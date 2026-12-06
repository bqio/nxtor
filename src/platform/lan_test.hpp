#pragma once

#include <atomic>
#include <cstdint>
#include <string>

extern "C" {
#include "runtime.h"
}

class LanTest {
public:
    ~LanTest();
    bool start(const char *address);
    void cancel() { cancelled.store(true); }
    bool done() const { return worker && worker_done(worker); }

    static constexpr unsigned port = 62152;
    static constexpr uint64_t target_bytes = 256ULL * 1024 * 1024;
    std::atomic<uint64_t> received{0};
    uint64_t elapsed_ms = 0;
    const char *error = nullptr;

private:
    static void run(void *context);
    void receive();

    Worker *worker = nullptr;
    std::atomic<bool> cancelled{false};
    std::string address;
};
