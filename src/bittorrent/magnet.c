#include "magnet.h"
#include "dht.h"
#include "platform/interrupt.h"
#include "peer.h"

#include "platform/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <strings.h>
#include <unistd.h>

#include "platform/storage.h"

enum { URL_LIMIT = 32, EXPLICIT_PEER_LIMIT = 32, SOURCE_LIMIT = 256, LOOKUP_WORKERS = 8 };
static const TrackerTransfer unknown_transfer = {.left = 16 * 1024};

typedef struct {
    char *trackers[URL_LIMIT];
    char *webseeds[URL_LIMIT];
    size_t tracker_count, webseed_count, explicit_count;
    PeerAddress explicit_peers[EXPLICIT_PEER_LIMIT];
    unsigned char hash[20];
    int has_hash;
} Magnet;

typedef struct {
    PeerAddress address;
    uint64_t retry_at;
    unsigned failures;
    int in_use;
} Source;

typedef struct {
    Mutex lock;
    const TorrentInfo *info;
    const unsigned char *id;
    DownloadProgress *progress;
    uint64_t deadline;
    Source sources[SOURCE_LIMIT];
    size_t count;
    atomic_bool done;
    unsigned char *metadata;
    size_t size;
    PeerAddress winner;
} Search;

int magnet_input(const char *input)
{
    return strncasecmp(input, "magnet:", 7) == 0;
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static char *decode_value(const char *start, size_t len)
{
    char *decoded = malloc(len + 1);
    if (decoded == NULL) {
        return NULL;
    }
    size_t used = 0;
    for (size_t i = 0; i < len; ++i) {
        int c = (unsigned char)start[i];
        if (c == '%') {
            if (len - i < 3) {
                free(decoded);
                return NULL;
            }
            int high = hex_digit(start[i + 1]), low = hex_digit(start[i + 2]);
            if (high < 0 || low < 0) {
                free(decoded);
                return NULL;
            }
            c = high * 16 + low;
            i += 2;
        }
        if (c == 0) {
            free(decoded);
            return NULL;
        }
        decoded[used++] = (char)c;
    }
    decoded[used] = '\0';
    return decoded;
}

static int decode_hash(const char *text, unsigned char hash[20])
{
    size_t len = strlen(text);
    if (len == 40) {
        for (size_t i = 0; i < 20; ++i) {
            int high = hex_digit(text[2 * i]), low = hex_digit(text[2 * i + 1]);
            if (high < 0 || low < 0) {
                return 0;
            }
            hash[i] = (unsigned char)(high * 16 + low);
        }
        return 1;
    }
    if (len != 32) {
        return 0;
    }
    unsigned bits = 0, acc = 0;
    size_t used = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i] | 0x20;
        unsigned value;
        if (c >= 'a' && c <= 'z') {
            value = c - 'a';
        } else if (c >= '2' && c <= '7') {
            value = c - '2' + 26;
        } else {
            return 0;
        }
        acc = (acc << 5) | value;
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            hash[used++] = (unsigned char)(acc >> bits);
        }
    }
    return 1;
}

static int parse_address(const char *value, PeerAddress *address)
{
    const char *start = value, *end, *port;
    if (*start == '[') {
        ++start;
        end = strchr(start, ']');
        if (end == NULL || end[1] != ':') {
            return 0;
        }
        port = end + 2;
    } else {
        end = strchr(start, ':');
        if (end == NULL) {
            return 0;
        }
        port = end + 1;
    }
    size_t host_len = (size_t)(end - start), port_len = strlen(port);
    if (host_len == 0 || host_len >= sizeof address->host || port_len == 0
        || port_len >= sizeof address->port || strspn(port, "0123456789") != port_len) {
        return 0;
    }
    unsigned long number = strtoul(port, NULL, 10);
    if (number == 0 || number > 65535
        || strspn(start, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:%_") < host_len) {
        return 0;
    }
    memcpy(address->host, start, host_len);
    address->host[host_len] = '\0';
    snprintf(address->port, sizeof address->port, "%lu", number);
    return 1;
}

static int parse_magnet(const char *uri, Magnet *magnet)
{
    if (strncasecmp(uri, "magnet:?", 8) != 0) {
        return 0;
    }
    for (const char *param = uri + 8; *param != '\0';) {
        size_t len = strcspn(param, "&#");
        const char *equals = memchr(param, '=', len);
        if (equals != NULL) {
            size_t key = (size_t)(equals - param);
            int xt = key == 2 && memcmp(param, "xt", key) == 0;
            int tracker = key == 2 && memcmp(param, "tr", key) == 0;
            int webseed = key == 2 && memcmp(param, "ws", key) == 0;
            int peer = key == 4 && memcmp(param, "x.pe", key) == 0;
            if (xt || tracker || webseed || peer) {
                char *value = decode_value(equals + 1, len - key - 1);
                if (value == NULL) {
                    return 0;
                }
                if (xt && strncasecmp(value, "urn:btih:", 9) == 0) {
                    unsigned char hash[20];
                    if (!decode_hash(value + 9, hash)
                        || (magnet->has_hash && memcmp(hash, magnet->hash, sizeof hash) != 0)) {
                        free(value);
                        return 0;
                    }
                    memcpy(magnet->hash, hash, sizeof hash);
                    magnet->has_hash = 1;
                } else if (tracker && *value != '\0' && magnet->tracker_count < URL_LIMIT) {
                    magnet->trackers[magnet->tracker_count++] = value;
                    value = NULL;
                } else if (webseed && *value != '\0' && magnet->webseed_count < URL_LIMIT) {
                    magnet->webseeds[magnet->webseed_count++] = value;
                    value = NULL;
                } else if (peer && magnet->explicit_count < EXPLICIT_PEER_LIMIT
                           && parse_address(value, &magnet->explicit_peers[magnet->explicit_count])) {
                    ++magnet->explicit_count;
                }
                free(value);
            }
        }
        param += len;
        if (*param != '&') {
            break;
        }
        ++param;
    }
    return magnet->has_hash;
}

static void free_magnet(Magnet *magnet)
{
    for (size_t i = 0; i < magnet->tracker_count; ++i) {
        free(magnet->trackers[i]);
    }
    for (size_t i = 0; i < magnet->webseed_count; ++i) {
        free(magnet->webseeds[i]);
    }
}

static char *encode_string(char *out, const char *text)
{
    size_t len = strlen(text);
    out += sprintf(out, "%zu:", len);
    memcpy(out, text, len);
    return out + len;
}

static unsigned char *build_metainfo(const Magnet *magnet, const unsigned char *info,
                                     size_t info_len, size_t *size)
{
    size_t capacity = info_len + 64;
    for (size_t i = 0; i < magnet->tracker_count; ++i) {
        capacity += strlen(magnet->trackers[i]) + 24;
    }
    for (size_t i = 0; i < magnet->webseed_count; ++i) {
        capacity += strlen(magnet->webseeds[i]) + 24;
    }
    char *buf = malloc(capacity);
    if (buf == NULL) {
        return NULL;
    }
    char *out = buf;
    *out++ = 'd';
    if (magnet->tracker_count != 0) {
        memcpy(out, "13:announce-listl", sizeof "13:announce-listl" - 1);
        out += sizeof "13:announce-listl" - 1;
        for (size_t i = 0; i < magnet->tracker_count; ++i) {
            *out++ = 'l';
            out = encode_string(out, magnet->trackers[i]);
            *out++ = 'e';
        }
        *out++ = 'e';
    }
    if (info != NULL) {
        memcpy(out, "4:info", 6);
        out += 6;
        memcpy(out, info, info_len);
        out += info_len;
    }
    if (magnet->webseed_count != 0) {
        memcpy(out, "8:url-listl", sizeof "8:url-listl" - 1);
        out += sizeof "8:url-listl" - 1;
        for (size_t i = 0; i < magnet->webseed_count; ++i) {
            out = encode_string(out, magnet->webseeds[i]);
        }
        *out++ = 'e';
    }
    *out++ = 'e';
    *size = (size_t)(out - buf);
    return (unsigned char *)buf;
}

static int load_metadata(const Magnet *magnet, const unsigned char *data, size_t len,
                         MagnetDownload *result)
{
    size_t size;
    unsigned char *buf = build_metainfo(magnet, data, len, &size);
    TorrentInfo info;
    if (buf == NULL || !torrent_read(buf, size, &info)
        || memcmp(info.info_hash, magnet->hash, sizeof magnet->hash) != 0) {
        free(buf);
        return 0;
    }
    result->metainfo = buf;
    result->info = info;
    return 1;
}

static const char metadata_directory[] = "sdmc:/switch/nxtor/metadata";
enum { CACHE_PATH_SIZE = sizeof metadata_directory + 1 + 40 + 5 };

static void cache_path(const unsigned char hash[20], char path[CACHE_PATH_SIZE])
{
    char name[41];
    const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 20; ++i) {
        name[2 * i] = hex[hash[i] >> 4];
        name[2 * i + 1] = hex[hash[i] & 15];
    }
    name[sizeof name - 1] = '\0';
    snprintf(path, CACHE_PATH_SIZE, "%s/%s.info", metadata_directory, name);
}

static int read_cache(const char *path, const Magnet *magnet, MagnetDownload *result)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    struct stat info;
    unsigned char *data = NULL;
    int valid = fstat(fd, &info) == 0 && S_ISREG(info.st_mode)
                && info.st_size > 0 && info.st_size <= TORRENT_METADATA_LIMIT
                && (data = malloc((size_t)info.st_size)) != NULL
                && storage_read(fd, data, (size_t)info.st_size);
    close(fd);
    int loaded = valid && torrent_verify_metadata(magnet->hash, data, (size_t)info.st_size)
                 && load_metadata(magnet, data, (size_t)info.st_size, result);
    free(data);
    return loaded;
}

int magnet_info_hash(const char *uri, unsigned char hash[20])
{
    Magnet magnet = {0};
    int valid = parse_magnet(uri, &magnet);
    if (valid)
        memcpy(hash, magnet.hash, sizeof magnet.hash);
    free_magnet(&magnet);
    return valid;
}

int magnet_cache_available(const char *uri)
{
    unsigned char hash[20];
    if (!magnet_info_hash(uri, hash))
        return 0;
    char path[CACHE_PATH_SIZE];
    cache_path(hash, path);
    struct stat info;
    return storage_stat(path, &info) == 0 && S_ISREG(info.st_mode)
           && info.st_size > 0 && info.st_size <= TORRENT_METADATA_LIMIT;
}

int magnet_cached(const char *uri, MagnetDownload *result)
{
    Magnet magnet = {0};
    int loaded = 0;
    if (parse_magnet(uri, &magnet)) {
        char path[CACHE_PATH_SIZE];
        cache_path(magnet.hash, path);
        loaded = read_cache(path, &magnet, result);
    }
    free_magnet(&magnet);
    return loaded;
}

static void write_cache(const char *path, const unsigned char *data, size_t len)
{
    if (!storage_mkdirs(metadata_directory)) {
        return;
    }
    char temp[sizeof metadata_directory + 32];
    int fd = -1;
    for (unsigned attempt = 0; attempt < 8 && fd < 0; ++attempt) {
        unsigned random;
        randomGet(&random, sizeof random);
        snprintf(temp, sizeof temp, "%s/%08x.tmp", metadata_directory, random);
        fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd < 0 && errno != EEXIST) {
            return;
        }
    }
    if (fd < 0) {
        return;
    }
    int saved = storage_write(fd, data, len) && fsync(fd) == 0;
    saved = close(fd) == 0 && saved;
    if (saved && rename(temp, path) == 0) {
        return;
    }
    if (saved && errno == EEXIST) {
        struct stat info;
        if (storage_stat(path, &info) == 0 && S_ISREG(info.st_mode)
            && unlink(path) == 0 && rename(temp, path) == 0) {
            return;
        }
    }
    unlink(temp);
}

static void add_source(void *context, const PeerAddress *address)
{
    Search *search = context;
    mutexLock(&search->lock);
    size_t i = 0;
    while (i < search->count && !peer_address_equal(&search->sources[i].address, address)) {
        ++i;
    }
    if (i == search->count && search->count < SOURCE_LIMIT) {
        search->sources[search->count++].address = *address;
        progress_add_peers(search->progress, 1);
    }
    mutexUnlock(&search->lock);
}

static int search_done(void *context)
{
    Search *search = context;
    return interrupted() || monotonic_ms() >= search->deadline
           || atomic_load(&search->done);
}

static Source *take_source(Search *search)
{
    uint64_t now = monotonic_ms();
    Source *result = NULL;
    mutexLock(&search->lock);
    for (size_t i = 0; i < search->count; ++i) {
        Source *source = &search->sources[i];
        if (!source->in_use && source->retry_at <= now) {
            source->in_use = 1;
            result = source;
            break;
        }
    }
    mutexUnlock(&search->lock);
    return result;
}

static void fetch_worker(void *context)
{
    Search *search = context;
    while (!search_done(search)) {
        Source *source = take_source(search);
        if (source == NULL) {
            break;
        }
        unsigned char *metadata = NULL;
        size_t len = 0;
        const char *error = peer_fetch_metadata(search->info, &source->address, search->id,
                                                 search_done, search, &metadata, &len);
        mutexLock(&search->lock);
        if (error == NULL && search->metadata == NULL) {
            search->metadata = metadata;
            search->size = len;
            search->winner = source->address;
            atomic_store(&search->done, true);
        } else {
            free(metadata);
            if (error != NULL && !search_done(search)) {
                progress_log(search->progress, 1, "Magnet peer %s, port %s: %s\n",
                             source->address.host, source->address.port, error);
            }
        }
        source->retry_at = monotonic_ms() + (5000u << source->failures);
        if (source->failures < 4) {
            ++source->failures;
        }
        source->in_use = 0;
        mutexUnlock(&search->lock);
    }
}

static void fetch_metadata(Search *search, size_t limit)
{
    size_t ready = 0;
    uint64_t now = monotonic_ms();
    for (size_t i = 0; i < search->count; ++i) {
        ready += search->sources[i].retry_at <= now;
    }
    if (ready == 0) {
        return;
    }
    progress_phase(search->progress, "Getting magnet metadata");
    Worker *workers[LOOKUP_WORKERS - 1];
    size_t count = 0;
    for (size_t i = 1; i < limit && i < ready; ++i) {
        Worker *worker = worker_start(fetch_worker, search);
        if (worker != NULL) {
            workers[count++] = worker;
        }
    }
    fetch_worker(search);
    for (size_t i = 0; i < count; ++i) {
        worker_join(workers[i]);
    }
}

static void promote_peer(TrackerPeers *peers, const PeerAddress *address)
{
    size_t index = 0;
    while (index < peers->count && !peer_address_equal(&peers->addresses[index], address)) {
        ++index;
    }
    if (index == peers->count && peers->count < TRACKER_PEER_LIMIT) {
        ++peers->count;
    }
    if (index == TRACKER_PEER_LIMIT) {
        --index;
    }
    memmove(&peers->addresses[1], &peers->addresses[0], index * sizeof *peers->addresses);
    peers->addresses[0] = *address;
}

static void add_discovered_peers(TrackerPeers *peers, const Search *search)
{
    promote_peer(peers, &search->winner);
    for (size_t i = 0; i < search->count && peers->count < TRACKER_PEER_LIMIT; ++i) {
        const PeerAddress *address = &search->sources[i].address;
        size_t j = 0;
        while (j < peers->count && !peer_address_equal(&peers->addresses[j], address)) {
            ++j;
        }
        if (j == peers->count) {
            peers->addresses[peers->count++] = *address;
        }
    }
}

static void resolve_sources(Search *search, const Magnet *magnet, MagnetDownload *result,
                            SwarmOptions options)
{
    tracker_discover(search->info, result->id, &result->peers, unknown_transfer);
    for (size_t i = 0; i < result->peers.count; ++i) {
        add_source(search, &result->peers.addresses[i]);
    }
    for (size_t i = 0; i < magnet->explicit_count; ++i) {
        add_source(search, &magnet->explicit_peers[i]);
    }
    size_t workers = options.peer_limit < LOOKUP_WORKERS ? options.peer_limit : LOOKUP_WORKERS;
    uint64_t next_dht = 0;
    while (!search_done(search)) {
        fetch_metadata(search, workers);
        if (search_done(search)) {
            break;
        }
        if (options.dht && monotonic_ms() >= next_dht) {
            progress_phase(search->progress, "Finding magnet peers through DHT");
            dht_find_peers(search->info, add_source, search_done, search);
            next_dht = monotonic_ms() + 15000;
            continue;
        }
        tracker_refresh(search->info, result->id, &result->peers, unknown_transfer,
                        add_source, search);
        if (search->count == 0 && result->peers.trackers == NULL && !options.dht) {
            break;
        }
        sleep_ms(250);
    }
}

int magnet_resolve(const char *uri, SwarmOptions options, DownloadProgress *progress,
                   MagnetDownload *result)
{
    Magnet magnet = {0};
    if (!parse_magnet(uri, &magnet)) {
        progress_log(progress, 0,
                     "Invalid magnet link. A valid BitTorrent v1 xt=urn:btih hash is required.\n");
        free_magnet(&magnet);
        return 0;
    }
    if (!peer_make_id(result->id)) {
        progress_log(progress, 0, "Could not generate a peer ID.\n");
        free_magnet(&magnet);
        return 0;
    }

    char path[CACHE_PATH_SIZE];
    cache_path(magnet.hash, path);
    if (read_cache(path, &magnet, result)) {
        if (!result->info.private_torrent) {
            for (size_t i = 0; i < magnet.explicit_count; ++i) {
                promote_peer(&result->peers, &magnet.explicit_peers[i]);
            }
        }
        progress_phase(progress, "Magnet metadata loaded from cache");
        free_magnet(&magnet);
        return 1;
    }

    progress_phase(progress, "Finding magnet peers");
    TorrentInfo bootstrap_info = {0};
    memcpy(bootstrap_info.info_hash, magnet.hash, sizeof magnet.hash);
    result->bootstrap = build_metainfo(&magnet, NULL, 0, &bootstrap_info.metainfo_len);
    bootstrap_info.metainfo = result->bootstrap;
    result->info = bootstrap_info;
    Search *search = calloc(1, sizeof *search);
    if (result->bootstrap == NULL || search == NULL) {
        progress_log(progress, 0, "Could not initialize the magnet lookup.\n");
        free(search);
        free_magnet(&magnet);
        return 0;
    }

    search->info = &bootstrap_info;
    search->id = result->id;
    search->progress = progress;
    search->deadline = monotonic_ms() + (uint64_t)options.idle_seconds * 1000;
    mutexInit(&search->lock);
    atomic_init(&search->done, false);
    resolve_sources(search, &magnet, result, options);

    int success = search->metadata != NULL && !interrupted()
                  && load_metadata(&magnet, search->metadata, search->size, result);
    if (success) {
        write_cache(path, search->metadata, search->size);
        if (result->info.private_torrent) {
            /* The flag is only known once the info dictionary has been verified. */
            tracker_finish(&bootstrap_info, result->id, &result->peers, unknown_transfer, 0);
            result->peers.count = 0;
        } else {
            add_discovered_peers(&result->peers, search);
        }
        progress_phase(search->progress, "Magnet metadata verified");
    } else if (!interrupted()) {
        progress_log(search->progress, 0, search->metadata == NULL
                     ? "Could not retrieve verified metadata for the magnet.\n"
                     : "The magnet metadata could not be loaded as a BitTorrent v1 torrent.\n");
    }
    free(search->metadata);
    free(search);
    free_magnet(&magnet);
    return success;
}

void magnet_release(MagnetDownload *magnet)
{
    tracker_finish(&magnet->info, magnet->id, &magnet->peers, unknown_transfer, 0);
    free(magnet->bootstrap);
    free(magnet->metainfo);
}
