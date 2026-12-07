#include "diagnostics.hpp"

#include <switch.h>
#include <unistd.h>

#include <array>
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
constexpr size_t queue_capacity = 128, batch_capacity = 32;
constexpr unsigned batch_delay_ms = 200;

struct Record {
    std::time_t time;
    uint64_t uptime_ms;
    char message[256];
};

std::array<Record, queue_capacity> pending;
size_t head = 0, queued = 0, dropped = 0;
Mutex queue_lock, file_lock;
CondVar wake;
Worker *worker = nullptr;
long log_size = 0;
bool enabled = false;
bool stopping = false;

void rotate_if_needed()
{
    if (log_size < log_limit)
        return;
    std::remove(previous_path);
    if (std::rename(log_path, previous_path) == 0)
        log_size = 0;
}

void close_log(FILE *file)
{
    if (!file)
        return;
    if (std::fflush(file) == 0)
        fsync(fileno(file));
    std::fclose(file);
}

void append(const Record *records, size_t count)
{
    FILE *file = nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (log_size >= log_limit) {
            close_log(file);
            file = nullptr;
            rotate_if_needed();
            if (log_size >= log_limit)
                break;
        }
        if (!file)
            file = std::fopen(log_path, "a");
        if (!file)
            break;
        const auto &record = records[i];
        const int written = std::fprintf(file, "[%lld +%llums] %s\n",
            static_cast<long long>(record.time),
            static_cast<unsigned long long>(record.uptime_ms), record.message);
        if (written < 0)
            break;
        log_size += written;
    }
    close_log(file);
}

void write_logs(void *)
{
    std::array<Record, batch_capacity> batch;
    for (;;) {
        mutexLock(&queue_lock);
        while (queued == 0 && !stopping)
            condvarWait(&wake, &queue_lock);
        if (queued == 0) {
            mutexUnlock(&queue_lock);
            return;
        }
        const auto deadline = monotonic_ms() + batch_delay_ms;
        while (queued < batch_capacity && !stopping) {
            const auto now = monotonic_ms();
            if (now >= deadline)
                break;
            wait_ms(&wake, &queue_lock, static_cast<unsigned>(deadline - now));
        }
        size_t count = 0;
        if (dropped) {
            auto &record = batch[count++];
            record.time = std::time(nullptr);
            record.uptime_ms = monotonic_ms();
            std::snprintf(record.message, sizeof record.message, "log: dropped %zu messages", dropped);
            dropped = 0;
        }
        while (queued && count < batch_capacity) {
            batch[count++] = pending[head];
            head = (head + 1) % queue_capacity;
            --queued;
        }
        mutexUnlock(&queue_lock);
        mutexLock(&file_lock);
        append(batch.data(), count);
        mutexUnlock(&file_lock);
    }
}
} // namespace

void diagnostics_init()
{
    mutexInit(&queue_lock);
    mutexInit(&file_lock);
    condvarInit(&wake);
    enabled = storage_mkdirs(directory);
    struct stat info {};
    if (enabled && storage_stat(log_path, &info) == 0)
        log_size = info.st_size;
    if (enabled)
        worker = worker_start(write_logs, nullptr);

    std::set_terminate([] {
        if (enabled && mutexTryLock(&file_lock)) {
            const Record fatal{std::time(nullptr), monotonic_ms(), "fatal: C++ std::terminate"};
            append(&fatal, 1);
            mutexUnlock(&file_lock);
        }
        std::abort();
    });
}

void diagnostics_shutdown()
{
    mutexLock(&queue_lock);
    stopping = true;
    condvarWakeOne(&wake);
    mutexUnlock(&queue_lock);
    worker_join(worker);
}

void diagnostics_log(const char *format, ...) noexcept
{
    if (!enabled)
        return;
    Record record{std::time(nullptr), monotonic_ms(), {}};
    va_list args;
    va_start(args, format);
    std::vsnprintf(record.message, sizeof record.message, format, args);
    va_end(args);

    mutexLock(&queue_lock);
    if (!stopping && worker) {
        if (queued == queue_capacity) {
            head = (head + 1) % queue_capacity;
            --queued;
            ++dropped;
        }
        pending[(head + queued) % queue_capacity] = record;
        ++queued;
        if (queued == 1 || queued == batch_capacity)
            condvarWakeOne(&wake);
    } else if (!stopping) {
        // Keep diagnostics available if the background thread could not start.
        mutexLock(&file_lock);
        append(&record, 1);
        mutexUnlock(&file_lock);
    }
    mutexUnlock(&queue_lock);
}
