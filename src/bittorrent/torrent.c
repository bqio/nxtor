#include "torrent.h"
#include "bencode.h"

#include <string.h>
#include <switch/crypto/sha1.h>

static int read_size(const unsigned char *buf, size_t len, uint64_t *size)
{
    int64_t value;
    size_t consumed;
    if (!bencode_read_int(buf, len, &value, &consumed) || value < 0) {
        return 0;
    }
    *size = (uint64_t)value;
    return 1;
}

static int read_file_sizes(const unsigned char *buf, size_t len, uint64_t *total)
{
    if (len < 3 || buf[0] != 'l') {
        return 0;
    }

    *total = 0;
    for (size_t pos = 1; pos < len - 1;) {
        const unsigned char *length;
        size_t entry_len, length_len;
        uint64_t file_size;
        if (!bencode_skip(buf + pos, len - pos, &entry_len)
            || !bencode_dict_get(buf + pos, entry_len, "length", &length, &length_len)
            || !read_size(length, length_len, &file_size)
            || file_size > UINT64_MAX - *total) {
            return 0;
        }
        *total += file_size;
        pos += entry_len;
    }
    return 1;
}

static int read_total_size(const unsigned char *info, size_t len, TorrentInfo *parsed)
{
    const unsigned char *length, *files;
    size_t length_len, files_len;
    int single = bencode_dict_get(info, len, "length", &length, &length_len);
    int multiple = bencode_dict_get(info, len, "files", &files, &files_len);
    if (single == multiple) {
        return 0;
    }
    parsed->multi_file = multiple;
    if (single) {
        return read_size(length, length_len, &parsed->total_size);
    }
    parsed->file_list = files;
    parsed->file_list_len = files_len;
    return read_file_sizes(files, files_len, &parsed->total_size);
}

int torrent_verify_metadata(const unsigned char hash[20], const unsigned char *data, size_t len)
{
    unsigned char computed[20];
    sha1CalculateHash(computed, data, len);
    return memcmp(hash, computed, sizeof computed) == 0;
}

int torrent_read(const unsigned char *buf, size_t len, TorrentInfo *result)
{
    TorrentInfo parsed = {0};
    const unsigned char *info, *field;
    size_t info_len, field_len, hashes_len, consumed;

    if (!bencode_skip(buf, len, &consumed) || consumed != len
        || !bencode_dict_get(buf, len, "info", &info, &info_len)
        || !bencode_dict_get(info, info_len, "name", &field, &field_len)
        || !bencode_read_string(field, field_len, &parsed.name, &parsed.name_len,
                                 &consumed)
        || !bencode_dict_get(info, info_len, "piece length", &field, &field_len)
        || !read_size(field, field_len, &parsed.piece_size)
        || parsed.piece_size == 0
        || !bencode_dict_get(info, info_len, "pieces", &field, &field_len)
        || !bencode_read_string(field, field_len, &parsed.piece_hashes,
                                 &hashes_len, &consumed)
        || hashes_len % 20 != 0
        || !read_total_size(info, info_len, &parsed)) {
        return 0;
    }

    parsed.piece_count = hashes_len / 20;
    if (bencode_dict_get(info, info_len, "private", &field, &field_len)) {
        int64_t value;
        if (!bencode_read_int(field, field_len, &value, &consumed)
            || (value != 0 && value != 1)) {
            return 0;
        }
        parsed.private_torrent = value == 1;
    }
    uint64_t expected = parsed.total_size / parsed.piece_size
                        + (parsed.total_size % parsed.piece_size != 0);
    if (parsed.piece_count != expected) {
        return 0;
    }
    sha1CalculateHash(parsed.info_hash, info, info_len);
    parsed.metainfo = buf;
    parsed.metainfo_len = len;
    *result = parsed;
    return 1;
}

int torrent_next_file(const TorrentInfo *info, size_t *cursor, TorrentFile *file)
{
    if (!info->multi_file || *cursor >= info->file_list_len - 1) {
        return 0;
    }
    const unsigned char *entry = info->file_list + *cursor, *field;
    size_t entry_len, field_len;
    if (!bencode_skip(entry, info->file_list_len - *cursor, &entry_len)
        || !bencode_dict_get(entry, entry_len, "length", &field, &field_len)
        || !read_size(field, field_len, &file->size)
        || !bencode_dict_get(entry, entry_len, "path", &file->path, &file->path_len)
        || file->path_len < 3 || file->path[0] != 'l') {
        return -1;
    }
    *cursor += entry_len;
    return 1;
}

uint64_t torrent_piece_length(const TorrentInfo *info, size_t index)
{
    if (index >= info->piece_count) {
        return 0;
    }
    uint64_t remaining = info->total_size - index * info->piece_size;
    return remaining < info->piece_size ? remaining : info->piece_size;
}

int torrent_verify_piece(const TorrentInfo *info, size_t index,
                         const unsigned char *data, size_t len)
{
    return len != 0 && len == torrent_piece_length(info, index)
           && torrent_verify_metadata(info->piece_hashes + index * 20, data, len);
}
