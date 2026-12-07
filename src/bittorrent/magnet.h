#pragma once

#include "swarm.h"

typedef struct {
    TorrentInfo info;
    TrackerPeers peers;
    unsigned char id[20];
    unsigned char *bootstrap;
    unsigned char *metainfo;
} MagnetDownload;

int magnet_input(const char *input);
int magnet_info_hash(const char *uri, unsigned char hash[20]);
int magnet_cache_available(const char *uri);
int magnet_cached(const char *uri, MagnetDownload *result);
int magnet_resolve(const char *uri, SwarmOptions options, DownloadProgress *progress,
                   MagnetDownload *result);
void magnet_release(MagnetDownload *magnet);
