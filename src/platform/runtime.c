#include "runtime.h"
#include "interrupt.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

struct Worker {
    Thread thread;
    void (*entry)(void *);
    void *context;
    atomic_bool done;
};

static atomic_bool cancelled;

int interrupted(void) { return atomic_load(&cancelled); }
void switch_cancel(void) { atomic_store(&cancelled, true); }
void switch_reset_cancel(void) { atomic_store(&cancelled, false); }

uint64_t monotonic_ms(void)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

void sleep_ms(unsigned ms) { svcSleepThread((int64_t)ms * 1000000); }

void wait_ms(CondVar *condition, Mutex *lock, unsigned ms)
{
    condvarWaitTimeout(condition, lock, (uint64_t)ms * 1000000);
}

static void run(void *context)
{
    Worker *worker = context;
    worker->entry(worker->context);
    atomic_store(&worker->done, true);
}

Worker *worker_start(void (*entry)(void *), void *context)
{
    Worker *worker = calloc(1, sizeof *worker);
    if (worker == NULL) {
        return NULL;
    }
    worker->entry = entry;
    worker->context = context;
    atomic_init(&worker->done, false);
    if (R_FAILED(threadCreate(&worker->thread, run, worker, NULL, 384 * 1024, 0x2c, -2))) {
        free(worker);
        return NULL;
    }
    if (R_FAILED(threadStart(&worker->thread))) {
        threadClose(&worker->thread);
        free(worker);
        return NULL;
    }
    return worker;
}

int worker_done(const Worker *worker) { return atomic_load(&worker->done); }

void worker_join(Worker *worker)
{
    if (worker != NULL) {
        threadWaitForExit(&worker->thread);
        threadClose(&worker->thread);
        free(worker);
    }
}
