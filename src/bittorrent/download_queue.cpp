#include "download_queue.hpp"
#include "diagnostics/diagnostics.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>
#include <utility>

extern "C" {
#include "platform/runtime.h"
#include "platform/storage.h"
}

namespace {
using Json = nlohmann::json;
using Status = DownloadQueue::Status;

std::string state_path(const std::string &directory, uint64_t revision)
{
    return directory + (revision % 2 ? "/queue.1.json" : "/queue.0.json");
}

Json read_state(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    auto state = Json::parse(input, nullptr, false);
    if (!state.is_object() || !state.contains("revision") || !state["revision"].is_number_unsigned()
        || !state.contains("items") || !state["items"].is_array())
        return nullptr;
    return state;
}

DownloadQueue::Item read_item(const Json &row)
{
    DownloadQueue::Item item;
    item.title = row.at("title").get<std::string>();
    item.source = row.at("source").get<std::string>();
    item.destination = row.at("destination").get<std::string>();
    const auto &options = row.at("options");
    auto &swarm = item.options.swarm;
    swarm.peer_limit = std::clamp(options.at("peers").get<size_t>(), size_t{1}, size_t{MAX_DOWNLOAD_PEERS});
    swarm.idle_seconds = std::clamp(options.at("timeout").get<unsigned>(), 1u, 3600u);
    swarm.dht = options.at("dht").get<bool>();
    swarm.pex = options.at("pex").get<bool>();
    swarm.webseed = options.at("webseed").get<bool>();
    item.options.exact_output = options.at("exact").get<bool>();
    item.options.managed_output = options.value("managed", false);
    std::snprintf(item.options.peer.host, sizeof item.options.peer.host, "%s",
                  options.at("peer_host").get_ref<const std::string &>().c_str());
    std::snprintf(item.options.peer.port, sizeof item.options.peer.port, "%s",
                  options.at("peer_port").get_ref<const std::string &>().c_str());
    const auto state = row.at("state").get<std::string>();
    if (state == "paused")
        item.state = Status::Paused;
    else if (state == "complete")
        item.state = Status::Complete;
    else if (state == "failed")
        item.state = Status::Failed;
    item.progress.size = row.at("size").get<uint64_t>();
    item.progress.verified = std::min(item.progress.size, row.at("verified").get<uint64_t>());
    const auto message = row.find("error");
    if (item.state == Status::Failed && message != row.end() && message->is_string())
        std::snprintf(item.progress.message, sizeof item.progress.message, "%s",
                      message->get_ref<const std::string &>().c_str());
    item.started = row.value("started", true);
    return item;
}
} // namespace

struct DownloadQueue::Transfer {
    std::string source, destination;
    SwitchOptions options{};
    Worker *worker = nullptr;
    bool succeeded = false;

    static void run(void *context)
    {
        auto &self = *static_cast<Transfer *>(context);
        self.succeeded = switch_download(self.source.c_str(), self.destination.c_str(), self.options);
    }
};

struct DownloadQueue::Cleanup {
    size_t index;
    Item item;
    Worker *worker = nullptr;
    const char *error = nullptr;

    static void run(void *context)
    {
        auto &job = *static_cast<Cleanup *>(context);
        const auto &item = job.item;
        job.error = switch_delete_download(item.source.c_str(), item.destination.c_str(),
                                           item.options, item.state == Status::Complete);
    }
};

DownloadQueue::DownloadQueue(bool available, std::string directory)
    : networking(available), state_directory(std::move(directory)), transfer(std::make_unique<Transfer>())
{
#ifdef __SWITCH__
    bool exfat_supported = true;
    if (fsdevGetDeviceFileSystem("sdmc") && hosversionAtLeast(2, 0, 0))
        detected_fat32 = R_SUCCEEDED(fsIsExFatSupported(&exfat_supported)) && !exfat_supported;
#endif
    diagnostics_log("storage: microSD auto detection=%s", detected_fat32 ? "FAT32" : "unknown");
    restore();
}

void DownloadQueue::restore()
{
    auto state = read_state(state_path(state_directory, 0));
    auto alternate = read_state(state_path(state_directory, 1));
    if (!alternate.is_null() && (state.is_null() || alternate["revision"] > state["revision"]))
        state = std::move(alternate);
    if (state.is_null())
        return;
    revision = state["revision"].get<uint64_t>();
    const auto large_files = state.find("allow_large_files");
    if (large_files != state.end() && large_files->is_boolean())
        sd_format_override = large_files->get<bool>();
    for (const auto &row : state["items"]) {
        try {
            auto item = read_item(row);
            if (item.source.empty() || item.destination.empty())
                continue;
            if (row["state"] == "running")
                resume_first = entries.size();
            if (item.progress.size || item.state == Status::Failed)
                recent = entries.size();
            entries.push_back(std::move(item));
        } catch (const Json::exception &) {
            continue;
        }
    }
}

void DownloadQueue::save()
{
    Json items = Json::array();
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto &item = entries[i];
        const auto &options = item.options;
        const auto &swarm = options.swarm;
        const char *state = item.state == Status::Paused || item.state == Status::Pausing ? "paused"
                          : item.state == Status::Complete ? "complete"
                          : item.state == Status::Failed ? "failed"
                          : item.state == Status::Running || resume_first == i ? "running" : "queued";
        items.push_back({
            {"title", item.title}, {"source", item.source}, {"destination", item.destination},
            {"state", state}, {"size", item.progress.size}, {"verified", item.progress.verified},
            {"started", item.started},
            {"options", {{"peers", swarm.peer_limit}, {"timeout", swarm.idle_seconds},
                         {"dht", bool(swarm.dht)}, {"pex", bool(swarm.pex)}, {"webseed", bool(swarm.webseed)},
                         {"exact", bool(options.exact_output)}, {"managed", bool(options.managed_output)},
                         {"peer_host", options.peer.host},
                         {"peer_port", options.peer.port}}}
        });
        if (item.state == Status::Failed && item.progress.message[0])
            items.back()["error"] = item.progress.message;
    }
    const uint64_t next = revision + 1;
    Json state{{"revision", next}, {"items", std::move(items)}};
    if (save_legacy_settings)
        state["allow_large_files"] = sd_format_override ? Json(*sd_format_override) : Json(nullptr);
    const auto data = state.dump();
    // Write only the older slot so the last complete snapshot survives an interrupted write.
    const auto path = state_path(state_directory, next);
    int fd = storage_mkdirs(state_directory.c_str())
             ? open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
    const bool written = fd >= 0 && storage_write(fd, data.data(), data.size()) && fsync(fd) == 0;
    const bool closed = fd >= 0 && close(fd) == 0;
    save_failed = !written || !closed;
    if (!save_failed)
        revision = next;
}

DownloadQueue::~DownloadQueue()
{
    if (transfer->worker) {
        switch_cancel();
        worker_join(transfer->worker);
        auto &item = entries[*active];
        const auto status = switch_status();
        if (status.size)
            item.progress = status;
        if (transfer->succeeded)
            item.state = Status::Complete;
        else if (item.state == Status::Pausing)
            item.state = Status::Paused;
        save();
    } else if (save_failed) {
        save();
    }
    if (cleanup)
        finish_cleanup();
}

bool DownloadQueue::add(std::string title, std::string source, std::string destination, SwitchOptions options)
{
    if (!networking || std::any_of(entries.begin(), entries.end(), [&](const Item &item) {
            return item.source == source && item.destination == destination
                   && item.options.exact_output == options.exact_output;
        })) {
        return false;
    }
    entries.push_back({std::move(title), std::move(source), std::move(destination), options});
    save();
    changed = true;
    return true;
}

const char *DownloadQueue::sd_format_label() const
{
    if (sd_format_override)
        return *sd_format_override ? "exFAT" : "FAT32";
    return detected_fat32 ? "Auto (FAT32)" : "Auto (split)";
}

void DownloadQueue::cycle_sd_format()
{
    if (!sd_format_override)
        sd_format_override = false;
    else if (!*sd_format_override)
        sd_format_override = true;
    else
        sd_format_override.reset();
}

std::optional<size_t> DownloadQueue::index_for_source(const std::string &source) const
{
    if (source.empty())
        return std::nullopt;
    std::optional<size_t> index;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto &item = entries[i];
        if (item.source == source) {
            if (item.state == Status::Complete)
                return i;
            index = i;
        }
    }
    return index;
}

std::optional<DownloadQueue::Status> DownloadQueue::status_for_source(const std::string &source) const
{
    const auto index = index_for_source(source);
    return index ? std::optional{entries[*index].state} : std::nullopt;
}

void DownloadQueue::toggle(size_t index)
{
    if (pending_removal == index || (cleanup && cleanup->index == index))
        return;
    auto &item = entries[index];
    switch (item.state) {
        case Status::Running:
            item.state = Status::Pausing;
            switch_cancel();
            break;
        case Status::Queued:
            item.state = Status::Paused;
            break;
        case Status::Paused:
        case Status::Failed:
            item.state = Status::Queued;
            break;
        default:
            return;
    }
    if (resume_first == index)
        resume_first.reset();
    save();
    changed = true;
}

bool DownloadQueue::remove(size_t index, bool delete_files)
{
    if (index >= entries.size() || removing())
        return false;
    auto &item = entries[index];
    if (active == index) {
        pending_removal = index;
        pending_delete_files = delete_files;
        item.state = Status::Pausing;
        switch_cancel();
        save();
        changed = true;
        return true;
    }
    if (delete_files && item.started) {
        auto job = std::make_unique<Cleanup>(Cleanup{index, item});
        job->worker = worker_start(Cleanup::run, job.get());
        if (!job->worker)
            return false;
        cleanup = std::move(job);
        changed = true;
        return true;
    }
    erase(index);
    return true;
}

void DownloadQueue::erase(size_t index)
{
    entries.erase(entries.begin() + index);
    for (auto *position : {&active, &recent, &resume_first}) {
        if (*position == index)
            position->reset();
        else if (*position && **position > index)
            --**position;
    }
    save();
    changed = true;
}

void DownloadQueue::finish_cleanup()
{
    worker_join(cleanup->worker);
    if (!cleanup->error) {
        erase(cleanup->index);
    } else {
        delete_error = cleanup->error;
        auto &item = entries[cleanup->index];
        std::snprintf(item.progress.message, sizeof item.progress.message, "%s", delete_error);
        recent = cleanup->index;
        changed = true;
    }
    cleanup.reset();
}

bool DownloadQueue::removing(size_t index) const
{
    return pending_removal == index || (cleanup && cleanup->index == index);
}

const char *DownloadQueue::take_delete_error()
{
    return std::exchange(delete_error, nullptr);
}

DownloadQueue::Update DownloadQueue::tick()
{
    bool progress_changed = false;
    if (cleanup && worker_done(cleanup->worker))
        finish_cleanup();
    if (active) {
        auto &item = entries[*active];
        if (worker_done(transfer->worker)) {
            worker_join(transfer->worker);
            transfer->worker = nullptr;
            item.progress = switch_status();
            item.state = transfer->succeeded ? Status::Complete
                         : item.state == Status::Pausing ? Status::Paused : Status::Failed;
            const char *outcome = item.state == Status::Complete ? "complete"
                                : item.state == Status::Paused ? "paused" : "failed";
            diagnostics_log("download end: index=%zu status=%s verified=%llu size=%llu",
                            *active, outcome, static_cast<unsigned long long>(item.progress.verified),
                            static_cast<unsigned long long>(item.progress.size));
            recent = active;
            active.reset();
            rate_samples.clear();
            speed = verified_speed = 0;
            if (pending_removal) {
                const size_t index = *pending_removal;
                pending_removal.reset();
                if (!remove(index, pending_delete_files))
                    delete_error = "Could not start file cleanup";
                if (delete_error || cleanup)
                    save();
            } else {
                save();
            }
            changed = true;
        } else if (const auto now = std::chrono::steady_clock::now();
                   now - rate_samples.back().time >= std::chrono::milliseconds(250)) {
            auto status = switch_status();
            if (status.received < rate_samples.back().received
                || status.verified < rate_samples.back().verified
                || std::strcmp(status.phase, item.progress.phase) != 0)
                rate_samples.clear();
            rate_samples.push_back({now, status.received, status.verified});
            const auto eta_cutoff = now - std::chrono::seconds(20);
            while (rate_samples.size() > 1 && rate_samples[1].time <= eta_cutoff)
                rate_samples.pop_front();
            const auto speed_cutoff = now - std::chrono::seconds(2);
            auto speed_baseline = rate_samples.rbegin();
            while (std::next(speed_baseline) != rate_samples.rend() && speed_baseline->time > speed_cutoff)
                ++speed_baseline;
            const double speed_seconds = std::chrono::duration<double>(now - speed_baseline->time).count();
            speed = speed_seconds > 0 ? (status.received - speed_baseline->received) / speed_seconds : 0;
            const auto &eta_baseline = rate_samples.front();
            const double eta_seconds = std::chrono::duration<double>(now - eta_baseline.time).count();
            verified_speed = eta_seconds >= 1.0 ? (status.verified - eta_baseline.verified) / eta_seconds : 0;
            item.progress = status;
            progress_changed = true;
        }
    }
    if (networking && !active && !cleanup && (dispatch_pending || changed)) {
        auto next = resume_first ? entries.begin() + *resume_first
                    : std::find_if(entries.begin(), entries.end(),
                                 [](const Item &item) { return item.state == Status::Queued; });
        dispatch_pending = next != entries.end();
        if (dispatch_pending) {
            resume_first.reset();
            transfer->source = next->source;
            transfer->destination = next->destination;
            transfer->options = next->options;
            transfer->options.allow_large_files = sd_format_override.value_or(false);
            switch_reset_cancel();
            next->progress.received = 0;
            next->progress.message[0] = '\0';
            next->progress.source_error[0] = '\0';
            diagnostics_log("download start: index=%zu peers=%zu timeout=%u",
                            static_cast<size_t>(next - entries.begin()), transfer->options.swarm.peer_limit,
                            transfer->options.swarm.idle_seconds);
            const auto started = std::chrono::steady_clock::now();
            transfer->worker = worker_start(Transfer::run, transfer.get());
            if (transfer->worker) {
                next->started = true;
                active = next - entries.begin();
                next->state = Status::Running;
                rate_samples.push_back({started, 0, 0});
            } else {
                diagnostics_log("download: could not start worker");
                next->state = Status::Failed;
                recent = next - entries.begin();
                std::snprintf(next->progress.message, sizeof next->progress.message,
                              "Could not start the download worker.");
            }
            save();
            changed = true;
        }
    }
    if (std::exchange(changed, false))
        return Update::State;
    return progress_changed ? Update::Progress : Update::None;
}
