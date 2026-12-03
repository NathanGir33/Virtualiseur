#pragma once

#include "Virgl.h"
#include "VirtioModern.h"
#include "../core/SharedGpu.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace vmm {

// Host copy of the guest screen, filled by VirtioGpu::CopyScanout. In virgl
// mode with Direct3D sharing, `texture` holds the screen instead of `pixels`.
struct ScanoutCopy {
    std::vector<std::uint8_t> pixels; // BGRX, stride = width * 4.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::shared_ptr<SharedScanout> texture;
};

// Guest cursor plane (hardware cursor) as set by the guest driver.
struct GpuCursor {
    bool visible = false;
    std::int32_t x = 0; // Top-left corner on the guest screen.
    std::int32_t y = 0;
    std::uint32_t hotX = 0;
    std::uint32_t hotY = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> pixels; // Premultiplied BGRA.
    std::uint64_t shapeSerial = 0;
    std::uint64_t moveSerial = 0;
};

// virtio-gpu 2D display adapter (no 3D). The guest renders into resources
// in its own RAM and transfers the damaged rectangles to host copies; the
// host shows the scanout resource and draws the cursor plane itself, so
// moving the pointer never forces the guest to redraw the screen.
//
// The PCI function has the VGA class and a memory BAR over the boot
// framebuffer: Linux then hands the screen over from simpledrm/simplefb to
// virtio-gpu, as with a real graphics card.
//
// UEFI: the card is a virtio-vga, laid out as QEMU's: video RAM in BAR 0
// (moved by the firmware, see Vram), Bochs display registers in BAR 2
// (BochsDisplay), virtio transport in the 64-bit BAR 4. OVMF's QemuVideoDxe
// drives the VGA side (linear GOP framebuffer for the firmware, GRUB and
// Linux efifb/simpledrm); Linux's virtio_gpu takes the card over later and
// removes those framebuffers itself.
//
// With `enable3d` and virglrenderer available, the device also offers
// VIRTIO_GPU_F_VIRGL: the guest Mesa "virgl" driver then renders with the
// host GPU through OpenGL. Every command then runs on the GPU thread, and
// fenced commands complete when the host GPU has finished them. Flushed
// scanout rectangles go GPU to GPU into a shared Direct3D texture the window
// draws as is (WGL_NV_DX_interop2), or are read back to system memory.
class VirtioGpu final : public VirtioModernDevice {
public:
    VirtioGpu(const GuestMemory& memory, const VirtioPlacement& placement,
              std::uint32_t width, std::uint32_t height, std::uint64_t framebufferBase,
              std::uint64_t framebufferBytes, bool enable3d, class Vram* vram = nullptr,
              class BochsDisplay* vga = nullptr);
    ~VirtioGpu() override;

    // A guest driver has set a scanout (Linux's virtio_gpu): the VGA
    // framebuffer is no longer the screen, for the life of the device.
    bool DriverScanoutSeen() const noexcept { return driverScanout_.load(std::memory_order_acquire); }

    bool Accelerated() const noexcept { return virgl_ != nullptr; }

    // UI side (any thread, no device lock). Returns false while the guest
    // driver shows nothing (the boot framebuffer is then the screen). Copies
    // the rows changed since the previous call into `copy` and adds them to
    // `rows`.
    bool CopyScanout(ScanoutCopy& copy, DirtyRows& rows);
    // Whole current screen as BGRX (stride = width * 4), for a thumbnail: a
    // separate copy that leaves the window's dirty rows alone. In the virgl
    // texture mode the shared texture is read back through a staging texture.
    bool SnapshotScanout(std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height);
    // Copies the cursor state; the image is copied only when its serial
    // differs from `cursor.shapeSerial`. Returns true if anything changed.
    bool CursorSnapshot(GpuCursor& cursor);

    // Device lock held: asks the guest to switch to a new resolution.
    void RequestDisplaySize(std::uint32_t width, std::uint32_t height);
    // Any thread: the size the guest driver last set on its scanout
    // ({0, 0} before it took the screen), to see whether it followed a request.
    std::pair<std::uint32_t, std::uint32_t> ScanoutSize() const noexcept
    {
        const auto size = scanoutSize_.load();
        return {static_cast<std::uint32_t>(size >> 32), static_cast<std::uint32_t>(size)};
    }
    // UI thread: the window can draw the shared Direct3D texture (virgl mode).
    void SetTextureDisplay(bool enabled);
    // Any thread: allows the shared texture at all (--gpu-share, control pipe).
    void SetShareAllowed(bool allowed);

    std::uint64_t Flushes() const noexcept { return flushes_.load(); }
    std::uint64_t Submits() const noexcept { return submits_.load(); }

protected:
    void RamBarChanged(std::uint32_t index, std::uint32_t base, bool mapped) override;
    // VIRTIO_GPU_F_EDID always (the window's size as the native mode: Windows'
    // viogpudo switches to it), VIRTIO_GPU_F_VIRGL with virglrenderer.
    std::uint64_t DeviceFeatures() const override { return kFeatureEdid | (virgl_ ? kFeatureVirgl : 0); }
    std::uint8_t ReadDeviceConfig(std::uint32_t offset) override;
    void WriteDeviceConfig(std::uint32_t offset, std::uint8_t value) override;
    void QueueNotify(std::uint16_t queue) override;
    // 3D: the doorbells wake the GPU thread itself (one thread wake-up per
    // command instead of two: EDK2's GOP sends hundreds, one at a time).
    HANDLE NotifyEvent(std::uint16_t queue) override { return virgl_ && queue < 2 ? gpuWake_[queue] : nullptr; }
    void DeviceReset() override;
    void DriverOk() override;

private:
    struct BackingEntry {
        std::uint8_t* host;
        std::uint64_t offset; // Offset of this entry in the backing store.
        std::uint32_t length;
    };
    struct Resource {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool swapRedBlue = false;
        std::vector<std::uint8_t> pixels; // Host copy, BGRA, stride = width * 4.
        std::vector<BackingEntry> backing;
        std::uint64_t backingBytes = 0;
    };
    struct Rect {
        std::uint32_t x, y, width, height;
    };

    void ProcessControlQueue();
    void ProcessCursorQueue();
    // Executes one control command; returns the response length written in `response`.
    std::size_t Execute(const std::vector<std::uint8_t>& request, std::vector<std::uint8_t>& response);
    std::uint32_t CreateResource(const std::vector<std::uint8_t>& request);
    std::uint32_t AttachBacking(const std::vector<std::uint8_t>& request);
    std::uint32_t TransferToHost(const std::vector<std::uint8_t>& request);
    std::uint32_t SetScanout(const std::vector<std::uint8_t>& request);
    std::uint32_t Flush(const std::vector<std::uint8_t>& request);
    // GET_EDID: an EDID whose preferred mode is the current display size.
    std::uint32_t GetEdid(const std::vector<std::uint8_t>& request, std::vector<std::uint8_t>& response) const;
    static constexpr std::uint64_t kFeatureVirgl = 1ull << 0;
    static constexpr std::uint64_t kFeatureEdid = 1ull << 1;
    void UpdateCursor(const std::vector<std::uint8_t>& request, bool move);
    bool CopyFromBacking(const Resource& resource, std::uint64_t offset, std::uint8_t* destination,
                         std::size_t length) const;
    std::shared_ptr<Resource> Find(std::uint32_t id) const;

    // --- 3D (virgl) mode: everything below runs on the GPU thread. ---
    struct Command {
        std::uint16_t queue = 0;
        std::uint16_t head = 0;
        std::vector<VirtQueue::Buffer> writable;
        std::vector<std::uint8_t> request;
        std::vector<std::uint8_t> response;
        std::uint64_t generation = 0;
    };
    struct VirglResource {
        std::vector<VirglIovec> iov; // Owned here, referenced by virglrenderer while attached.
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };
    void PostCommands(std::uint16_t queue);
    void Execute3d(const std::shared_ptr<Command>& command);
    std::uint32_t Execute3dControl(Command& command);
    void Cursor3d(const Command& command);
    void Complete(const Command& command);
    void OnFence(std::uint32_t fence);
    void Readback(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);
    // Brings this scanout rectangle (resource coordinates) to the window:
    // GPU copy into the shared texture, or readback to system memory.
    void UpdateScreen(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);
    bool UseTexture();
    bool EnsureSharedTexture(std::uint32_t width, std::uint32_t height);
    void RefreshScreen(); // Whole scanout again (display path changed).
    // Guest flushes (virgl): accumulated, then brought to the window at most
    // every kScreenInterval. EDK2's GOP flushes every small blit (hundreds
    // per GRUB key press), each copy locking the Direct3D interop: copied
    // one by one they made GRUB crawl. A guest presenting frames (one flush
    // per frame, 16 ms apart at 60 Hz) is copied at once, as before.
    void QueueScreenUpdate(std::uint32_t left, std::uint32_t top, std::uint32_t right, std::uint32_t bottom);
    void FlushScreenUpdates();
    void Reset3d();
    bool BuildBacking(const std::vector<std::uint8_t>& request, std::vector<BackingEntry>& backing,
                      std::uint64_t& total) const;

    std::unique_ptr<VirglRenderer> virgl_;
    HANDLE gpuWake_[2] = {}; // Doorbell events of the control and cursor queues (3D).
    // The guest driver negotiated VIRTIO_GPU_F_VIRGL (Linux with Mesa). The
    // UEFI firmware and boot loaders do not: their 2D commands are then run
    // at once in system memory (as without 3D), not through virglrenderer.
    std::atomic_bool use3d_ = false;
    std::uint32_t numCapsets_ = 0;
    std::uint32_t capsetVersion_[2] = {};
    std::uint32_t capsetSize_[2] = {};
    std::atomic_uint64_t generation_ = 0;
    std::map<std::uint32_t, VirglResource> virglResources_;
    std::deque<std::shared_ptr<Command>> fenced_;
    std::uint32_t scanoutResourceId_ = 0;
    // GPU thread: pending flushed area (scanout resource coordinates).
    bool pendingScreen_ = false;
    std::uint32_t pendingLeft_ = 0, pendingTop_ = 0, pendingRight_ = 0, pendingBottom_ = 0;
    std::chrono::steady_clock::time_point lastScreenUpdate_{};
    bool scanoutSwapRedBlue_ = false;
    bool sharedFailed_ = false;                 // GPU thread: the texture path broke, readback for good.
    std::atomic_bool textureDisplay_ = false;   // Set by the UI.
    std::atomic_bool shareAllowed_ = true;      // --gpu-share / control pipe.
    std::atomic_bool textureActive_ = false;    // The shared texture holds the screen.
    std::shared_ptr<SharedScanout> shared_ = std::make_shared<SharedScanout>();

    std::atomic_uint32_t displayWidth_;
    std::atomic_uint32_t displayHeight_;
    std::uint32_t eventsRead_ = 0;
    mutable std::atomic<std::uint64_t> lastEdidSize_ = 0; // width << 32 | height of the last EDID served (log).
    std::atomic<std::uint64_t> scanoutSize_ = 0;          // ScanoutSize(): width << 32 | height.
    std::map<std::uint32_t, std::shared_ptr<Resource>> resources_;
    std::uint64_t resourceBytes_ = 0;

    // Shared with the UI thread.
    std::mutex displayMutex_;
    std::shared_ptr<Resource> scanout_;
    Rect scanoutRect_{};
    bool scanoutActive_ = false;
    class Vram* vram_ = nullptr;
    std::atomic_bool driverScanout_ = false;
    bool fullCopy_ = true;
    DirtyRows dirty_; // Scanout rows flushed since the last copy.
    GpuCursor cursor_;

    std::atomic_uint64_t flushes_ = 0;
    std::atomic_uint64_t submits_ = 0;
};

} // namespace vmm
