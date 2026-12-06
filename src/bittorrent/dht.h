#pragma once

#include "peer_address.h"
#include "torrent.h"

void dht_find_peers(const TorrentInfo *info, PeerAddressSink sink,
                    int (*cancelled)(void *), void *context);
