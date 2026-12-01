#pragma once

#include "../core/Bus.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <thread>

namespace vmm {

// High Precision Event Timer at 0xFED00000 (--hpet on): a 64-bit main
// counter at 100 MHz, derived from the host's QueryPerformanceCounter, and
// three comparators, one-shot or periodic, edge or level, routed to free
// I/O APIC inputs (no legacy replacement, no FSB delivery).
//
// Every counter read is an MMIO exit: a guest that takes the HPET as its
// clock source pays for it, which is why the option is off by default
// (Windows and Linux prefer the Hyper-V reference TSC page).
class Hpet final : public MmioDevice {
public:
    static constexpr std::uint32_t kSize = 0x400;
    static constexpr std::uint64_t kPeriodFemtoseconds = 10'000'000; // 10 ns: 100 MHz.
    static constexpr std::uint32_t kTimers = 3;
    // I/O APIC inputs a comparator may use: lines no other device drives.
    static constexpr std::uint32_t kRouteCapability = (1u << 3) | (1u << 6) | (1u << 7) | (1u << 13);

    explicit Hpet(InterruptSink& sink);
    ~Hpet() override;
    Hpet(const Hpet&) = delete;
    Hpet& operator=(const Hpet&) = delete;

    DeviceLock& Lock() noexcept { return lock_; }

    std::uint64_t MmioRead(std::uint64_t address, std::uint8_t size) override;
    void MmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value) override;

private:
    struct Timer {
        std::uint64_t config = 0;
        std::uint64_t comparator = ~0ull;
        std::uint64_t period = 0;
        bool armed = false; // Fires when the counter reaches the comparator.
    };

    std::uint64_t Counter() const; // lock_ held.
    std::uint64_t ReadRegister(std::uint32_t offset) const;
    void WriteRegister(std::uint32_t offset, std::uint64_t value);
    std::uint32_t Route(const Timer& timer) const noexcept;
    void Fire(std::uint32_t index);
    void Worker(std::stop_token stop);

    InterruptSink& sink_;
    DeviceLock lock_;
    std::condition_variable_any wake_;
    bool changed_ = false;
    std::uint64_t qpcFrequency_ = 1;
    std::uint64_t generalConfig_ = 0;
    std::uint64_t interruptStatus_ = 0;
    std::uint64_t counterBase_ = 0; // Counter when it last started (or its frozen value).
    std::uint64_t qpcBase_ = 0;     // QPC when it last started.
    std::array<Timer, kTimers> timers_{};
    std::jthread worker_;
};

} // namespace vmm
