// CPU core layout on Linux handhelds. The roles keep the Vita's core numbers (platform/cores.h); pf::Thread runs
// Vita core k on Linux core (k + 1) mod 4, so on a 4-core device:
//
//   role     Vita core   Linux core   threads
//   Game     0           1            guest game thread
//   Render   1           2            render thread
//   Main     0           1            process main thread (guest message loop and game loop)
//   Audio    2           3            audio mixer, timer service
//   Helper   3           0            other guest threads (Vita core 2 / Linux core 3 with use_core3=off)
//   Io       3           0            guest file reading threads (likewise)
//
// The Vita's "core 3" (CapUnlocker) is always there with 4 or more cores: Linux core 0, shared with the system, the
// audio driver and input. With fewer cores no affinity is set.

#include <platform/cores.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <unistd.h>

namespace pf { namespace cores
{

namespace
{

const char* const s_names[RoleCount] = { "game", "render", "main", "audio", "helper", "io" };

// Vita core of each role without and with core 3 (as src/platform/cores.cpp).
const int s_layout[2][RoleCount] =
{
    { 0, 1, 0, 2, 2, 2 },
    { 0, 1, 0, 2, 3, 3 },
};

bool s_core3 = false;
bool s_core3Full = false;

int linuxCore(int vitaCore)
{
    return (vitaCore + 1) & 3;
}

}

void init()
{
    static const char* const Tasks[] = { "helpers", "jobs" };
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const bool allowed = Config::getBool("use_core3", true);
    s_core3 = allowed && online >= 4;
    s_core3Full = s_core3 && Config::getChoice("core3_tasks", Tasks, 2, 0) == 0;
    Thread::setCurrentCpuMask(mask(Main));
    if (Config::getBool("linux_thread_nice", true))
        Thread::setCurrentPriority(Thread::PriorityHigh);
    if (online < 4)
        logInfo("cores: %ld online, no thread affinity", online);
    else
        logInfo("cores: %ld online%s; Linux cores: game %d, render %d, main %d, audio %d, helpers %d, io %d", online,
                allowed ? "" : " (use_core3=off)", linuxCore(core(Game)), linuxCore(core(Render)),
                linuxCore(core(Main)), linuxCore(core(Audio)), linuxCore(core(Helper)), linuxCore(core(Io)));
}

bool hasCore3()
{
    return s_core3;
}

bool core3Waited()
{
    return s_core3Full;
}

int core(Role role)
{
    return s_layout[s_core3Full ? 1 : 0][role];
}

int mask(Role role)
{
    return Thread::Cpu0 << core(role);
}

const char* name(Role role)
{
    return s_names[role];
}

}}
