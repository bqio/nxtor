#include "client.h"
#include "progress.h"
#include <errno.h>
#include "platform/interrupt.h"

#include <switch.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

struct DownloadProgress {
    unsigned char active;
};

static Mutex lock;
static SwitchStatus status;
static atomic_uint_fast64_t received;

void switch_progress_init(void)
{
    mutexInit(&lock);
    status = (SwitchStatus){0};
    atomic_store_explicit(&received, 0, memory_order_relaxed);
}

SwitchStatus switch_status(void)
{
    mutexLock(&lock);
    SwitchStatus current = status;
    current.received = atomic_load_explicit(&received, memory_order_relaxed);
    mutexUnlock(&lock);
    return current;
}

DownloadProgress *progress_start(uint64_t size, size_t pieces, const char *phase)
{
    (void)pieces;
    DownloadProgress *progress = calloc(1, sizeof *progress);
    mutexLock(&lock);
    status = (SwitchStatus){.size = size};
    atomic_store_explicit(&received, 0, memory_order_relaxed);
    snprintf(status.phase, sizeof status.phase, "%s", phase);
    mutexUnlock(&lock);
    return progress;
}

void progress_target(DownloadProgress *progress, uint64_t size, size_t pieces)
{
    (void)progress; (void)pieces;
    mutexLock(&lock);
    status.size = size;
    status.source_error[0] = '\0';
    mutexUnlock(&lock);
}

void progress_phase(DownloadProgress *progress, const char *phase)
{
    (void)progress;
    mutexLock(&lock);
    snprintf(status.phase, sizeof status.phase, "%s", phase);
    status.checked_pieces = status.check_total = 0;
    mutexUnlock(&lock);
}

void progress_listening(uint16_t port)
{
    mutexLock(&lock);
    status.listen_port = port;
    mutexUnlock(&lock);
}

void progress_check(size_t checked, size_t total, uint64_t verified)
{
    mutexLock(&lock);
    if (checked == 0)
        snprintf(status.phase, sizeof status.phase, "%s", "Checking partial download");
    status.checked_pieces = checked;
    status.check_total = total;
    status.verified = verified;
    mutexUnlock(&lock);
}

void progress_discovered(DownloadProgress *progress, size_t peers)
{
    (void)progress;
    mutexLock(&lock);
    status.peers = peers;
    mutexUnlock(&lock);
}

void progress_add_peers(DownloadProgress *progress, size_t peers)
{
    (void)progress;
    mutexLock(&lock);
    status.peers += peers;
    mutexUnlock(&lock);
}

void progress_connection(DownloadProgress *progress, int delta)
{
    (void)progress;
    mutexLock(&lock);
    if (delta > 0) {
        ++status.active;
    } else if (status.active != 0) {
        --status.active;
    }
    mutexUnlock(&lock);
}

void progress_block(void *context, size_t bytes)
{
    (void)context;
    atomic_fetch_add_explicit(&received, bytes, memory_order_relaxed);
}

uint64_t progress_received(DownloadProgress *progress, uint64_t fallback)
{
    (void)progress; (void)fallback;
    return atomic_load_explicit(&received, memory_order_relaxed);
}

void progress_verified(DownloadProgress *progress, size_t pieces, uint64_t bytes)
{
    (void)progress; (void)pieces;
    mutexLock(&lock);
    status.verified = bytes;
    mutexUnlock(&lock);
}

void progress_log(DownloadProgress *progress, int source_error, const char *format, ...)
{
    (void)progress;
    va_list arguments;
    va_start(arguments, format);
    mutexLock(&lock);
    vsnprintf(source_error ? status.source_error : status.message, sizeof status.message,
              format, arguments);
    mutexUnlock(&lock);
    va_end(arguments);
}

void progress_output_error(DownloadProgress *progress, int error)
{
    int no_space = error == ENOSPC;
#ifdef __SWITCH__
    if (error == EIO) {
        const Result result = fsdevGetLastResult();
        /* Horizon filesystem result 39 is insufficient space on the SD card. */
        no_space = R_VALUE(result) == MAKERESULT(2, 39);
    }
#endif
    progress_log(progress, 0, "%s", no_space
                 ? "microSD ran out of space while saving the download."
                 : "Could not save data to microSD. Check the card and try again.");
}

void progress_finish(DownloadProgress *progress, int success)
{
    mutexLock(&lock);
    snprintf(status.phase, sizeof status.phase, "%s",
             success ? "Done" : interrupted() ? "Paused" : "Failed");
    status.checked_pieces = status.check_total = 0;
    if (success) {
        status.source_error[0] = '\0';
    }
    mutexUnlock(&lock);
    free(progress);
}
