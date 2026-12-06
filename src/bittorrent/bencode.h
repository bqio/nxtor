#pragma once

#include <stddef.h>
#include <stdint.h>

int bencode_read_string(const unsigned char *buf, size_t len,
                        const unsigned char **data, size_t *data_len,
                        size_t *consumed);
int bencode_read_int(const unsigned char *buf, size_t len,
                     int64_t *value, size_t *consumed);

/* Validate one value and report its encoded length. */
int bencode_skip(const unsigned char *buf, size_t len, size_t *consumed);

/* Find a key in a dictionary already validated by bencode_skip. */
int bencode_dict_get(const unsigned char *buf, size_t len, const char *key,
                     const unsigned char **value, size_t *value_len);

/* Network messages may contain dictionary keys in arbitrary order. */
int bencode_network_skip(const unsigned char *buf, size_t len, size_t *consumed);
int bencode_network_dict(const unsigned char *buf, size_t len);
int bencode_network_get(const unsigned char *buf, size_t len, const char *key,
                        const unsigned char **value, size_t *value_len);
