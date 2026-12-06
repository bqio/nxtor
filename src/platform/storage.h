#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

int storage_stat(const char *path, struct stat *result);
int storage_is_file(const char *path);
int storage_mkdirs(const char *path);
int storage_seek(int fd, uint64_t offset);
int storage_read(int fd, void *data, size_t len);
int storage_write(int fd, const void *data, size_t len);
