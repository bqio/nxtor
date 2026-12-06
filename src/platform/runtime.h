#pragma once

#include <stdint.h>
#include <switch.h>

uint64_t monotonic_ms(void);
void sleep_ms(unsigned ms);
void wait_ms(CondVar *condition, Mutex *lock, unsigned ms);

typedef struct Worker Worker;
Worker *worker_start(void (*entry)(void *), void *context);
int worker_done(const Worker *worker);
void worker_join(Worker *worker);
