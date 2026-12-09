#include "output.h"
#include "bencode.h"
#include "platform/interrupt.h"

#include "platform/runtime.h"
#include "platform/storage.h"
#ifdef __SWITCH__
#include "diagnostics/diagnostics.hpp"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/statvfs.h>
#include <unistd.h>

typedef struct {
    char *path;
    uint64_t end;
    uint64_t present;
    int exists;
} OutputFile;

struct DownloadOutput {
    DownloadTimings *timings;
    const TorrentInfo *info;
    char *path;
    char *partial;
    char *resume_path;
    OutputFile *files;
    size_t count;
    size_t capacity;
    size_t index;
    int stream;
    int resume;
    int dirty_stream;
    int initialized;
    int new_resume;
    int write_failed;
    uint64_t layout_end;
    unsigned char *bitmap;
    size_t bitmap_size;
    size_t verified_pieces;
    uint64_t verified_bytes;
    uint64_t last_flush;
#ifdef __SWITCH__
    uint64_t next_slow_io_log;
    uint64_t data_write_ms, data_flush_ms;
    uint64_t data_write_calls, data_flush_calls, data_write_bytes;
#endif
};

static const unsigned char signature[] = {'B','T','R','E','S','U','M','1'};
enum { RESUME_HEADER_LEN = sizeof signature + 20 };

/* Reject invalid UTF-8 and characters the SD filesystem cannot use in a component. */
static int read_component(const unsigned char *data, size_t len, char name[1021])
{
    if (len == 0 || len >= 1021 || data[len - 1] == '.' || data[len - 1] == ' ') {
        return 0;
    }
    size_t characters = 0;
    for (size_t i = 0; i < len;) {
        unsigned first = data[i++];
        if (++characters > 255 || first < 32 || first == 127) {
            return 0;
        }
        if (first < 128) {
            if (strchr("<>:\"/\\|?*", (int)first) != NULL) {
                return 0;
            }
            continue;
        }
        size_t tail = first >= 0xc2 && first <= 0xdf ? 1
                      : first >= 0xe0 && first <= 0xef ? 2
                      : first >= 0xf0 && first <= 0xf4 ? 3 : 0;
        if (tail == 0 || tail > len - i
            || (first == 0xe0 && data[i] < 0xa0) || (first == 0xed && data[i] >= 0xa0)
            || (first == 0xf0 && data[i] < 0x90) || (first == 0xf4 && data[i] >= 0x90)) {
            return 0;
        }
        while (tail-- != 0) {
            if ((data[i++] & 0xc0) != 0x80) {
                return 0;
            }
        }
    }
    memcpy(name, data, len);
    name[len] = '\0';
    return 1;
}

static char *join_path(const char *path, const char *suffix)
{
    size_t len = strlen(path), extra = strlen(suffix);
    char *joined = malloc((len + extra + 1) * sizeof *joined);
    if (joined != NULL) {
        memcpy(joined, path, len);
        memcpy(joined + len, suffix, extra + 1);
    }
    return joined;
}

static char *output_path(const TorrentInfo *info, const char *path, const char *directory, int create)
{
    if (path != NULL) {
        return *path != '\0' ? strdup(path) : NULL;
    }
    char name[1022] = {'/'};
    if (!read_component(info->name, info->name_len, name + 1)) {
        return NULL;
    }
    if (directory == NULL) {
        return strdup(name + 1);
    }
    if (*directory == '\0' || (create && !storage_mkdirs(directory))) {
        return NULL;
    }
    struct stat info_dir;
    if (create && (storage_stat(directory, &info_dir) != 0 || !S_ISDIR(info_dir.st_mode)))
        return NULL;
    size_t len = strlen(directory);
    return join_path(directory, name + (directory[len - 1] == '/'));
}

char *output_file_path(const char *target, const TorrentFile *file)
{
    char *path = strdup(target);
    if (path == NULL) {
        return NULL;
    }
    size_t path_len = strlen(path);
    for (size_t pos = 1; pos < file->path_len - 1;) {
        const unsigned char *component;
        size_t len, consumed;
        char name[1021];
        if (!bencode_read_string(file->path + pos, file->path_len - pos,
                                 &component, &len, &consumed)
            || !read_component(component, len, name)) {
            break;
        }
        size_t name_len = strlen(name);
        char *extended = realloc(path, (path_len + name_len + 2) * sizeof *path);
        if (extended == NULL) {
            break;
        }
        path = extended;
        path[path_len++] = '/';
        memcpy(path + path_len, name, name_len + 1);
        path_len += name_len;
        pos += consumed;
        if (pos == file->path_len - 1) {
            return path;
        }
    }
    free(path);
    return NULL;
}

static int remember_file(DownloadOutput *output, char *path, uint64_t size)
{
    if (path == NULL) {
        return 0;
    }
    if (output->count == output->capacity) {
        size_t capacity = output->capacity == 0 ? 8 : output->capacity * 2;
        OutputFile *files = realloc(output->files, capacity * sizeof *files);
        if (files == NULL) {
            free(path);
            return 0;
        }
        output->files = files;
        output->capacity = capacity;
    }
    output->layout_end += size;
    output->files[output->count++] = (OutputFile){.path = path, .end = output->layout_end};
    return 1;
}

static int build_layout(DownloadOutput *output, const TorrentInfo *info)
{
    if (!info->multi_file) {
        return remember_file(output, strdup(output->partial), info->total_size);
    }
    size_t cursor = 1;
    TorrentFile file;
    int status;
    while ((status = torrent_next_file(info, &cursor, &file)) == 1) {
        if (!remember_file(output, output_file_path(output->partial, &file), file.size)) {
            return 0;
        }
    }
    return status == 0;
}

static size_t find_file(const DownloadOutput *output, uint64_t offset)
{
    size_t first = 0, last = output->count;
    while (first < last) {
        size_t middle = first + (last - first) / 2;
        if (output->files[middle].end <= offset) {
            first = middle + 1;
        } else {
            last = middle;
        }
    }
    return first;
}

static int missing_path(void)
{
    return errno == ENOENT || errno == ENOTDIR;
}

static int regular_file(int fd, struct stat *info)
{
    return fstat(fd, info) == 0 && S_ISREG(info->st_mode) && info->st_nlink == 1;
}

static int open_file(const char *path, int flags)
{
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    return open(path, flags, 0666);
}

static int check_directory(const char *path, int create)
{
    struct stat info;
    if (storage_stat(path, &info) != 0 && missing_path()) {
        if (!create) {
            return 1;
        }
        if (mkdir(path, 0777) == 0) {
            return 1;
        }
    }
    return storage_stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static int check_parents(const DownloadOutput *output, char *path, int create)
{
    for (char *separator = strchr(path + strlen(output->partial) + 1, '/');
         separator != NULL; separator = strchr(separator + 1, '/')) {
        *separator = '\0';
        int valid = check_directory(path, create);
        *separator = '/';
        if (!valid) {
            return 0;
        }
    }
    return 1;
}

static int prepare_files(DownloadOutput *output, int create, int split_large_files)
{
#ifndef __SWITCH__
    (void)split_large_files;
#endif
    int multi = output->info->multi_file;
    if (multi && !check_directory(output->partial, create)) {
        return 0;
    }
    uint64_t start = 0;
    for (size_t i = 0; i < output->count; ++i) {
        OutputFile *file = &output->files[i];
        if (multi && !check_parents(output, file->path, create)) {
            return 0;
        }
        int flags = create ? O_RDWR : O_RDONLY;
        if (create && !file->exists) {
            flags |= O_CREAT | O_EXCL;
#ifdef __SWITCH__
            if (split_large_files && file->end - start > UINT32_MAX) {
                /* Horizon exposes the segments as one seekable file through fsdev. */
                Result rc = fsdevCreateFile(file->path, 0, FsCreateOption_BigFile);
                diagnostics_log("output: create concatenation file index=%zu size=%llu result=0x%08x",
                                i, (unsigned long long)(file->end - start), rc);
                if (R_FAILED(rc)) {
                    return 0;
                }
                flags = O_RDWR;
            }
#endif
        }
        int fd = open_file(file->path, flags);
        if (fd < 0) {
            if (create || !missing_path()) {
                return 0;
            }
            file->present = 0;
            file->exists = 0;
        } else {
            struct stat info;
            int valid = regular_file(fd, &info) && info.st_size >= 0
                        && (uint64_t)info.st_size <= file->end - start;
            close(fd);
            if (!valid) {
                return 0;
            }
            file->present = (uint64_t)info.st_size;
            file->exists = 1;
        }
        start = file->end;
    }
    return 1;
}

static int path_compare(const char *a, const char *b)
{
    return strcasecmp(a, b);
}

static int sort_paths(const void *a, const void *b)
{
    return path_compare(*(char *const *)a, *(char *const *)b);
}

static size_t find_path(char *const *paths, size_t count, const char *path)
{
    size_t first = 0, last = count;
    while (first < last) {
        size_t middle = first + (last - first) / 2;
        if (path_compare(paths[middle], path) < 0) {
            first = middle + 1;
        } else {
            last = middle;
        }
    }
    return first;
}

static int check_directory_contents(const char *path, char *const *expected, size_t count)
{
    DIR *directory = opendir(path);
    if (directory == NULL) {
        return missing_path();
    }
    int valid = 1;
    while (valid) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL) {
            valid = errno == 0;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char *prefix = join_path(path, "/");
        char *child = prefix == NULL ? NULL : join_path(prefix, entry->d_name);
        free(prefix);
        struct stat info;
        valid = child != NULL && storage_stat(child, &info) == 0;
        if (valid && S_ISDIR(info.st_mode)) {
            char *folder = join_path(child, "/");
            if (folder != NULL) {
                size_t index = find_path(expected, count, folder);
                valid = index < count && strncasecmp(expected[index], folder, strlen(folder)) == 0
                        && check_directory_contents(child, expected, count);
            } else {
                valid = 0;
            }
            free(folder);
        } else if (valid) {
            size_t index = find_path(expected, count, child);
            valid = S_ISREG(info.st_mode) && index < count && path_compare(expected[index], child) == 0;
        }
        free(child);
    }
    closedir(directory);
    return valid;
}

static int validate_layout(const DownloadOutput *output, int existing)
{
    if (!output->info->multi_file) {
        return 1;
    }
    char **paths = malloc(output->count * sizeof *paths);
    if (paths == NULL) {
        return 0;
    }
    for (size_t i = 0; i < output->count; ++i) {
        paths[i] = output->files[i].path;
    }
    qsort(paths, output->count, sizeof *paths, sort_paths);
    int valid = 1;
    for (size_t i = 0; i < output->count && valid; ++i) {
        if (i != 0 && path_compare(paths[i - 1], paths[i]) == 0) {
            valid = 0;
            break;
        }
        char *prefix = join_path(paths[i], "/");
        if (prefix == NULL) {
            valid = 0;
        } else {
            size_t child = find_path(paths, output->count, prefix);
            size_t len = strlen(prefix);
            if (child < output->count && strlen(paths[child]) >= len
                && strncasecmp(paths[child], prefix, len) == 0) {
                valid = 0;
            }
        }
        free(prefix);
    }
    if (valid && existing) {
        struct stat info;
        valid = storage_stat(output->partial, &info) == 0 && S_ISDIR(info.st_mode)
                && check_directory_contents(output->partial, paths, output->count);
    }
    free(paths);
    return valid;
}

#ifdef __SWITCH__
static void log_slow_io(DownloadOutput *output, const char *operation, uint64_t now,
                        uint64_t duration, size_t bytes)
{
    if (duration >= 200 && now >= output->next_slow_io_log) {
        output->next_slow_io_log = now + 30000;
        diagnostics_log("output: slow microSD %s duration_ms=%" PRIu64 " bytes=%zu",
                        operation, duration, bytes);
    }
}
#endif

static int flush_stream(DownloadOutput *output)
{
    if (output->dirty_stream) {
        const uint64_t started = monotonic_ms();
        if (fsync(output->stream) != 0) {
            return 0;
        }
        output->dirty_stream = 0;
        output->last_flush = started;
#ifdef __SWITCH__
        const uint64_t finished = monotonic_ms();
        output->data_flush_ms += finished - started;
        ++output->data_flush_calls;
        log_slow_io(output, "flush", finished, finished - started, 0);
#endif
    }
    return 1;
}

static int close_stream(DownloadOutput *output)
{
    if (output->stream < 0) {
        return 1;
    }
    int success = flush_stream(output);
    if (close(output->stream) != 0) {
        success = 0;
    }
    output->stream = -1;
    output->dirty_stream = 0;
    return success;
}

static int select_file(DownloadOutput *output, size_t index, int writing)
{
    if (output->stream >= 0 && output->index == index) {
        return 1;
    }
    if (!close_stream(output)) {
        return 0;
    }
    output->index = index;
    output->stream = open_file(output->files[index].path, writing ? O_RDWR : O_RDONLY);
    struct stat info;
    return output->stream >= 0 && regular_file(output->stream, &info);
}

static int piece_on_disk(const DownloadOutput *output, uint64_t offset, size_t len)
{
    size_t index = find_file(output, offset);
    while (len > 0 && index < output->count) {
        uint64_t start = index == 0 ? 0 : output->files[index - 1].end;
        uint64_t end = output->files[index].end;
        uint64_t bytes = end - offset < len ? end - offset : len;
        if (bytes != 0 && offset - start + bytes > output->files[index].present) {
            return 0;
        }
        len -= (size_t)bytes;
        offset += bytes;
        ++index;
    }
    return len == 0;
}

static int transfer_file_bytes(DownloadOutput *output, uint64_t offset,
                                unsigned char *input, const unsigned char *data, size_t len)
{
    int writing = data != NULL;
    for (size_t index = find_file(output, offset); len > 0 && index < output->count; ++index) {
        uint64_t start = index == 0 ? 0 : output->files[index - 1].end;
        uint64_t available = output->files[index].end - offset;
        size_t chunk = available < len ? (size_t)available : len;
        if (chunk == 0) {
            continue;
        }
        if (!select_file(output, index, writing) || !storage_seek(output->stream, offset - start)) {
            return 0;
        }
        if (writing) {
            output->dirty_stream = 1;
#ifdef __SWITCH__
            const uint64_t started = monotonic_ms();
#endif
            if (!storage_write(output->stream, data, chunk)) {
                return 0;
            }
#ifdef __SWITCH__
            const uint64_t finished = monotonic_ms();
            output->data_write_ms += finished - started;
            ++output->data_write_calls;
            output->data_write_bytes += chunk;
            log_slow_io(output, "write", finished, finished - started, chunk);
#endif
            data += chunk;
        } else {
            if (!storage_read(output->stream, input, chunk)) {
                return 0;
            }
            input += chunk;
        }
        offset += chunk;
        len -= chunk;
    }
    return len == 0;
}

static void mark_verified(DownloadOutput *output, size_t index, size_t len)
{
    output->bitmap[index / 8] |= (unsigned char)(1u << (index % 8));
    ++output->verified_pieces;
    output->verified_bytes += len;
}

static int scan_existing(DownloadOutput *output)
{
    const TorrentInfo *info = output->info;
    if (info->piece_count == 0) {
        return 1;
    }
    unsigned char *piece = malloc((size_t)torrent_piece_length(info, 0));
    if (piece == NULL) {
        return 0;
    }
    progress_check(0, info->piece_count, 0);
    int valid = 1;
    size_t index = 0;
    for (; index < info->piece_count && !interrupted(); ++index) {
        size_t len = (size_t)torrent_piece_length(info, index);
        uint64_t offset = index * info->piece_size;
        if (piece_on_disk(output, offset, len)) {
            if (!transfer_file_bytes(output, offset, piece, NULL, len)) {
                valid = 0;
                break;
            }
            if (torrent_verify_piece(info, index, piece, len))
                mark_verified(output, index, len);
        }
        if ((index + 1) % 16 == 0)
            progress_check(index + 1, info->piece_count, output->verified_bytes);
    }
    progress_check(index, info->piece_count, output->verified_bytes);
    free(piece);
    return close_stream(output) && valid && !interrupted();
}

static void resume_header(const TorrentInfo *info, unsigned char header[RESUME_HEADER_LEN])
{
    memcpy(header, signature, sizeof signature);
    memcpy(header + sizeof signature, info->info_hash, sizeof info->info_hash);
}

static int checkpoint(DownloadOutput *output)
{
    return flush_stream(output) && storage_seek(output->resume, RESUME_HEADER_LEN)
           && storage_write(output->resume, output->bitmap, output->bitmap_size)
           && ftruncate(output->resume, (off_t)(RESUME_HEADER_LEN + output->bitmap_size)) == 0
           && fsync(output->resume) == 0;
}

/* A clean pause seals the bitmap. Resuming truncates the seal before any
   new data can be written. */
static int resume_digest(const DownloadOutput *output, unsigned char digest[SHA1_HASH_SIZE])
{
    Sha1Context hash;
    unsigned char header[RESUME_HEADER_LEN];
    resume_header(output->info, header);
    sha1ContextCreate(&hash);
    sha1ContextUpdate(&hash, header, sizeof header);
    sha1ContextUpdate(&hash, output->bitmap, output->bitmap_size);
    for (size_t i = 0; i < output->count; ++i) {
        struct stat info = {0};
        if (storage_stat(output->files[i].path, &info) != 0 || !S_ISREG(info.st_mode)
            || info.st_nlink != 1 || info.st_size < 0 || info.st_mtime <= 0) {
            return 0;
        }
        const uint64_t metadata[] = {(uint64_t)info.st_size, (uint64_t)info.st_mtime,
                                     (uint64_t)info.st_mtim.tv_nsec, (uint64_t)info.st_ctime};
        sha1ContextUpdate(&hash, metadata, sizeof metadata);
    }
    sha1ContextGetHash(&hash, digest);
    return 1;
}

static int restore_checkpoint(DownloadOutput *output, off_t resume_size)
{
    unsigned char stored[SHA1_HASH_SIZE], digest[SHA1_HASH_SIZE];
    if (resume_size < 0
        || (uint64_t)resume_size != RESUME_HEADER_LEN + output->bitmap_size + sizeof stored
        || !storage_seek(output->resume, RESUME_HEADER_LEN)
        || !storage_read(output->resume, output->bitmap, output->bitmap_size)
        || !storage_read(output->resume, stored, sizeof stored)
        || !resume_digest(output, digest) || memcmp(stored, digest, sizeof stored) != 0) {
        memset(output->bitmap, 0, output->bitmap_size);
        return 0;
    }
    const TorrentInfo *info = output->info;
    size_t pieces = 0;
    uint64_t bytes = 0;
    for (size_t index = 0; index < info->piece_count; ++index) {
        if (output_has_piece(output, index)) {
            size_t len = (size_t)torrent_piece_length(info, index);
            if (!piece_on_disk(output, index * info->piece_size, len)) {
                memset(output->bitmap, 0, output->bitmap_size);
                return 0;
            }
            ++pieces;
            bytes += len;
        }
    }
    output->verified_pieces = pieces;
    output->verified_bytes = bytes;
    return 1;
}

static int start_resume(DownloadOutput *output, int split_large_files, DownloadProgress *progress)
{
    const TorrentInfo *info = output->info;
    output->resume = open_file(output->resume_path, O_RDWR | O_CREAT | O_EXCL);
    output->new_resume = output->resume >= 0;
    if (output->resume < 0 && errno == EEXIST) {
        output->resume = open_file(output->resume_path, O_RDWR);
    }
    struct stat resume_info, info_path;
    if (output->resume < 0 || !regular_file(output->resume, &resume_info)
        || storage_stat(output->path, &info_path) == 0 || !missing_path()) {
        return 0;
    }
    int existing = storage_stat(output->partial, &info_path) == 0;
    if ((!existing && !missing_path()) || !validate_layout(output, existing)) {
        return 0;
    }
    unsigned char expected[RESUME_HEADER_LEN], actual[RESUME_HEADER_LEN];
    resume_header(info, expected);
    if (!output->new_resume) {
        if (resume_info.st_size != 0 || existing) {
            if (!storage_read(output->resume, actual, sizeof actual)
                || memcmp(actual, expected, sizeof actual) != 0) {
                progress_log(progress, 0, "Resume state belongs to a different torrent or is invalid.\n");
                return 0;
            }
        }
    }
    if (existing) {
        if (!prepare_files(output, 0, 0)) {
            return 0;
        }
        if (!output->new_resume && restore_checkpoint(output, resume_info.st_size)) {
            if (output->timings)
                output->timings->checkpoint_restored = 1;
            progress_phase(progress, "Restoring saved progress");
#ifdef __SWITCH__
            diagnostics_log("output: restored clean checkpoint pieces=%zu", output->verified_pieces);
#endif
        } else if (!scan_existing(output)) {
            return 0;
        }
    }
    if (existing && output->new_resume && info->piece_count != 0 && output->verified_pieces == 0) {
        progress_log(progress, 0, "Existing partial output has no piece matching this torrent.\n");
        return 0;
    }
    if ((output->new_resume || !existing)
        && (!storage_seek(output->resume, 0) || !storage_write(output->resume, expected, sizeof expected))) {
        return 0;
    }
    if (!checkpoint(output)) {
        return 0;
    }
    output->initialized = 1;
    output->last_flush = monotonic_ms();
    return prepare_files(output, 1, split_large_files);
}

DownloadOutput *output_open(const TorrentInfo *info, const char *path, const char *directory,
                            int split_large_files, DownloadProgress *progress, DownloadTimings *timings)
{
    DownloadOutput *output = calloc(1, sizeof *output);
    if (output == NULL) {
        return NULL;
    }
    output->info = info;
    output->timings = timings;
    output->stream = output->resume = -1;
    output->bitmap_size = info->piece_count / 8 + (info->piece_count % 8 != 0);
    output->bitmap = calloc(output->bitmap_size == 0 ? 1 : output->bitmap_size, 1);
    output->path = output_path(info, path, directory, 1);
    if (output->path != NULL && output->bitmap != NULL) {
        output->partial = join_path(output->path, ".part");
        output->resume_path = join_path(output->path, ".part.resume");
        struct stat existing;
        if (output->partial != NULL && output->resume_path != NULL
            && storage_stat(output->path, &existing) != 0 && missing_path()
            && build_layout(output, info) && start_resume(output, split_large_files, progress)) {
            return output;
        }
    }
    output_finish(output, 0, 0);
    return NULL;
}

int output_has_piece(const DownloadOutput *output, size_t index)
{
    return (output->bitmap[index / 8] & (1u << (index % 8))) != 0;
}

size_t output_verified_pieces(const DownloadOutput *output) { return output->verified_pieces; }
uint64_t output_verified_bytes(const DownloadOutput *output) { return output->verified_bytes; }

int output_check_space(const DownloadOutput *output, DownloadProgress *progress)
{
    uint64_t remaining = 0, start = 0;
    for (size_t i = 0; i < output->count; ++i) {
        const OutputFile *file = &output->files[i];
        remaining += file->end - start - file->present;
        start = file->end;
    }
    if (remaining == 0)
        return 1;

    struct statvfs space;
    if (statvfs(output->partial, &space) != 0)
        return 1;
    const uint64_t block = space.f_frsize ? space.f_frsize : space.f_bsize;
    if (block == 0 || space.f_bavail >= remaining / block + (remaining % block != 0))
        return 1;

    const uint64_t mib = 1024 * 1024;
    progress_log(progress, 0, "Not enough space on microSD. Need %" PRIu64 " MiB, available %" PRIu64 " MiB.",
                 remaining / mib + (remaining % mib != 0), (uint64_t)space.f_bavail * block / mib);
    return 0;
}

int output_write_piece(DownloadOutput *output, size_t index,
                       const unsigned char *data, size_t len)
{
    return output_write_pieces(output, index, 1, data, len);
}

int output_write_pieces(DownloadOutput *output, size_t index, size_t count,
                        const unsigned char *data, size_t len)
{
    if (count == 0 || index >= output->info->piece_count || count > output->info->piece_count - index) {
        output->write_failed = 1;
        return 0;
    }
    size_t remaining = len;
    for (size_t i = index; i < index + count; ++i) {
        const uint64_t bytes = torrent_piece_length(output->info, i);
        if (bytes == 0 || bytes > remaining || output_has_piece(output, i)) {
            output->write_failed = 1;
            return 0;
        }
        remaining -= (size_t)bytes;
    }
    if (remaining != 0 || !transfer_file_bytes(output, index * output->info->piece_size, NULL, data, len)) {
        output->write_failed = 1;
        return 0;
    }
    for (size_t i = index; i < index + count; ++i)
        mark_verified(output, i, (size_t)torrent_piece_length(output->info, i));
    /* A crash recovery scans the output. Only data needs periodic flushing. */
    if (monotonic_ms() - output->last_flush >= 1000 && !flush_stream(output)) {
        output->write_failed = 1;
        return 0;
    }
    return 1;
}

int output_finish(DownloadOutput *output, int commit, int clean_pause)
{
    int flushed = close_stream(output);
#ifdef __SWITCH__
    if (output->timings) {
        output->timings->sd_write_ms += output->data_write_ms;
        output->timings->fsync_ms += output->data_flush_ms;
        output->timings->fsync_calls += output->data_flush_calls;
    }
    if (output->data_write_calls != 0) {
        diagnostics_log("output: microSD data bytes=%" PRIu64 " write_calls=%" PRIu64
                        " write_ms=%" PRIu64 " fsync_calls=%" PRIu64 " fsync_ms=%" PRIu64,
                        output->data_write_bytes, output->data_write_calls, output->data_write_ms,
                        output->data_flush_calls, output->data_flush_ms);
    }
#endif
    if (output->initialized && !checkpoint(output)) {
        flushed = 0;
    }
    if (clean_pause && !commit && flushed && output->initialized
        && !output->write_failed && output->verified_pieces > 0) {
        unsigned char digest[SHA1_HASH_SIZE];
        if (resume_digest(output, digest)
            && (!storage_write(output->resume, digest, sizeof digest) || fsync(output->resume) != 0)) {
            checkpoint(output);
        }
    }
    struct stat existing;
    int success = commit && flushed && output->verified_pieces == output->info->piece_count
                  && storage_stat(output->path, &existing) != 0 && errno == ENOENT
                  && rename(output->partial, output->path) == 0;
    if (output->resume >= 0) {
        close(output->resume);
        if (success || (output->new_resume && !output->initialized)) {
            unlink(output->resume_path);
        }
    }
    for (size_t i = 0; i < output->count; ++i) {
        free(output->files[i].path);
    }
    free(output->path);
    free(output->partial);
    free(output->resume_path);
    free(output->bitmap);
    free(output->files);
    free(output);
    return success;
}

static int remove_path(const char *path, int directory)
{
    return (directory ? rmdir(path) : unlink(path)) == 0 || errno == ENOENT;
}

static int remove_tree(const char *path)
{
    struct stat info;
    if (storage_stat(path, &info) != 0)
        return missing_path();
    if (S_ISREG(info.st_mode))
        return remove_path(path, 0);
    if (!S_ISDIR(info.st_mode))
        return 0;
#ifdef __SWITCH__
    return R_SUCCEEDED(fsdevDeleteDirectoryRecursively(path));
#else
    char *prefix = join_path(path, "/");
    DIR *dir = prefix ? opendir(path) : NULL;
    int removed = dir != NULL;
    while (removed) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            removed = errno == 0;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char *child = join_path(prefix, entry->d_name);
        removed = child && remove_tree(child);
        free(child);
    }
    if (dir)
        closedir(dir);
    free(prefix);
    return removed && remove_path(path, 1);
#endif
}

static int resume_matches(const char *path, const unsigned char hash[20])
{
    unsigned char header[RESUME_HEADER_LEN];
    struct stat stat_info;
    int fd = open_file(path, O_RDONLY);
    if (fd < 0)
        return 0;
    int matches = regular_file(fd, &stat_info) && storage_read(fd, header, sizeof header)
                  && memcmp(header, signature, sizeof signature) == 0
                  && memcmp(header + sizeof signature, hash, 20) == 0;
    close(fd);
    return matches;
}

char *output_target_path(const TorrentInfo *info, const char *path, const char *directory, int complete)
{
    char *target = output_path(info, path, directory, 0);
    if (!target || complete)
        return target;
    char *partial = join_path(target, ".part");
    free(target);
    return partial;
}

char *output_find_partial(const char *path, const char *directory, const unsigned char hash[20])
{
    const char suffix[] = ".resume";
    char *resume = path ? join_path(path, ".part.resume") : NULL;
    if (!path) {
        const size_t dir_len = strlen(directory);
        char *prefix = join_path(directory, directory[dir_len - 1] == '/' ? "" : "/");
        DIR *dir = prefix ? opendir(directory) : NULL;
        int valid = dir != NULL;
        while (valid) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                valid = errno == 0;
                break;
            }
            size_t len = strlen(entry->d_name);
            const char ending[] = ".part.resume";
            if (len <= sizeof ending - 1 || strcasecmp(entry->d_name + len - (sizeof ending - 1), ending) != 0)
                continue;
            char *candidate = join_path(prefix, entry->d_name);
            if (!candidate) {
                valid = 0;
            } else if (!resume_matches(candidate, hash)) {
                free(candidate);
            } else if (resume) {
                free(candidate);
                valid = 0;
            } else {
                resume = candidate;
            }
        }
        if (dir)
            closedir(dir);
        free(prefix);
        if (!valid) {
            free(resume);
            return NULL;
        }
    }
    if (!resume || !resume_matches(resume, hash)) {
        free(resume);
        return NULL;
    }
    resume[strlen(resume) - (sizeof suffix - 1)] = '\0';
    return resume;
}

int output_delete_partial(const char *path, const char *directory, const unsigned char hash[20])
{
    char *partial = output_find_partial(path, directory, hash);
    if (!partial)
        return 0;
    char *resume = join_path(partial, ".resume");
    int removed = resume && resume_matches(resume, hash)
                  && remove_tree(partial) && remove_path(resume, 0);
    free(resume);
    free(partial);
    return removed;
}

int output_delete(const TorrentInfo *info, const char *path, const char *directory, int complete)
{
    char *final_path = output_path(info, path, directory, 0);
    if (final_path == NULL)
        return 0;
    DownloadOutput *output = calloc(1, sizeof *output);
    if (output == NULL) {
        free(final_path);
        return 0;
    }
    output->info = info;
    output->stream = output->resume = -1;
    output->path = final_path;
    output->partial = complete ? strdup(final_path) : join_path(final_path, ".part");
    output->resume_path = join_path(final_path, ".part.resume");
    int removed = 0;
    struct stat existing;
    if (!output->partial || !output->resume_path)
        goto done;
    if (storage_stat(output->partial, &existing) != 0) {
        if (!missing_path())
            goto done;
        if (complete || (storage_stat(output->resume_path, &existing) != 0 && missing_path())) {
            removed = 1;
            goto done;
        }
    }
    if (!complete) {
        removed = output_delete_partial(final_path, NULL, info->info_hash);
        goto done;
    }
    if (!build_layout(output, info) || !validate_layout(output, 1) || !prepare_files(output, 0, 0))
        goto done;

    uint64_t start = 0;
    for (size_t i = 0; i < output->count; ++i) {
        const OutputFile *file = &output->files[i];
        if (file->exists && file->present != file->end - start)
            goto done;
        start = file->end;
    }
    removed = remove_tree(output->partial);
done:
    output_finish(output, 0, 0);
    return removed;
}
