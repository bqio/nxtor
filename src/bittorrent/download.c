#include "client.h"
#include "platform/interrupt.h"
#include "magnet.h"
#include "output.h"
#include "peer.h"
#include "platform/storage.h"
#include "webseed.h"
#ifdef __SWITCH__
#include <switch.h>
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PIECE_LIMIT = 64 * 1024 * 1024, BUFFER_BUDGET = 64 * 1024 * 1024,
       METAINFO_LIMIT = 32 * 1024 * 1024 };

static uint64_t piece_buffer_budget(void)
{
#ifdef __SWITCH__
    u64 memory_limit = 0;
    if (R_SUCCEEDED(svcGetInfo(&memory_limit, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0))
        && memory_limit >= 1024ULL * 1024 * 1024)
        return 2ULL * BUFFER_BUDGET;
#endif
    return BUFFER_BUDGET;
}

static unsigned char *read_metainfo(const char *path, size_t *len, DownloadProgress *progress)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        if (progress)
            progress_log(progress, 0, "Cannot open %.140s: %.80s", path, strerror(errno));
        return NULL;
    }
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    unsigned char *data = NULL;
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        if (progress)
            progress_log(progress, 0, "Cannot seek in %.140s: %.80s", path, strerror(errno));
    } else if (size == 0 || size > METAINFO_LIMIT) {
        if (progress)
            progress_log(progress, 0, "Invalid .torrent size (%ld bytes). Limit is 32 MiB.", size);
    } else {
        data = malloc((size_t)size);
        if (data == NULL) {
            if (progress)
                progress_log(progress, 0, "Could not allocate memory for the .torrent.");
        } else if (fread(data, 1, (size_t)size, file) == (size_t)size) {
            *len = (size_t)size;
        } else {
            if (progress)
                progress_log(progress, 0, "Could not read all bytes from %.160s.", path);
            free(data);
            data = NULL;
        }
    }
    fclose(file);
    return data;
}

int switch_download_metadata_available(const char *input)
{
    if (magnet_input(input))
        return magnet_cache_available(input);
    struct stat info;
    return storage_stat(input, &info) == 0 && S_ISREG(info.st_mode)
           && info.st_size > 0 && info.st_size <= METAINFO_LIMIT;
}

unsigned char *switch_read_download_metadata(const char *input, TorrentInfo *info)
{
    if (magnet_input(input)) {
        MagnetDownload *magnet = calloc(1, sizeof *magnet);
        if (!magnet)
            return NULL;
        unsigned char *data = NULL;
        if (magnet_cached(input, magnet)) {
            *info = magnet->info;
            data = magnet->metainfo;
        }
        free(magnet);
        return data;
    }
    size_t len;
    unsigned char *data = read_metainfo(input, &len, NULL);
    if (data && torrent_read(data, len, info))
        return data;
    free(data);
    return NULL;
}

static char *managed_directory(const unsigned char hash[20], const char *destination)
{
    const char hex[] = "0123456789abcdef";
    size_t len = strlen(destination);
    char *path = malloc(len + 2 * 20 + 2);
    if (path == NULL)
        return NULL;
    memcpy(path, destination, len);
    path[len++] = '/';
    for (size_t i = 0; i < 20; ++i) {
        path[len++] = hex[hash[i] >> 4];
        path[len++] = hex[hash[i] & 15];
    }
    path[len] = '\0';
    return path;
}

#ifndef __SWITCH__
static int exceeds_fat32_file_limit(const TorrentInfo *info)
{
    if (!info->multi_file)
        return info->total_size > UINT32_MAX;
    size_t cursor = 1;
    TorrentFile file;
    while (torrent_next_file(info, &cursor, &file) == 1) {
        if (file.size > UINT32_MAX)
            return 1;
    }
    return 0;
}
#endif

static int transfer(const TorrentInfo *info, MagnetDownload *magnet, const char *destination,
                    SwitchOptions settings, DownloadProgress *progress)
{
    progress_target(progress, info->total_size, info->piece_count);
#ifndef __SWITCH__
    if (!settings.allow_large_files && exceeds_fat32_file_limit(info)) {
        progress_log(progress, 0, "A file exceeds the FAT32 limit of 4 GiB minus 1 byte.");
        return 0;
    }
#endif
    SwarmOptions options = settings.swarm;
    int direct = settings.peer.host[0] != '\0';
    uint64_t block = torrent_piece_length(info, 0);
    if (block > PIECE_LIMIT) {
        progress_log(progress, 0, "This download has pieces larger than 64 MiB.");
        return 0;
    }
    const uint64_t buffer_budget = piece_buffer_budget();
    if (block != 0 && options.peer_limit > buffer_budget / block) {
        options.peer_limit = buffer_budget / block;
    }
    if (direct && info->private_torrent) {
        progress_log(progress, 0, "Private torrents require automatic tracker discovery.");
        return 0;
    }
    if (direct || info->private_torrent || settings.listen_only) {
        options.dht = options.pex = options.webseed = 0;
    }
    if (direct) {
        options.peer_limit = 1;
    }
    unsigned char id[20];
    const unsigned char *peer_id = magnet == NULL ? id : magnet->id;
    if (magnet == NULL && !peer_make_id(id)) {
        progress_log(progress, 0, "Could not initialize the peer ID.");
        return 0;
    }
    TrackerPeers local = {0};
    TrackerPeers *peers = magnet == NULL ? &local : &magnet->peers;
    progress_phase(progress, "Preparing output");
    char *managed = settings.managed_output ? managed_directory(info->info_hash, destination) : NULL;
    DownloadOutput *output = settings.managed_output && managed == NULL ? NULL
        : output_open(info, settings.exact_output ? destination : NULL,
                      settings.exact_output ? NULL : managed ? managed : destination,
                      !settings.allow_large_files, progress, options.timings);
    free(managed);
    if (output == NULL) {
        if (!interrupted()) {
            progress_log(progress, 0, "Could not open output. Check the SD path and existing files.");
        }
        return 0;
    }

    size_t verified = output_verified_pieces(output);
    uint64_t resumed = output_verified_bytes(output);
    if (options.timings)
        options.timings->resumed_bytes = resumed;
    uint64_t downloaded = resumed;
    int complete = verified == info->piece_count;
    if (!complete && !interrupted() && !output_check_space(output, progress)) {
        output_finish(output, 0, 0);
        return 0;
    }
    if (verified != 0) {
        progress_verified(progress, verified, resumed);
        progress_log(progress, 0, "Resuming with %zu verified pieces.", verified);
    }
    uint16_t port = 0;
    int listener = -1;
    if (!complete && !interrupted()) {
        if (!direct) {
            listener = peer_listen(&port);
            if (settings.listen_only && listener >= 0)
                progress_listening(port);
        }
        if (direct) {
            peers->addresses[0] = settings.peer;
            peers->count = 1;
        } else if (!settings.listen_only && (magnet == NULL || magnet->bootstrap == NULL || info->private_torrent)) {
            progress_phase(progress, "Finding peers");
            tracker_discover(info, peer_id, peers, (TrackerTransfer){.left = info->total_size - resumed, .port = port});
        }
        if (!interrupted() && (peers->count || peers->trackers || options.dht
                               || (settings.listen_only && listener >= 0)
                               || (options.webseed && webseed_available(info)))) {
            progress_discovered(progress, peers->count);
            progress_phase(progress, "Downloading");
            complete = swarm_download(output, info, peers, peer_id, options, listener, port,
                                      buffer_budget, progress, &downloaded);
        } else if (!interrupted()) {
            progress_log(progress, 0, "No peers or web seeds found.");
        }
    }
    complete = complete && !interrupted();
    if (complete) {
        progress_phase(progress, "Finalizing");
    }
    uint64_t saved = output_verified_bytes(output);
    int success = output_finish(output, complete, interrupted());
    TrackerTransfer stats = {progress_received(progress, downloaded - resumed), info->total_size - saved, port};
    tracker_finish(info, peer_id, peers, stats, success && verified != info->piece_count);
    if (listener >= 0)
        close(listener);
    if (complete && !success) {
        progress_log(progress, 0, "Could not finalize the verified download on microSD.");
    } else if (interrupted() && !success) {
        progress_log(progress, 0, "Verified pieces are kept for resume.");
    }
    return success;
}

int switch_download(const char *input, const char *destination, SwitchOptions options)
{
    DownloadProgress *progress = progress_start(0, 0, "Reading metainfo");
    int success = 0;
    if (magnet_input(input)) {
        if (options.peer.host[0] != '\0') {
            progress_log(progress, 0, "Use x.pe in the magnet link for explicit peers.");
        } else {
            MagnetDownload *magnet = calloc(1, sizeof *magnet);
            if (magnet == NULL) {
                progress_log(progress, 0, "Could not allocate magnet state.");
                progress_finish(progress, 0);
                return 0;
            }
            progress_phase(progress, "Checking magnet metadata cache");
            success = magnet_resolve(input, options.swarm, progress, magnet)
                      && transfer(&magnet->info, magnet, destination, options, progress);
            magnet_release(magnet);
            free(magnet);
        }
    } else {
        size_t len;
        unsigned char *data = read_metainfo(input, &len, progress);
        TorrentInfo info;
        if (data != NULL) {
            if (torrent_read(data, len, &info)) {
                success = transfer(&info, NULL, destination, options, progress);
            } else {
                progress_log(progress, 0, "Invalid or unsupported BitTorrent v1 metainfo.");
            }
        }
        free(data);
    }
    progress_finish(progress, success);
    return success;
}

static int safe_destination(const char *path)
{
    if (strncmp(path, "sdmc:/", 6) != 0 || !path[6] || strpbrk(path + 6, ":\\"))
        return 0;
    for (const char *part = path + 6; *part;) {
        size_t len = strcspn(part, "/");
        if (!len || part[len - 1] == '.' || part[len - 1] == ' ')
            return 0;
        part += len + (part[len] == '/');
    }
    return 1;
}

static int delete_output(const TorrentInfo *info, const char *destination, SwitchOptions options, int complete)
{
    char *managed = options.managed_output ? managed_directory(info->info_hash, destination) : NULL;
    if (options.managed_output && !managed)
        return 0;
    int result = output_delete(info, options.exact_output ? destination : NULL,
                               options.exact_output ? NULL : managed ? managed : destination, complete);
    if (result && managed)
        rmdir(managed);
    free(managed);
    return result;
}

static char *target_path(const TorrentInfo *info, const char *destination, SwitchOptions options, int complete)
{
    char *managed = options.managed_output ? managed_directory(info->info_hash, destination) : NULL;
    char *target = options.managed_output && !managed ? NULL
        : output_target_path(info, NULL, managed ? managed : destination, complete);
    free(managed);
    return target;
}

char *switch_download_file_path(const TorrentInfo *info, const TorrentFile *file,
                                const char *destination, SwitchOptions options)
{
    if (!safe_destination(destination) || info->multi_file != (file != NULL)
        || (options.exact_output && destination[strlen(destination) - 1] == '/'))
        return NULL;
    char *target = options.exact_output ? output_target_path(NULL, destination, NULL, 1)
                                       : target_path(info, destination, options, 1);
    if (!target || !file)
        return target;
    char *path = output_file_path(target, file);
    free(target);
    return path;
}

char *switch_download_target(const char *input, const char *destination, SwitchOptions options, int complete)
{
    if (!safe_destination(destination))
        return NULL;
    if (options.exact_output)
        return destination[strlen(destination) - 1] == '/' ? NULL
            : output_target_path(NULL, destination, NULL, complete);
    if (magnet_input(input)) {
        MagnetDownload *magnet = calloc(1, sizeof *magnet);
        if (!magnet)
            return NULL;
        const int cached = magnet_cached(input, magnet);
        char *target = cached ? target_path(&magnet->info, destination, options, complete) : NULL;
        magnet_release(magnet);
        free(magnet);
        unsigned char hash[20];
        if (!cached && !complete && magnet_info_hash(input, hash)) {
            char *managed = options.managed_output ? managed_directory(hash, destination) : NULL;
            if (!options.managed_output || managed)
                target = output_find_partial(NULL, managed ? managed : destination, hash);
            free(managed);
        }
        return target;
    }
    size_t len;
    unsigned char *data = read_metainfo(input, &len, NULL);
    TorrentInfo info;
    char *target = data && torrent_read(data, len, &info)
                   ? target_path(&info, destination, options, complete) : NULL;
    free(data);
    return target;
}

const char *switch_delete_download(const char *input, const char *destination, SwitchOptions options, int complete)
{
    if (!safe_destination(destination) || (options.exact_output && destination[strlen(destination) - 1] == '/'))
        return "The download path is invalid";
    if (magnet_input(input)) {
        MagnetDownload *magnet = calloc(1, sizeof *magnet);
        if (!magnet)
            return "Could not allocate cleanup memory";
        int cached = magnet_cached(input, magnet);
        int removed = cached && delete_output(&magnet->info, destination, options, complete);
        unsigned char hash[20];
        if (!cached && !complete && magnet_info_hash(input, hash)) {
            char *managed = options.managed_output ? managed_directory(hash, destination) : NULL;
            if (!options.managed_output || managed) {
                removed = output_delete_partial(options.exact_output ? destination : NULL,
                                                managed ? managed : destination, hash);
                if (removed && managed)
                    rmdir(managed);
            }
            free(managed);
        }
        magnet_release(magnet);
        free(magnet);
        if (removed)
            return NULL;
        return cached ? "Could not verify or delete the files on microSD"
                      : complete ? "Torrent metadata for the completed download is missing"
                                 : "Could not verify or delete the matching .part files";
    }
    size_t len;
    unsigned char *data = read_metainfo(input, &len, NULL);
    TorrentInfo info;
    int valid = data && torrent_read(data, len, &info);
    int removed = valid && delete_output(&info, destination, options, complete);
    free(data);
    return removed ? NULL : valid ? "Could not verify or delete the files on microSD"
                                  : "The original .torrent file is missing or invalid";
}
