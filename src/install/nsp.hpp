#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace install
{
    struct Progress {
        std::atomic<uint64_t> written{0}, total{0};
        std::atomic<bool> cancel{false}, committing{false};
    };

    struct PackageStatus {
        std::string path;
        uint64_t size = 0;
        bool installed = false;
    };

    // Checks registered metadata on microSD and internal storage without staging content.
    void check_installed(PackageStatus *packages, size_t count, const std::atomic<bool> &cancel);

    // Returns a message on failure. The caller runs this off the UI thread.
    std::string package_to_sd(const std::string &path, uint64_t expected_size, Progress &progress);
}
