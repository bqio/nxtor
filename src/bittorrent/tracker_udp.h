#pragma once

#include "tracker.h"

typedef enum {
    TRACKER_UPDATE,
    TRACKER_COMPLETED,
    TRACKER_STARTED,
    TRACKER_STOPPED
} TrackerEvent;

enum { UDP_TRACKER_RESPONSE_CAPACITY = 8192, UDP_TRACKER_PEERS_OFFSET = 20 };

/* Returns the response length, or 0 on failure. */
size_t tracker_udp_announce(const unsigned char *url, size_t url_len,
                             const TorrentInfo *info, const unsigned char id[20],
                             TrackerEvent event, TrackerTransfer transfer, int *family,
                             unsigned char response[UDP_TRACKER_RESPONSE_CAPACITY]);
