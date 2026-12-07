#include "benchmark.hpp"
#include "diagnostics/diagnostics.hpp"
#include "lan_test.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <switch.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

extern "C" {
#include "bittorrent/client.h"
#include "bittorrent/network.h"
#include "bittorrent/torrent.h"
#include "storage.h"
}

namespace {
    constexpr char data_directory[] = "sdmc:/switch/nxtor";
    constexpr uint64_t test_bytes = LanTest::target_bytes;
    constexpr size_t write_size = 256 * 1024;
    constexpr unsigned sample_ms = 20;
    constexpr uint16_t benchmark_port = 62154;

    struct Socket {
        int fd;
        ~Socket() { if (fd >= 0) close(fd); }
    };

    void report(int socket, const char *format, ...) __attribute__((format(printf, 2, 3)));
    void report(int socket, const char *format, ...)
    {
        char line[256];
        va_list args;
        va_start(args, format);
        std::vsnprintf(line, sizeof line - 1, format, args);
        va_end(args);
        diagnostics_log("%s", line);
        auto size = std::strlen(line);
        line[size++] = '\n';
        for (size_t sent = 0; sent < size;) {
            const auto count = send(socket, line + sent, size - sent, 0);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            sent += static_cast<size_t>(count);
        }
    }

    uint64_t bytes_per_second(uint64_t bytes, uint64_t elapsed)
    {
        return elapsed ? bytes * 1000 / elapsed : 0;
    }

    int accept_benchmark(const char *host)
    {
        in_addr allowed{};
        if (inet_pton(AF_INET, host, &allowed) != 1)
            return -1;
        Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        if (listener.fd < 0)
            return -1;
        sockaddr_in local{};
        local.sin_len = sizeof local;
        local.sin_family = AF_INET;
        local.sin_port = htons(benchmark_port);
        const int flags = fcntl(listener.fd, F_GETFL);
        if (flags < 0 || fcntl(listener.fd, F_SETFL, flags | O_NONBLOCK) != 0
            || bind(listener.fd, reinterpret_cast<sockaddr *>(&local), sizeof local) != 0
            || listen(listener.fd, 1) != 0)
            return -1;

        const auto deadline = monotonic_ms() + 40000;
        while (monotonic_ms() < deadline && appletMainLoop()) {
            if (socket_wait(listener.fd, POLLIN, 200) <= 0)
                continue;
            sockaddr_in peer{};
            socklen_t length = sizeof peer;
            const int client = accept(listener.fd, reinterpret_cast<sockaddr *>(&peer), &length);
            if (client < 0)
                continue;
            const timeval timeout{10, 0};
            const int client_flags = fcntl(client, F_GETFL);
            if (peer.sin_addr.s_addr == allowed.s_addr && client_flags >= 0
                && fcntl(client, F_SETFL, client_flags & ~O_NONBLOCK) == 0
                && setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0
                && setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0)
                return client;
            close(client);
        }
        return -1;
    }

    bool receive_exact(int socket, void *target, size_t size)
    {
        auto *data = static_cast<unsigned char *>(target);
        while (size) {
            const auto count = recv(socket, data, size, 0);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return false;
            data += count;
            size -= static_cast<size_t>(count);
        }
        return true;
    }

    bool measure_lan(int socket)
    {
        unsigned char buffer[64 * 1024];
        uint64_t bytes = 0;
        const auto started = monotonic_ms();
        while (bytes < test_bytes && appletMainLoop() && receive_exact(socket, buffer, sizeof buffer))
            bytes += sizeof buffer;
        const auto elapsed = monotonic_ms() - started;
        report(socket, "benchmark: lan bytes=%" PRIu64 " ms=%" PRIu64 " bytes_s=%" PRIu64 " %s",
               bytes, elapsed, bytes_per_second(bytes, elapsed), bytes == test_bytes ? "ok" : "failed");
        return bytes == test_bytes;
    }

    bool receive_metainfo(int socket, const char *path)
    {
        uint32_t size = 0;
        unsigned char buffer[32 * 1024];
        if (!receive_exact(socket, &size, sizeof size))
            return false;
        size = ntohl(size);
        if (!size || size > sizeof buffer || !receive_exact(socket, buffer, size))
            return false;
        TorrentInfo info{};
        if (!torrent_read(buffer, size, &info) || info.multi_file || info.total_size != test_bytes)
            return false;
        const int file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (file < 0)
            return false;
        const bool written = storage_write(file, buffer, size);
        return close(file) == 0 && written;
    }

    bool measure_sd(int socket, const std::string &directory)
    {
        struct statvfs space{};
        if (statvfs(directory.c_str(), &space) == 0 && space.f_frsize
            && space.f_bavail < (test_bytes + space.f_frsize - 1) / space.f_frsize) {
            report(socket, "benchmark: sd insufficient_space");
            return false;
        }
        std::unique_ptr<unsigned char, decltype(&std::free)> buffer(
            static_cast<unsigned char *>(std::malloc(write_size)), std::free);
        if (!buffer) {
            report(socket, "benchmark: sd out_of_memory");
            return false;
        }
        randomGet(buffer.get(), write_size);
        const auto path = directory + "/write.bin";
        const int file = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (file < 0) {
            report(socket, "benchmark: sd open_failed");
            return false;
        }

        const uint64_t started = monotonic_ms();
        uint64_t bytes = 0;
        while (bytes < test_bytes && appletMainLoop() && storage_write(file, buffer.get(), write_size))
            bytes += write_size;
        const uint64_t before_sync = monotonic_ms();
        const bool synced = bytes == test_bytes && fsync(file) == 0;
        const uint64_t finished = monotonic_ms();
        const bool closed = close(file) == 0;
        const bool removed = unlink(path.c_str()) == 0;
        const bool ok = synced && closed && removed;
        report(socket, "benchmark: sd bytes=%" PRIu64 " ms=%" PRIu64 " fsync_ms=%" PRIu64 " bytes_s=%" PRIu64 " %s",
               bytes, finished - started, finished - before_sync, bytes_per_second(bytes, finished - started),
               ok ? "ok" : "failed");
        return ok;
    }

    struct Transfer {
        const char *metainfo;
        const char *destination;
        DownloadVariant variant;
        size_t peers;
        uint64_t pause_after_verified;
        DownloadTimings timings{};
        bool success = false;
    };

    void run_transfer(void *context)
    {
        auto &transfer = *static_cast<Transfer *>(context);
        SwitchOptions options{};
        options.swarm.peer_limit = transfer.peers;
        options.swarm.idle_seconds = 20;
        options.swarm.timings = &transfer.timings;
        options.swarm.variant = transfer.variant;
        options.swarm.pause_after_verified = transfer.pause_after_verified;
        options.exact_output = 1;
        options.listen_only = 1;
        transfer.success = switch_download(transfer.metainfo, transfer.destination, options) != 0;
    }

    struct Samples {
        int64_t first_block = -1, first_verified = -1, at_95 = -1, last_verified = -1;
        uint64_t verified = 0;

        void observe(const SwitchStatus &status, int64_t elapsed)
        {
            if (first_block < 0 && status.received)
                first_block = elapsed;
            if (status.verified > verified) {
                verified = status.verified;
                last_verified = elapsed;
                if (first_verified < 0)
                    first_verified = elapsed;
                if (at_95 < 0 && status.size && verified >= status.size - status.size / 20)
                    at_95 = elapsed;
            }
        }
    };

    struct TrialResult {
        bool complete = false, paused = false, checkpoint_restored = false;
        uint64_t verified = 0, received = 0, resumed = 0, queued_bytes = 0;
        size_t data_peers = 0;
        WriteBatchCounts single_peer_batches{}, multi_peer_batches{};
    };

    TrialResult measure_torrent(int socket, const char *metainfo, const std::string &destination,
                                DownloadVariant variant, size_t peers, uint64_t pause_after = 0,
                                uint64_t expected_resume = 0)
    {
        Transfer transfer{metainfo, destination.c_str(), variant, peers, pause_after};
        switch_progress_init();
        switch_reset_cancel();
        Samples samples;
        samples.verified = expected_resume;
        const uint64_t started = monotonic_ms();
        Worker *worker = worker_start(run_transfer, &transfer);
        if (!worker) {
            report(socket, "benchmark: torrent start_failed");
            return {};
        }
        bool advertised = false;
        while (!worker_done(worker) && appletMainLoop()) {
            const auto status = switch_status();
            if (!advertised && status.listen_port) {
                advertised = true;
                report(socket, "benchmark: torrent listen_port=%u peers=%zu",
                       static_cast<unsigned>(status.listen_port), peers);
            }
            samples.observe(status, monotonic_ms() - started);
            sleep_ms(sample_ms);
        }
        if (!worker_done(worker))
            switch_cancel();
        worker_join(worker);
        const auto status = switch_status();
        const uint64_t total = monotonic_ms() - started;
        samples.observe(status, total);
        const uint64_t transfer_ms = samples.first_block >= 0 && samples.last_verified > samples.first_block
            ? static_cast<uint64_t>(samples.last_verified - samples.first_block) : 0;
        const auto &timings = transfer.timings;
        const uint64_t newly_verified = status.verified - std::min(status.verified, timings.resumed_bytes);
        const bool paused = pause_after && timings.pause_queued_bytes && std::strcmp(status.phase, "Paused") == 0
            && status.verified >= pause_after && status.verified < test_bytes;
        report(socket, "benchmark: torrent received=%" PRIu64 " verified=%" PRIu64
               " first_block_ms=%" PRId64 " first_verified_ms=%" PRId64 " at_95_ms=%" PRId64
               " last_verified_ms=%" PRId64 " total_ms=%" PRIu64 " verified_bytes_s=%" PRIu64
               " end_to_end_bytes_s=%" PRIu64 " %s",
               status.received, status.verified, samples.first_block, samples.first_verified, samples.at_95,
               samples.last_verified, total, bytes_per_second(newly_verified, transfer_ms),
               bytes_per_second(newly_verified, total),
               transfer.success ? "ok" : paused ? "paused" : "failed");
        report(socket, "benchmark: timing pieces=%" PRIu64 " read_ms=%" PRIu64 " gap_ms=%" PRIu64
               " hash_ms=%" PRIu64 " write_wait_ms=%" PRIu64 " output_ms=%" PRIu64
               " sd_write_ms=%" PRIu64 " fsync_ms=%" PRIu64 " fsync_calls=%" PRIu64 " prefetched=%" PRIu64,
               timings.pieces, timings.read_ms, timings.gap_ms, timings.hash_ms,
               timings.write_wait_ms, timings.write_ms, timings.sd_write_ms, timings.fsync_ms,
               timings.fsync_calls, timings.prefetched_pieces);
        report(socket, "benchmark: peers peak=%zu data=%zu", timings.peak_peers, timings.data_peers);
        if (!transfer.success && !paused)
            report(socket, "benchmark: torrent error=%.180s", status.message[0] ? status.message : status.source_error);

        TrialResult result{};
        result.complete = transfer.success && status.size == test_bytes && status.verified == status.size;
        result.paused = paused;
        result.checkpoint_restored = timings.checkpoint_restored;
        result.verified = status.verified;
        result.received = status.received;
        result.resumed = timings.resumed_bytes;
        result.queued_bytes = timings.pause_queued_bytes;
        result.data_peers = timings.data_peers;
        result.single_peer_batches = timings.single_peer_batches;
        result.multi_peer_batches = timings.multi_peer_batches;
        return result;
    }

    void clean_torrent(const std::string &destination)
    {
        // This directory belongs to this run. Remove only the downloader's known output files.
        unlink(destination.c_str());
        unlink((destination + ".part").c_str());
        unlink((destination + ".part.resume").c_str());
    }

    bool check_write_policy(int socket, const char *metainfo, const std::string &destination)
    {
        constexpr size_t peer_counts[]{1, 4};
        bool success = true;
        for (const auto peers : peer_counts) {
            if (!appletMainLoop())
                return false;
            report(socket, "benchmark: write_policy starting peers=%zu", peers);
            const auto result = measure_torrent(socket, metainfo, destination, DOWNLOAD_DEFAULT, peers);
            clean_torrent(destination);
            const auto &single = result.single_peer_batches;
            const auto &multi = result.multi_peer_batches;
            const bool saw_expected = peers == 1 ? single.eager && !multi.delayed : multi.delayed != 0;
            const bool ok = result.complete && result.data_peers == peers && saw_expected
                && !single.delayed && !multi.eager;
            report(socket, "benchmark: write_policy peers=%zu single_eager=%zu single_delayed=%zu"
                   " multi_eager=%zu multi_delayed=%zu %s", peers, single.eager, single.delayed,
                   multi.eager, multi.delayed, ok ? "ok" : "failed");
            success = success && ok;
        }
        return success;
    }

    bool check_pause_resume(int socket, const char *metainfo, const std::string &destination,
                            DownloadVariant variant, size_t peers)
    {
        constexpr uint64_t pause_after = 32 * 1024 * 1024;
        report(socket, "benchmark: pause starting");
        const auto paused = measure_torrent(socket, metainfo, destination, variant, peers, pause_after);
        report(socket, "benchmark: pause queued_bytes=%" PRIu64 " verified_bytes=%" PRIu64 " %s",
               paused.queued_bytes, paused.verified, paused.paused ? "ok" : "failed");
        if (!paused.paused || !appletMainLoop())
            return false;

        report(socket, "benchmark: resume starting");
        const auto resumed = measure_torrent(socket, metainfo, destination, variant, peers, 0, paused.verified);
        const bool success = resumed.complete && resumed.checkpoint_restored && resumed.resumed == paused.verified
            && resumed.received == test_bytes - resumed.resumed;
        report(socket, "benchmark: resume restored=%d resumed_bytes=%" PRIu64 " received=%" PRIu64
               " verified=%" PRIu64 " %s", resumed.checkpoint_restored, resumed.resumed, resumed.received,
               resumed.verified, success ? "ok" : "failed");
        return success;
    }

}

int run_benchmark(const char *host)
{
    Socket client{accept_benchmark(host)};
    if (client.fd < 0) {
        diagnostics_log("benchmark: control connection was unavailable");
        return EXIT_FAILURE;
    }
    report(client.fd, "benchmark: ready protocol=3 applet_type=%d sample_ms=%u",
           static_cast<int>(appletGetAppletType()), sample_ms);
    const bool lan = measure_lan(client.fd);

    uint32_t suffix;
    randomGet(&suffix, sizeof suffix);
    char directory[sizeof data_directory + 32];
    std::snprintf(directory, sizeof directory, "%s/.benchmark-%08" PRIx32, data_directory, suffix);
    if (!storage_mkdirs(data_directory) || mkdir(directory, 0777) != 0) {
        report(client.fd, "benchmark: scratch directory failed errno=%d", errno);
        report(client.fd, "benchmark: done lan=%d sd=0 torrent=0 pause_resume=0 cleaned=1", lan);
        return EXIT_FAILURE;
    }

    const auto metainfo = std::string(directory) + "/payload.torrent";
    const bool got_metainfo = lan && receive_metainfo(client.fd, metainfo.c_str());
    unsigned char plan[3]{};
    const bool got_plan = got_metainfo && receive_exact(client.fd, plan, sizeof plan)
        && plan[0] != 0 && plan[0] <= MAX_DOWNLOAD_PEERS && plan[1] <= 1 && plan[2] <= 1
        && (!plan[2] || (plan[0] == 1 && !plan[1]));
    const bool sd = measure_sd(client.fd, directory);
    if (lan && !got_metainfo)
        report(client.fd, "benchmark: torrent invalid metainfo");
    if (got_metainfo && !got_plan)
        report(client.fd, "benchmark: torrent invalid plan");
    const auto destination = std::string(directory) + "/payload";
    bool torrent = got_plan;
    unsigned completed_rounds = 0;
    auto variant_b = DOWNLOAD_DEFAULT;
    for (unsigned round = 1; got_plan && !plan[2] && round <= 3 && appletMainLoop(); ++round) {
        report(client.fd, "benchmark: choose round=%u", round);
        unsigned char value = 0;
        if (!receive_exact(client.fd, &value, sizeof value) || value > DOWNLOAD_EAGER_WRITE
            || (round != 2 && value != DOWNLOAD_DEFAULT)) {
            report(client.fd, "benchmark: invalid variant for round=%u", round);
            torrent = false;
            break;
        }
        const auto variant = value == DOWNLOAD_DEFAULT ? DOWNLOAD_DELAYED_WRITE
            : static_cast<DownloadVariant>(value);
        if (round == 2)
            variant_b = variant;
        report(client.fd, "benchmark: run round=%u variant=%u peers=%u", round,
               static_cast<unsigned>(value), static_cast<unsigned>(plan[0]));
        const auto result = measure_torrent(client.fd, metainfo.c_str(), destination, variant, plan[0]);
        clean_torrent(destination);
        torrent = torrent && result.complete && result.data_peers >= plan[0];
        ++completed_rounds;
    }
    if (got_plan && plan[2])
        torrent = check_write_policy(client.fd, metainfo.c_str(), destination);
    else
        torrent = torrent && completed_rounds == 3;
    bool pause_resume = false;
    if (torrent && plan[1] && appletMainLoop()) {
        pause_resume = check_pause_resume(client.fd, metainfo.c_str(), destination, variant_b, plan[0]);
        clean_torrent(destination);
    }
    unlink(metainfo.c_str());
    const bool cleaned = rmdir(directory) == 0;
    report(client.fd, "benchmark: done lan=%d sd=%d torrent=%d pause_resume=%d cleaned=%d",
           lan, sd, torrent, pause_resume, cleaned);
    return lan && sd && torrent && (!plan[1] || pause_resume) && cleaned ? EXIT_SUCCESS : EXIT_FAILURE;
}
