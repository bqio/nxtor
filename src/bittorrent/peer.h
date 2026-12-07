#pragma once

#include "peer_address.h"
#include "torrent.h"

typedef struct Peer Peer;
enum { MAX_PIECE_SIZE = 64 * 1024 * 1024 };

typedef enum {
    PEER_PIECE_ERROR,
    PEER_PIECE_RECEIVED,
    PEER_PIECE_UNAVAILABLE
} PeerPieceResult;

/* Returns NULL on success or a description of the failure. */
const char *peer_open(const TorrentInfo *info, const char *host, const char *port,
                     const unsigned char id[20], int enable_pex, Peer **result);
/* Opens a nonblocking IPv4 listener. The caller owns the returned socket. */
int peer_listen(uint16_t *port);
/* Takes ownership of an accepted socket, including on failure. */
const char *peer_open_incoming(int socket, const TorrentInfo *info, const unsigned char id[20],
                              int enable_pex, Peer **result);
/* Fetches and verifies the raw v1 info dictionary. The caller owns it on success. */
const char *peer_fetch_metadata(const TorrentInfo *info, const PeerAddress *address,
                                const unsigned char id[20], int (*cancelled)(void *),
                                void *context, unsigned char **metadata, size_t *len);
int peer_make_id(unsigned char id[20]);
int peer_remote_address(const Peer *peer, PeerAddress *address);
void peer_set_exchange(Peer *peer, PeerAddressSink receive, PeerAddressSnapshot snapshot,
                        void *context);
void peer_set_progress(Peer *peer, void (*handler)(void *, size_t), void *context);
int64_t peer_unchoke_ms(const Peer *peer);
void peer_format_trace(const Peer *peer, char *text, size_t size);
int peer_unchoked(const Peer *peer);
int peer_has_piece(const Peer *peer, size_t index);
const char *peer_poll(Peer *peer, unsigned wait_ms);
int peer_prefetch_piece(Peer *peer, uint32_t index, uint32_t len);
PeerPieceResult peer_read_piece(Peer *peer, uint32_t index, unsigned char *data,
                                uint32_t len, int wait_for_have, const char **error);
void peer_close(Peer *peer);
