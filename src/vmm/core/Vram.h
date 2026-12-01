#pragma once

#include "DirtyRows.h"
#include "WindowsHypervisorBackend.h"

#include <cstdint>
#include <mutex>
#include <vector>

namespace vmm {

// Video RAM of the virtio-vga card (UEFI): host memory the guest sees
// through PCI BAR 0, wherever the firmware puts it. Mapped with WHP dirty
// page tracking, so that the screen of a linear-framebuffer client (OVMF's
// QemuVideoDxe, GRUB, Linux efifb/simpledrm) is refreshed from the pages it
// really wrote, without any exit: reads and writes run at RAM speed.
class Vram final {
public:
    Vram(virtualiseur::whp::Partition& partition, std::uint32_t bytes);
    ~Vram();
    Vram(const Vram&) = delete;
    Vram& operator=(const Vram&) = delete;

    std::uint32_t Size() const noexcept { return size_; }
    std::uint8_t* Data() const noexcept { return data_; }

    // BAR 0 placed at `base` / no longer decoded (vCPU thread, PCI config).
    void Map(std::uint64_t base);
    void Unmap();

    // Display thread: adds to `rows` the rows of the visible window
    // [offset, offset + stride * height) written since the previous query.
    // Only those pages are queried. Everything after a (re)mapping, or when
    // WHP cannot track this range.
    void DirtyRows(std::uint64_t offset, std::uint32_t stride, std::uint32_t height, vmm::DirtyRows& rows);

private:
    virtualiseur::whp::Partition& partition_;
    std::uint8_t* data_ = nullptr;
    std::uint32_t size_ = 0;
    std::mutex mutex_;
    std::uint64_t base_ = 0;
    bool mapped_ = false;
    bool tracked_ = false;
    bool fresh_ = false; // Mapped since the last query: redraw everything.
    std::vector<std::uint64_t> bitmap_;
};

} // namespace vmm
