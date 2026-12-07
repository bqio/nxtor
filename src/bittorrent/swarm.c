#include "swarm.h"
#include "dht.h"
#include "dialer.h"
#include "platform/interrupt.h"
#include "webseed.h"

#include "platform/runtime.h"
#ifdef __SWITCH__
#include "diagnostics/diagnostics.hpp"
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { PIECE_BUFFER_BUDGET = 256 * 1024 * 1024, DHT_PEER_LIMIT = 64 };
enum { WRITE_BATCH_BYTES = 1024 * 1024, WRITE_BATCH_DELAY_MS = 150 };
enum { WEBSEED_NO_PEER_WAIT_MS = 3000, WEBSEED_PEER_IDLE_MS = 10000 };
enum { PENDING, IN_PROGRESS, VERIFIED };

typedef struct {
    Mutex lock;
    Mutex output_lock;
    CondVar work_available;
    DownloadOutput *output;
    const TorrentInfo *info;
    PeerDialer *dialer;
    TrackerPeers *peers;
    const unsigned char *peer_id;
    DownloadProgress *progress;
    DownloadTimings *timings;
    DownloadVariant variant;
    uint64_t pause_after_verified;
    unsigned char *pieces;
    size_t pending;
    size_t completed;
    size_t first_pending;
    size_t opening;
    size_t connected;
    size_t peak_connected;
    size_t incoming_connections;
    uint16_t port;
    size_t discovered;
    size_t dht_peers;
    size_t known;
    uint64_t downloaded;
    uint64_t resumed;
    atomic_uint_fast64_t last_activity;
    uint64_t write_ms;
    uint64_t write_wait_ms;
    unsigned char *write_buffer;
    unsigned char *batch_spare;
    size_t write_piece;
    size_t write_pending, batch_bytes, batch_capacity;
    uint64_t batch_deadline;
    int batch_ready, writer_busy;
    int writer_done;
    int async_write;
    uint64_t idle_limit;
    int write_failed;
    int dht_running;
    int tracker_running;
    int webseed;
    int probe_webseed;
    int switching_to_webseed;
    int waiting;
    int stop_discovery;
} Swarm;

static void record_activity(Swarm *swarm)
{
    const uint_fast64_t now = monotonic_ms();
    uint_fast64_t previous = atomic_load_explicit(&swarm->last_activity, memory_order_relaxed);
    while (now > previous && !atomic_compare_exchange_weak_explicit(
               &swarm->last_activity, &previous, now, memory_order_relaxed, memory_order_relaxed)) {
        // A peer may have published a newer timestamp while this thread was paused.
    }
}

static uint64_t peer_idle_ms(const Swarm *swarm)
{
    const uint64_t last = atomic_load_explicit(&swarm->last_activity, memory_order_relaxed);
    return monotonic_ms() - last;
}

static int stopped(Swarm *swarm)
{
    if (interrupted() || swarm->write_failed || swarm->completed == swarm->info->piece_count
        || swarm->switching_to_webseed)
        return 1;
    if (swarm->write_pending || swarm->writer_busy)
        return 0;
    const uint64_t idle = peer_idle_ms(swarm);
    if (idle >= swarm->idle_limit)
        return 1;
    if (swarm->probe_webseed && (idle >= WEBSEED_PEER_IDLE_MS
        || (idle >= WEBSEED_NO_PEER_WAIT_MS && !swarm->dht_running && !swarm->connected))) {
        swarm->switching_to_webseed = 1;
        peer_dialer_stop(swarm->dialer);
        return 1;
    }
    return 0;
}

static void add_address(Swarm *swarm, const PeerAddress *address, int from_dht)
{
    mutexLock(&swarm->lock);
    if (!stopped(swarm) && (!from_dht || swarm->dht_peers < DHT_PEER_LIMIT)) {
        int added = peer_dialer_add(swarm->dialer, address);
        if (added) {
            swarm->dht_peers += from_dht;
            ++swarm->discovered;
            if (added == 1) {
                ++swarm->known;
                progress_add_peers(swarm->progress, 1);
            }
            condvarWakeAll(&swarm->work_available);
        }
    }
    mutexUnlock(&swarm->lock);
}

static void add_pex_address(void *context, const PeerAddress *address)
{
    add_address(context, address, 0);
}

static void add_dht_address(void *context, const PeerAddress *address)
{
    add_address(context, address, 1);
}

static size_t exchange_snapshot(void *context, PeerAddress *addresses, size_t capacity)
{
    Swarm *swarm = context;
    return peer_dialer_snapshot(swarm->dialer, addresses, capacity);
}

static int cancel_dht(void *context)
{
    Swarm *swarm = context;
    mutexLock(&swarm->lock);
    int done = stopped(swarm) || swarm->stop_discovery || swarm->dht_peers >= DHT_PEER_LIMIT;
    mutexUnlock(&swarm->lock);
    return done;
}

static void dht_worker(void *context)
{
    Swarm *swarm = context;
    unsigned delay = 2000;
    while (!cancel_dht(swarm)) {
        mutexLock(&swarm->lock);
        size_t previous = swarm->dht_peers;
        mutexUnlock(&swarm->lock);
        dht_find_peers(swarm->info, add_dht_address, cancel_dht, swarm);
        if (swarm->webseed) {
            break;
        }
        mutexLock(&swarm->lock);
        if (swarm->dht_peers > previous) {
            delay = 15000;
        }
        uint64_t next = monotonic_ms() + delay;
        while (!stopped(swarm) && !swarm->stop_discovery
               && swarm->dht_peers < DHT_PEER_LIMIT && monotonic_ms() < next) {
            wait_ms(&swarm->work_available, &swarm->lock, 250);
        }
        mutexUnlock(&swarm->lock);
        if (delay <= 32000) {
            delay *= 2;
        }
    }
    mutexLock(&swarm->lock);
    swarm->dht_running = 0;
    condvarWakeAll(&swarm->work_available);
    mutexUnlock(&swarm->lock);
}

static void tracker_worker(void *context)
{
    Swarm *swarm = context;
    for (;;) {
        mutexLock(&swarm->lock);
        wait_ms(&swarm->work_available, &swarm->lock, 250);
        int done = stopped(swarm) || swarm->stop_discovery;
        TrackerTransfer transfer = {
            progress_received(swarm->progress, swarm->downloaded - swarm->resumed),
            swarm->info->total_size - swarm->downloaded,
            swarm->port
        };
        mutexUnlock(&swarm->lock);
        if (done) {
            break;
        }
        tracker_refresh(swarm->info, swarm->peer_id, swarm->peers, transfer,
                        add_pex_address, swarm);
    }
    mutexLock(&swarm->lock);
    swarm->tracker_running = 0;
    condvarWakeAll(&swarm->work_available);
    mutexUnlock(&swarm->lock);
}

typedef struct {
    Swarm *swarm;
    uint64_t bytes;
    uint64_t last_read_ms, pieces, read_ms, gap_ms, hash_ms, prefetched_pieces;
} PeerTransfer;

static void receive_block(void *context, size_t bytes)
{
    PeerTransfer *transfer = context;
    Swarm *swarm = transfer->swarm;
    transfer->bytes += bytes;
    record_activity(swarm);
    progress_block(swarm->progress, bytes);
}

static void advance_first_pending(Swarm *swarm)
{
    while (swarm->first_pending < swarm->info->piece_count
           && swarm->pieces[swarm->first_pending] != PENDING) {
        ++swarm->first_pending;
    }
}

static void return_pieces(Swarm *swarm, size_t piece, size_t count)
{
    memset(swarm->pieces + piece, PENDING, count);
    swarm->pending += count;
    if (piece < swarm->first_pending)
        swarm->first_pending = piece;
    condvarWakeAll(&swarm->work_available);
}

static int reserve_piece(Swarm *swarm, const Peer *peer, size_t *piece)
{
    mutexLock(&swarm->lock);
    int result = stopped(swarm) ? -1 : 0;
    if (result == 0 && peer_unchoked(peer)) {
        for (size_t index = swarm->first_pending; index < swarm->info->piece_count; ++index) {
            if (swarm->pieces[index] == PENDING && peer_has_piece(peer, index)) {
                swarm->pieces[index] = IN_PROGRESS;
                --swarm->pending;
                if (index == swarm->first_pending)
                    advance_first_pending(swarm);
                *piece = index;
                result = 1;
                break;
            }
        }
    }
    mutexUnlock(&swarm->lock);
    return result;
}

/* Called with the swarm lock held. Only one thread owns the output at a time. */
static void write_verified_pieces(Swarm *swarm, size_t piece, size_t count,
                                 const unsigned char *data, size_t len)
{
    int written = 0;
    if (!swarm->write_failed) {
        /* Serialize file writes without blocking the other peers' state updates. */
        mutexUnlock(&swarm->lock);
        const uint64_t started = monotonic_ms();
        written = output_write_pieces(swarm->output, piece, count, data, len);
        swarm->write_ms += monotonic_ms() - started;
        if (!written)
            progress_output_error(swarm->progress, errno);
        mutexLock(&swarm->lock);
    }
    if (swarm->write_failed) {
        return_pieces(swarm, piece, count);
    } else if (!written) {
        swarm->write_failed = 1;
        peer_dialer_stop(swarm->dialer);
        condvarWakeAll(&swarm->work_available);
    } else {
        memset(swarm->pieces + piece, VERIFIED, count);
        swarm->completed += count;
        swarm->downloaded += len;
        record_activity(swarm);
        if (stopped(swarm)) {
            peer_dialer_stop(swarm->dialer);
            condvarWakeAll(&swarm->work_available);
        }
        progress_verified(swarm->progress, swarm->completed, swarm->downloaded);
    }
}

static void write_pending_pieces(void *context)
{
    Swarm *swarm = context;
    mutexLock(&swarm->lock);
    for (;;) {
        while (!swarm->write_pending && !swarm->writer_done)
            condvarWait(&swarm->work_available, &swarm->lock);
        if (!swarm->write_pending)
            break;
        if (swarm->batch_capacity) {
            const uint64_t now = monotonic_ms();
            if (!swarm->batch_ready && !swarm->writer_done && !interrupted()
                && !swarm->write_failed && now < swarm->batch_deadline) {
                wait_ms(&swarm->work_available, &swarm->lock, (unsigned)(swarm->batch_deadline - now));
                continue;
            }
            unsigned char *data = swarm->write_buffer;
            const size_t piece = swarm->write_piece, count = swarm->write_pending, len = swarm->batch_bytes;
            swarm->write_buffer = swarm->batch_spare;
            swarm->batch_spare = data;
            swarm->write_pending = 0;
            swarm->batch_bytes = 0;
            swarm->batch_ready = 0;
            swarm->writer_busy = 1;
            condvarWakeAll(&swarm->work_available);
            write_verified_pieces(swarm, piece, count, data, len);
            swarm->writer_busy = 0;
        } else {
            write_verified_pieces(swarm, swarm->write_piece, 1, swarm->write_buffer,
                                  (size_t)torrent_piece_length(swarm->info, swarm->write_piece));
            swarm->write_pending = 0;
        }
        condvarWakeAll(&swarm->work_available);
    }
    mutexUnlock(&swarm->lock);
}

static int transfer_piece(Swarm *swarm, Peer *peer, const PeerAddress *address,
                          size_t piece, unsigned char **data, PeerTransfer *transfer,
                          int prefetched, size_t *next_piece, const char **reason)
{
    uint32_t len = (uint32_t)torrent_piece_length(swarm->info, piece);
    const char *error = NULL;
    const uint64_t started_read = swarm->timings ? monotonic_ms() : 0;
    if (swarm->timings && !prefetched && transfer->last_read_ms)
        transfer->gap_ms += started_read - transfer->last_read_ms;
    PeerPieceResult result = peer_read_piece(peer, (uint32_t)piece, *data, len, 0, &error);
    if (swarm->timings) {
        transfer->last_read_ms = monotonic_ms();
        transfer->read_ms += transfer->last_read_ms - started_read;
    }

    // The current piece has no outstanding blocks. Let the next responses queue in the socket
    // while this piece is hashed and handed to the writer.
    if (result == PEER_PIECE_RECEIVED && swarm->variant == DOWNLOAD_PREFETCH
        && reserve_piece(swarm, peer, next_piece) > 0) {
        const uint64_t request_started = swarm->timings ? monotonic_ms() : 0;
        const uint32_t next_len = (uint32_t)torrent_piece_length(swarm->info, *next_piece);
        if (peer_prefetch_piece(peer, (uint32_t)*next_piece, next_len)) {
            ++transfer->prefetched_pieces;
            if (swarm->timings)
                transfer->gap_ms += request_started - transfer->last_read_ms;
        } else {
            *reason = "Could not prefetch the next piece";
        }
    }
    const uint64_t started_hash = swarm->timings ? monotonic_ms() : 0;
    int verified = result == PEER_PIECE_RECEIVED
                   && torrent_verify_piece(swarm->info, piece, *data, len);
    if (swarm->timings && result == PEER_PIECE_RECEIVED) {
        transfer->hash_ms += monotonic_ms() - started_hash;
        transfer->pieces += verified;
    }
    if (!verified && result != PEER_PIECE_UNAVAILABLE && !interrupted()) {
        progress_log(swarm->progress, 1, "Piece %zu (%s, port %s): %s\n",
                     piece, address->host, address->port,
                     error == NULL ? "SHA-1 verification failed" : error);
    }

    if (!verified) {
        *reason = error ? error : result == PEER_PIECE_UNAVAILABLE ? "piece unavailable" : "SHA-1 verification failed";
        mutexLock(&swarm->lock);
        return_pieces(swarm, piece, 1);
        mutexUnlock(&swarm->lock);
        return 0;
    }

    if (!swarm->async_write) {
        const uint64_t started = monotonic_ms();
        mutexLock(&swarm->output_lock);
        mutexLock(&swarm->lock);
        swarm->write_wait_ms += monotonic_ms() - started;
        write_verified_pieces(swarm, piece, 1, *data, len);
        const int success = !swarm->write_failed;
        mutexUnlock(&swarm->lock);
        mutexUnlock(&swarm->output_lock);
        return success;
    }

    mutexLock(&swarm->lock);
    const uint64_t started = monotonic_ms();
    while (swarm->write_pending && !swarm->write_failed) {
        if (swarm->batch_capacity) {
            if (!swarm->batch_ready && piece == swarm->write_piece + swarm->write_pending
                && len <= swarm->batch_capacity - swarm->batch_bytes)
                break;
            swarm->batch_ready = 1;
            condvarWakeAll(&swarm->work_available);
        }
        condvarWait(&swarm->work_available, &swarm->lock);
    }
    swarm->write_wait_ms += monotonic_ms() - started;
    const int success = !swarm->write_failed;
    if (success && swarm->batch_capacity) {
        if (!swarm->write_pending) {
            swarm->write_piece = piece;
            const int single_peer = swarm->connected == 1;
            const int eager = swarm->variant == DOWNLOAD_EAGER_WRITE
                || (swarm->variant == DOWNLOAD_DEFAULT && single_peer);
            swarm->batch_deadline = monotonic_ms() + (eager ? 0 : WRITE_BATCH_DELAY_MS);
            if (swarm->timings) {
                WriteBatchCounts *counts = single_peer ? &swarm->timings->single_peer_batches
                    : &swarm->timings->multi_peer_batches;
                if (eager)
                    ++counts->eager;
                else
                    ++counts->delayed;
            }
        }
        memcpy(swarm->write_buffer + swarm->batch_bytes, *data, len);
        swarm->batch_bytes += len;
        ++swarm->write_pending;
        swarm->batch_ready = swarm->batch_bytes == swarm->batch_capacity
            || piece + 1 == swarm->info->piece_count;
        condvarWakeAll(&swarm->work_available);
    } else if (success) {
        unsigned char *spare = swarm->write_buffer;
        swarm->write_buffer = *data;
        *data = spare;
        swarm->write_piece = piece;
        swarm->write_pending = 1;
        condvarWakeAll(&swarm->work_available);
    }
    // The writer cannot drain the staging buffer until this thread releases the lock.
    if (success && swarm->pause_after_verified && swarm->timings
        && swarm->downloaded >= swarm->pause_after_verified && !interrupted()) {
        swarm->timings->pause_queued_bytes = swarm->batch_capacity ? swarm->batch_bytes : len;
        switch_cancel();
    }
    mutexUnlock(&swarm->lock);
    return success;
}

static int serve_peer(Swarm *swarm, Peer *peer, const PeerAddress *address,
                       unsigned char **data, PeerTransfer *transfer, const char **reason)
{
    int productive = 0;
    uint64_t idle_since = monotonic_ms();
    peer_set_progress(peer, receive_block, transfer);
    peer_set_exchange(peer, add_pex_address, exchange_snapshot, swarm);
    size_t next_piece = SIZE_MAX;
    for (;;) {
        size_t piece;
        const int prefetched = next_piece != SIZE_MAX;
        int reserved;
        if (prefetched) {
            mutexLock(&swarm->lock);
            reserved = stopped(swarm) ? -1 : 1;
            mutexUnlock(&swarm->lock);
            piece = next_piece;
            if (reserved > 0)
                next_piece = SIZE_MAX;
        } else {
            reserved = reserve_piece(swarm, peer, &piece);
        }
        if (reserved < 0) {
            break;
        }
        if (reserved > 0) {
            if (!transfer_piece(swarm, peer, address, piece, data, transfer, prefetched, &next_piece, reason)) {
                if (!*reason)
                    *reason = "output write failed";
                break;
            }
            productive = 1;
            if (*reason)
                break;
            idle_since = monotonic_ms();
        } else {
            unsigned idle_limit = peer_unchoked(peer) ? 5000 : 35000;
            if (monotonic_ms() - idle_since >= idle_limit) {
                *reason = peer_unchoked(peer) ? "no useful pieces" : "choked timeout";
                break;
            }
            const char *error = peer_poll(peer, 250);
            if (error != NULL) {
                *reason = error;
                if (!interrupted()) {
                    progress_log(swarm->progress, 1, "Peer %s, port %s: %s\n",
                                 address->host, address->port, error);
                }
                break;
            }
        }
    }
    if (next_piece != SIZE_MAX) {
        mutexLock(&swarm->lock);
        return_pieces(swarm, next_piece, 1);
        mutexUnlock(&swarm->lock);
    }
    if (!*reason)
        *reason = interrupted() ? "interrupted" : "swarm stopped";
    return productive;
}

static void download_worker(void *arg)
{
    Swarm *swarm = arg;
    unsigned char *data = malloc((size_t)torrent_piece_length(swarm->info, 0));
    if (data == NULL) {
        progress_log(swarm->progress, 1, "Could not allocate a buffer for a download worker.\n");
        return;
    }

    for (;;) {
        mutexLock(&swarm->lock);
        while (swarm->pending == 0 && !stopped(swarm)) {
            wait_ms(&swarm->work_available, &swarm->lock, 250);
        }
        int done = stopped(swarm);
        size_t completed = swarm->completed;
        size_t discovered = swarm->discovered;
        if (!done) {
            ++swarm->opening;
        }
        mutexUnlock(&swarm->lock);
        if (done) {
            break;
        }
        size_t candidate;
        PeerAddress address;
        uint64_t connect_ms;
        Peer *peer = peer_dialer_next(swarm->dialer, &candidate, &address, &connect_ms);
        mutexLock(&swarm->lock);
        --swarm->opening;
        if (peer != NULL) {
            ++swarm->connected;
            if (candidate == PEER_DIALER_INCOMING)
                ++swarm->incoming_connections;
            if (swarm->connected > swarm->peak_connected)
                swarm->peak_connected = swarm->connected;
        }
        condvarWakeAll(&swarm->work_available);
        if (peer == NULL) {
            int retry = !stopped(swarm)
                        && (swarm->opening != 0 || swarm->connected != 0 || swarm->dht_running
                           || swarm->tracker_running || swarm->known != 0 || swarm->port != 0);
            if (retry && swarm->completed == completed && swarm->discovered == discovered) {
                if (!swarm->waiting && swarm->connected == 0) {
                    swarm->waiting = 1;
                    progress_phase(swarm->progress, "Waiting for peers");
                }
                wait_ms(&swarm->work_available, &swarm->lock, 250);
            }
            mutexUnlock(&swarm->lock);
            if (retry) {
                continue;
            }
            break;
        }
        progress_connection(swarm->progress, 1);
        if (swarm->waiting) {
            swarm->waiting = 0;
            progress_phase(swarm->progress, "Downloading");
        }
        mutexUnlock(&swarm->lock);
        PeerTransfer transfer = {.swarm = swarm};
        const char *reason = NULL;
        const uint64_t started = monotonic_ms();
        int productive = serve_peer(swarm, peer, &address, &data, &transfer, &reason);
#ifdef __SWITCH__
        const uint64_t elapsed = monotonic_ms() - started;
        diagnostics_log("peer: %s host=%s port=%s connect_ms=%" PRIu64 " unchoke_ms=%" PRId64
                        " bytes=%" PRIu64 " elapsed_ms=%" PRIu64 " avg_bytes_s=%" PRIu64 " reason=%s",
                        candidate == PEER_DIALER_INCOMING ? "incoming" : "outgoing",
                        address.host, address.port, connect_ms, peer_unchoke_ms(peer), transfer.bytes,
                        elapsed, elapsed ? transfer.bytes * 1000 / elapsed : 0, reason);
        if (!interrupted()) {
            char trace[176];
            peer_format_trace(peer, trace, sizeof trace);
            diagnostics_log("peer: trace host=%s port=%s %s", address.host, address.port, trace);
        }
#else
        (void)started;
#endif
        peer_close(peer);
        progress_connection(swarm->progress, -1);

        peer_dialer_release(swarm->dialer, candidate, productive);
        mutexLock(&swarm->lock);
        if (swarm->timings) {
            swarm->timings->pieces += transfer.pieces;
            swarm->timings->read_ms += transfer.read_ms;
            swarm->timings->gap_ms += transfer.gap_ms;
            swarm->timings->hash_ms += transfer.hash_ms;
            swarm->timings->prefetched_pieces += transfer.prefetched_pieces;
            swarm->timings->data_peers += transfer.bytes != 0;
        }
        --swarm->connected;
        condvarWakeAll(&swarm->work_available);
        mutexUnlock(&swarm->lock);
    }
    free(data);
}

static int download_swarm(DownloadOutput *output, const TorrentInfo *info,
                          TrackerPeers *peers, const unsigned char id[20], SwarmOptions options,
                          int listener, uint16_t port, uint64_t buffer_budget,
                          DownloadProgress *progress, uint64_t *downloaded, int *retry_peers)
{
    size_t worker_count = options.peer_limit;
    const uint64_t started_ms = monotonic_ms();
    size_t resumed_pieces = output_verified_pieces(output);
    size_t missing_pieces = info->piece_count - resumed_pieces;
    uint64_t resumed = output_verified_bytes(output);
    if (listener < 0 && !options.dht && peers->trackers == NULL
        && (!options.pex || peers->count == 0) && peers->count < worker_count) {
        worker_count = peers->count;
    }
    if (missing_pieces < worker_count) {
        worker_count = missing_pieces;
    }
    if (worker_count > 0) {
        size_t buffer_slots = PIECE_BUFFER_BUDGET / torrent_piece_length(info, 0);
        if (buffer_slots < worker_count) {
            worker_count = buffer_slots;
            progress_log(progress, 0, "Limited to %zu download peers by the 256 MiB piece buffer budget.\n",
                         worker_count);
        }
    }
#ifdef __SWITCH__
    diagnostics_log("swarm: piece_bytes=%" PRIu64 " worker_limit=%zu known_peers=%zu listen_port=%u pex=%d",
                    torrent_piece_length(info, 0), worker_count, peers->count, (unsigned)port, !!options.pex);
#endif
    const int webseed = options.webseed && webseed_available(info);
    Swarm swarm = {
        .output = output,
        .info = info,
        .progress = progress,
        .timings = options.timings,
        .variant = options.variant,
        .pause_after_verified = options.pause_after_verified,
        .pieces = calloc(info->piece_count, 1),
        .pending = missing_pieces,
        .completed = resumed_pieces,
        .downloaded = resumed,
        .resumed = resumed,
        .known = peers->count,
        .port = port,
        .peers = peers,
        .peer_id = id,
        .idle_limit = (uint64_t)options.idle_seconds * 1000,
        .webseed = webseed,
        .probe_webseed = webseed && retry_peers != NULL && worker_count != 0,
        .dialer = worker_count == 0 ? NULL
                  : peer_dialer_create(info, peers, id, worker_count, options.pex, listener, progress)
    };
    atomic_init(&swarm.last_activity, monotonic_ms());
    if (swarm.pieces == NULL || (worker_count != 0 && swarm.dialer == NULL)) {
        progress_log(progress, 0, "Could not initialize the piece scheduler.\n");
        peer_dialer_destroy(swarm.dialer);
        free(swarm.pieces);
        return 0;
    }
    for (size_t i = 0; i < info->piece_count; ++i) {
        if (output_has_piece(output, i)) {
            swarm.pieces[i] = VERIFIED;
        }
    }
    advance_first_pending(&swarm);
    mutexInit(&swarm.lock);
    mutexInit(&swarm.output_lock);
    condvarInit(&swarm.work_available);
    Worker *writer = NULL;
    const uint64_t piece_size = torrent_piece_length(info, 0);
    if (worker_count != 0 && piece_size <= buffer_budget / (worker_count + 1)) {
        if (piece_size <= WRITE_BATCH_BYTES / 2
            && buffer_budget - piece_size * worker_count >= 2 * WRITE_BATCH_BYTES) {
            swarm.write_buffer = malloc(WRITE_BATCH_BYTES);
            swarm.batch_spare = malloc(WRITE_BATCH_BYTES);
            if (swarm.write_buffer && swarm.batch_spare)
                swarm.batch_capacity = WRITE_BATCH_BYTES;
            else {
                free(swarm.write_buffer);
                free(swarm.batch_spare);
                swarm.write_buffer = NULL;
                swarm.batch_spare = NULL;
            }
        }
        if (!swarm.write_buffer)
            swarm.write_buffer = malloc((size_t)piece_size);
        if (swarm.write_buffer)
            writer = worker_start(write_pending_pieces, &swarm);
        swarm.async_write = writer != NULL;
    }
    Worker *discoverer = NULL;
    if (options.dht && worker_count != 0) {
        swarm.dht_running = 1;
        discoverer = worker_start(dht_worker, &swarm);
        if (discoverer == NULL) {
            swarm.dht_running = 0;
        }
    }
    Worker *refresher = NULL;
    if (peers->trackers != NULL && worker_count != 0) {
        swarm.tracker_running = 1;
        refresher = worker_start(tracker_worker, &swarm);
        if (refresher == NULL) {
            swarm.tracker_running = 0;
        }
    }
    Worker *workers[MAX_DOWNLOAD_PEERS - 1];
    size_t started = 0;
    for (size_t i = 1; i < worker_count; ++i) {
        Worker *thread = worker_start(download_worker, &swarm);
        if (thread != NULL) {
            workers[started++] = thread;
        }
    }
    if (worker_count != 0) {
        download_worker(&swarm);
    }
    for (size_t i = 0; i < started; ++i) {
        worker_join(workers[i]);
    }
    mutexLock(&swarm.lock);
    swarm.stop_discovery = 1;
    swarm.writer_done = 1;
    condvarWakeAll(&swarm.work_available);
    mutexUnlock(&swarm.lock);
    worker_join(writer);
    const int peer_timeout = peer_idle_ms(&swarm) >= swarm.idle_limit;
    free(swarm.write_buffer);
    free(swarm.batch_spare);
    worker_join(discoverer);
    worker_join(refresher);
    if (swarm.timings) {
        swarm.timings->write_ms += swarm.write_ms;
        swarm.timings->write_wait_ms += swarm.write_wait_ms;
        if (swarm.peak_connected > swarm.timings->peak_peers)
            swarm.timings->peak_peers = swarm.peak_connected;
    }

    int complete = swarm.completed == info->piece_count;
    const int probe = swarm.switching_to_webseed && !complete
                      && !swarm.write_failed && !interrupted();
    if (probe)
        peer_dialer_save_candidates(swarm.dialer, peers);
    peer_dialer_destroy(swarm.dialer);
#ifdef __SWITCH__
    diagnostics_log("swarm: tcp elapsed_ms=%" PRIu64 " verified_bytes=%" PRIu64
                    " output_ms=%" PRIu64 " write_wait_ms=%" PRIu64 " async_write=%d batch_bytes=%zu peak_connected=%zu incoming=%zu",
                    monotonic_ms() - started_ms, swarm.downloaded - swarm.resumed,
                    swarm.write_ms, swarm.write_wait_ms, swarm.async_write, swarm.batch_capacity,
                    swarm.peak_connected, swarm.incoming_connections);
#else
    (void)started_ms;
#endif

    if (!complete && !swarm.write_failed && !interrupted() && swarm.webseed) {
        for (size_t index = 0; index < info->piece_count; ++index) {
            swarm.pieces[index] = swarm.pieces[index] == VERIFIED;
        }
        // Try each web seed once before giving peer discovery its normal idle window.
        int result = webseed_download(info, output, swarm.pieces, &swarm.completed,
                                      &swarm.downloaded, probe ? 0 : options.idle_seconds, progress);
        complete = result > 0;
        swarm.write_failed = result < 0;
        if (probe && result == 0 && !interrupted())
            *retry_peers = 1;
    }
    *downloaded = swarm.downloaded;
    if (!complete && !swarm.write_failed && !interrupted() && (!retry_peers || !*retry_peers)) {
        const char *reason = swarm.webseed ? "Web seeds could not supply the remaining pieces"
                             : swarm.known == 0 ? "No peers found"
                             : peer_timeout ? "Timed out waiting for a verified piece"
                             : "Peers could not supply the remaining pieces";
        progress_log(progress, 0, "%s. Verified %zu/%zu pieces.",
                     reason, swarm.completed, info->piece_count);
    }
    free(swarm.pieces);
    return complete;
}

int swarm_download(DownloadOutput *output, const TorrentInfo *info,
                   TrackerPeers *peers, const unsigned char id[20], SwarmOptions options,
                   int listener, uint16_t port, uint64_t buffer_budget,
                   DownloadProgress *progress, uint64_t *downloaded)
{
    int retry_peers = 0;
    int complete = download_swarm(output, info, peers, id, options, listener, port, buffer_budget,
                                  progress, downloaded, &retry_peers);
    if (retry_peers && !interrupted()) {
        progress_discovered(progress, peers->count);
        progress_phase(progress, "Downloading");
        complete = download_swarm(output, info, peers, id, options, listener, port, buffer_budget,
                                  progress, downloaded, NULL);
    }
    return complete;
}
