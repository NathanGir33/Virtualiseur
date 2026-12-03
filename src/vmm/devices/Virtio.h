#pragma once

#include "../core/Bus.h"
#include "../core/GuestMemory.h"
#include "Pci.h"

#include <cstdint>
#include <vector>

namespace vmm {

// Split virtqueue (virtio 1.0): the driver gives the addresses of the
// descriptor table, the available (driver) ring and the used (device) ring.
class VirtQueue final {
public:
    static constexpr std::uint16_t kSize = 256; // Maximum queue size.

    struct Buffer {
        std::uint64_t address;
        std::uint32_t length;
    };
    struct Element {
        std::uint16_t head = 0;
        std::vector<Buffer> readable; // Driver -> device.
        std::vector<Buffer> writable; // Device -> driver.
    };

    // `size` must be a power of two no larger than kSize. `eventIndex`:
    // VIRTIO_RING_F_EVENT_IDX was negotiated.
    void Enable(std::uint64_t descriptors, std::uint64_t available, std::uint64_t used, std::uint16_t size,
                bool eventIndex = false) noexcept
    {
        descriptors_ = descriptors;
        available_ = available;
        used_ = used;
        size_ = size;
        ready_ = size != 0 && size <= kSize && (size & (size - 1)) == 0;
        lastAvailable_ = 0;
        signalledUsed_ = 0;
        eventIndex_ = eventIndex;
    }
    bool Ready() const noexcept { return ready_; }
    void Reset() noexcept { ready_ = false; lastAvailable_ = 0; signalledUsed_ = 0; }

    // With EVENT_IDX, an empty ring also asks the driver to notify the next
    // buffer it adds (avail_event), then looks again: one added meanwhile is seen.
    bool HasAvailable(const GuestMemory& memory);
    // Pops the next descriptor chain. Returns false when the ring is empty or
    // the chain is malformed (the chain is then skipped).
    bool Pop(const GuestMemory& memory, Element& element);
    void Push(const GuestMemory& memory, std::uint16_t head, std::uint32_t written);
    // After Push: whether the driver wants an interrupt. Without EVENT_IDX,
    // unless it set VRING_AVAIL_F_NO_INTERRUPT; with it, only once the used
    // index passed the used_event it wrote (it polls the ring meanwhile).
    bool NeedInterrupt(const GuestMemory& memory);

    static constexpr std::uint32_t kFeatureIndirectDescriptors = 1u << 28;
    static constexpr std::uint32_t kFeatureEventIndex = 1u << 29;
    // kFeatureEventIndex, or 0 with VIRTUALISEUR_SANS_EVENT_IDX=1 (A/B measurements).
    static std::uint32_t EventIndexOffer() noexcept;

private:
    static bool ReadChain(const GuestMemory& memory, std::uint64_t table, std::uint32_t tableSize,
                          std::uint16_t first, bool allowIndirect, Element& element);
    std::uint64_t Descriptors() const noexcept { return descriptors_; }
    std::uint64_t Available() const noexcept { return available_; }
    std::uint64_t Used() const noexcept { return used_; }

    std::uint64_t descriptors_ = 0;
    std::uint64_t available_ = 0;
    std::uint64_t used_ = 0;
    std::uint16_t size_ = kSize;
    // EVENT_IDX: writes avail_event = lastAvailable_ and tells whether a
    // buffer was added meanwhile.
    bool PublishAvailEvent(const GuestMemory& memory);

    bool ready_ = false;
    bool eventIndex_ = false;
    std::uint16_t lastAvailable_ = 0;
    std::uint16_t signalledUsed_ = 0; // Used index at the last interrupt decision.
};

} // namespace vmm
