#include <platform/time.h>
#include <platform/perf.h>
#include <cerrno>
#include <ctime>

namespace pf
{

namespace
{

uint64_t monotonicUs()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000u + uint64_t(t.tv_nsec) / 1000u;
}

// The clocks count from the process start, as the Vita's process time does.
const uint64_t s_startUs = monotonicUs();

}

uint64_t ticksUs()
{
    perf::count(perf::CountClock);
    return monotonicUs() - s_startUs;
}

uint32_t ticksUsLow()
{
    perf::count(perf::CountClock);
    return uint32_t(monotonicUs() - s_startUs);
}

uint32_t clockUsLow()
{
    return uint32_t(monotonicUs() - s_startUs);
}

uint32_t ticksMs()
{
    perf::count(perf::CountClock);
    return uint32_t((monotonicUs() - s_startUs) / 1000);
}

void sleepMs(uint32_t milliseconds)
{
    // Sleep(0) must still let other guest threads take the execution lock.
    sleepUs(milliseconds ? milliseconds * 1000 : 50);
}

void sleepUs(uint32_t microseconds)
{
    timespec t{ time_t(microseconds / 1000000u), long(microseconds % 1000000u) * 1000 };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

}
