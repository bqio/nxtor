#pragma once

#include "torrent.h"
#include "progress.h"

typedef struct DownloadOutput DownloadOutput;

/* Exact path and destination directory are mutually exclusive. */
DownloadOutput *output_open(const TorrentInfo *info, const char *path, const char *directory,
                            int split_large_files, DownloadProgress *progress, DownloadTimings *timings);
int output_has_piece(const DownloadOutput *output, size_t index);
uint64_t output_verified_bytes(const DownloadOutput *output);
int output_check_space(const DownloadOutput *output, DownloadProgress *progress);
size_t output_verified_pieces(const DownloadOutput *output);
int output_write_piece(DownloadOutput *output, size_t index,
                       const unsigned char *data, size_t len);
int output_write_pieces(DownloadOutput *output, size_t index, size_t count,
                        const unsigned char *data, size_t len);
int output_finish(DownloadOutput *output, int commit, int clean_pause);
int output_delete(const TorrentInfo *info, const char *path, const char *directory, int complete);
int output_delete_partial(const char *path, const char *directory, const unsigned char hash[20]);
char *output_target_path(const TorrentInfo *info, const char *path, const char *directory, int complete);
char *output_find_partial(const char *path, const char *directory, const unsigned char hash[20]);
/* Resolves a validated metainfo path beneath the download's root. The caller frees it. */
char *output_file_path(const char *target, const TorrentFile *file);
