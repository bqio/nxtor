#pragma once

#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

extern "C" {
#include "client.h"
}

class DownloadQueue {
public:
    enum class Status { Queued, Running, Pausing, Paused, Complete, Failed };
    enum class Update { None, Progress, State };

    struct Item {
        std::string title, source, destination;
        SwitchOptions options{};
        Status state = Status::Queued;
        SwitchStatus progress{};
        bool started = false;
    };

    DownloadQueue(bool available, std::string state_directory);
    ~DownloadQueue();
    bool add(std::string title, std::string source, std::string destination, SwitchOptions options);
    std::optional<size_t> index_for_source(const std::string &source) const;
    std::optional<Status> status_for_source(const std::string &source) const;
    void toggle(size_t index);
    bool remove(size_t index, bool delete_files);
    const char *take_delete_error();
    bool removing() const { return pending_removal.has_value() || cleanup != nullptr; }
    bool removing(size_t index) const;
    Update tick();

    const bool networking;
    const std::vector<Item> &items() const { return entries; }
    std::optional<size_t> current() const { return active; }
    std::optional<size_t> last() const { return recent; }
    uint64_t rate() const { return speed; }
    uint64_t verified_rate() const { return verified_speed; }
    bool storage_error() const { return save_failed; }
    const char *sd_format_label() const;
    void cycle_sd_format();
    std::optional<bool> sd_format() const { return sd_format_override; }
    void set_sd_format(std::optional<bool> format) { sd_format_override = format; }
    void settings_migrated() { save_legacy_settings = false; }

private:
    struct Transfer;
    struct Cleanup;
    struct RateSample {
        std::chrono::steady_clock::time_point time;
        uint64_t received, verified;
    };
    void restore();
    void save();
    void erase(size_t index);
    void finish_cleanup();
    const std::string state_directory;
    uint64_t revision = 0;
    bool save_failed = false;
    std::optional<bool> sd_format_override;
    bool save_legacy_settings = true;
    bool detected_fat32 = false;
    std::unique_ptr<Transfer> transfer;
    std::unique_ptr<Cleanup> cleanup;
    std::vector<Item> entries;
    std::optional<size_t> active, recent, resume_first;
    std::optional<size_t> pending_removal;
    bool pending_delete_files = false;
    const char *delete_error = nullptr;
    std::deque<RateSample> rate_samples;
    uint64_t speed = 0;
    uint64_t verified_speed = 0;
    bool changed = false;
    bool dispatch_pending = true;
};
