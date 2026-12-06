#pragma once

#include "peer_address.h"

enum { PEX_CONTACT_LIMIT = 50, PEX_SOURCE_LIMIT = 24, PEX_MESSAGE_CAPACITY = 2048 };

typedef struct {
    unsigned char bytes[18];
    size_t len;
} PexContact;

typedef struct {
    PexContact contacts[PEX_CONTACT_LIMIT];
    size_t count;
} PexContacts;

typedef struct {
    PexContact hosts[PEX_SOURCE_LIMIT];
    size_t count;
} PexSource;

int pex_handshake_id(const unsigned char *data, size_t len);
void pex_receive(PexSource *source, const unsigned char *data, size_t len,
                 PeerAddressSink sink, void *context);
size_t pex_delta(PexContacts *previous, const PeerAddress *addresses, size_t count,
                 const PeerAddress *self, unsigned char output[PEX_MESSAGE_CAPACITY]);
