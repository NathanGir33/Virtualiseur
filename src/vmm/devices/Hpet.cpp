#include "Hpet.h"

#include "../core/Log.h"

#include <Windows.h>

#include <chrono>

namespace vmm {
namespace {

constexpr std::uint32_t kCapabilities = 0x000;
constexpr std::uint32_t kConfiguration = 0x010;
constexpr std::uint32_t kInterruptStatus = 0x020;
constexpr std::uint32_t kMainCounter = 0x0F0;
constexpr std::uint32_t kTimerBase = 0x100; // + 0x20 per timer: config, comparator, FSB route.

constexpr std::uint64_t kEnable = 1u << 0;
constexpr std::uint64_t kLevel = 1u << 1;       // Tn_INT_TYPE_CNF
constexpr std::uint64_t kInterruptEnable = 1u << 2;
constexpr std::uint64_t kPeriodic = 1u << 3;    // Tn_TYPE_CNF
constexpr std::uint64_t kPeriodicCapable = 1u << 4;
constexpr std::uint64_t k64BitCapable = 1u << 5;
constexpr std::uint64_t kValueSet = 1u << 6;    // Tn_VAL_SET_CNF
constexpr std::uint64_t k32BitMode = 1u << 8;
constexpr std::uint64_t kRouteMask = 0x1Full << 9;
constexpr std::uint64_t kTimerWritable = kLevel | kInterruptEnable | kPeriodic | kValueSet | k32BitMode | kRouteMask;
constexpr std::uint64_t kTicksPerSecond = 1'000'000'000'000'000ull / Hpet::kPeriodFemtoseconds;

std::uint64_t Qpc()
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}

} // namespace

Hpet::Hpet(InterruptSink& sink) : sink_(sink)
{
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    qpcFrequency_ = static_cast<std::uint64_t>(frequency.QuadPart);
    for (auto& timer : timers_) {
        timer.config = kPeriodicCapable | k64BitCapable | (static_cast<std::uint64_t>(kRouteCapability) << 32);
    }
    worker_ = std::jthread([this](std::stop_token stop) { Worker(stop); });
}

Hpet::~Hpet()
{
    worker_.request_stop();
    wake_.notify_all();
}

std::uint64_t Hpet::Counter() const
{
    if ((generalConfig_ & kEnable) == 0) return counterBase_;
    const auto elapsed = Qpc() - qpcBase_;
    // elapsed * kTicksPerSecond / qpcFrequency_, without overflowing.
    return counterBase_ + (elapsed / qpcFrequency_) * kTicksPerSecond + (elapsed % qpcFrequency_) * kTicksPerSecond / qpcFrequency_;
}

std::uint32_t Hpet::Route(const Timer& timer) const noexcept
{
    return static_cast<std::uint32_t>((timer.config & kRouteMask) >> 9);
}

std::uint64_t Hpet::ReadRegister(std::uint32_t offset) const
{
    switch (offset) {
    case kCapabilities:
        // Period (fs), vendor 8086, legacy replacement not supported, 64-bit
        // counter, 3 timers (count - 1), revision 1.
        return (kPeriodFemtoseconds << 32) | 0x80860000ull | (1u << 13) | ((kTimers - 1) << 8) | 0x01;
    case kConfiguration: return generalConfig_;
    case kInterruptStatus: return interruptStatus_;
    case kMainCounter: return Counter();
    default: break;
    }
    if (offset >= kTimerBase && offset < kTimerBase + 0x20 * kTimers) {
        const auto& timer = timers_[(offset - kTimerBase) / 0x20];
        switch ((offset - kTimerBase) % 0x20) {
        case 0x00: return timer.config;
        case 0x08: return (timer.config & k32BitMode) != 0 ? timer.comparator & 0xFFFFFFFF : timer.comparator;
        default: return 0; // FSB route: not supported.
        }
    }
    return 0;
}

void Hpet::WriteRegister(std::uint32_t offset, std::uint64_t value)
{
    switch (offset) {
    case kConfiguration: {
        const bool wasEnabled = (generalConfig_ & kEnable) != 0;
        const bool enabled = (value & kEnable) != 0;
        if (wasEnabled && !enabled) counterBase_ = Counter(); // Freeze.
        if (!wasEnabled && enabled) qpcBase_ = Qpc();          // Start from the frozen value.
        generalConfig_ = value & kEnable; // No legacy replacement.
        break;
    }
    case kInterruptStatus:
        // Writing 1 clears a level-triggered timer's status and its line.
        for (std::uint32_t index = 0; index < kTimers; ++index) {
            if ((value & interruptStatus_ & (1ull << index)) == 0) continue;
            interruptStatus_ &= ~(1ull << index);
            sink_.SetGsi(Route(timers_[index]), false);
        }
        break;
    case kMainCounter:
        // Written while halted (as the specification asks); otherwise restart from it.
        counterBase_ = value;
        qpcBase_ = Qpc();
        for (auto& timer : timers_) timer.armed = true;
        break;
    default:
        if (offset >= kTimerBase && offset < kTimerBase + 0x20 * kTimers) {
            auto& timer = timers_[(offset - kTimerBase) / 0x20];
            const auto index = static_cast<std::uint32_t>(&timer - timers_.data());
            switch ((offset - kTimerBase) % 0x20) {
            case 0x00: {
                auto config = (timer.config & ~kTimerWritable) | (value & kTimerWritable);
                // A route the timer cannot use keeps the previous one.
                const auto route = static_cast<std::uint32_t>((config & kRouteMask) >> 9);
                if ((kRouteCapability & (1u << route)) == 0) config = (config & ~kRouteMask) | (timer.config & kRouteMask);
                if ((timer.config & kLevel) != 0 && (config & kLevel) == 0 && (interruptStatus_ & (1ull << index)) != 0) {
                    interruptStatus_ &= ~(1ull << index);
                    sink_.SetGsi(Route(timer), false);
                }
                timer.config = config;
                break;
            }
            case 0x08: {
                auto comparator = (timer.config & k32BitMode) != 0 ? value & 0xFFFFFFFF : value;
                const bool periodic = (timer.config & kPeriodic) != 0;
                // Periodic: the write sets the period, and with VAL_SET also
                // the next comparison (QEMU's reading of the specification).
                if (!periodic || (timer.config & kValueSet) != 0) timer.comparator = comparator;
                if (periodic) timer.period = comparator;
                timer.config &= ~kValueSet;
                timer.armed = true;
                break;
            }
            default: break;
            }
        }
        break;
    }
    changed_ = true;
    wake_.notify_all();
}

std::uint64_t Hpet::MmioRead(std::uint64_t address, std::uint8_t size)
{
    const std::lock_guard guard(lock_);
    const auto offset = static_cast<std::uint32_t>(address - 0xFED00000ull) & (kSize - 1);
    const auto value = ReadRegister(offset & ~7u) >> ((offset & 7) * 8); // 32- or 64-bit accesses.
    return size >= 8 ? value : value & ((1ull << (size * 8)) - 1);
}

void Hpet::MmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value)
{
    const std::lock_guard guard(lock_);
    const auto offset = static_cast<std::uint32_t>(address - 0xFED00000ull) & (kSize - 1);
    const auto aligned = offset & ~7u;
    if (size >= 8) {
        WriteRegister(aligned, value);
        return;
    }
    // A 32-bit half: merged into the 64-bit register.
    const auto shift = (offset & 7) * 8;
    const auto mask = ((1ull << (size * 8)) - 1) << shift;
    auto current = ReadRegister(aligned);
    if (aligned == kInterruptStatus) current = 0; // Write-1-to-clear: only the bits written.
    WriteRegister(aligned, (current & ~mask) | ((value << shift) & mask));
}

void Hpet::Fire(std::uint32_t index)
{
    const auto& timer = timers_[index];
    const auto gsi = Route(timer);
    if ((timer.config & kLevel) != 0) {
        interruptStatus_ |= 1ull << index;
        sink_.SetGsi(gsi, true); // Until the guest clears the status bit.
    } else {
        sink_.SetGsi(gsi, true);
        sink_.SetGsi(gsi, false);
    }
}

void Hpet::Worker(std::stop_token stop)
{
    SetThreadDescription(GetCurrentThread(), L"HPET");
    std::unique_lock guard(lock_);
    while (!stop.stop_requested()) {
        auto wait = std::chrono::nanoseconds::max();
        if ((generalConfig_ & kEnable) != 0) {
            const auto now = Counter();
            for (std::uint32_t index = 0; index < kTimers; ++index) {
                auto& timer = timers_[index];
                if (!timer.armed || (timer.config & kInterruptEnable) == 0) continue;
                const bool narrow = (timer.config & k32BitMode) != 0;
                // Ticks to go, modulo the comparator width; "past" when the
                // distance is more than half the range (the counter crossed it).
                const auto range = narrow ? 0xFFFFFFFFull : ~0ull;
                const auto distance = (timer.comparator - now) & range;
                if (distance == 0 || distance > range / 2) {
                    Fire(index);
                    if ((timer.config & kPeriodic) != 0 && timer.period != 0) {
                        // Next period after now (missed periods are skipped at once).
                        const auto late = (now - timer.comparator) & range;
                        timer.comparator = (timer.comparator + (late / timer.period + 1) * timer.period) & range;
                    } else {
                        timer.armed = false;
                    }
                    continue;
                }
                const auto ns = std::chrono::nanoseconds(static_cast<std::int64_t>((std::min<std::uint64_t>)(distance, 1ull << 40) * 10));
                if (ns < wait) wait = ns;
            }
        }
        changed_ = false;
        if (wait == std::chrono::nanoseconds::max()) {
            wake_.wait(guard, stop, [this] { return changed_; });
        } else {
            wake_.wait_for(guard, stop, wait, [this] { return changed_; });
        }
    }
}

} // namespace vmm
