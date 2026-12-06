#include "webseed.h"
#include <errno.h>
#include "bencode.h"
#include "platform/interrupt.h"

#include "http.h"
#include "platform/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { TARGET_CAPACITY = 8192, READ_SIZE = 64 * 1024 };

typedef HttpUrl WebSeed;

typedef struct {
    char *target;
    uint64_t start;
    uint64_t end;
} WebFile;

typedef struct {
    const TorrentInfo *info;
    DownloadOutput *output;
    DownloadProgress *progress;
    unsigned char *verified;
    size_t *completed;
    uint64_t *downloaded;
    unsigned char *buffer;
    size_t piece;
    size_t filled;
} WebDownload;

static int http_url(const unsigned char *url, size_t len)
{
    return (len >= 7 && strncasecmp((const char *)url, "http://", 7) == 0)
           || (len >= 8 && strncasecmp((const char *)url, "https://", 8) == 0);
}

static int seed_url(const TorrentInfo *info, size_t *cursor, const unsigned char **url,
                    size_t *url_len)
{
    const unsigned char *value;
    size_t len, consumed;
    if (!bencode_dict_get(info->metainfo, info->metainfo_len, "url-list", &value, &len)) {
        return 0;
    }
    if (value[0] != 'l') {
        if (*cursor != 0) {
            return 0;
        }
        *cursor = len;
        return bencode_read_string(value, len, url, url_len, &consumed);
    }

    if (*cursor == 0) {
        *cursor = 1;
    }
    while (*cursor < len - 1) {
        const unsigned char *entry = value + *cursor;
        if (bencode_read_string(entry, len - *cursor, url, url_len, &consumed)) {
            *cursor += consumed;
            return 1;
        }
        if (!bencode_skip(entry, len - *cursor, &consumed)) {
            break;
        }
        *cursor += consumed;
    }
    return 0;
}

int webseed_available(const TorrentInfo *info)
{
    const unsigned char *url;
    size_t cursor = 0, len;
    while (seed_url(info, &cursor, &url, &len)) {
        if (http_url(url, len)) {
            return 1;
        }
    }
    return 0;
}

static int append_component(char *target, size_t *used, const unsigned char *value,
                            size_t len)
{
    const char hex[] = "0123456789ABCDEF";
    if (len == 0 || len >= (TARGET_CAPACITY - *used - 1) / 3
        || (len == 1 && value[0] == '.')
        || (len == 2 && value[0] == '.' && value[1] == '.')
        || memchr(value, 0, len) != NULL || memchr(value, '/', len) != NULL
        || memchr(value, '\\', len) != NULL) {
        return 0;
    }
    if (target[*used - 1] != '/') {
        target[(*used)++] = '/';
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = value[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            target[(*used)++] = c;
        } else {
            target[(*used)++] = '%';
            target[(*used)++] = hex[c >> 4];
            target[(*used)++] = hex[c & 15];
        }
    }
    target[*used] = '\0';
    return 1;
}

static char *file_target(const WebSeed *seed, const TorrentInfo *info,
                            const TorrentFile *file)
{
    char target[TARGET_CAPACITY];
    strcpy(target, seed->path);
    size_t used = strlen(target);
    if ((file != NULL || target[used - 1] == '/')
        && !append_component(target, &used, info->name, info->name_len)) {
        return NULL;
    }
    if (file != NULL) {
        for (size_t pos = 1; pos < file->path_len - 1;) {
            const unsigned char *component;
            size_t len, consumed;
            if (!bencode_read_string(file->path + pos, file->path_len - pos,
                                     &component, &len, &consumed)
                || !append_component(target, &used, component, len)) {
                return NULL;
            }
            pos += consumed;
        }
    }
    if (strlen(seed->query) >= TARGET_CAPACITY - used) {
        return NULL;
    }
    strcpy(target + used, seed->query);
    return strdup(target);
}

static HttpRequest *file_request(const WebSeed *seed, const WebFile *file,
                                 uint64_t start, uint64_t end)
{
    uint64_t size = file->end - file->start;
    int partial = start != 0 || end != size;
    char range[96], url[HTTP_URL_LIMIT + TARGET_CAPACITY];
    int count = snprintf(url, sizeof url, "%s%s", seed->origin, file->target);
    if (count < 0 || (size_t)count >= sizeof url) {
        return NULL;
    }
    snprintf(range, sizeof range, "Range: bytes=%llu-%llu",
             (unsigned long long)start, (unsigned long long)(end - 1));
    HttpRequest *request = http_get(url, partial ? range : NULL, 5000, 1);
    if (request == NULL) {
        return NULL;
    }
    long status = http_status(request);
    if (!partial && status == 200) {
        return request;
    }
    if (status == 206) {
        char expected[96];
        snprintf(expected, sizeof expected, "bytes %llu-%llu/%llu",
                 (unsigned long long)start, (unsigned long long)(end - 1), (unsigned long long)size);
        if (strcmp(http_content_range(request), expected) == 0) {
            return request;
        }
    }
    http_close(request);
    return NULL;
}

/* Returns -1 for an output error, 0 for invalid or incomplete remote data. */
static int read_range(HttpRequest *request, uint64_t remaining, WebDownload *job)
{
    while (remaining != 0) {
        if (interrupted()) {
            return 0;
        }
        const TorrentInfo *info = job->info;
        size_t piece_len = (size_t)torrent_piece_length(info, job->piece);
        size_t chunk = piece_len - job->filled;
        if (chunk > remaining) {
            chunk = (size_t)remaining;
        }
        if (chunk > READ_SIZE) {
            chunk = READ_SIZE;
        }
        ssize_t received = http_read(request, job->buffer + job->filled, chunk);
        if (received <= 0) {
            return 0;
        }
        job->filled += received;
        remaining -= received;
        progress_block(job->progress, received);
        if (job->filled == piece_len) {
            if (!torrent_verify_piece(info, job->piece, job->buffer, piece_len)) {
                progress_log(job->progress, 1, "Web seed SHA-1 mismatch at piece %zu.\n", job->piece);
                return 0;
            }
            if (!output_write_piece(job->output, job->piece, job->buffer, piece_len)) {
                progress_output_error(job->progress, errno);
                return -1;
            }
            job->verified[job->piece++] = 1;
            ++*job->completed;
            *job->downloaded += piece_len;
            progress_verified(job->progress, *job->completed, *job->downloaded);
            job->filled = 0;
        }
    }
    return 1;
}

static int download_ranges(const WebSeed *seed,
                            const WebFile *files, size_t count, WebDownload *job)
{
    const TorrentInfo *info = job->info;
    size_t file_index = 0;
    for (job->piece = 0; job->piece < info->piece_count;) {
        if (interrupted()) {
            return 0;
        }
        if (job->verified[job->piece]) {
            ++job->piece;
            continue;
        }
        size_t run_end = job->piece + 1;
        while (run_end < info->piece_count && !job->verified[run_end]) {
            ++run_end;
        }
        job->filled = 0;
        uint64_t end = run_end == info->piece_count ? info->total_size : run_end * info->piece_size;
        for (uint64_t offset = job->piece * info->piece_size; offset < end;) {
            while (file_index < count && files[file_index].end <= offset) {
                ++file_index;
            }
            if (file_index == count) {
                return 0;
            }
            const WebFile *file = &files[file_index];
            uint64_t last = end < file->end ? end : file->end;
            HttpRequest *request = file_request(seed, file, offset - file->start,
                                            last - file->start);
            if (request == NULL) {
                return 0;
            }
            int result = read_range(request, last - offset, job);
            http_close(request);
            if (result <= 0) {
                return result;
            }
            offset = last;
        }
    }
    return 1;
}

static int download_seed(const WebSeed *seed, WebDownload *job)
{
    const TorrentInfo *info = job->info;
    size_t capacity = 8, count = 0, cursor = 1;
    WebFile *files = malloc(capacity * sizeof *files);
    if (files == NULL) {
        return 0;
    }
    uint64_t offset = 0;
    int result = 0;
    for (;;) {
        TorrentFile file;
        int next = info->multi_file ? torrent_next_file(info, &cursor, &file) : count == 0;
        if (next <= 0) {
            if (next == 0 && offset == info->total_size) {
                result = download_ranges(seed, files, count, job);
            }
            break;
        }
        if (count == capacity) {
            capacity *= 2;
            WebFile *expanded = realloc(files, capacity * sizeof *files);
            if (expanded == NULL) {
                break;
            }
            files = expanded;
        }
        char *target = file_target(seed, info, info->multi_file ? &file : NULL);
        if (target == NULL) {
            break;
        }
        uint64_t size = info->multi_file ? file.size : info->total_size;
        files[count++] = (WebFile){target, offset, offset + size};
        offset += size;
    }
    for (size_t i = 0; i < count; ++i) {
        free(files[i].target);
    }
    free(files);
    return result;
}

int webseed_download(const TorrentInfo *info, DownloadOutput *output,
                     unsigned char *verified, size_t *completed,
                     uint64_t *downloaded, unsigned idle_seconds, DownloadProgress *progress)
{
    unsigned char *buffer = malloc((size_t)torrent_piece_length(info, 0));
    if (buffer == NULL) {
        return 0;
    }
    WebDownload job = {info, output, progress, verified, completed, downloaded, buffer, 0, 0};
    progress_phase(progress, "Web seed");
    int result = 0;
    uint64_t idle = (uint64_t)idle_seconds * 1000;
    uint64_t last_progress = monotonic_ms();
    unsigned delay = 2000;
    while (!interrupted()) {
        size_t cursor = 0, len, before = *completed;
        const unsigned char *url;
        int attempted = 0;
        while (!interrupted() && seed_url(info, &cursor, &url, &len)) {
            WebSeed seed = {0};
            if (http_parse_url(url, len, &seed)) {
                attempted = 1;
                result = download_seed(&seed, &job);
                if (result != 0) {
                    break;
                }
            }
        }
        if (result != 0 || !attempted || interrupted()) {
            break;
        }
        uint64_t now = monotonic_ms();
        if (*completed != before) {
            last_progress = now;
            delay = 2000;
        }
        if (now - last_progress >= idle) {
            break;
        }
        uint64_t next = now + delay;
        if (next >= last_progress + idle) {
            break;
        }
        progress_phase(progress, "Waiting for web seed");
        while (!interrupted() && monotonic_ms() < next) {
            sleep_ms(100);
        }
        if (!interrupted()) {
            progress_phase(progress, "Web seed");
        }
        if (delay < 64000) {
            delay *= 2;
        }
    }
    free(buffer);
    return result < 0 ? result : result == 1 && *completed == info->piece_count;
}
