#include "bencode.h"

#include <string.h>

int bencode_read_string(const unsigned char *buf, size_t len,
                        const unsigned char **data, size_t *data_len,
                        size_t *consumed)
{
    size_t pos = 0;
    size_t length = 0;

    while (pos < len && buf[pos] >= '0' && buf[pos] <= '9') {
        size_t digit = (size_t)(buf[pos] - '0');
        if (length > (SIZE_MAX - digit) / 10) {
            return 0;
        }
        length = length * 10 + digit;
        ++pos;
    }

    if (pos == 0 || pos == len || buf[pos] != ':') {
        return 0;
    }
    ++pos;

    if (length > len - pos) {
        return 0;
    }

    *data = buf + pos;
    *data_len = length;
    *consumed = pos + length;
    return 1;
}

int bencode_read_int(const unsigned char *buf, size_t len,
                     int64_t *value, size_t *consumed)
{
    if (len < 3 || buf[0] != 'i') {
        return 0;
    }

    int negative = buf[1] == '-';
    size_t pos = negative ? 2 : 1;
    size_t first_digit = pos;
    uint64_t limit = (uint64_t)INT64_MAX + (unsigned)negative;
    uint64_t magnitude = 0;

    while (pos < len && buf[pos] >= '0' && buf[pos] <= '9') {
        uint64_t digit = (uint64_t)(buf[pos] - '0');
        if (magnitude > (limit - digit) / 10) {
            return 0;
        }
        magnitude = magnitude * 10 + digit;
        ++pos;
    }

    if (pos == first_digit || pos == len || buf[pos] != 'e') {
        return 0;
    }
    if (buf[first_digit] == '0' && (negative || pos - first_digit > 1)) {
        return 0;
    }

    if (negative && magnitude == limit) {
        *value = INT64_MIN;
    } else {
        *value = negative ? -(int64_t)magnitude : (int64_t)magnitude;
    }
    *consumed = pos + 1;
    return 1;
}

static int skip_value(const unsigned char *buf, size_t len, size_t *consumed,
                      unsigned depth, int sorted)
{
    if (len == 0 || depth == 64) {
        return 0;
    }
    if (buf[0] == 'i') {
        int64_t value;
        return bencode_read_int(buf, len, &value, consumed);
    }
    if (buf[0] != 'l' && buf[0] != 'd') {
        const unsigned char *data;
        size_t data_len;
        return bencode_read_string(buf, len, &data, &data_len, consumed);
    }

    const unsigned char *previous_key = NULL;
    size_t previous_len = 0;
    size_t pos = 1;

    while (pos < len && buf[pos] != 'e') {
        size_t item_len;
        if (buf[0] == 'd') {
            const unsigned char *key;
            size_t key_len;
            if (!bencode_read_string(buf + pos, len - pos, &key, &key_len,
                                     &item_len)) {
                return 0;
            }
            if (sorted && previous_key != NULL) {
                size_t prefix_len = previous_len < key_len ? previous_len : key_len;
                int order = memcmp(previous_key, key, prefix_len);
                if (order > 0 || (order == 0 && previous_len >= key_len)) {
                    return 0;
                }
            }
            previous_key = key;
            previous_len = key_len;
            pos += item_len;
        }
        if (!skip_value(buf + pos, len - pos, &item_len, depth + 1, sorted)) {
            return 0;
        }
        pos += item_len;
    }

    if (pos == len) {
        return 0;
    }
    *consumed = pos + 1;
    return 1;
}

int bencode_skip(const unsigned char *buf, size_t len, size_t *consumed)
{
    return skip_value(buf, len, consumed, 0, 1);
}

static int dict_get(const unsigned char *buf, size_t len, const char *key,
                     const unsigned char **value, size_t *value_len, int sorted)
{
    if (len < 2 || buf[0] != 'd') {
        return 0;
    }

    size_t wanted_len = strlen(key);
    size_t pos = 1;

    while (pos < len && buf[pos] != 'e') {
        const unsigned char *entry_key;
        size_t entry_len, encoded_len;
        if (!bencode_read_string(buf + pos, len - pos, &entry_key, &entry_len,
                                 &encoded_len)) {
            return 0;
        }
        pos += encoded_len;
        if (!skip_value(buf + pos, len - pos, &encoded_len, 0, sorted)) {
            return 0;
        }
        if (entry_len == wanted_len && memcmp(entry_key, key, wanted_len) == 0) {
            *value = buf + pos;
            *value_len = encoded_len;
            return 1;
        }
        pos += encoded_len;
    }

    return 0;
}

int bencode_dict_get(const unsigned char *buf, size_t len, const char *key,
                     const unsigned char **value, size_t *value_len)
{
    return dict_get(buf, len, key, value, value_len, 1);
}

int bencode_network_dict(const unsigned char *buf, size_t len)
{
    size_t consumed;
    return len > 0 && buf[0] == 'd' && bencode_network_skip(buf, len, &consumed) && consumed == len;
}

int bencode_network_skip(const unsigned char *buf, size_t len, size_t *consumed)
{
    return skip_value(buf, len, consumed, 0, 0);
}

int bencode_network_get(const unsigned char *buf, size_t len, const char *key,
                        const unsigned char **value, size_t *value_len)
{
    return dict_get(buf, len, key, value, value_len, 0);
}
