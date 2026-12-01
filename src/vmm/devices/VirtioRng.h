#pragma once

#include "VirtioModern.h"

#include <atomic>
#include <cstdint>

namespace vmm {

// virtio-rng (entropy source, modern 1AF4:1044, class "other"). One request
// queue: each guest buffer is filled from the Windows system RNG
// (BCryptGenRandom), at most 64 KiB per request. Linux's hw_random driver
// (virtio-rng) then feeds the kernel's entropy pool from the first boot.
class VirtioRng final : public VirtioModernDevice {
public:
    VirtioRng(const GuestMemory& memory, const VirtioPlacement& placement);

    std::uint64_t BytesProvided() const noexcept { return bytes_.load(); }

protected:
    std::uint64_t DeviceFeatures() const override { return 0; }
    std::uint8_t ReadDeviceConfig(std::uint32_t) override { return 0; } // No device configuration.
    void QueueNotify(std::uint16_t queue) override;

private:
    std::atomic_uint64_t bytes_ = 0;
    bool failureLogged_ = false;
};

} // namespace vmm
