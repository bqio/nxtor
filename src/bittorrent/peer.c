#include "peer.h"
#include "bencode.h"
#include "platform/interrupt.h"
#include "network.h"
#include "pex.h"
#include "platform/runtime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    BLOCK_SIZE = 16 * 1024,
    METADATA_REQUEST_WINDOW = 8,
    DEFAULT_REQUEST_WINDOW = 16,
    MAX_REQUEST_WINDOW = 64,
    REQUEST_SIZE = 17,
    CHOKE = 0,
    UNCHOKE = 1,
    INTERESTED = 2,
    HAVE = 4,
    BITFIELD = 5,
    REQUEST = 6,
    PIECE = 7,
    EXTENDED = 20,
    LOCAL_PEX_ID = 1,
    LOCAL_METADATA_ID = 1,
    TRACE_EVENTS = 8
};

enum {
    BLOCK_REQUESTED = 1,
    BLOCK_PENDING = 2,
    BLOCK_RECEIVED = 4
};

static const char read_timeout[] = "timed out";

typedef struct {
    int (*check)(void *);
    void *context;
} PeerCancel;

static int cancelled(const PeerCancel *cancel)
{
    return interrupted() || (cancel != NULL && cancel->check(cancel->context));
}

struct Peer {
    int socket;
    size_t piece_count;
    size_t bitfield_len;
    int choked;
    int availability_known;
    int extensions;
    int pex_enabled;
    int remote_pex_id;
    uint32_t request_window;
    uint32_t prefetched_index, prefetched_blocks;
    uint64_t next_pex_check;
    uint64_t session_started;
    int64_t unchoke_ms;
    PeerAddress remote;
    PexSource pex_source;
    PexContacts advertised;
    PeerAddressSink on_address;
    PeerAddressSnapshot snapshot;
    void *exchange_context;
    void (*on_block)(void *, size_t);
    void *progress_context;
    struct { char direction; int type; uint32_t detail; } trace[TRACE_EVENTS];
    size_t trace_next, trace_count;
    uint64_t requested_blocks;
    uint64_t received_blocks;
    unsigned char pieces[];
};

static void trace_frame(Peer *peer, char direction, int type, uint32_t detail)
{
    peer->trace[peer->trace_next].direction = direction;
    peer->trace[peer->trace_next].type = type;
    peer->trace[peer->trace_next].detail = detail;
    peer->trace_next = (peer->trace_next + 1) % TRACE_EVENTS;
    if (peer->trace_count < TRACE_EVENTS)
        ++peer->trace_count;
}

void peer_format_trace(const Peer *peer, char *text, size_t size)
{
    int length = snprintf(text, size, "ext=%d pex=%d requested=%llu received=%llu window=%u events=",
                          peer->extensions, peer->pex_enabled, (unsigned long long)peer->requested_blocks,
                          (unsigned long long)peer->received_blocks, (unsigned)peer->request_window);
    if (length < 0 || (size_t)length >= size)
        return;
    size_t offset = (size_t)length;
    for (size_t i = 0; i < peer->trace_count; ++i) {
        size_t index = (peer->trace_next + TRACE_EVENTS - peer->trace_count + i) % TRACE_EVENTS;
        length = snprintf(text + offset, size - offset, "%s%c%d:%u",
                          i ? "," : "", peer->trace[index].direction, peer->trace[index].type,
                          (unsigned)peer->trace[index].detail);
        if (length < 0 || (size_t)length >= size - offset)
            break;
        offset += (size_t)length;
    }
}

static uint32_t read_u32(const unsigned char *bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof value);
    return ntohl(value);
}

static void write_u32(unsigned char *bytes, uint32_t value)
{
    value = htonl(value);
    memcpy(bytes, &value, sizeof value);
}

static int send_all(int socket, const unsigned char *data, int len)
{
    uint64_t deadline = monotonic_ms() + 10000;
    while (len > 0 && !interrupted() && monotonic_ms() < deadline) {
        ssize_t sent = send(socket, data, (size_t)len, 0);
        if (sent > 0) {
            data += sent;
            len -= (int)sent;
        } else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (socket_wait(socket, POLLOUT, 250) < 0 && errno != EINTR) {
                return 0;
            }
        } else {
            return 0;
        }
    }
    return len == 0;
}

static const char *recv_until(int socket, unsigned char *data, int len,
                              uint64_t deadline, const PeerCancel *cancel)
{
    while (len > 0) {
        if (cancelled(cancel)) {
            return "download interrupted";
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return read_timeout;
        }
        /* Peer sockets stay nonblocking. Poll only when their receive buffer is empty. */
        int received = recv(socket, (char *)data, len, 0);
        if (received == 0) {
            return "peer closed the connection";
        }
        if (received < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                uint64_t remaining = deadline - now;
                if (socket_wait(socket, POLLIN, remaining < 250 ? (int)remaining : 250) < 0
                    && errno != EINTR) {
                    return "socket read failed";
                }
                continue;
            }
            return errno == ECONNRESET
                   ? "peer reset the connection" : "socket read failed";
        }
        data += received;
        len -= received;
    }
    return NULL;
}

static const char *recv_all(int socket, unsigned char *data, int len, uint64_t deadline)
{
    return recv_until(socket, data, len, deadline, NULL);
}

static int nonblocking(int socket)
{
    int flags = fcntl(socket, F_GETFL);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
}

int peer_listen(uint16_t *port)
{
    int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0)
        return -1;
    const int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
#ifdef __SWITCH__
    address.sin_len = sizeof address;
#endif
    address.sin_port = htons(51413);
    if (bind(listener, (const struct sockaddr *)&address, sizeof address) != 0) {
        address.sin_port = 0;
        if (bind(listener, (const struct sockaddr *)&address, sizeof address) != 0) {
            close(listener);
            return -1;
        }
    }
    socklen_t length = sizeof address;
    if (!nonblocking(listener) || listen(listener, 8) != 0
        || getsockname(listener, (struct sockaddr *)&address, &length) != 0) {
        close(listener);
        return -1;
    }
    *port = ntohs(address.sin_port);
    return listener;
}

static int connect_peer(const char *host, const char *port, const PeerCancel *cancel)
{
    struct addrinfo hints = {0}, *addresses;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICSERV;
    if (cancelled(cancel) || getaddrinfo(host, port, &hints, &addresses) != 0) {
        return (-1);
    }

    int peer = (-1);
    for (const struct addrinfo *addr = addresses; addr != NULL && !cancelled(cancel); addr = addr->ai_next) {
        int candidate = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
        if (candidate == (-1)) {
            continue;
        }
        if (nonblocking(candidate)) {
            int connected = connect(candidate, addr->ai_addr, addr->ai_addrlen) == 0;
            if (!connected && (errno == EINPROGRESS || errno == EWOULDBLOCK)) {
                uint64_t deadline = monotonic_ms() + 5000;
                while (!cancelled(cancel) && monotonic_ms() < deadline) {
                    int ready = socket_wait(candidate, POLLOUT, 250);
                    if (ready > 0) {
                        int error;
                        socklen_t size = sizeof error;
                        connected = getsockopt(candidate, SOL_SOCKET, SO_ERROR, &error, &size) == 0
                                    && error == 0;
                        break;
                    }
                    if (ready < 0 && errno != EINTR) {
                        break;
                    }
                }
            }
            if (connected) {
                peer = candidate;
                break;
            }
        }
        close(candidate);
    }
    freeaddrinfo(addresses);
    return peer;
}

int peer_make_id(unsigned char id[20])
{
    randomGet(id, 20);
    return 1;
}

static const char *handshake(int socket, const TorrentInfo *info,
                             const unsigned char id[20], int *extensions,
                             const PeerCancel *cancel, int incoming)
{
    unsigned char local[68] = "\x13" "BitTorrent protocol";
    unsigned char remote[sizeof local];
    if (*extensions) {
        local[25] |= 0x10;
    }
    memcpy(local + 28, info->info_hash, sizeof info->info_hash);
    memcpy(local + 48, id, 20);
    if (!incoming && !send_all(socket, local, sizeof local)) {
        return "could not send the handshake";
    }
    uint64_t deadline = monotonic_ms() + (incoming ? 3000 : 10000);
    const char *error = recv_until(socket, remote, 1, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    if (remote[0] != local[0]) {
        return "invalid BitTorrent protocol header";
    }
    error = recv_until(socket, remote + 1, 19, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    if (memcmp(remote, local, 20) != 0) {
        return "invalid BitTorrent protocol header";
    }
    error = recv_until(socket, remote + 20, sizeof remote - 20, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    if (memcmp(remote + 28, info->info_hash, sizeof info->info_hash) != 0)
        return "peer returned a different info_hash";
    if (memcmp(remote + 48, id, 20) == 0)
        return "self connection";
    *extensions = *extensions && (remote[25] & 0x10) != 0;
    if (incoming && !send_all(socket, local, sizeof local))
        return "could not send the handshake";
    return NULL;
}

static int send_extended(int socket, unsigned char id, const unsigned char *body, size_t len)
{
    unsigned char packet[6 + PEX_MESSAGE_CAPACITY];
    write_u32(packet, (uint32_t)len + 2);
    packet[4] = EXTENDED;
    packet[5] = id;
    memcpy(packet + 6, body, len);
    return send_all(socket, packet, (int)len + 6);
}

static const char *try_send_pex(Peer *peer)
{
    if (peer->remote_pex_id == 0 || peer->snapshot == NULL) {
        return NULL;
    }
    uint64_t now = monotonic_ms();
    if (now < peer->next_pex_check) {
        return NULL;
    }
    PeerAddress addresses[PEX_CONTACT_LIMIT];
    size_t count = peer->snapshot(peer->exchange_context, addresses, PEX_CONTACT_LIMIT);
    unsigned char body[PEX_MESSAGE_CAPACITY];
    size_t len = pex_delta(&peer->advertised, addresses, count, &peer->remote, body);
    peer->next_pex_check = now + (len == 0 ? 1000 : 60000);
    if (len != 0) {
        trace_frame(peer, 'T', EXTENDED, (uint32_t)peer->remote_pex_id);
        if (!send_extended(peer->socket, (unsigned char)peer->remote_pex_id, body, len))
            return "could not send a PEX update";
    }
    return NULL;
}

static void encode_request(unsigned char request[REQUEST_SIZE], uint32_t index,
                           uint32_t offset, uint32_t len)
{
    write_u32(request, 13);
    request[4] = REQUEST;
    write_u32(request + 5, index);
    write_u32(request + 9, offset);
    write_u32(request + 13, len);
}

typedef struct {
    int type;
    uint32_t len;
    unsigned char payload[1024 + BLOCK_SIZE];
} PeerFrame;

static const char *read_header(int socket, PeerFrame *frame, uint64_t deadline,
                               const PeerCancel *cancel)
{
    unsigned char prefix[4], type;
    const char *error = recv_until(socket, prefix, sizeof prefix, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    uint32_t len = read_u32(prefix);
    if (len == 0) {
        frame->type = -1; /* Keepalive. */
        frame->len = 0;
        return NULL;
    }
    error = recv_until(socket, &type, 1, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    frame->type = type;
    frame->len = len - 1;
    return NULL;
}

static const char *read_frame(Peer *peer, PeerFrame *frame, uint64_t deadline)
{
    const char *error = read_header(peer->socket, frame, deadline, NULL);
    if (error != NULL) {
        return error;
    }
    if (frame->type == BITFIELD) {
        trace_frame(peer, 'R', frame->type, frame->len);
        if (peer->availability_known || frame->len != peer->bitfield_len) {
            return "invalid peer bitfield length or position";
        }
        return recv_all(peer->socket, peer->pieces, (int)frame->len, deadline);
    }
    if (frame->len > sizeof frame->payload) {
        trace_frame(peer, 'R', frame->type, frame->len);
        return "peer message exceeded the supported size";
    }
    error = recv_all(peer->socket, frame->payload, (int)frame->len, deadline);
    trace_frame(peer, error ? 'P' : 'R', frame->type,
                !error && frame->type == EXTENDED && frame->len ? frame->payload[0] : frame->len);
    return error;
}

static const char *read_metadata_frame(int socket, PeerFrame *frame, uint64_t deadline,
                                       const PeerCancel *cancel)
{
    const char *error = read_header(socket, frame, deadline, cancel);
    if (error != NULL) {
        return error;
    }
    if (frame->type == EXTENDED) {
        if (frame->len > sizeof frame->payload) {
            return "metadata message is too large";
        }
        return recv_until(socket, frame->payload, (int)frame->len, deadline, cancel);
    }
    if (frame->len > TORRENT_METADATA_LIMIT / 20 / 8 + 1) {
        return "peer message is too large before metadata";
    }
    /* The bitfield can arrive before the piece count is known. */
    for (uint32_t left = frame->len; left > 0;) {
        int count = left < sizeof frame->payload ? (int)left : (int)sizeof frame->payload;
        error = recv_until(socket, frame->payload, count, deadline, cancel);
        if (error != NULL) {
            return error;
        }
        left -= (uint32_t)count;
    }
    return NULL;
}

static int extension_integer(const unsigned char *dict, size_t len, const char *key,
                            int64_t *value)
{
    const unsigned char *field;
    size_t field_len, consumed;
    return bencode_network_get(dict, len, key, &field, &field_len)
           && bencode_read_int(field, field_len, value, &consumed);
}

static const char *metadata_handshake(int socket, const PeerCancel *cancel,
                                     unsigned char *remote_id, size_t *size)
{
    const unsigned char hello[] = "d1:md11:ut_metadatai1eee";
    if (!send_extended(socket, 0, hello, sizeof hello - 1)) {
        return "could not send the metadata handshake";
    }
    uint64_t deadline = monotonic_ms() + 8000;
    for (;;) {
        PeerFrame frame;
        const char *error = read_metadata_frame(socket, &frame, deadline, cancel);
        if (error != NULL) {
            return error;
        }
        if (frame.type != EXTENDED || frame.len < 2 || frame.payload[0] != 0) {
            continue;
        }
        const unsigned char *dict = frame.payload + 1, *mapping;
        size_t len = frame.len - 1, mapping_len;
        int64_t id, bytes;
        if (!bencode_network_dict(dict, len)
            || !bencode_network_get(dict, len, "m", &mapping, &mapping_len)
            || !extension_integer(mapping, mapping_len, "ut_metadata", &id)
            || id <= 0 || id > 255) {
            return "peer does not support ut_metadata";
        }
        if (!extension_integer(dict, len, "metadata_size", &bytes)
            || bytes <= 0 || bytes > TORRENT_METADATA_LIMIT) {
            return "peer did not advertise usable metadata";
        }
        *remote_id = (unsigned char)id;
        *size = (size_t)bytes;
        return NULL;
    }
}

static int send_metadata_message(int socket, unsigned char remote_id, unsigned type, size_t piece)
{
    unsigned char packet[64];
    int len = snprintf((char *)packet, sizeof packet, "d8:msg_typei%ue5:piecei%zuee",
                       type, piece);
    return len > 0 && (size_t)len < sizeof packet
           && send_extended(socket, remote_id, packet, (size_t)len);
}

static const char *receive_metadata(int socket, unsigned char remote_id,
                                     unsigned char *data, size_t len, const PeerCancel *cancel)
{
    unsigned char received[TORRENT_METADATA_LIMIT / BLOCK_SIZE] = {0};
    size_t count = (len + BLOCK_SIZE - 1) / BLOCK_SIZE;
    size_t next = 0, pending = 0, complete = 0;
    uint64_t deadline = monotonic_ms() + 10000;
    while (complete < count) {
        while (next < count && pending < METADATA_REQUEST_WINDOW && !cancelled(cancel)) {
            if (!send_metadata_message(socket, remote_id, 0, next++)) {
                return "could not request a metadata block";
            }
            ++pending;
        }
        PeerFrame frame;
        const char *error = read_metadata_frame(socket, &frame, deadline, cancel);
        if (error != NULL) {
            return error;
        }
        if (frame.type != EXTENDED || frame.len < 2 || frame.payload[0] != LOCAL_METADATA_ID) {
            continue;
        }
        const unsigned char *dict = frame.payload + 1;
        size_t bytes = frame.len - 1, header;
        int64_t type, index;
        if (*dict != 'd' || !bencode_network_skip(dict, bytes, &header)
            || !extension_integer(dict, header, "msg_type", &type)
            || !extension_integer(dict, header, "piece", &index) || index < 0) {
            return "invalid metadata message";
        }
        if (type == 0) {
            if (!send_metadata_message(socket, remote_id, 2, (size_t)index)) {
                return "could not reject an incoming metadata request";
            }
            continue;
        }
        if (type != 1 && type != 2) {
            continue;
        }
        if ((uint64_t)index >= next || received[index]) {
            continue;
        }
        if (type == 2) {
            return "peer rejected the metadata request";
        }
        size_t offset = (size_t)index * BLOCK_SIZE;
        size_t expected = len - offset < BLOCK_SIZE ? len - offset : BLOCK_SIZE;
        int64_t total;
        if (!extension_integer(dict, header, "total_size", &total)
            || total != (int64_t)len || bytes - header != expected) {
            return "peer returned an invalid metadata block length";
        }
        memcpy(data + offset, dict + header, expected);
        received[index] = 1;
        ++complete;
        --pending;
        deadline = monotonic_ms() + 10000;
    }
    return NULL;
}

const char *peer_fetch_metadata(const TorrentInfo *info, const PeerAddress *address,
                                const unsigned char id[20], int (*check)(void *),
                                void *context, unsigned char **metadata, size_t *len)
{
    const PeerCancel cancel = {check, context};
    int socket = connect_peer(address->host, address->port, &cancel);
    if (socket == (-1)) {
        return "could not connect to the peer";
    }
    int extensions = 1;
    const char *error = handshake(socket, info, id, &extensions, &cancel, 0);
    if (error == NULL && !extensions) {
        error = "peer does not support extension messages";
    }
    unsigned char remote_id;
    size_t size;
    if (error == NULL) {
        error = metadata_handshake(socket, &cancel, &remote_id, &size);
    }
    unsigned char *buf = NULL;
    if (error == NULL) {
        buf = malloc(size);
        error = buf != NULL ? receive_metadata(socket, remote_id, buf, size, &cancel)
                            : "could not allocate a metadata buffer";
    }
    close(socket);
    if (error == NULL && !torrent_verify_metadata(info->info_hash, buf, size)) {
        error = "metadata SHA-1 does not match the magnet";
    }
    if (error == NULL) {
        *metadata = buf;
        *len = size;
    } else {
        free(buf);
    }
    return error;
}

static const char *update_peer(Peer *peer, const PeerFrame *frame)
{
    switch (frame->type) {
    case BITFIELD: {
        unsigned remainder = (unsigned)(peer->piece_count % 8);
        if (remainder != 0
            && (peer->pieces[frame->len - 1] & (0xffu >> remainder)) != 0) {
            return "peer bitfield has nonzero padding bits";
        }
        peer->availability_known = 1;
        break;
    }
    case CHOKE:
    case UNCHOKE:
        if (frame->len != 0) {
            return "invalid choke or unchoke message";
        }
        peer->choked = frame->type == CHOKE;
        if (!peer->choked && peer->unchoke_ms < 0)
            peer->unchoke_ms = (int64_t)(monotonic_ms() - peer->session_started);
        break;
    case HAVE: {
        if (frame->len != 4) {
            return "invalid have message";
        }
        uint32_t announced = read_u32(frame->payload);
        if (announced >= peer->piece_count) {
            return "peer announced an out-of-range piece index";
        }
        peer->pieces[announced / 8] |= (unsigned char)(0x80u >> (announced % 8));
        peer->availability_known = 1;
        break;
    }
    case EXTENDED:
        if (peer->extensions && frame->len > 1) {
            unsigned char id = frame->payload[0];
            if (id == 0) {
                const unsigned char *dict = frame->payload + 1;
                const size_t len = frame->len - 1;
                int64_t reqq;
                if (extension_integer(dict, len, "reqq", &reqq) && reqq > 0)
                    peer->request_window = reqq < MAX_REQUEST_WINDOW ? (uint32_t)reqq : MAX_REQUEST_WINDOW;
                if (peer->pex_enabled) {
                    int remote_id = pex_handshake_id(dict, len);
                    if (remote_id >= 0)
                        peer->remote_pex_id = remote_id;
                }
            } else if (id == LOCAL_PEX_ID && peer->remote_pex_id != 0 && peer->on_address != NULL) {
                pex_receive(&peer->pex_source, frame->payload + 1, frame->len - 1,
                            peer->on_address, peer->exchange_context);
            }
        }
        break;
    }
    return NULL;
}

void peer_set_progress(Peer *peer, void (*handler)(void *, size_t), void *context)
{
    peer->on_block = handler;
    peer->progress_context = context;
}

int peer_remote_address(const Peer *peer, PeerAddress *address)
{
    struct sockaddr_storage remote;
    socklen_t len = sizeof remote;
    return getpeername(peer->socket, (struct sockaddr *)&remote, &len) == 0
           && getnameinfo((const struct sockaddr *)&remote, len, address->host, sizeof address->host,
                          address->port, sizeof address->port, NI_NUMERICHOST | NI_NUMERICSERV) == 0;
}

void peer_set_exchange(Peer *peer, PeerAddressSink receive, PeerAddressSnapshot snapshot,
                        void *context)
{
    if (peer->pex_enabled && peer_remote_address(peer, &peer->remote)) {
        peer->on_address = receive;
        peer->snapshot = snapshot;
        peer->exchange_context = context;
    }
}

int64_t peer_unchoke_ms(const Peer *peer) { return peer->unchoke_ms; }

int peer_unchoked(const Peer *peer)
{
    return !peer->choked;
}

int peer_has_piece(const Peer *peer, size_t index)
{
    return !peer->availability_known
           || (peer->pieces[index / 8] & (0x80u >> (index % 8))) != 0;
}

const char *peer_poll(Peer *peer, unsigned wait_ms)
{
    if (interrupted()) {
        return "download interrupted";
    }
    const char *error = try_send_pex(peer);
    if (error != NULL) {
        return error;
    }
    int ready = socket_wait(peer->socket, POLLIN, (int)wait_ms);
    if (ready <= 0) {
        return ready == 0 ? NULL : "socket read failed";
    }
    PeerFrame frame;
    error = read_frame(peer, &frame, monotonic_ms() + 10000);
    return error == NULL ? update_peer(peer, &frame) : error;
}

static uint32_t block_length(uint32_t piece_len, uint32_t offset)
{
    return piece_len - offset < BLOCK_SIZE ? piece_len - offset : BLOCK_SIZE;
}

int peer_prefetch_piece(Peer *peer, uint32_t index, uint32_t len)
{
    enum { PREFETCH_LIMIT = 4 };
    if (peer->prefetched_blocks || peer->choked || !peer_has_piece(peer, index)
        || len == 0 || len > MAX_PIECE_SIZE)
        return 0;
    uint32_t count = (len + BLOCK_SIZE - 1) / BLOCK_SIZE;
    if (count > peer->request_window)
        count = peer->request_window;
    if (count > PREFETCH_LIMIT)
        count = PREFETCH_LIMIT;
    unsigned char requests[PREFETCH_LIMIT * REQUEST_SIZE];
    for (uint32_t block = 0; block < count; ++block) {
        const uint32_t offset = block * BLOCK_SIZE;
        encode_request(requests + block * REQUEST_SIZE, index, offset, block_length(len, offset));
    }
    trace_frame(peer, 'T', REQUEST, count);
    if (!send_all(peer->socket, requests, (int)(count * REQUEST_SIZE)))
        return 0;
    peer->requested_blocks += count;
    peer->prefetched_index = index;
    peer->prefetched_blocks = count;
    return 1;
}

PeerPieceResult peer_read_piece(Peer *peer, uint32_t index, unsigned char *data,
                                uint32_t len, int wait_for_have, const char **error)
{
    if (index >= peer->piece_count || len == 0 || len > MAX_PIECE_SIZE) {
        *error = "invalid piece index or length";
        return PEER_PIECE_ERROR;
    }

    unsigned char blocks[MAX_PIECE_SIZE / BLOCK_SIZE] = {0};
    uint32_t block_count = (len + BLOCK_SIZE - 1) / BLOCK_SIZE;
    uint32_t next_block = 0, pending = 0, remaining = block_count;
    if (peer->prefetched_blocks) {
        if (peer->prefetched_index != index || peer->prefetched_blocks > block_count) {
            *error = "invalid prefetched piece";
            return PEER_PIECE_ERROR;
        }
        next_block = pending = peer->prefetched_blocks;
        memset(blocks, BLOCK_REQUESTED | BLOCK_PENDING, pending);
        peer->prefetched_blocks = 0;
    }
    uint64_t deadline = monotonic_ms() + (wait_for_have ? 45000 : 30000);

    while (remaining > 0) {
        *error = try_send_pex(peer);
        if (*error != NULL) {
            return PEER_PIECE_ERROR;
        }
        int available = peer_has_piece(peer, index);
        if (!available && !wait_for_have && pending == 0) {
            return PEER_PIECE_UNAVAILABLE;
        }
        if (available && !peer->choked && next_block < block_count
            && pending <= peer->request_window * 3 / 4) {
            unsigned char requests[MAX_REQUEST_WINDOW * REQUEST_SIZE];
            int request_bytes = 0;
            while (pending < peer->request_window && next_block < block_count) {
                uint32_t block = next_block++;
                if (blocks[block] & BLOCK_RECEIVED) {
                    continue;
                }
                uint32_t offset = block * BLOCK_SIZE;
                encode_request(requests + request_bytes, index, offset, block_length(len, offset));
                request_bytes += REQUEST_SIZE;
                blocks[block] = BLOCK_REQUESTED | BLOCK_PENDING;
                ++pending;
            }
            if (request_bytes) {
                const uint32_t count = (uint32_t)request_bytes / REQUEST_SIZE;
                trace_frame(peer, 'T', REQUEST, count);
                if (!send_all(peer->socket, requests, request_bytes)) {
                    *error = "could not send block requests";
                    return PEER_PIECE_ERROR;
                }
                peer->requested_blocks += count;
            }
        }

        PeerFrame frame;
        *error = read_frame(peer, &frame, deadline);
        if (*error != NULL) {
            if (*error == read_timeout) {
                *error = !available ? "timed out waiting for the peer to announce the piece"
                         : peer->choked ? "timed out waiting for unchoke"
                         : "timed out waiting for a block";
            }
            return PEER_PIECE_ERROR;
        }
        *error = update_peer(peer, &frame);
        if (*error != NULL) {
            return PEER_PIECE_ERROR;
        }
        switch (frame.type) {
        case CHOKE:
            for (uint32_t block = 0; block < next_block; ++block) {
                blocks[block] &= (unsigned char)~BLOCK_PENDING;
            }
            next_block = 0;
            pending = 0;
            break;
        case PIECE: {
            if (frame.len <= 8) {
                *error = "invalid piece message length";
                return PEER_PIECE_ERROR;
            }
            if (read_u32(frame.payload) != index) {
                break;
            }
            uint32_t offset = read_u32(frame.payload + 4);
            if (offset >= len || offset % BLOCK_SIZE != 0) {
                *error = "invalid block offset";
                return PEER_PIECE_ERROR;
            }
            uint32_t block = offset / BLOCK_SIZE;
            if ((blocks[block] & (BLOCK_REQUESTED | BLOCK_RECEIVED)) == BLOCK_REQUESTED) {
                uint32_t bytes = block_length(len, offset);
                if (frame.len != 8 + bytes) {
                    *error = "peer returned an unexpected block length";
                    return PEER_PIECE_ERROR;
                }
                memcpy(data + offset, frame.payload + 8, bytes);
                if (blocks[block] & BLOCK_PENDING) {
                    --pending;
                }
                blocks[block] = BLOCK_RECEIVED;
                --remaining;
                ++peer->received_blocks;
                if (peer->on_block != NULL) {
                    peer->on_block(peer->progress_context, bytes);
                }
                deadline = monotonic_ms() + 20000;
            }
            break;
        }
        }
    }
    return PEER_PIECE_RECEIVED;
}

void peer_close(Peer *peer)
{
    if (peer != NULL) {
        close(peer->socket);
        free(peer);
    }
}

static const char *open_session(int socket, const TorrentInfo *info, const unsigned char id[20],
                               int enable_pex, int incoming, Peer **result)
{
    size_t bitfield_len = info->piece_count / 8 + (info->piece_count % 8 != 0);
    if (bitfield_len > INT_MAX) {
        close(socket);
        return "The torrent has too many pieces.";
    }
    const unsigned char interested[] = {0, 0, 0, 1, INTERESTED};
    const unsigned char pex_handshake[] = "d1:md6:ut_pexi1eee";
    const unsigned char basic_handshake[] = "d1:mdee";
    const int pex_enabled = enable_pex && !info->private_torrent;
    int extensions = 1;
    const char *error = handshake(socket, info, id, &extensions, NULL, incoming);
    Peer *peer = NULL;
    if (error == NULL && extensions
        && !send_extended(socket, 0, pex_enabled ? pex_handshake : basic_handshake,
                          pex_enabled ? sizeof pex_handshake - 1 : sizeof basic_handshake - 1)) {
        error = "Could not send the extension handshake.";
    }
    if (error == NULL && !send_all(socket, interested, sizeof interested)) {
        error = "Could not send interest to the peer.";
    }
    if (error == NULL) {
        peer = calloc(1, sizeof *peer + bitfield_len);
        if (peer == NULL) {
            error = "Could not allocate the peer bitfield.";
        }
    }
    if (error != NULL) {
        close(socket);
        return error;
    }

    peer->socket = socket;
    peer->piece_count = info->piece_count;
    peer->bitfield_len = bitfield_len;
    peer->choked = 1;
    peer->session_started = monotonic_ms();
    peer->unchoke_ms = -1;
    peer->extensions = extensions;
    peer->pex_enabled = extensions && pex_enabled;
    peer->request_window = DEFAULT_REQUEST_WINDOW;
    if (extensions)
        trace_frame(peer, 'T', EXTENDED, 0);
    trace_frame(peer, 'T', INTERESTED, 0);
    *result = peer;
    return NULL;
}

const char *peer_open(const TorrentInfo *info, const char *host, const char *port,
                     const unsigned char id[20], int enable_pex, Peer **result)
{
    int socket = connect_peer(host, port, NULL);
    return socket < 0 ? "Could not connect to the peer."
                      : open_session(socket, info, id, enable_pex, 0, result);
}

const char *peer_open_incoming(int socket, const TorrentInfo *info, const unsigned char id[20],
                              int enable_pex, Peer **result)
{
    if (!nonblocking(socket)) {
        close(socket);
        return "Could not configure an incoming peer socket.";
    }
    return open_session(socket, info, id, enable_pex, 1, result);
}
