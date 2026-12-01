#include "BochsDisplay.h"

#include "../core/Log.h"
#include "LegacyDevices.h"

#include <algorithm>
#include <cstring>

namespace vmm {
namespace {

// DISPI register indices and ENABLE bits (QEMU's hw/display/vga.c).
constexpr std::uint32_t kId = 0x0;
constexpr std::uint32_t kXres = 0x1;
constexpr std::uint32_t kYres = 0x2;
constexpr std::uint32_t kBpp = 0x3;
constexpr std::uint32_t kEnable = 0x4;
constexpr std::uint32_t kVirtWidth = 0x6;
constexpr std::uint32_t kVirtHeight = 0x7;
constexpr std::uint32_t kXOffset = 0x8;
constexpr std::uint32_t kYOffset = 0x9;
constexpr std::uint32_t kVideoMemory64K = 0xA;
constexpr std::uint16_t kEnabled = 0x01;
constexpr std::uint16_t kGetCaps = 0x02;
constexpr std::uint16_t kLinearFramebuffer = 0x40;
constexpr std::uint16_t kId5 = 0xB0C5;

// EDID 1.4 block with one preferred mode: OVMF picks its resolution from
// it, so the firmware screen already has the window's size.
std::array<std::uint8_t, 128> BuildEdid(std::uint32_t width, std::uint32_t height)
{
    width = std::clamp<std::uint32_t>(width, 640, 4095);
    height = std::clamp<std::uint32_t>(height, 480, 4095);
    std::array<std::uint8_t, 128> e{};
    const std::uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    std::memcpy(e.data(), header, 8);
    const std::uint16_t maker = (('V' - '@') << 10) | (('R' - '@') << 5) | ('T' - '@'); // "VRT".
    e[8] = static_cast<std::uint8_t>(maker >> 8);
    e[9] = static_cast<std::uint8_t>(maker);
    e[10] = 0x01;            // Product code.
    e[16] = 1;               // Week 1,
    e[17] = 2026 - 1990;     // 2026.
    e[18] = 1;               // EDID 1.4.
    e[19] = 4;
    e[20] = 0x80;            // Digital input.
    e[21] = static_cast<std::uint8_t>(width * 254 / 9600); // Size in cm at 96 dpi.
    e[22] = static_cast<std::uint8_t>(height * 254 / 9600);
    e[23] = 120;             // Gamma 2.2.
    e[24] = 0x06;            // sRGB, preferred timing is the native mode.
    const std::uint8_t chroma[10] = {0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54}; // sRGB.
    std::memcpy(e.data() + 25, chroma, 10);
    for (int slot = 0; slot < 8; ++slot) e[38 + slot * 2] = e[39 + slot * 2] = 0x01; // No standard timings.

    // Detailed timing: reduced blanking, 60 Hz (30 Hz if the clock overflows).
    const std::uint32_t hBlank = 160, hSyncOffset = 48, hSyncWidth = 32;
    const std::uint32_t vBlank = 30, vSyncOffset = 3, vSyncWidth = 6;
    std::uint64_t clock = static_cast<std::uint64_t>(width + hBlank) * (height + vBlank) * 60 / 10000;
    if (clock > 0xFFFF) clock /= 2;
    auto* d = e.data() + 54;
    d[0] = static_cast<std::uint8_t>(clock);
    d[1] = static_cast<std::uint8_t>(clock >> 8);
    d[2] = static_cast<std::uint8_t>(width);
    d[3] = static_cast<std::uint8_t>(hBlank);
    d[4] = static_cast<std::uint8_t>(((width >> 8) << 4) | (hBlank >> 8));
    d[5] = static_cast<std::uint8_t>(height);
    d[6] = static_cast<std::uint8_t>(vBlank);
    d[7] = static_cast<std::uint8_t>(((height >> 8) << 4) | (vBlank >> 8));
    d[8] = static_cast<std::uint8_t>(hSyncOffset);
    d[9] = static_cast<std::uint8_t>(hSyncWidth);
    d[10] = static_cast<std::uint8_t>((vSyncOffset << 4) | vSyncWidth);
    d[11] = 0;
    const std::uint32_t widthMm = width * 254 / 960, heightMm = height * 254 / 960;
    d[12] = static_cast<std::uint8_t>(widthMm);
    d[13] = static_cast<std::uint8_t>(heightMm);
    d[14] = static_cast<std::uint8_t>(((widthMm >> 8) << 4) | ((heightMm >> 8) & 0x0F));
    d[17] = 0x1E;            // Digital separate sync, positive polarities.
    // Monitor name, then two dummy descriptors.
    const std::uint8_t name[18] = {0, 0, 0, 0xFC, 0, 'V', 'i', 'r', 't', 'u', 'a', 'l', 'i', 's', 'e', 'u', 'r', '\n'};
    std::memcpy(e.data() + 72, name, 18);
    e[93] = 0x10;
    e[111] = 0x10;
    std::uint8_t sum = 0;
    for (int index = 0; index < 127; ++index) sum = static_cast<std::uint8_t>(sum + e[index]);
    e[127] = static_cast<std::uint8_t>(0x100 - sum);
    return e;
}

} // namespace

BochsDisplay::BochsDisplay(std::uint32_t vramBytes, std::uint32_t preferredWidth, std::uint32_t preferredHeight,
                           VgaRegisters& vga, DeviceLock& vgaLock)
    : vramBytes_(vramBytes), vga_(vga), vgaLock_(vgaLock), edid_(BuildEdid(preferredWidth, preferredHeight))
{
    registers_[kId] = kId5;
    registers_[kBpp] = 8;
}

BochsDisplay::Mode BochsDisplay::CurrentMode() const
{
    const std::lock_guard guard(mutex_);
    return mode_;
}

std::uint16_t BochsDisplay::ReadRegister(std::uint32_t index)
{
    if (index >= registers_.size()) return 0;
    if ((registers_[kEnable] & kGetCaps) != 0) {
        // Capabilities: the largest mode the card accepts.
        if (index == kXres) return 16000;
        if (index == kYres) return 12000;
        if (index == kBpp) return 32;
    }
    if (index == kVideoMemory64K) return static_cast<std::uint16_t>(vramBytes_ >> 16);
    return registers_[index];
}

void BochsDisplay::WriteRegister(std::uint32_t index, std::uint16_t value)
{
    if (index >= registers_.size()) return;
    const auto bytesPerPixel = [this] { return (std::max<std::uint32_t>)(1, (registers_[kBpp] + 7) / 8); };
    switch (index) {
    case kId:
        if (value >= 0xB0C0 && value <= kId5) registers_[kId] = value;
        break;
    case kBpp:
        registers_[kBpp] = value == 0 ? 8 : value;
        break;
    case kEnable:
        if ((value & kEnabled) != 0 && (registers_[kEnable] & kEnabled) == 0) {
            // Enabling: virtual screen = visible screen, at the start of the video RAM.
            registers_[kVirtWidth] = registers_[kXres];
            const auto line = registers_[kXres] * bytesPerPixel();
            registers_[kVirtHeight] = static_cast<std::uint16_t>(line == 0 ? 0 : (std::min<std::uint32_t>)(0xFFFF, vramBytes_ / line));
            registers_[kXOffset] = 0;
            registers_[kYOffset] = 0;
        }
        registers_[kEnable] = value;
        break;
    case kVirtWidth:
        if (value >= registers_[kXres]) {
            registers_[kVirtWidth] = value;
            const auto line = value * bytesPerPixel();
            registers_[kVirtHeight] = static_cast<std::uint16_t>(line == 0 ? 0 : (std::min<std::uint32_t>)(0xFFFF, vramBytes_ / line));
        }
        break;
    case kVirtHeight:
    case kVideoMemory64K:
        break; // Read-only.
    default:
        registers_[index] = value;
        break;
    }
    UpdateMode();
}

void BochsDisplay::UpdateMode()
{
    Mode mode;
    const auto enable = registers_[kEnable];
    mode.bpp = registers_[kBpp];
    mode.width = registers_[kXres];
    mode.height = registers_[kYres];
    const std::uint64_t virtualWidth = (std::max)(registers_[kVirtWidth], registers_[kXres]);
    mode.stride = static_cast<std::uint32_t>(virtualWidth * 4);
    mode.offset = (static_cast<std::uint64_t>(registers_[kYOffset]) * virtualWidth + registers_[kXOffset]) * 4;
    mode.active = (enable & kEnabled) != 0 && (enable & kLinearFramebuffer) != 0 && mode.bpp == 32 && mode.width != 0 &&
                  mode.height != 0 && mode.offset + static_cast<std::uint64_t>(mode.stride) * mode.height <= vramBytes_;
    if (mode.active == mode_.active && mode.width == mode_.width && mode.height == mode_.height &&
        mode.stride == mode_.stride && mode.offset == mode_.offset) {
        return;
    }
    if (mode.active) {
        VMM_INFO("Affichage VGA (Bochs) : %ux%u, 32 bits, %u octets par ligne.", mode.width, mode.height, mode.stride);
    } else if ((enable & kEnabled) != 0 && mode.bpp != 32 && !unsupportedLogged_) {
        unsupportedLogged_ = true;
        VMM_WARN("Affichage VGA (Bochs) : mode %u bits non affiché (32 bits seulement).", mode.bpp);
    }
    mode.serial = mode_.serial + 1;
    mode_ = mode;
}

std::uint64_t BochsDisplay::MmioRead(std::uint64_t address, std::uint8_t size)
{
    const auto offset = static_cast<std::uint32_t>(address & (kMmioSize - 1)); // The BAR is 4 KiB aligned.
    std::uint64_t value = 0;
    for (std::uint8_t byte = 0; byte < size; ++byte) {
        const auto at = offset + byte;
        std::uint8_t part = 0;
        if (at < edid_.size()) {
            part = edid_[at];
        } else if (at >= 0x400 && at < 0x420) {
            const std::lock_guard guard(vgaLock_);
            part = static_cast<std::uint8_t>(vga_.IoRead(static_cast<std::uint16_t>(0x3C0 + at - 0x400), 1));
        } else if (at >= 0x500 && at < 0x520) {
            const std::lock_guard guard(mutex_);
            part = static_cast<std::uint8_t>(ReadRegister((at - 0x500) >> 1) >> (((at - 0x500) & 1) * 8));
        } else if (at >= 0x600 && at < 0x608) {
            const std::uint32_t ext = at < 0x604 ? 8 : endian_; // Region size, byte order.
            part = static_cast<std::uint8_t>(ext >> ((at & 3) * 8));
        }
        value |= static_cast<std::uint64_t>(part) << (byte * 8);
    }
    return value;
}

void BochsDisplay::MmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value)
{
    const auto offset = static_cast<std::uint32_t>(address & (kMmioSize - 1));
    if (offset >= 0x400 && offset < 0x420) {
        // Legacy VGA registers (attribute controller, misc...): absorbed by
        // the same register file as the ports.
        const std::lock_guard guard(vgaLock_);
        for (std::uint8_t byte = 0; byte < size && offset + byte < 0x420; ++byte) {
            vga_.IoWrite(static_cast<std::uint16_t>(0x3C0 + offset + byte - 0x400), 1, static_cast<std::uint8_t>(value >> (byte * 8)));
        }
    } else if (offset >= 0x500 && offset < 0x520 && size >= 2 && (offset & 1) == 0) {
        const std::lock_guard guard(mutex_);
        WriteRegister((offset - 0x500) >> 1, static_cast<std::uint16_t>(value));
        if (size >= 4) WriteRegister((offset - 0x500 + 2) >> 1, static_cast<std::uint16_t>(value >> 16));
    } else if (offset == 0x604 && size == 4) {
        endian_ = static_cast<std::uint32_t>(value) == 0xBEBEBEBE ? 0xBEBEBEBE : 0x1E1E1E1E;
    }
}

std::uint32_t BochsDisplay::IoRead(std::uint16_t port, std::uint8_t size)
{
    const std::lock_guard guard(mutex_);
    if (port == 0x1CE) return index_;
    if (port == 0x1CF || port == 0x1D0) return ReadRegister(index_) & (size == 1 ? 0xFF : 0xFFFF);
    return 0xFFFF;
}

void BochsDisplay::IoWrite(std::uint16_t port, std::uint8_t /*size*/, std::uint32_t value)
{
    const std::lock_guard guard(mutex_);
    if (port == 0x1CE) index_ = static_cast<std::uint16_t>(value);
    else if (port == 0x1CF || port == 0x1D0) WriteRegister(index_, static_cast<std::uint16_t>(value));
}

} // namespace vmm
