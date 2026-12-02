#ifndef PLATFORM_SYNC_H_
#define PLATFORM_SYNC_H_

#include <cstdint>
#include <pthread.h>
#include <atomic>

namespace pf
{

class CondVar;

// Unlock passes a contended mutex to a waiter: the first one (FIFO), or with priorityOrder the one with the highest
// thread priority. On Linux a ticket lock gives the same FIFO hand-over (priorityOrder is not kept there).
class Mutex
{
public:
    explicit Mutex(const char* name, bool recursive = true, bool priorityOrder = false);
    ~Mutex();

    void lock();
    void unlock();
    bool tryLock();

private:
    friend class CondVar;
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    // Under m_guard: tickets are taken from m_next and served in order; m_owner (a thread id, 0 when free) holds it
    // m_count times.
    pthread_mutex_t m_guard;
    pthread_cond_t  m_turn;
    uint32_t m_next = 0, m_serving = 0;
    int      m_owner = 0;
    uint32_t m_count = 0;
    bool     m_recursive;
    char   m_name[32]; // kept for error messages
};

// Lightweight mutex: locking and unlocking without contention make no system call. Unlock passes it to the first
// waiter (FIFO). The kernel keeps the object's address, so it must not move.
class LwMutex
{
public:
    explicit LwMutex(const char* name, bool recursive = false);
    ~LwMutex();

    void lock();
    void unlock();
    bool tryLock();

private:
    LwMutex(const LwMutex&) = delete;
    LwMutex& operator=(const LwMutex&) = delete;
    pthread_mutex_t m_mutex;        // no FIFO hand-over on Linux
    char   m_name[32];              // kept for error messages
};

template< typename M >
class BasicLockGuard
{
public:
    explicit BasicLockGuard(M& mutex) : m_mutex(mutex) { m_mutex.lock(); }
    ~BasicLockGuard() { m_mutex.unlock(); }
private:
    BasicLockGuard(const BasicLockGuard&) = delete;
    BasicLockGuard& operator=(const BasicLockGuard&) = delete;
    M& m_mutex;
};

typedef BasicLockGuard<Mutex>   LockGuard;
typedef BasicLockGuard<LwMutex> LwLockGuard;

// Bound to one mutex; wait() must be called with that mutex held. Waits may return without a signal.
// Timeouts are cut to about 35 minutes; wait errors other than a timeout are fatal.
class CondVar
{
public:
    CondVar(const char* name, Mutex& mutex);
    ~CondVar();

    void wait();
    bool waitFor(uint32_t milliseconds); // false on timeout
    void signal();
    void broadcast();

private:
    CondVar(const CondVar&) = delete;
    CondVar& operator=(const CondVar&) = delete;
    bool waitUntil(const struct timespec* deadline);
    Mutex&         m_mutex;
    pthread_cond_t m_cond;     // waited on with m_mutex.m_guard
};

// Timeouts are cut to about 35 minutes; wait errors other than a timeout are fatal.
class Semaphore
{
public:
    Semaphore(const char* name, int initialCount, int maxCount = 0x7fffffff);
    ~Semaphore();

    void wait();
    bool waitFor(uint32_t milliseconds); // false on timeout
    bool waitForUs(uint32_t microseconds); // false on timeout; 0 only polls
    bool tryWait();
    void post(int count = 1);

private:
    Semaphore(const Semaphore&) = delete;
    Semaphore& operator=(const Semaphore&) = delete;
    bool waitUntil(const struct timespec* deadline);
    pthread_mutex_t m_mutex;
    pthread_cond_t  m_cond;
    int m_count, m_max;
};

class Thread
{
public:
    typedef int (*Entry)(void* argument);

    // Lower is more urgent; user threads range from 64 to 191.
    enum Priority
    {
        PriorityHigh   = 64,
        PriorityNormal = 96,
        PriorityLow    = 127
    };

    enum Cpu
    {
        CpuDefault = 0,             // inherit the process affinity
        Cpu0       = 0x00010000,
        Cpu1       = 0x00020000,
        Cpu2       = 0x00040000,
        Cpu3       = 0x00080000,    // the system core; user threads may use it only with CapUnlocker
        CpuAll     = Cpu0 | Cpu1 | Cpu2
    };

    Thread(const char* name, Entry entry, void* argument,
           int priority = PriorityNormal, uint32_t stackSize = 256 * 1024, int cpuMask = CpuDefault);
    ~Thread();

    void start();
    int join(); // exit status
    // False (logged) if the kernel refuses the value.
    bool setPriority(int priority);
    bool setCpuMask(int cpuMask);

    static int currentId();
    static bool setCurrentPriority(int priority);
    static bool setCurrentCpuMask(int cpuMask);

private:
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    // On Linux the Cpu bits keep naming the Vita's cores, run on Linux cores (k + 1) mod 4 (core 0 is left to the
    // system; fewer than 4 cores: no affinity), priorities become nice values (lower than
    // normal needs the right to raise priority; refused, the thread keeps normal priority), and both are applied
    // by the thread itself as it starts.
    static void* trampoline(void* argument);

    pthread_t m_thread;
    std::atomic<int> m_tid{0};
    int      m_priority, m_cpuMask, m_status = 0;
    uint32_t m_stackSize;
    char     m_name[16];
    Entry   m_entry;
    void*   m_argument;
    bool    m_started;
};

}

#endif
