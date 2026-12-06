#include "peer_address.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

int peer_address_equal(const PeerAddress *a, const PeerAddress *b)
{
    return strcmp(a->host, b->host) == 0 && strcmp(a->port, b->port) == 0;
}

int peer_address_decode(const unsigned char *data, size_t len, PeerAddress *address)
{
    if (len != 6 && len != 18) {
        return 0;
    }
    size_t width = len - 2;
    unsigned port = (unsigned)data[width] * 256 + data[width + 1];
    union { struct in_addr v4; struct in6_addr v6; } binary;
    memcpy(&binary, data, width);
    if (port == 0
        || (len == 6 && (data[0] == 0 || data[0] >= 224))
        || (len == 18 && (IN6_IS_ADDR_UNSPECIFIED(&binary.v6)
                          || IN6_IS_ADDR_MULTICAST(&binary.v6)
                          || IN6_IS_ADDR_LINKLOCAL(&binary.v6)))) {
        return 0;
    }
    if (inet_ntop(len == 6 ? AF_INET : AF_INET6, &binary, address->host,
                  sizeof address->host) == NULL) {
        return 0;
    }
    snprintf(address->port, sizeof address->port, "%u", port);
    return 1;
}

size_t peer_address_encode(const PeerAddress *address, unsigned char data[18])
{
    unsigned long port = strtoul(address->port, NULL, 10);
    if (port == 0 || port > 65535) {
        return 0;
    }
    union { struct in_addr v4; struct in6_addr v6; } binary;
    size_t width;
    if (inet_pton(AF_INET, address->host, &binary) == 1) {
        width = 4;
    } else if (inet_pton(AF_INET6, address->host, &binary) == 1) {
        width = 16;
    } else {
        return 0;
    }
    memcpy(data, &binary, width);
    data[width] = (unsigned char)(port >> 8);
    data[width + 1] = (unsigned char)port;
    return width + 2;
}

void peer_addresses_decode(const unsigned char *data, size_t len, size_t stride,
                           PeerAddressSink sink, void *context)
{
    if ((stride != 6 && stride != 18) || len % stride != 0) {
        return;
    }
    for (size_t pos = 0; pos < len; pos += stride) {
        PeerAddress address;
        if (peer_address_decode(data + pos, stride, &address)) {
            sink(context, &address);
        }
    }
}
