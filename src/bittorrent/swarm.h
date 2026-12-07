#pragma once

#include "output.h"
#include "progress.h"
#include "tracker.h"

enum { DEFAULT_DOWNLOAD_PEERS = 8, MAX_DOWNLOAD_PEERS = 32, DEFAULT_IDLE_SECONDS = 120 };

typedef struct {
    size_t peer_limit;
    int dht;
    int pex;
    int webseed;
    unsigned idle_seconds;
    DownloadTimings *timings;
    DownloadVariant variant;
    uint64_t pause_after_verified;
} SwarmOptions;

int swarm_download(DownloadOutput *output, const TorrentInfo *info,
                   TrackerPeers *peers, const unsigned char id[20], SwarmOptions options,
                   int listener, uint16_t port, uint64_t buffer_budget,
                   DownloadProgress *progress, uint64_t *downloaded);
