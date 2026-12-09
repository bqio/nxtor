#pragma once

#include <stddef.h>
#include <stdint.h>
#include "platform/interrupt.h"
#include "swarm.h"
#include "torrent.h"

typedef struct {
    char phase[96];
    char message[256];
    char source_error[256];
    uint64_t received, verified, size;
    size_t active, peers;
    size_t checked_pieces, check_total;
    uint16_t listen_port;
} SwitchStatus;

void switch_progress_init(void);
SwitchStatus switch_status(void);

typedef struct {
    SwarmOptions swarm;
    PeerAddress peer;
    int exact_output;
    int managed_output;
    int allow_large_files;
    int listen_only;
} SwitchOptions;

int switch_download(const char *input, const char *destination, SwitchOptions options);
/* Checks whether a local metainfo file or magnet cache entry is present. */
int switch_download_metadata_available(const char *input);
/* Returns the buffer backing info. The caller frees it after using info. */
unsigned char *switch_read_download_metadata(const char *input, TorrentInfo *info);
const char *switch_delete_download(const char *input, const char *destination, SwitchOptions options, int complete);
/* Returns the target path. The caller frees it. */
char *switch_download_target(const char *input, const char *destination, SwitchOptions options, int complete);
/* Resolves a file from the already-read metadata of a completed download. */
char *switch_download_file_path(const TorrentInfo *info, const TorrentFile *file,
                                const char *destination, SwitchOptions options);
