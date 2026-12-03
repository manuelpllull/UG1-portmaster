// pf synchronisation on Linux (pthreads), with the Vita kernel objects' behaviour where the runtime relies on it:
// Mutex hands a contended lock to the first waiter (FIFO), waits with timeouts use the monotonic clock.

#include <platform/sync.h>
#include <platform/config.h>
#include <platform/log.h>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace pf
{

namespace
{

int threadId()
{
    static thread_local int id = 0;
    if (!id)
        id = int(syscall(SYS_gettid));
    return id;
}

void initCond(pthread_cond_t* cond)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
}

// Now plus the timeout on the monotonic clock; timeouts are cut to about 35 minutes, as on the Vita.
timespec deadlineUs(uint64_t microseconds)
{
    if (microseconds > 0x7fffffffu)
        microseconds = 0x7fffffffu;
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += time_t(microseconds / 1000000u);
    t.tv_nsec += long(microseconds % 1000000u) * 1000;
    if (t.tv_nsec >= 1000000000)
    {
        t.tv_nsec -= 1000000000;
        ++t.tv_sec;
    }
    return t;
}

void copyName(char* to, size_t size, const char* name)
{
    strncpy(to, name ? name : "", size - 1);
    to[size - 1] = 0;
}

}

// ---- Mutex: a ticket lock ------------------------------------------------------------------------------------------

Mutex::Mutex(const char* name, bool recursive, bool priorityOrder)
    :   m_recursive(recursive)
{
    (void)priorityOrder;
    copyName(m_name, sizeof(m_name), name);
    pthread_mutex_init(&m_guard, nullptr);
    initCond(&m_turn);
}

Mutex::~Mutex()
{
    pthread_cond_destroy(&m_turn);
    pthread_mutex_destroy(&m_guard);
}

void Mutex::lock()
{
    const int self = threadId();
    pthread_mutex_lock(&m_guard);
    if (m_owner == self)
    {
        if (m_recursive)
            ++m_count;
        else
            logError("Mutex(%s): locked again by its owner", m_name);
        pthread_mutex_unlock(&m_guard);
        return;
    }
    const uint32_t ticket = m_next++;
    while (m_serving != ticket)
        pthread_cond_wait(&m_turn, &m_guard);
    m_owner = self;
    m_count = 1;
    pthread_mutex_unlock(&m_guard);
}

void Mutex::unlock()
{
    const int self = threadId();
    pthread_mutex_lock(&m_guard);
    if (m_owner != self)
    {
        pthread_mutex_unlock(&m_guard);
        logError("Mutex(%s): unlocked by a thread that does not hold it", m_name);
        return;
    }
    if (--m_count == 0)
    {
        m_owner = 0;
        ++m_serving;
        if (m_serving != m_next)
            pthread_cond_broadcast(&m_turn);
    }
    pthread_mutex_unlock(&m_guard);
}

bool Mutex::tryLock()
{
    const int self = threadId();
    pthread_mutex_lock(&m_guard);
    bool got = false;
    if (m_owner == self && m_recursive)
    {
        ++m_count;
        got = true;
    }
    else if (m_owner == 0 && m_serving == m_next)
    {
        ++m_next;
        m_owner = self;
        m_count = 1;
        got = true;
    }
    pthread_mutex_unlock(&m_guard);
    return got;
}

// ---- LwMutex -------------------------------------------------------------------------------------------------------

LwMutex::LwMutex(const char* name, bool recursive)
{
    copyName(m_name, sizeof(m_name), name);
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, recursive ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
    pthread_mutex_init(&m_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

LwMutex::~LwMutex()
{
    pthread_mutex_destroy(&m_mutex);
}

void LwMutex::lock()
{
    pthread_mutex_lock(&m_mutex);
}

void LwMutex::unlock()
{
    pthread_mutex_unlock(&m_mutex);
}

bool LwMutex::tryLock()
{
    return pthread_mutex_trylock(&m_mutex) == 0;
}

// ---- CondVar: waits release the bound Mutex completely and take a new ticket to get it back ------------------------

CondVar::CondVar(const char* name, Mutex& mutex)
    :   m_mutex(mutex)
{
    (void)name;
    initCond(&m_cond);
}

CondVar::~CondVar()
{
    pthread_cond_destroy(&m_cond);
}

bool CondVar::waitUntil(const timespec* deadline)
{
    Mutex& m = m_mutex;
    const int self = threadId();
    pthread_mutex_lock(&m.m_guard);
    if (m.m_owner != self)
    {
        pthread_mutex_unlock(&m.m_guard);
        fatal("CondVar wait without its mutex (%s)", m.m_name);
    }
    const uint32_t count = m.m_count;
    m.m_owner = 0;
    m.m_count = 0;
    ++m.m_serving;
    if (m.m_serving != m.m_next)
        pthread_cond_broadcast(&m.m_turn);
    // A signal needs m_guard, so none is lost between the release and the wait; the wait may still end without one.
    const int result = deadline ? pthread_cond_timedwait(&m_cond, &m.m_guard, deadline)
                                : pthread_cond_wait(&m_cond, &m.m_guard);
    const uint32_t ticket = m.m_next++;
    while (m.m_serving != ticket)
        pthread_cond_wait(&m.m_turn, &m.m_guard);
    m.m_owner = self;
    m.m_count = count;
    pthread_mutex_unlock(&m.m_guard);
    return result != ETIMEDOUT;
}

void CondVar::wait()
{
    waitUntil(nullptr);
}

bool CondVar::waitFor(uint32_t milliseconds)
{
    const timespec deadline = deadlineUs(uint64_t(milliseconds ? milliseconds : 1) * 1000u);
    return waitUntil(&deadline);
}

void CondVar::signal()
{
    pthread_mutex_lock(&m_mutex.m_guard);
    pthread_cond_signal(&m_cond);
    pthread_mutex_unlock(&m_mutex.m_guard);
}

void CondVar::broadcast()
{
    pthread_mutex_lock(&m_mutex.m_guard);
    pthread_cond_broadcast(&m_cond);
    pthread_mutex_unlock(&m_mutex.m_guard);
}

// ---- Semaphore -----------------------------------------------------------------------------------------------------

Semaphore::Semaphore(const char* name, int initialCount, int maxCount)
    :   m_count(initialCount), m_max(maxCount)
{
    (void)name;
    pthread_mutex_init(&m_mutex, nullptr);
    initCond(&m_cond);
}

Semaphore::~Semaphore()
{
    pthread_cond_destroy(&m_cond);
    pthread_mutex_destroy(&m_mutex);
}

bool Semaphore::waitUntil(const timespec* deadline)
{
    pthread_mutex_lock(&m_mutex);
    int result = 0;
    while (m_count <= 0 && result != ETIMEDOUT)
        result = deadline ? pthread_cond_timedwait(&m_cond, &m_mutex, deadline) : pthread_cond_wait(&m_cond, &m_mutex);
    const bool got = m_count > 0;
    if (got)
        --m_count;
    pthread_mutex_unlock(&m_mutex);
    return got;
}

void Semaphore::wait()
{
    waitUntil(nullptr);
}

bool Semaphore::waitFor(uint32_t milliseconds)
{
    const timespec deadline = deadlineUs(uint64_t(milliseconds ? milliseconds : 1) * 1000u);
    return waitUntil(&deadline);
}

bool Semaphore::waitForUs(uint32_t microseconds)
{
    if (microseconds == 0)
        return tryWait();
    const timespec deadline = deadlineUs(microseconds);
    return waitUntil(&deadline);
}

bool Semaphore::tryWait()
{
    pthread_mutex_lock(&m_mutex);
    const bool got = m_count > 0;
    if (got)
        --m_count;
    pthread_mutex_unlock(&m_mutex);
    return got;
}

void Semaphore::post(int count)
{
    pthread_mutex_lock(&m_mutex);
    if (count <= 0 || m_count > m_max - count)
    {
        pthread_mutex_unlock(&m_mutex);
        logError("Semaphore post of %d over its maximum", count);
        return;
    }
    m_count += count;
    if (count == 1)
        pthread_cond_signal(&m_cond);
    else
        pthread_cond_broadcast(&m_cond);
    pthread_mutex_unlock(&m_mutex);
}

// ---- Thread --------------------------------------------------------------------------------------------------------

namespace
{

int minAllowedNice()
{
    static const int s_min = [] {
        struct rlimit rl = {};
        if (getrlimit(RLIMIT_NICE, &rl) != 0)
            return 0;
        return rl.rlim_cur >= 20 ? 20 - int(rl.rlim_cur) : 0;
    }();
    return s_min;
}

// Vita priorities (64 most urgent, 96 normal, 191 least) as nice values: when RLIMIT_NICE permits negative values,
// 8 Vita steps per nice step (PriorityHigh is nice -4); when RLIMIT_NICE=0 (e.g. under EmulationStation), map into
// [0..19] so time-critical threads stay at nice 0 while heavier compute threads yield CFS weight cleanly.
int niceOf(int priority)
{
    static std::atomic<bool> s_unprivLogged{false};
    if (Config::getBool("linux_thread_nice", true) && minAllowedNice() >= 0)
    {
        if (!s_unprivLogged.exchange(true))
            logInfo("threads: RLIMIT_NICE=0; using unprivileged nice hierarchy [0..19]");
        if (priority <= 16)
            return 0;
        if (priority <= 56)
            return 0;
        if (priority <= 72)
            return 2;
        if (priority <= 76)
            return 3;
        if (priority <= 88)
            return 5;
        const int n = 7 + (priority - 96) / 16;
        return n < 7 ? 7 : n > 19 ? 19 : n;
    }
    int nice = (priority - Thread::PriorityNormal) / 8;
    return nice < -20 ? -20 : nice > 19 ? 19 : nice;
}

bool applyPriority(int tid, int priority)
{
    static std::atomic<bool> s_refusedLogged{false};
    // Under RLIMIT_NICE=0 (e.g. EmulationStation), keep the main thread at nice 0 so child threads
    // inherit nice 0 and time-critical threads (presenter, timer) stay at nice 0 without EACCES.
    if (Config::getBool("linux_thread_nice", true) && minAllowedNice() >= 0 && tid == getpid())
        return true;
    int nice = niceOf(priority);
    if (setpriority(PRIO_PROCESS, id_t(tid), nice) == 0)
        return true;
    if (nice < 0 && (errno == EACCES || errno == EPERM))
    {
        // No right to raise priority: the thread stays at the process's priority.
        if (!s_refusedLogged.exchange(true))
            logInfo("threads: no right to raise thread priorities; every thread runs at normal priority");
        setpriority(PRIO_PROCESS, id_t(tid), 0);
        return true;
    }
    logError("setpriority(%d, %d) failed: %s", tid, nice, strerror(errno));
    return false;
}

// The Cpu bits name the Vita's cores (platform/cores.h); Vita core k runs on Linux core (k + 1) mod 4, so the game,
// render and helper cores of the Vita layout are Linux cores 1-3 and the Vita's system core 3 is Linux core 0, the
// one the system, the audio driver and input use.
bool applyCpuMask(int tid, int cpuMask)
{
    if (cpuMask == Thread::CpuDefault)
        return true;
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 4)
        return true;    // fewer cores than the layout names: left to the scheduler
    cpu_set_t set;
    CPU_ZERO(&set);
    int count = 0;
    for (int core = 0; core < 4; ++core)
    {
        if (cpuMask & (Thread::Cpu0 << core))
        {
            CPU_SET((core + 1) & 3, &set);
            ++count;
        }
    }
    if (!count)
        return true;    // fewer cores than the layout names: left to the scheduler
    if (sched_setaffinity(pid_t(tid), sizeof(set), &set) == 0)
        return true;
    logError("sched_setaffinity(%d, 0x%x) failed: %s", tid, cpuMask, strerror(errno));
    return false;
}

}

Thread::Thread(const char* name, Entry entry, void* argument, int priority, uint32_t stackSize, int cpuMask)
    :   m_thread()
    ,   m_priority(priority)
    ,   m_cpuMask(cpuMask)
    ,   m_stackSize(stackSize)
    ,   m_entry(entry)
    ,   m_argument(argument)
    ,   m_started(false)
{
    copyName(m_name, sizeof(m_name), name);
}

Thread::~Thread()
{
    if (m_started)
        join();
}

void* Thread::trampoline(void* argument)
{
    Thread* self = static_cast<Thread*>(argument);
    const int tid = threadId();
    pthread_setname_np(pthread_self(), self->m_name);
    applyPriority(tid, self->m_priority);
    applyCpuMask(tid, self->m_cpuMask);
    self->m_tid.store(tid, std::memory_order_release);
    self->m_status = self->m_entry(self->m_argument);
    return nullptr;
}

void Thread::start()
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // Linux needs more room than the Vita for the same frames (signal frames, glibc); never under 128 KB.
    size_t stack = m_stackSize < 128 * 1024 ? 128 * 1024 : m_stackSize;
    pthread_attr_setstacksize(&attr, stack);
    m_started = true;
    const int result = pthread_create(&m_thread, &attr, &trampoline, this);
    pthread_attr_destroy(&attr);
    if (result != 0)
        fatal("pthread_create(%s) failed: %s", m_name, strerror(result));
}

int Thread::join()
{
    if (m_started)
    {
        pthread_join(m_thread, nullptr);
        m_started = false;
    }
    return m_status;
}

bool Thread::setPriority(int priority)
{
    m_priority = priority;
    const int tid = m_tid.load(std::memory_order_acquire);
    return tid ? applyPriority(tid, priority) : true;
}

bool Thread::setCpuMask(int cpuMask)
{
    m_cpuMask = cpuMask;
    const int tid = m_tid.load(std::memory_order_acquire);
    return tid ? applyCpuMask(tid, cpuMask) : true;
}

int Thread::currentId()
{
    return threadId();
}

bool Thread::setCurrentPriority(int priority)
{
    return applyPriority(threadId(), priority);
}

bool Thread::setCurrentCpuMask(int cpuMask)
{
    return applyCpuMask(threadId(), cpuMask);
}

}
