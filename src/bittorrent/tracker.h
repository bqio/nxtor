#pragma once

#include "peer_address.h"
#include "torrent.h"

enum { TRACKER_PEER_LIMIT = 128 };

typedef struct TrackerUrl TrackerUrl;

typedef struct {
    uint64_t downloaded;
    uint64_t left;
    uint16_t port;
} TrackerTransfer;

typedef struct {
    PeerAddress addresses[TRACKER_PEER_LIMIT];
    size_t count;
    TrackerUrl *trackers;
} TrackerPeers;

int tracker_discover(const TorrentInfo *info, const unsigned char id[20],
                      TrackerPeers *peers, TrackerTransfer transfer);
void tracker_refresh(const TorrentInfo *info, const unsigned char id[20],
                     TrackerPeers *peers, TrackerTransfer transfer,
                     PeerAddressSink sink, void *context);
void tracker_finish(const TorrentInfo *info, const unsigned char id[20],
                    TrackerPeers *peers, TrackerTransfer transfer, int complete);
