#pragma once

#include "output.h"
#include "progress.h"

int webseed_available(const TorrentInfo *info);
int webseed_download(const TorrentInfo *info, DownloadOutput *output,
                     unsigned char *verified, size_t *completed,
                     uint64_t *downloaded, unsigned idle_seconds, DownloadProgress *progress);
