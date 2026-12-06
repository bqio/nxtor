#include "pex.h"
#include "bencode.h"

#include <stdio.h>
#include <string.h>

int pex_handshake_id(const unsigned char *data, size_t len)
{
    const unsigned char *mapping, *entry;
    size_t mapping_len, entry_len, consumed;
    int64_t id;
    if (!bencode_network_dict(data, len)
        || !bencode_network_get(data, len, "m", &mapping, &mapping_len)
        || !bencode_network_get(mapping, mapping_len, "ut_pex", &entry, &entry_len)
        || !bencode_read_int(entry, entry_len, &id, &consumed)
        || id < 0 || id > 255) {
        return -1;
    }
    return (int)id;
}

static void receive_family(PexSource *source, const unsigned char *dict, size_t len,
                            const char *key, size_t stride, PeerAddressSink sink,
                            void *context)
{
    const unsigned char *entry, *value;
    size_t entry_len, value_len, consumed;
    if (!bencode_network_get(dict, len, key, &entry, &entry_len)
        || !bencode_read_string(entry, entry_len, &value, &value_len, &consumed)
        || value_len % stride != 0) {
        return;
    }

    for (size_t pos = 0; pos < value_len && source->count < PEX_SOURCE_LIMIT; pos += stride) {
        const unsigned char *bytes = value + pos;
        size_t host_len = stride - 2, previous = 0;
        for (; previous < source->count; ++previous) {
            const PexContact *host = &source->hosts[previous];
            if (host->len == host_len && memcmp(host->bytes, bytes, host_len) == 0) {
                break;
            }
        }
        PeerAddress address;
        if (previous == source->count && peer_address_decode(bytes, stride, &address)) {
            PexContact *host = &source->hosts[source->count++];
            host->len = host_len;
            memcpy(host->bytes, bytes, host_len);
            sink(context, &address);
        }
    }
}

void pex_receive(PexSource *source, const unsigned char *data, size_t len,
                 PeerAddressSink sink, void *context)
{
    if (source->count < PEX_SOURCE_LIMIT && bencode_network_dict(data, len)) {
        receive_family(source, data, len, "added", 6, sink, context);
        receive_family(source, data, len, "added6", 18, sink, context);
    }
}

static int contains(const PexContacts *list, const PexContact *contact)
{
    for (size_t i = 0; i < list->count; ++i) {
        if (list->contacts[i].len == contact->len
            && memcmp(list->contacts[i].bytes, contact->bytes, contact->len) == 0) {
            return 1;
        }
    }
    return 0;
}

static size_t append_delta(unsigned char *output, const char *key, size_t width,
                            const PexContacts *list, const PexContacts *subtract)
{
    unsigned char compact[PEX_CONTACT_LIMIT * 18];
    size_t len = 0;
    for (size_t i = 0; i < list->count; ++i) {
        const PexContact *contact = &list->contacts[i];
        if (contact->len == width && !contains(subtract, contact)) {
            memcpy(compact + len, contact->bytes, width);
            len += width;
        }
    }
    if (len == 0) {
        return 0;
    }
    int header = sprintf((char *)output, "%zu:%s%zu:", strlen(key), key, len);
    memcpy(output + header, compact, len);
    return (size_t)header + len;
}

size_t pex_delta(PexContacts *previous, const PeerAddress *addresses, size_t count,
                 const PeerAddress *self, unsigned char output[PEX_MESSAGE_CAPACITY])
{
    PexContacts current = {0};
    for (size_t i = 0; i < count && current.count < PEX_CONTACT_LIMIT; ++i) {
        PexContact contact = {0};
        contact.len = peer_address_encode(&addresses[i], contact.bytes);
        if (contact.len != 0 && !peer_address_equal(&addresses[i], self)
            && !contains(&current, &contact)) {
            current.contacts[current.count++] = contact;
        }
    }

    size_t pos = 1;
    output[0] = 'd';
    pos += append_delta(output + pos, "added", 6, &current, previous);
    pos += append_delta(output + pos, "added6", 18, &current, previous);
    pos += append_delta(output + pos, "dropped", 6, previous, &current);
    pos += append_delta(output + pos, "dropped6", 18, previous, &current);
    *previous = current;
    if (pos == 1) {
        return 0;
    }
    output[pos++] = 'e';
    return pos;
}
