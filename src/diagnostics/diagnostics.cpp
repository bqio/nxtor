#include "diagnostics.hpp"

#include <switch.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>

extern "C" {
#include "platform/runtime.h"
#include "platform/storage.h"
}

namespace {
constexpr char directory[] = "sdmc:/switch/nxtor";
constexpr char log_path[] = "sdmc:/switch/nxtor/nxtor.log";
constexpr char previous_path[] = "sdmc:/switch/nxtor/nxtor.previous.log";
constexpr long log_limit = 256 * 1024;
Mutex log_lock;
long log_size = 0;
bool enabled = false;

void rotate_if_needed()
{
    if (log_size < log_limit)
        return;
    std::remove(previous_path);
    if (std::rename(log_path, previous_path) == 0)
        log_size = 0;
}

void append(const char *message)
{
    rotate_if_needed();
    if (log_size >= log_limit)
        return;
    FILE *file = std::fopen(log_path, "a");
    if (!file)
        return;
    const int written = std::fprintf(file, "[%lld +%llums] %s\n",
        static_cast<long long>(std::time(nullptr)),
        static_cast<unsigned long long>(monotonic_ms()), message);
    if (written > 0)
        log_size += written;
    if (std::fflush(file) == 0)
        fsync(fileno(file));
    std::fclose(file);
}
} // namespace

void diagnostics_init()
{
    mutexInit(&log_lock);
    enabled = storage_mkdirs(directory);
    struct stat info {};
    if (enabled && storage_stat(log_path, &info) == 0)
        log_size = info.st_size;

    std::set_terminate([] {
        if (enabled && mutexTryLock(&log_lock)) {
            append("fatal: C++ std::terminate");
            mutexUnlock(&log_lock);
        }
        std::abort();
    });
}

void diagnostics_log(const char *format, ...) noexcept
{
    if (!enabled)
        return;
    char message[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(message, sizeof message, format, args);
    va_end(args);

    mutexLock(&log_lock);
    append(message);
    mutexUnlock(&log_lock);
}
