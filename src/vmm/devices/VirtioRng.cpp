#include "VirtioRng.h"

#include "../core/Log.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace vmm {
namespace {

constexpr std::uint32_t kMaxRequest = 64 * 1024;

} // namespace

VirtioRng::VirtioRng(const GuestMemory& memory, const VirtioPlacement& placement)
    : VirtioModernDevice(4, 0xFF, 0x00, memory, placement, 1) // Virtio device type 4: entropy source.
{
}

void VirtioRng::QueueNotify(std::uint16_t queue)
{
    if (queue != 0) return;
    auto& ring = queues_[0];
    VirtQueue::Element element;
    std::vector<std::uint8_t> random;
    bool any = false;
    while (ring.Pop(memory_, element)) {
        std::uint32_t written = 0;
        for (const auto& buffer : element.writable) {
            const auto count = (std::min)(buffer.length, kMaxRequest - written);
            if (count == 0) break;
            random.resize(count);
            if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random.data(), count, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
                if (!failureLogged_) {
                    failureLogged_ = true;
                    VMM_WARN("virtio-rng : BCryptGenRandom a échoué, requête rendue vide.");
                }
                break;
            }
            if (!memory_.Write(buffer.address, random.data(), count)) break;
            written += count;
        }
        ring.Push(memory_, element.head, written);
        bytes_ += written;
        any = true;
    }
    if (any) SignalUsedBuffers(0);
}

} // namespace vmm
