#include "tracker.h"
#include "tracker_udp.h"
#include "bencode.h"
#include "platform/interrupt.h"

#include "http.h"
#include "platform/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

enum { RESPONSE_LIMIT = 1024 * 1024 };

struct TrackerUrl {
    const unsigned char *url;
    size_t len;
    uint64_t next_announce;
    uint16_t attempted_port;
    unsigned failures;
    int started;
    TrackerUrl *next;
};

static void escape_id(const unsigned char input[20], char escaped[61])
{
    const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < 20; ++i) {
        escaped[3 * i] = '%';
        escaped[3 * i + 1] = hex[input[i] >> 4];
        escaped[3 * i + 2] = hex[input[i] & 15];
    }
    escaped[60] = '\0';
}

static unsigned char *http_announce(const unsigned char *url, size_t url_len,
                                    const TorrentInfo *info, const unsigned char id[20],
                                    TrackerEvent event, TrackerTransfer transfer, size_t *len)
{
    HttpUrl parts;
    if (!http_parse_url(url, url_len, &parts)) {
        return NULL;
    }
    char hash[61], peer_id[61], target[HTTP_URL_LIMIT + 256];
    escape_id(info->info_hash, hash);
    escape_id(id, peer_id);
    const char *event_arg = event == TRACKER_STARTED ? "&event=started"
                            : event == TRACKER_COMPLETED ? "&event=completed"
                            : event == TRACKER_STOPPED ? "&event=stopped" : "";
    int want_peers = event == TRACKER_STARTED || event == TRACKER_UPDATE;
    int count = snprintf(target, sizeof target,
                         "%s%s%s%cinfo_hash=%s&peer_id=%s&port=%u&compact=1"
                         "&uploaded=0&downloaded=%llu&left=%llu&numwant=%u%s",
                         parts.origin, parts.path, parts.query, parts.query[0] ? '&' : '?', hash, peer_id,
                         transfer.port ? (unsigned)transfer.port : 1u,
                         (unsigned long long)transfer.downloaded, (unsigned long long)transfer.left,
                         want_peers ? 80u : 0u, event_arg);
    if (count < 0 || (size_t)count >= sizeof target) {
        return NULL;
    }
    long timeout = event == TRACKER_STOPPED && interrupted() ? 1500 : 4000;
    HttpRequest *request = http_get(target, NULL, timeout, want_peers || !interrupted());
    unsigned char *body = NULL;
    if (request != NULL && http_status(request) == 200) {
        body = malloc(RESPONSE_LIMIT + 1);
        *len = 0;
        uint64_t deadline = monotonic_ms() + 8000;
        while (body != NULL) {
            ssize_t received = http_read(request, body + *len, RESPONSE_LIMIT + 1 - *len);
            if (received < 0 || *len + (size_t)received > RESPONSE_LIMIT
                || monotonic_ms() >= deadline || (want_peers && interrupted())) {
                free(body);
                body = NULL;
            } else if (received == 0) {
                break;
            } else {
                *len += (size_t)received;
            }
        }
    }
    http_close(request);
    return body;
}

static void add_peer(TrackerPeers *peers, const char *host, unsigned port)
{
    if (peers->count == TRACKER_PEER_LIMIT || port == 0 || port > 65535) {
        return;
    }
    char service[6];
    snprintf(service, sizeof service, "%u", port);
    for (size_t i = 0; i < peers->count; ++i) {
        if (strcmp(peers->addresses[i].host, host) == 0
            && strcmp(peers->addresses[i].port, service) == 0) {
            return;
        }
    }
    PeerAddress *address = &peers->addresses[peers->count++];
    strcpy(address->host, host);
    strcpy(address->port, service);
}

static void add_compact_peer(void *context, const PeerAddress *address)
{
    add_peer(context, address->host, (unsigned)strtoul(address->port, NULL, 10));
}

static void dictionary_peers(const unsigned char *list, size_t len, TrackerPeers *peers)
{
    for (size_t pos = 1; pos < len - 1 && peers->count < TRACKER_PEER_LIMIT;) {
        const unsigned char *entry = list + pos, *field, *ip;
        size_t entry_len, field_len, ip_len, consumed;
        if (!bencode_skip(entry, len - pos, &entry_len)) {
            return;
        }
        pos += entry_len;
        int64_t port;
        if (!bencode_dict_get(entry, entry_len, "ip", &field, &field_len)
            || !bencode_read_string(field, field_len, &ip, &ip_len, &consumed)
            || ip_len == 0 || ip_len >= sizeof peers->addresses[0].host
            || !bencode_dict_get(entry, entry_len, "port", &field, &field_len)
            || !bencode_read_int(field, field_len, &port, &consumed)
            || port < 1 || port > 65535) {
            continue;
        }
        char host[sizeof peers->addresses[0].host];
        memcpy(host, ip, ip_len);
        host[ip_len] = '\0';
        if (strspn(host, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:%_")
            == ip_len) {
            add_peer(peers, host, (unsigned)port);
        }
    }
}

static int read_response(const unsigned char *body, size_t len, TrackerPeers *peers,
                          uint32_t *interval)
{
    const unsigned char *field, *data;
    size_t field_len, data_len, consumed;
    if (len == 0 || body[0] != 'd' || !bencode_skip(body, len, &consumed) || consumed != len
        || bencode_dict_get(body, len, "failure reason", &field, &field_len)) {
        return 0;
    }
    if (bencode_dict_get(body, len, "peers", &field, &field_len)) {
        if (field[0] == 'l') {
            dictionary_peers(field, field_len, peers);
        } else if (bencode_read_string(field, field_len, &data, &data_len, &consumed)) {
            peer_addresses_decode(data, data_len, 6, add_compact_peer, peers);
        }
    }
    if (bencode_dict_get(body, len, "peers6", &field, &field_len)
        && bencode_read_string(field, field_len, &data, &data_len, &consumed)) {
        peer_addresses_decode(data, data_len, 18, add_compact_peer, peers);
    }
    int64_t seconds;
    if (bencode_dict_get(body, len, "interval", &field, &field_len)
        && bencode_read_int(field, field_len, &seconds, &consumed) && seconds > 0) {
        *interval = seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
    }
    if (bencode_dict_get(body, len, "min interval", &field, &field_len)
        && bencode_read_int(field, field_len, &seconds, &consumed) && seconds > *interval) {
        *interval = seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
    }
    return 1;
}

static int request_tracker(const unsigned char *url, size_t url_len, const TorrentInfo *info,
                           const unsigned char id[20], TrackerEvent event, TrackerTransfer transfer,
                           TrackerPeers *peers, uint32_t *interval)
{
    if (url_len >= 6 && strncasecmp((const char *)url, "udp://", 6) == 0) {
        unsigned char response[UDP_TRACKER_RESPONSE_CAPACITY];
        int family;
        size_t len = tracker_udp_announce(url, url_len, info, id, event, transfer,
                                         &family, response);
        if (len != 0 && peers != NULL) {
            uint32_t seconds = (uint32_t)response[8] << 24 | (uint32_t)response[9] << 16
                               | (uint32_t)response[10] << 8 | response[11];
            if (seconds > 0) {
                *interval = seconds;
            }
            peer_addresses_decode(response + UDP_TRACKER_PEERS_OFFSET,
                                   len - UDP_TRACKER_PEERS_OFFSET, family == AF_INET6 ? 18 : 6,
                                   add_compact_peer, peers);
        }
        return len != 0;
    }

    size_t len;
    unsigned char *body = http_announce(url, url_len, info, id, event, transfer, &len);
    int success = body != NULL && (peers == NULL || read_response(body, len, peers, interval));
    free(body);
    return success;
}

static int announce_tracker(TrackerUrl *entry, const TorrentInfo *info,
                            const unsigned char id[20], TrackerPeers *peers,
                            TrackerTransfer transfer)
{
    uint32_t interval = 300;
    TrackerEvent event = entry->started ? TRACKER_UPDATE : TRACKER_STARTED;
    entry->attempted_port = transfer.port;
    if (request_tracker(entry->url, entry->len, info, id, event, transfer, peers, &interval)) {
        entry->started = 1;
        entry->failures = 0;
        entry->next_announce = monotonic_ms() + (uint64_t)interval * 1000;
        return 1;
    }
    entry->next_announce = monotonic_ms() + (2000u << entry->failures);
    if (entry->failures < 5) {
        ++entry->failures;
    }
    return 0;
}

static int discover_url(const unsigned char *url, size_t url_len, const TorrentInfo *info,
                        const unsigned char id[20], TrackerPeers *peers,
                        TrackerTransfer transfer)
{
    if (interrupted() || !((url_len >= 6 && strncasecmp((const char *)url, "udp://", 6) == 0)
                          || (url_len >= 7 && strncasecmp((const char *)url, "http://", 7) == 0)
                          || (url_len >= 8 && strncasecmp((const char *)url, "https://", 8) == 0))) {
        return 0;
    }
    TrackerUrl **tail = &peers->trackers;
    while (*tail != NULL) {
        if ((*tail)->len == url_len && memcmp((*tail)->url, url, url_len) == 0) {
            return (*tail)->started;
        }
        tail = &(*tail)->next;
    }
    TrackerUrl *entry = calloc(1, sizeof *entry);
    if (entry == NULL) {
        return 0;
    }
    entry->url = url;
    entry->len = url_len;
    *tail = entry;
    return announce_tracker(entry, info, id, peers, transfer);
}

int tracker_discover(const TorrentInfo *info, const unsigned char id[20], TrackerPeers *peers,
                      TrackerTransfer transfer)
{
    const unsigned char *list, *url;
    size_t len, url_len, consumed;
    if (bencode_dict_get(info->metainfo, info->metainfo_len, "announce-list", &list, &len)
        && list[0] == 'l') {
        for (size_t pos = 1; pos < len - 1 && peers->count < TRACKER_PEER_LIMIT;) {
            const unsigned char *tier = list + pos;
            size_t tier_len;
            if (!bencode_skip(tier, len - pos, &tier_len)) {
                break;
            }
            pos += tier_len;
            if (tier[0] != 'l') {
                continue;
            }
            for (size_t item = 1; item < tier_len - 1 && peers->count < TRACKER_PEER_LIMIT;) {
                if (!bencode_read_string(tier + item, tier_len - item,
                                         &url, &url_len, &consumed)) {
                    break;
                }
                if (discover_url(url, url_len, info, id, peers, transfer) && info->private_torrent) {
                    return peers->count != 0;
                }
                item += consumed;
            }
        }
    }
    if (peers->count == 0
        && bencode_dict_get(info->metainfo, info->metainfo_len, "announce", &list, &len)
        && bencode_read_string(list, len, &url, &url_len, &consumed)) {
        discover_url(url, url_len, info, id, peers, transfer);
    }
    return peers->count != 0;
}

void tracker_refresh(const TorrentInfo *info, const unsigned char id[20], TrackerPeers *peers,
                     TrackerTransfer transfer, PeerAddressSink sink, void *context)
{
    TrackerUrl *private_active = NULL;
    if (info->private_torrent) {
        for (TrackerUrl *entry = peers->trackers; entry != NULL; entry = entry->next) {
            if (entry->started) {
                private_active = entry;
                break;
            }
        }
    }
    for (TrackerUrl *entry = peers->trackers; entry != NULL && !interrupted(); entry = entry->next) {
        if ((private_active != NULL && entry != private_active)
            || (entry->attempted_port == transfer.port && monotonic_ms() < entry->next_announce)) {
            continue;
        }
        TrackerPeers batch = {0};
        int responded = announce_tracker(entry, info, id, &batch, transfer);
        for (size_t i = 0; i < batch.count; ++i) {
            sink(context, &batch.addresses[i]);
        }
        if (info->private_torrent && responded) {
            break;
        }
    }
}

void tracker_finish(const TorrentInfo *info, const unsigned char id[20],
                    TrackerPeers *peers, TrackerTransfer transfer, int complete)
{
    uint64_t deadline = interrupted() ? monotonic_ms() + 2500 : 0;
    while (peers->trackers != NULL) {
        TrackerUrl *entry = peers->trackers;
        if (entry->started && (deadline == 0 || monotonic_ms() < deadline)) {
            if (complete) {
                request_tracker(entry->url, entry->len, info, id, TRACKER_COMPLETED, transfer, NULL, NULL);
            }
            request_tracker(entry->url, entry->len, info, id, TRACKER_STOPPED, transfer, NULL, NULL);
        }
        peers->trackers = entry->next;
        free(entry);
    }
}
