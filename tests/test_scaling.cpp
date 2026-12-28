#include "scaling.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Without this <windows.h> brings in <rpcndr.h>, which defines `small` as `char`.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <ctime>
#endif

namespace scaling {

double spent(Clock clock) {
#ifdef _WIN32
    // GetThreadTimes() and GetProcessTimes() count whole scheduler ticks (15.6 ms).
    ULONG64 cycles = 0;
    REQUIRE((clock == Clock::Thread ? QueryThreadCycleTime(GetCurrentThread(), &cycles)
                                    : QueryProcessCycleTime(GetCurrentProcess(), &cycles)));
    return static_cast<double>(cycles);
#else
    timespec time{};
    REQUIRE(
        clock_gettime(clock == Clock::Thread ? CLOCK_THREAD_CPUTIME_ID : CLOCK_PROCESS_CPUTIME_ID,
                      &time) == 0);
    return static_cast<double>(time.tv_sec) * 1e9 + static_cast<double>(time.tv_nsec);
#endif
}

double ratio(const std::string& name, double limit, int factor,
             const std::function<double()>& small, const std::function<double()>& large) {
    double small_best = std::numeric_limits<double>::max();
    double large_best = std::numeric_limits<double>::max();
    int round = 0;
    const auto over = [&](double times) { return large_best >= small_best * limit * times; };
    do {
        double sample = 0;
        for (int i = 0; i < factor; ++i)
            sample += small();
        small_best = std::min(small_best, sample);
        large_best = std::min(large_best, large());
        ++round;
    } while (round < 3 || (round < 15 && over(1) && !over(2)));
    std::cout << "[scaling] " << name << ": cost " << small_best << " -> " << large_best
              << ", ratio " << large_best / small_best << ", limit " << limit << ", linear 1, "
              << round << " rounds\n";
    return large_best / small_best;
}

void check(const std::string& name, double limit, int factor, const std::function<double()>& small,
           const std::function<double()>& large) {
    INFO(name);
    CHECK(ratio(name, limit, factor, small, large) < limit);
}

} // namespace scaling

namespace {

/// Work of @p steps steps the compiler cannot drop.  Each step needs the one
/// before it, in a register: through memory (a volatile) a step took 3.2 cycles
/// in one place and 7.2 in another on the same CPU, for as long as it was
/// measured, and a ratio between two places was off by that much.
void spin(int steps) {
    unsigned value = 1;
    for (int i = 0; i < steps; ++i) {
        value ^= value << 13;
        value ^= value >> 17;
        value ^= value << 5;
    }
    static volatile unsigned sink;
    sink = value;
}

} // namespace

TEST_CASE("scaling helper: tells quadratic from linear and does not count waiting", "[scaling]") {
    constexpr int kSteps = 200000;
    const auto small = [] { return scaling::cost([] { spin(kSteps); }); };
    CHECK(scaling::ratio("helper, linear", 2.0, 4, small,
                         [] { return scaling::cost([] { spin(kSteps * 4); }); }) < 2.0);
    CHECK(scaling::ratio("helper, quadratic", 2.0, 4, small,
                         [] { return scaling::cost([] { spin(kSteps * 16); }); }) > 2.0);
    // Off the CPU for far longer than the work takes, as on a busy machine.
    // Counted, the wait is many times the work; the limit leaves room for a
    // CPU that is slow after a wake-up.
    CHECK(scaling::ratio("helper, waiting", 10.0, 1, small, [] {
              return scaling::cost([] {
                  spin(kSteps);
                  std::this_thread::sleep_for(std::chrono::milliseconds(20));
              });
          }) < 10.0);
    // The work of another thread is the process's, not the caller's.  The same
    // work on both sides, so the speed of the CPU does not matter.
    //
    // The process's time lags behind: what a thread has run on another CPU is
    // added when the system next looks at it (a timer tick, some milliseconds).
    // So the work is long next to that, and the thread lives until it is measured.
    const auto elsewhere = [](scaling::Clock clock) {
        std::promise<void> worked;
        std::promise<void> measured;
        std::thread worker;
        const double cost = scaling::cost(
            [&] {
                worker = std::thread([&] {
                    spin(kSteps * 128);
                    worked.set_value();
                    measured.get_future().wait();
                });
                worked.get_future().wait();
            },
            clock);
        measured.set_value();
        worker.join();
        return cost;
    };
    CHECK(scaling::ratio("helper, another thread", 10.0, 1,
                         [&] { return elsewhere(scaling::Clock::Thread); },
                         [&] { return elsewhere(scaling::Clock::Process); }) > 10.0);
}
