// The log on Linux: as on the Vita (a file appended by a writer thread), and every line also on stdout, which the
// PortMaster launcher copies into the port's log.txt.

#include <platform/log.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

namespace pf
{

// s_logPath is read and cleared under s_logMutex. The path is copied: callers may pass a temporary.
static char            s_logPathBuffer[512];
static const char*     s_logPath = nullptr;
static pthread_mutex_t s_logMutex = PTHREAD_MUTEX_INITIALIZER;
static bool            s_console = true;

// Text waiting for the writer thread, under s_logMutex.
static const unsigned PendingSize = 64 * 1024;
static char     s_pending[PendingSize];
static unsigned s_pendingLength = 0;
static pthread_cond_t s_logCond = PTHREAD_COND_INITIALIZER;
static pthread_t s_logThread;
static bool      s_threadRunning = false;
static bool      s_writerStop = false;

static void appendFile(const char* text, unsigned length)
{
    if (!s_logPath || !length)
        return;
    int file = open(s_logPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (file >= 0)
    {
        ssize_t written = write(file, text, length);
        (void)written;
        close(file);
    }
}

// Under s_logMutex.
static void flushPending()
{
    appendFile(s_pending, s_pendingLength);
    s_pendingLength = 0;
}

// Under s_logMutex.
static void queueText(const char* text, unsigned length)
{
    if (!s_threadRunning || length > PendingSize)
    {
        flushPending();
        appendFile(text, length);
        return;
    }
    if (s_pendingLength + length > PendingSize)
        flushPending();
    memcpy(s_pending + s_pendingLength, text, length);
    s_pendingLength += length;
    pthread_cond_signal(&s_logCond);
}

static void* writerEntry(void*)
{
    static char batch[PendingSize];
    pthread_mutex_lock(&s_logMutex);
    for (;;)
    {
        while (!s_pendingLength && !s_writerStop)
            pthread_cond_wait(&s_logCond, &s_logMutex);
        const bool stop = s_writerStop;
        const unsigned length = s_pendingLength;
        memcpy(batch, s_pending, length);
        s_pendingLength = 0;
        pthread_mutex_unlock(&s_logMutex);
        appendFile(batch, length);
        if (stop)
            return nullptr;
        pthread_mutex_lock(&s_logMutex);
    }
}

static void console(const char* text, unsigned length)
{
    if (s_console)
    {
        fwrite(text, 1, length, stdout);
        fflush(stdout);
    }
}

static void writeLine(const char* level, const char* fmt, va_list args, bool now = false)
{
    char buffer[1024];
    int prefix = snprintf(buffer, sizeof(buffer), "[%s] ", level);
    int len = vsnprintf(buffer + prefix, sizeof(buffer) - prefix - 1, fmt, args);
    if (len < 0)
        return;
    len += prefix;
    if (len > int(sizeof(buffer)) - 2)
        len = int(sizeof(buffer)) - 2;
    buffer[len++] = '\n';
    buffer[len] = 0;

    pthread_mutex_lock(&s_logMutex);
    console(buffer, unsigned(len));
    if (now)
    {
        flushPending();
        appendFile(buffer, unsigned(len));
    }
    else
    {
        queueText(buffer, unsigned(len));
    }
    pthread_mutex_unlock(&s_logMutex);
}

void logInit(const char* logFilePath)
{
    pthread_mutex_lock(&s_logMutex);
    if (logFilePath)
    {
        snprintf(s_logPathBuffer, sizeof(s_logPathBuffer), "%s", logFilePath);
        s_logPath = s_logPathBuffer;
        int file = open(s_logPath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (file >= 0)
            close(file);
    }
    pthread_mutex_unlock(&s_logMutex);
    if (!s_threadRunning && pthread_create(&s_logThread, nullptr, &writerEntry, nullptr) == 0)
    {
        pthread_setname_np(s_logThread, "log");
        s_threadRunning = true;
    }
}

void logSetConsole(bool enabled)
{
    s_console = enabled;
}

void logShutdown()
{
    if (s_threadRunning)
    {
        pthread_mutex_lock(&s_logMutex);
        s_writerStop = true;
        pthread_cond_signal(&s_logCond);
        pthread_mutex_unlock(&s_logMutex);
        pthread_join(s_logThread, nullptr);
        s_threadRunning = false;
    }
    pthread_mutex_lock(&s_logMutex);
    flushPending();
    s_logPath = nullptr;
    pthread_mutex_unlock(&s_logMutex);
}

void logDebug(const char* fmt, ...)
{
#ifdef NFSU_LOG_DEBUG
    va_list args;
    va_start(args, fmt);
    writeLine("debug", fmt, args);
    va_end(args);
#else
    (void)fmt;
#endif
}

void logInfo(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("info", fmt, args);
    va_end(args);
}

void logBlock(const char* text, unsigned length)
{
    if (!length)
        return;
    pthread_mutex_lock(&s_logMutex);
    console(text, length);
    queueText(text, length);
    pthread_mutex_unlock(&s_logMutex);
}

void logError(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("error", fmt, args);
    va_end(args);
}

void fatal(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("fatal", fmt, args, true);
    va_end(args);
    logShutdown();
    _Exit(1);
}

}
