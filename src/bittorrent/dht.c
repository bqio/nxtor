#include "dht.h"
#include "bencode.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include "network.h"
#include "platform/runtime.h"
#include <stdio.h>
#include <string.h>

enum { NODE_LIMIT = 256, QUERY_LIMIT = 64, PARALLEL_QUERIES = 6, REPLY_LIMIT = 4096 };
enum { UNQUERIED, IN_FLIGHT, FINISHED };

typedef struct {
    struct sockaddr_in address;
    unsigned char id[20];
    unsigned char transaction[4];
    int knows_id;
    int state;
    uint64_t sent_at;
} DhtNode;

typedef struct {
    const TorrentInfo *info;
    PeerAddressSink sink;
    int (*cancelled)(void *);
    void *context;
    unsigned char id[20];
    DhtNode nodes[NODE_LIMIT];
    size_t count;
} DhtLookup;

static int closer(const unsigned char *a, const unsigned char *b,
                   const unsigned char *target)
{
    for (size_t i = 0; i < 20; ++i) {
        unsigned x = a[i] ^ target[i], y = b[i] ^ target[i];
        if (x != y) {
            return x < y;
        }
    }
    return 0;
}

static int same_node(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void add_node(DhtLookup *lookup, const struct sockaddr_in *address,
                     const unsigned char *id)
{
    unsigned first = ntohl(address->sin_addr.s_addr) >> 24;
    if (address->sin_port == 0 || first == 0 || first >= 224) {
        return;
    }
    DhtNode *farthest = NULL;
    for (size_t i = 0; i < lookup->count; ++i) {
        DhtNode *node = &lookup->nodes[i];
        if (same_node(&node->address, address)) {
            if (id != NULL && !node->knows_id) {
                memcpy(node->id, id, 20);
                node->knows_id = 1;
            }
            return;
        }
        if (node->state == UNQUERIED && node->knows_id
            && (farthest == NULL || closer(farthest->id, node->id, lookup->info->info_hash))) {
            farthest = node;
        }
    }
    DhtNode *node;
    if (lookup->count < NODE_LIMIT) {
        node = &lookup->nodes[lookup->count++];
    } else if (id != NULL && farthest != NULL && closer(id, farthest->id, lookup->info->info_hash)) {
        node = farthest;
    } else {
        return;
    }
    *node = (DhtNode){.address = *address, .knows_id = id != NULL};
    if (id != NULL) {
        memcpy(node->id, id, 20);
    }
}

static void bootstrap_host(DhtLookup *lookup, const char *host, unsigned port)
{
    char service[6];
    snprintf(service, sizeof service, "%u", port);
    struct addrinfo hints = {0}, *addresses;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = AI_NUMERICSERV;
    if (lookup->cancelled(lookup->context) || getaddrinfo(host, service, &hints, &addresses) != 0) {
        return;
    }
    for (const struct addrinfo *addr = addresses; addr != NULL; addr = addr->ai_next) {
        if (addr->ai_addrlen == sizeof(struct sockaddr_in)) {
            add_node(lookup, (const struct sockaddr_in *)addr->ai_addr, NULL);
        }
    }
    freeaddrinfo(addresses);
}

static void bootstrap(DhtLookup *lookup)
{
    const TorrentInfo *info = lookup->info;
    const unsigned char *list;
    size_t len;
    if (bencode_dict_get(info->metainfo, info->metainfo_len, "nodes", &list, &len)
        && list[0] == 'l') {
        for (size_t pos = 1; pos < len - 1 && lookup->count < PARALLEL_QUERIES;) {
            size_t entry_len, host_len, used, consumed;
            const unsigned char *entry = list + pos, *name;
            if (!bencode_skip(entry, len - pos, &entry_len)) {
                break;
            }
            pos += entry_len;
            int64_t port;
            if (entry[0] != 'l' || entry_len < 3
                || !bencode_read_string(entry + 1, entry_len - 1, &name, &host_len, &used)
                || host_len == 0 || host_len >= 256 || memchr(name, 0, host_len) != NULL
                || !bencode_read_int(entry + 1 + used, entry_len - 1 - used, &port, &consumed)
                || port < 1 || port > 65535 || 1 + used + consumed != entry_len - 1) {
                continue;
            }
            char host[256];
            memcpy(host, name, host_len);
            host[host_len] = '\0';
            bootstrap_host(lookup, host, (unsigned)port);
        }
    }
    if (lookup->count == 0) {
        bootstrap_host(lookup, "dht.libtorrent.org", 25401);
        bootstrap_host(lookup, "router.bittorrent.com", 6881);
        bootstrap_host(lookup, "dht.transmissionbt.com", 6881);
    }
}

static DhtNode *next_node(DhtLookup *lookup)
{
    DhtNode *best = NULL;
    for (size_t i = 0; i < lookup->count; ++i) {
        DhtNode *node = &lookup->nodes[i];
        if (node->state != UNQUERIED) {
            continue;
        }
        if (!node->knows_id) {
            return node;
        }
        if (best == NULL || closer(node->id, best->id, lookup->info->info_hash)) {
            best = node;
        }
    }
    return best;
}

static int send_query(int socket, const DhtLookup *lookup, DhtNode *node)
{
    randomGet(node->transaction, sizeof node->transaction);
    char packet[] = "d1:ad2:id20:....................9:info_hash20:...................."
                    "e1:q9:get_peers2:roi1e1:t4:....1:y1:qe";
    memcpy(packet + sizeof "d1:ad2:id20:" - 1, lookup->id, 20);
    const size_t hash_offset = sizeof "d1:ad2:id20:....................9:info_hash20:" - 1;
    const size_t transaction_offset = sizeof "d1:ad2:id20:....................9:info_hash20:"
                                             "....................e1:q9:get_peers2:roi1e1:t4:" - 1;
    memcpy(packet + hash_offset, lookup->info->info_hash, 20);
    memcpy(packet + transaction_offset, node->transaction, sizeof node->transaction);
    int len = sizeof packet - 1;
    return sendto(socket, packet, len, 0, (const struct sockaddr *)&node->address,
                  sizeof node->address) == len;
}

static int get_string(const unsigned char *dict, size_t len, const char *key,
                      const unsigned char **data, size_t *data_len)
{
    const unsigned char *entry;
    size_t entry_len, used;
    return bencode_network_get(dict, len, key, &entry, &entry_len)
           && bencode_read_string(entry, entry_len, data, data_len, &used);
}

static void read_values(const unsigned char *list, size_t len, DhtLookup *lookup)
{
    if (len < 2 || list[0] != 'l') {
        return;
    }
    for (size_t pos = 1; pos < len - 1;) {
        const unsigned char *part;
        size_t width, used;
        if (!bencode_read_string(list + pos, len - pos, &part, &width, &used)) {
            break;
        }
        PeerAddress address;
        if (peer_address_decode(part, width, &address)) {
            lookup->sink(lookup->context, &address);
        }
        pos += used;
    }
}

static void read_reply(DhtLookup *lookup, const unsigned char *buf, size_t len,
                        const struct sockaddr_in *sender)
{
    const unsigned char *transaction, *type, *dict, *field;
    size_t tx_len, type_len, dict_len, field_len;
    if (!bencode_network_dict(buf, len)
        || !get_string(buf, len, "t", &transaction, &tx_len) || tx_len != 4
        || !get_string(buf, len, "y", &type, &type_len) || type_len != 1
        || (*type != 'r' && *type != 'e')) {
        return;
    }

    for (size_t i = 0; i < lookup->count; ++i) {
        DhtNode *node = &lookup->nodes[i];
        if (node->state != IN_FLIGHT || !same_node(&node->address, sender)
            || memcmp(transaction, node->transaction, tx_len) != 0) {
            continue;
        }
        node->state = FINISHED;
        if (*type == 'e' || !bencode_network_get(buf, len, "r", &dict, &dict_len)
            || !get_string(dict, dict_len, "id", &field, &field_len) || field_len != 20) {
            return;
        }
        if (bencode_network_get(dict, dict_len, "values", &field, &field_len)) {
            read_values(field, field_len, lookup);
        }
        if (get_string(dict, dict_len, "nodes", &field, &field_len) && field_len % 26 == 0) {
            for (size_t pos = 0; pos < field_len; pos += 26) {
                struct sockaddr_in address = {.sin_family = AF_INET};
#ifdef __SWITCH__
                address.sin_len = sizeof address;
#endif
                memcpy(&address.sin_addr, field + pos + 20, 4);
                memcpy(&address.sin_port, field + pos + 24, 2);
                add_node(lookup, &address, field + pos);
            }
        }
        return;
    }
}

static void search_dht(int socket, DhtLookup *lookup)
{
    uint64_t deadline = monotonic_ms() + 8000;
    size_t sent = 0;
    while (monotonic_ms() < deadline && !lookup->cancelled(lookup->context)) {
        size_t in_flight = 0;
        uint64_t now = monotonic_ms();
        for (size_t i = 0; i < lookup->count; ++i) {
            DhtNode *node = &lookup->nodes[i];
            if (node->state == IN_FLIGHT && now - node->sent_at >= 1500) {
                node->state = FINISHED;
            }
            in_flight += node->state == IN_FLIGHT;
        }
        while (in_flight < PARALLEL_QUERIES && sent < QUERY_LIMIT) {
            DhtNode *node = next_node(lookup);
            if (node == NULL) {
                break;
            }
            ++sent;
            if (send_query(socket, lookup, node)) {
                node->state = IN_FLIGHT;
                node->sent_at = monotonic_ms();
                ++in_flight;
            } else {
                node->state = FINISHED;
            }
        }
        if (in_flight == 0) {
            break;
        }
        int readable = socket_wait(socket, POLLIN, 150);
        if (readable == (-1)) {
            break;
        }
        if (readable > 0) {
            unsigned char response[REPLY_LIMIT];
            struct sockaddr_in source;
            socklen_t source_len = sizeof source;
            int len = recvfrom(socket, (char *)response, sizeof response, 0,
                               (struct sockaddr *)&source, &source_len);
            if (len > 0 && source_len == sizeof source && source.sin_family == AF_INET) {
                read_reply(lookup, response, (size_t)len, &source);
            }
        }
    }
}

void dht_find_peers(const TorrentInfo *info, PeerAddressSink sink,
                    int (*cancelled)(void *), void *context)
{
    DhtLookup lookup = {.info = info, .sink = sink, .cancelled = cancelled, .context = context};
    if (info->private_torrent || cancelled(context)) {
        return;
    }
    randomGet(lookup.id, sizeof lookup.id);
    int udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp != (-1)) {
        bootstrap(&lookup);
        search_dht(udp, &lookup);
        close(udp);
    }
}
