#pragma once

#include <stddef.h>

typedef struct {
    char host[256];
    char port[6];
} PeerAddress;

typedef void (*PeerAddressSink)(void *context, const PeerAddress *address);
typedef size_t (*PeerAddressSnapshot)(void *context, PeerAddress *addresses, size_t capacity);

int peer_address_equal(const PeerAddress *a, const PeerAddress *b);
int peer_address_decode(const unsigned char *data, size_t len, PeerAddress *address);
size_t peer_address_encode(const PeerAddress *address, unsigned char data[18]);
void peer_addresses_decode(const unsigned char *data, size_t len, size_t stride,
                           PeerAddressSink sink, void *context);
