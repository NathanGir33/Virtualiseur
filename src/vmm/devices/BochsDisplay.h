#pragma once

#include "../core/Bus.h"

#include <array>
#include <cstdint>
#include <mutex>

namespace vmm {

class VgaRegisters;

// EDID 1.4 block (128 bytes) whose only detailed timing, the preferred
// native mode, is `width` x `height` (640x480 to 4095x4095): the Bochs MMIO
// BAR for OVMF, and virtio-gpu's GET_EDID for the guest drivers.
std::array<std::uint8_t, 128> BuildEdid(std::uint32_t width, std::uint32_t height);

// VGA side of the virtio-vga card (UEFI): the Bochs "DISPI" display
// interface of QEMU's standard VGA, through which OVMF's QemuVideoDxe sets a
// linear framebuffer mode in the video RAM (BAR 0). Its MMIO BAR (BAR 2,
// 4 KiB), as QEMU lays it out:
//   0x000  EDID (128 bytes): the preferred mode is the window's resolution
//   0x400  VGA registers 0x3C0-0x3DF (forwarded to VgaRegisters)
//   0x500  DISPI registers, 16 bits each (index << 1)
//   0x600  QEMU extended registers (size, byte order)
// plus the legacy index/data ports 0x1CE/0x1CF (QemuVideoDxe falls back to
// them without the MMIO BAR).
class BochsDisplay final : public MmioDevice, public IoDevice {
public:
    static constexpr std::uint32_t kMmioSize = 0x1000;

    // What the display shows: a 32 bpp linear mode, or nothing.
    struct Mode {
        bool active = false;      // Enabled, linear framebuffer, 32 bpp.
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t stride = 0; // Bytes per line (virtual width).
        std::uint64_t offset = 0; // First visible pixel in the video RAM.
        std::uint32_t bpp = 0;
        std::uint64_t serial = 0; // Changes with every mode change.
    };

    BochsDisplay(std::uint32_t vramBytes, std::uint32_t preferredWidth, std::uint32_t preferredHeight,
                 VgaRegisters& vga, DeviceLock& vgaLock);

    Mode CurrentMode() const;
    // Taken around every register access (MMIO BAR, ports): the VM-wide lock.
    DeviceLock& Lock() noexcept { return vgaLock_; }

    std::uint64_t MmioRead(std::uint64_t address, std::uint8_t size) override;
    void MmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value) override;
    std::uint32_t IoRead(std::uint16_t port, std::uint8_t size) override;
    void IoWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    std::uint16_t ReadRegister(std::uint32_t index);
    void WriteRegister(std::uint32_t index, std::uint16_t value);
    void UpdateMode();

    const std::uint32_t vramBytes_;
    VgaRegisters& vga_;
    DeviceLock& vgaLock_;
    std::array<std::uint8_t, 128> edid_{};

    mutable std::mutex mutex_;
    std::array<std::uint16_t, 16> registers_{};
    std::uint16_t index_ = 0; // Port 0x1CE.
    std::uint32_t endian_ = 0x1E1E1E1E; // Little-endian framebuffer.
    Mode mode_;
    bool unsupportedLogged_ = false;
};

} // namespace vmm
