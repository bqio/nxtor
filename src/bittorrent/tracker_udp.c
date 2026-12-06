#include "tracker_udp.h"
#include "platform/interrupt.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include "network.h"
#include "platform/runtime.h"
#include <string.h>

enum {
    CONNECT = 0,
    ANNOUNCE = 1,
    TRACKER_ERROR = 3,
    ANNOUNCE_SIZE = 98,
    MAX_URL_DATA = 1024
};

static void put_be(unsigned char *p, size_t len, uint64_t value)
{
    while (len > 0) {
        p[--len] = (unsigned char)value;
        value >>= 8;
    }
}

static uint32_t get_u32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static const unsigned char *parse_address(const unsigned char *url, size_t len,
                                         char host[256], char port[6])
{
    /* Skip udp://. IPv6 literal addresses are enclosed in brackets. */
    if (len <= 6) {
        return NULL;
    }
    const unsigned char *end = url + len, *start = url + 6, *separator;
    for (const unsigned char *p = start; p < end; ++p) {
        if (*p <= 32 || *p >= 127 || *p == '#' || *p == '\\') {
            return NULL;
        }
    }
    if (*start == '[') {
        ++start;
        separator = memchr(start, ']', (size_t)(end - start));
        if (separator == NULL || end - separator < 2 || separator[1] != ':') {
            return NULL;
        }
    } else {
        separator = memchr(start, ':', (size_t)(end - start));
        if (separator == NULL) {
            return NULL;
        }
    }
    size_t host_len = (size_t)(separator - start);
    if (host_len == 0 || host_len >= 256
        || memchr(start, '/', host_len) != NULL || memchr(start, '?', host_len) != NULL
        || memchr(start, '@', host_len) != NULL) {
        return NULL;
    }
    memcpy(host, start, host_len);
    host[host_len] = '\0';

    const unsigned char *digits = separator + (*separator == ']' ? 2 : 1);
    const unsigned char *p = digits;
    unsigned value = 0;
    while (p < end && *p >= '0' && *p <= '9' && p - digits < 5) {
        value = value * 10 + (*p++ - '0');
    }
    if (value == 0 || value > 65535 || (p < end && *p != '/' && *p != '?')
        || end - p > MAX_URL_DATA) {
        return NULL;
    }
    memcpy(port, digits, (size_t)(p - digits));
    port[p - digits] = '\0';
    return p;
}

static size_t exchange(int socket, const unsigned char *request, int request_len,
                       uint32_t action, size_t minimum,
                       unsigned char response[UDP_TRACKER_RESPONSE_CAPACITY],
                       int retry)
{
    for (int attempt = 0; attempt <= retry; ++attempt) {
        if (retry && interrupted()) {
            return 0;
        }
        if (send(socket, (const char *)request, request_len, 0) != request_len) {
            return 0;
        }
        uint64_t deadline = monotonic_ms() + (retry ? 3500 : 1500);
        for (;;) {
            uint64_t now = monotonic_ms();
            if (retry && interrupted()) {
                return 0;
            }
            if (now >= deadline) {
                break;
            }
            uint64_t left = deadline - now;
            if (retry && left > 250) {
                left = 250;
            }
            int ready = socket_wait(socket, POLLIN, (int)left);
            if (ready == 0) {
                continue;
            }
            if (ready == (-1)) {
                return 0;
            }
            int len = recv(socket, (char *)response, UDP_TRACKER_RESPONSE_CAPACITY, 0);
            if (len == (-1)) {
                if (errno == EMSGSIZE) {
                    continue;
                }
                return 0;
            }
            if (len < 8 || memcmp(response + 4, request + 12, 4) != 0) {
                continue;
            }
            uint32_t response_action = get_u32(response);
            if (response_action == TRACKER_ERROR) {
                return 0;
            }
            if (response_action == action && (size_t)len >= minimum) {
                return (size_t)len;
            }
        }
    }
    return 0;
}

static size_t announce_to(int socket, const unsigned char *url_data, size_t url_len,
                         const TorrentInfo *info, const unsigned char id[20],
                         TrackerEvent event, TrackerTransfer transfer,
                         unsigned char response[UDP_TRACKER_RESPONSE_CAPACITY])
{
    unsigned char connect_request[16] = {0x00, 0x00, 0x04, 0x17, 0x27, 0x10, 0x19, 0x80};
    unsigned char request[ANNOUNCE_SIZE + MAX_URL_DATA + 2 * ((MAX_URL_DATA + 254) / 255)] = {0};
    int retry = event == TRACKER_STARTED || event == TRACKER_UPDATE;
    randomGet(connect_request + 12, 4);
    randomGet(request + 12, 4);
    if (!exchange(socket, connect_request, sizeof connect_request, CONNECT, 16,
                     response, retry)) {
        return 0;
    }

    memcpy(request, response + 8, 8);
    put_be(request + 8, 4, ANNOUNCE);
    memcpy(request + 16, info->info_hash, 20);
    memcpy(request + 36, id, 20);
    put_be(request + 56, 8, transfer.downloaded);
    put_be(request + 64, 8, transfer.left);
    put_be(request + 80, 4, event);
    memcpy(request + 88, id, 4);
    put_be(request + 92, 4, retry ? 80 : 0);
    put_be(request + 96, 2, transfer.port ? transfer.port : 1);

    size_t request_len = ANNOUNCE_SIZE;
    for (size_t pos = 0; pos < url_len;) {
        size_t len = url_len - pos < 255 ? url_len - pos : 255;
        request[request_len++] = 2; /* BEP 41 URLData. */
        request[request_len++] = (unsigned char)len;
        memcpy(request + request_len, url_data + pos, len);
        request_len += len;
        pos += len;
    }
    return exchange(socket, request, (int)request_len, ANNOUNCE, UDP_TRACKER_PEERS_OFFSET,
                    response, retry);
}

size_t tracker_udp_announce(const unsigned char *url, size_t url_len,
                             const TorrentInfo *info, const unsigned char id[20],
                             TrackerEvent event, TrackerTransfer transfer, int *family,
                             unsigned char response[UDP_TRACKER_RESPONSE_CAPACITY])
{
    char host[256], port[6];
    const unsigned char *url_data = parse_address(url, url_len, host, port);
    if (url_data == NULL) {
        return 0;
    }
    struct addrinfo hints = {0}, *addresses;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = AI_NUMERICSERV;
    size_t received = 0;
    if (getaddrinfo(host, port, &hints, &addresses) == 0) {
        for (const struct addrinfo *addr = addresses; addr != NULL; addr = addr->ai_next) {
            int udp = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
            if (udp == (-1)) {
                continue;
            }
            if (connect(udp, addr->ai_addr, addr->ai_addrlen) == 0) {
                received = announce_to(udp, url_data, (size_t)(url + url_len - url_data),
                                       info, id, event, transfer, response);
            }
            close(udp);
            size_t stride = addr->ai_family == AF_INET6 ? 18 : 6;
            if (received != 0 && (received - UDP_TRACKER_PEERS_OFFSET) % stride == 0) {
                *family = addr->ai_family;
                break;
            }
            received = 0;
        }
        freeaddrinfo(addresses);
    }
    return received;
}
