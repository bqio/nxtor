#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct DownloadProgress DownloadProgress;

typedef enum {
    DOWNLOAD_DEFAULT,
    DOWNLOAD_PREFETCH,
    DOWNLOAD_EAGER_WRITE,
    DOWNLOAD_DELAYED_WRITE
} DownloadVariant;

typedef struct {
    size_t eager, delayed;
} WriteBatchCounts;

typedef struct {
    uint64_t pieces, read_ms, gap_ms, hash_ms;
    uint64_t write_ms, write_wait_ms, sd_write_ms, fsync_ms, fsync_calls;
    uint64_t prefetched_pieces;
    uint64_t resumed_bytes, pause_queued_bytes;
    size_t peak_peers, data_peers;
    WriteBatchCounts single_peer_batches, multi_peer_batches;
    int checkpoint_restored;
} DownloadTimings;

DownloadProgress *progress_start(uint64_t size, size_t pieces, const char *phase);
void progress_target(DownloadProgress *progress, uint64_t size, size_t pieces);
void progress_phase(DownloadProgress *progress, const char *phase);
void progress_listening(uint16_t port);
void progress_discovered(DownloadProgress *progress, size_t peers);
void progress_add_peers(DownloadProgress *progress, size_t peers);
void progress_connection(DownloadProgress *progress, int delta);
void progress_block(void *context, size_t bytes);
uint64_t progress_received(DownloadProgress *progress, uint64_t fallback);
void progress_verified(DownloadProgress *progress, size_t pieces, uint64_t bytes);
void progress_check(size_t checked, size_t total, uint64_t verified);
void progress_log(DownloadProgress *progress, int peer_message, const char *format, ...);
void progress_output_error(DownloadProgress *progress, int error);
void progress_finish(DownloadProgress *progress, int success);
