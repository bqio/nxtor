#pragma once

#include "peer.h"
#include "progress.h"
#include "tracker.h"

typedef struct PeerDialer PeerDialer;
#define PEER_DIALER_INCOMING SIZE_MAX

PeerDialer *peer_dialer_create(const TorrentInfo *info, const TrackerPeers *peers,
                              const unsigned char id[20], size_t worker_count, int enable_pex, int listener,
                              DownloadProgress *progress);
Peer *peer_dialer_next(PeerDialer *dialer, size_t *candidate,
                       PeerAddress *address, uint64_t *connect_ms);
/* 0 if ignored, 1 if appended, 2 if a stale address was replaced. */
int peer_dialer_add(PeerDialer *dialer, const PeerAddress *address);
size_t peer_dialer_snapshot(PeerDialer *dialer, PeerAddress *addresses, size_t capacity);
void peer_dialer_save_candidates(PeerDialer *dialer, TrackerPeers *peers);
void peer_dialer_release(PeerDialer *dialer, size_t candidate, int productive);
void peer_dialer_stop(PeerDialer *dialer);
void peer_dialer_destroy(PeerDialer *dialer);
