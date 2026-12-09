#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace install
{
    enum class Destination { MicroSD, Nand };

    struct Space {
        uint64_t required, available;
    };

    struct Estimates {
        std::optional<Space> micro_sd, nand;
    };

    struct Progress {
        std::atomic<uint64_t> processed{0}, total{0}, written{0};
        std::atomic<uint64_t> required{0}, available{0};
        std::atomic<bool> cancel{false}, committing{false};
        std::optional<uint64_t> available_after; // Read after joining the worker.
    };

    struct PackageStatus {
        std::string path;
        uint64_t size = 0;
        bool installed_on_micro_sd = false, installed_on_nand = false;
    };

    // Checks registered metadata on microSD and internal storage without staging content.
    void check_installed(PackageStatus *packages, size_t count, const std::atomic<bool> &cancel);

    // Both operations run off the UI thread and return a message on failure.
    std::string estimate_package(const std::string &path, uint64_t expected_size, Estimates &estimates,
                                 const std::atomic<bool> &cancel);
    std::string install_package(const std::string &path, uint64_t expected_size, Destination destination,
                                Progress &progress);
}
