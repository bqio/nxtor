#pragma once

#include <stddef.h>
#include <stdint.h>

enum { TORRENT_METADATA_LIMIT = 16 * 1024 * 1024 };

typedef struct {
    const unsigned char *name;
    size_t name_len;
    uint64_t total_size;
    uint64_t piece_size;
    size_t piece_count;
    int multi_file;
    int private_torrent;
    unsigned char info_hash[20];
    const unsigned char *piece_hashes;
    const unsigned char *file_list;
    size_t file_list_len;
    const unsigned char *metainfo;
    size_t metainfo_len;
} TorrentInfo;

typedef struct {
    uint64_t size;
    const unsigned char *path;
    size_t path_len;
} TorrentFile;

/* The name and piece hashes point into buf, which must outlive the result. */
int torrent_read(const unsigned char *buf, size_t len, TorrentInfo *result);
int torrent_verify_metadata(const unsigned char hash[20], const unsigned char *data, size_t len);
/* For a multi-file torrent, start cursor at 1. Returns 1, 0 at end, or -1. */
int torrent_next_file(const TorrentInfo *info, size_t *cursor, TorrentFile *file);
uint64_t torrent_piece_length(const TorrentInfo *info, size_t index);
int torrent_verify_piece(const TorrentInfo *info, size_t index,
                         const unsigned char *data, size_t len);
