#include "Virtio.h"

#include "../core/Log.h"

#include <Windows.h>

#include <atomic>

namespace vmm {
namespace {
constexpr std::uint16_t kDescNext = 1;
constexpr std::uint16_t kDescWrite = 2;
constexpr std::uint16_t kDescIndirect = 4;
} // namespace

bool VirtQueue::PublishAvailEvent(const GuestMemory& memory)
{
    if (!eventIndex_) return false;
    // used->avail_event, after the size_ used elements.
    (void)memory.WriteValue(Used() + 4 + size_ * 8ull, lastAvailable_);
    std::atomic_thread_fence(std::memory_order_seq_cst); // Write it before reading the index again.
    std::uint16_t index = 0;
    return memory.ReadValue(Available() + 2, index) && index != lastAvailable_;
}

bool VirtQueue::HasAvailable(const GuestMemory& memory)
{
    if (!Ready()) return false;
    std::uint16_t index = 0;
    if (!memory.ReadValue(Available() + 2, index)) return false;
    return index != lastAvailable_ || PublishAvailEvent(memory);
}

bool VirtQueue::Pop(const GuestMemory& memory, Element& element)
{
    if (!Ready()) return false;
    std::uint16_t availableIndex = 0;
    if (!memory.ReadValue(Available() + 2, availableIndex)) return false;
    if (availableIndex == lastAvailable_ &&
        (!PublishAvailEvent(memory) || !memory.ReadValue(Available() + 2, availableIndex))) {
        return false;
    }
    std::uint16_t head = 0;
    if (!memory.ReadValue(Available() + 4 + (lastAvailable_ % size_) * 2ull, head)) return false;
    ++lastAvailable_;

    element.head = head;
    element.readable.clear();
    element.writable.clear();

    return ReadChain(memory, Descriptors(), size_, head, true, element);
}

// Walks a descriptor chain in `table` (the ring's table or an indirect table).
bool VirtQueue::ReadChain(const GuestMemory& memory, std::uint64_t table, std::uint32_t tableSize,
                          std::uint16_t first, bool allowIndirect, Element& element)
{
    std::uint16_t index = first;
    for (std::uint32_t count = 0; count < tableSize; ++count) {
        if (index >= tableSize) return false;
        const auto descriptor = table + index * 16ull;
        std::uint64_t address = 0;
        std::uint32_t length = 0;
        std::uint16_t flags = 0;
        std::uint16_t next = 0;
        if (!memory.ReadValue(descriptor, address) || !memory.ReadValue(descriptor + 8, length) ||
            !memory.ReadValue(descriptor + 12, flags) || !memory.ReadValue(descriptor + 14, next)) {
            return false;
        }
        if ((flags & kDescIndirect) != 0) {
            // An indirect table replaces the rest of the chain and cannot nest.
            if (!allowIndirect || length < 16 || (length % 16) != 0 || length > 16 * 4096) return false;
            return ReadChain(memory, address, length / 16, 0, false, element);
        }
        ((flags & kDescWrite) != 0 ? element.writable : element.readable).push_back({address, length});
        if ((flags & kDescNext) == 0) return true;
        index = next;
    }
    return false;
}

void VirtQueue::Push(const GuestMemory& memory, std::uint16_t head, std::uint32_t written)
{
    std::uint16_t usedIndex = 0;
    if (!memory.ReadValue(Used() + 2, usedIndex)) return;
    const auto slot = Used() + 4 + (usedIndex % size_) * 8ull;
    (void)memory.WriteValue(slot, static_cast<std::uint32_t>(head));
    (void)memory.WriteValue(slot + 4, written);
    (void)memory.WriteValue(Used() + 2, static_cast<std::uint16_t>(usedIndex + 1));
}

bool VirtQueue::NeedInterrupt(const GuestMemory& memory)
{
    if (!eventIndex_) {
        std::uint16_t flags = 0;
        return !(memory.ReadValue(Available(), flags) && (flags & 1) != 0);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst); // The used index is written before used_event is read.
    std::uint16_t usedIndex = 0;
    std::uint16_t usedEvent = 0;
    // avail->used_event, after the size_ available entries.
    if (!memory.ReadValue(Used() + 2, usedIndex) || !memory.ReadValue(Available() + 4 + size_ * 2ull, usedEvent)) return true;
    const auto previous = signalledUsed_;
    signalledUsed_ = usedIndex;
    // vring_need_event: used_event lies in [previous, usedIndex).
    return static_cast<std::uint16_t>(usedIndex - usedEvent - 1) < static_cast<std::uint16_t>(usedIndex - previous);
}

std::uint32_t VirtQueue::EventIndexOffer() noexcept
{
    static const bool disabled = [] {
        char value[8]{};
        return GetEnvironmentVariableA("VIRTUALISEUR_SANS_EVENT_IDX", value, sizeof(value)) > 0 && value[0] == '1';
    }();
    return disabled ? 0 : kFeatureEventIndex;
}

} // namespace vmm
