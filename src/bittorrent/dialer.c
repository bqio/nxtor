#include "dialer.h"
#include "platform/interrupt.h"

#include "platform/runtime.h"
#include <inttypes.h>
#include <stdatomic.h>
#ifdef __SWITCH__
#include "diagnostics/diagnostics.hpp"
#endif
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { MIN_ATTEMPT_LIMIT = 8, IDLE_PEER_LIMIT_MS = 20000, CANDIDATE_LIMIT = 256 };

typedef struct {
    Worker *thread;
    const TorrentInfo *info;
    const unsigned char *id;
    const PeerAddress *address;
    size_t candidate;
    Peer *peer;
    const char *error;
    uint64_t started_at, connected_at;
    int enable_pex;
    int incoming_socket;
} PeerAttempt;

struct PeerDialer {
    Mutex attempts_lock;
    Mutex pool_lock;
    atomic_bool stopped;
    const TorrentInfo *info;
    const unsigned char *id;
    DownloadProgress *progress;
    size_t attempt_limit;
    size_t outgoing_limit;
    int listener;
    size_t next;
    size_t count;
    int enable_pex;
    PeerAddress addresses[CANDIDATE_LIMIT];
    PeerAddress connected[CANDIDATE_LIMIT];
    unsigned char failures[CANDIDATE_LIMIT];
    unsigned char attempted[CANDIDATE_LIMIT];
    unsigned char in_use[CANDIDATE_LIMIT];
    unsigned char opening[CANDIDATE_LIMIT];
    uint64_t retry_at[CANDIDATE_LIMIT];
    PeerAttempt attempts[];
};

static void dial(void *arg)
{
    PeerAttempt *attempt = arg;
    attempt->started_at = monotonic_ms();
    if (attempt->candidate == PEER_DIALER_INCOMING) {
        attempt->error = peer_open_incoming(attempt->incoming_socket, attempt->info, attempt->id,
                                            attempt->enable_pex, &attempt->peer);
    } else {
        attempt->error = peer_open(attempt->info, attempt->address->host, attempt->address->port,
                                   attempt->id, attempt->enable_pex, &attempt->peer);
    }
    attempt->connected_at = monotonic_ms();
}

PeerDialer *peer_dialer_create(const TorrentInfo *info, const TrackerPeers *peers,
                              const unsigned char id[20], size_t worker_count, int enable_pex, int listener,
                              DownloadProgress *progress)
{
    size_t limit = worker_count > MIN_ATTEMPT_LIMIT ? worker_count : MIN_ATTEMPT_LIMIT;
    size_t attempts = limit + (listener >= 0);
    PeerDialer *dialer = calloc(1, sizeof *dialer + attempts * sizeof *dialer->attempts);
    if (dialer != NULL) {
        atomic_init(&dialer->stopped, false);
        mutexInit(&dialer->attempts_lock);
        mutexInit(&dialer->pool_lock);
        dialer->info = info;
        dialer->count = peers->count;
        memcpy(dialer->addresses, peers->addresses, peers->count * sizeof *peers->addresses);
        dialer->enable_pex = enable_pex;
        dialer->id = id;
        dialer->progress = progress;
        dialer->attempt_limit = attempts;
        dialer->outgoing_limit = limit;
        dialer->listener = listener;
    }
    return dialer;
}

static void retry_later(PeerDialer *dialer, size_t candidate, int productive)
{
    unsigned failures = productive ? 0 : dialer->failures[candidate];
    const unsigned delay = productive ? 1000 : (3000u << failures);
    dialer->retry_at[candidate] = monotonic_ms() + delay;
    dialer->failures[candidate] = (unsigned char)(productive || failures == 6 ? failures : failures + 1);
}

static int start_attempt(PeerDialer *dialer, PeerAttempt *attempt, size_t candidate, int socket)
{
    *attempt = (PeerAttempt){
        .info = dialer->info,
        .id = dialer->id,
        .address = candidate == PEER_DIALER_INCOMING ? NULL : &dialer->addresses[candidate],
        .candidate = candidate,
        .enable_pex = dialer->enable_pex,
        .incoming_socket = socket
    };
    attempt->thread = worker_start(dial, attempt);
    return attempt->thread != NULL;
}

static void refill_attempts(PeerDialer *dialer)
{
    if (dialer->listener >= 0) {
        PeerAttempt *incoming = &dialer->attempts[dialer->outgoing_limit];
        if (incoming->thread == NULL) {
            int socket = accept(dialer->listener, NULL, NULL);
            if (socket >= 0 && !start_attempt(dialer, incoming, PEER_DIALER_INCOMING, socket))
                close(socket);
        }
    }

    mutexLock(&dialer->pool_lock);
    const uint64_t now = monotonic_ms();
    size_t slot = 0;
    for (int retry = 0; retry <= 1; ++retry) {
        for (size_t checked = 0; checked < dialer->count; ++checked) {
            while (slot < dialer->outgoing_limit && dialer->attempts[slot].thread != NULL)
                ++slot;
            if (slot == dialer->outgoing_limit)
                break;
            const size_t candidate = dialer->next;
            dialer->next = (candidate + 1) % dialer->count;
            if (dialer->attempted[candidate] != retry || dialer->in_use[candidate]
                || dialer->opening[candidate] || dialer->retry_at[candidate] > now)
                continue;
            if (start_attempt(dialer, &dialer->attempts[slot], candidate, -1)) {
                dialer->attempted[candidate] = 1;
                dialer->opening[candidate] = 1;
                ++slot;
            } else {
                progress_log(dialer->progress, 1, "Could not start a peer connection worker.\n");
                break;
            }
        }
    }
    mutexUnlock(&dialer->pool_lock);
}

static Peer *next_connection(PeerDialer *dialer, size_t *candidate, uint64_t *connect_ms)
{
    uint64_t deadline = monotonic_ms() + 250;
    while (!interrupted() && !atomic_load(&dialer->stopped) && monotonic_ms() < deadline) {
        refill_attempts(dialer);
        PeerAttempt *attempt = NULL;
        size_t active = 0;
        for (size_t i = dialer->attempt_limit; i > 0; --i) {
            PeerAttempt *candidate_attempt = &dialer->attempts[i - 1];
            if (candidate_attempt->thread != NULL) {
                ++active;
                if (worker_done(candidate_attempt->thread)) {
                    attempt = candidate_attempt;
                    break;
                }
            }
        }
        if (active == 0)
            return NULL;
        if (attempt == NULL) {
            sleep_ms(10);
            continue;
        }
        worker_join(attempt->thread);
        attempt->thread = NULL;
        *connect_ms = attempt->connected_at - attempt->started_at;

        if (attempt->candidate == PEER_DIALER_INCOMING) {
            Peer *peer = attempt->peer;
            attempt->peer = NULL;
            if (peer != NULL && monotonic_ms() - attempt->connected_at < IDLE_PEER_LIMIT_MS) {
                *candidate = PEER_DIALER_INCOMING;
                return peer;
            }
            peer_close(peer);
            continue;
        }

        const char *error = attempt->error;
        if (attempt->peer != NULL) {
            Peer *peer = attempt->peer;
            attempt->peer = NULL;
            if (monotonic_ms() - attempt->connected_at >= IDLE_PEER_LIMIT_MS) {
                peer_close(peer);
                error = "connection expired before it could be used";
            } else {
                *candidate = attempt->candidate;
                PeerAddress connected = {0};
                peer_remote_address(peer, &connected);
                mutexLock(&dialer->pool_lock);
                dialer->opening[*candidate] = 0;
                dialer->in_use[*candidate] = 1;
                dialer->connected[*candidate] = connected;
                mutexUnlock(&dialer->pool_lock);
                return peer;
            }
        }
        const PeerAddress *address = attempt->address;
        if (!interrupted()) {
#ifdef __SWITCH__
            diagnostics_log("peer: dial failed host=%s port=%s connect_ms=%" PRIu64 " reason=%s",
                            address->host, address->port, *connect_ms, error);
#endif
            progress_log(dialer->progress, 1, "Could not open peer session (%s, port %s): %s\n",
                         address->host, address->port, error);
        }
        mutexLock(&dialer->pool_lock);
        dialer->opening[attempt->candidate] = 0;
        retry_later(dialer, attempt->candidate, 0);
        mutexUnlock(&dialer->pool_lock);
    }
    return NULL;
}

Peer *peer_dialer_next(PeerDialer *dialer, size_t *candidate,
                       PeerAddress *address, uint64_t *connect_ms)
{
    mutexLock(&dialer->attempts_lock);
    Peer *peer = next_connection(dialer, candidate, connect_ms);
    if (peer != NULL) {
        if (*candidate == PEER_DIALER_INCOMING) {
            *address = (PeerAddress){0};
            peer_remote_address(peer, address);
        } else {
            *address = dialer->addresses[*candidate];
        }
    }
    mutexUnlock(&dialer->attempts_lock);
    return peer;
}

int peer_dialer_add(PeerDialer *dialer, const PeerAddress *address)
{
    mutexLock(&dialer->pool_lock);
    size_t stale = CANDIDATE_LIMIT;
    for (size_t i = 0; i < dialer->count; ++i) {
        if (peer_address_equal(&dialer->addresses[i], address)) {
            mutexUnlock(&dialer->pool_lock);
            return 0;
        }
        if (!dialer->in_use[i] && !dialer->opening[i] && dialer->failures[i] >= 2
            && (stale == CANDIDATE_LIMIT || dialer->failures[i] > dialer->failures[stale])) {
            stale = i;
        }
    }
    int added = 0;
    if (dialer->count < CANDIDATE_LIMIT) {
        dialer->addresses[dialer->count++] = *address;
        added = 1;
    } else if (stale != CANDIDATE_LIMIT) {
        dialer->addresses[stale] = *address;
        dialer->failures[stale] = 0;
        dialer->attempted[stale] = 0;
        dialer->retry_at[stale] = 0;
        added = 2;
    }
    mutexUnlock(&dialer->pool_lock);
    return added;
}

size_t peer_dialer_snapshot(PeerDialer *dialer, PeerAddress *addresses, size_t capacity)
{
    mutexLock(&dialer->pool_lock);
    size_t count = 0;
    for (size_t i = 0; i < dialer->count && count < capacity; ++i) {
        if (dialer->in_use[i] && dialer->connected[i].host[0] != '\0') {
            addresses[count++] = dialer->connected[i];
        }
    }
    mutexUnlock(&dialer->pool_lock);
    return count;
}

void peer_dialer_save_candidates(PeerDialer *dialer, TrackerPeers *peers)
{
    mutexLock(&dialer->pool_lock);
    peers->count = dialer->count < TRACKER_PEER_LIMIT ? dialer->count : TRACKER_PEER_LIMIT;
    memcpy(peers->addresses, dialer->addresses, peers->count * sizeof *peers->addresses);
    mutexUnlock(&dialer->pool_lock);
}

void peer_dialer_release(PeerDialer *dialer, size_t candidate, int productive)
{
    // An accepted connection's source port is not a reconnect or PEX address.
    if (candidate == PEER_DIALER_INCOMING)
        return;
    mutexLock(&dialer->pool_lock);
    dialer->in_use[candidate] = 0;
    retry_later(dialer, candidate, productive);
    mutexUnlock(&dialer->pool_lock);
}

void peer_dialer_stop(PeerDialer *dialer)
{
    atomic_store(&dialer->stopped, true);
}

void peer_dialer_destroy(PeerDialer *dialer)
{
    if (dialer == NULL) {
        return;
    }
    for (size_t i = 0; i < dialer->attempt_limit; ++i) {
        PeerAttempt *attempt = &dialer->attempts[i];
        if (attempt->thread != NULL) {
            worker_join(attempt->thread);
            peer_close(attempt->peer);
        }
    }
    free(dialer);
}
