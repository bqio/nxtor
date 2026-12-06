#include "storage.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int storage_stat(const char *path, struct stat *result)
{
#ifdef __SWITCH__
    return stat(path, result);
#else
    return lstat(path, result);
#endif
}

int storage_is_file(const char *path)
{
    struct stat info;
    return storage_stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

int storage_mkdirs(const char *path)
{
    char *copy = strdup(path);
    if (copy == NULL) {
        return 0;
    }
    char *start = strncmp(copy, "sdmc:/", 6) == 0 ? copy + 6 : copy + (copy[0] == '/');
    int ok = 1;
    for (char *sep = strchr(start, '/'); sep != NULL && ok; sep = strchr(sep + 1, '/')) {
        *sep = '\0';
        if (sep != start) {
            ok = mkdir(copy, 0777) == 0 || errno == EEXIST;
        }
        *sep = '/';
    }
    ok = ok && (mkdir(copy, 0777) == 0 || errno == EEXIST);
    free(copy);
    return ok;
}

int storage_seek(int fd, uint64_t offset)
{
    off_t position = (off_t)offset;
    return position >= 0 && (uint64_t)position == offset && lseek(fd, position, SEEK_SET) == position;
}

int storage_read(int fd, void *data, size_t len)
{
    unsigned char *out = data;
    while (len != 0) {
        ssize_t n = read(fd, out, len < 256 * 1024 ? len : 256 * 1024);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        out += n;
        len -= (size_t)n;
    }
    return 1;
}

int storage_write(int fd, const void *data, size_t len)
{
    const unsigned char *in = data;
    while (len != 0) {
        ssize_t n = write(fd, in, len < 256 * 1024 ? len : 256 * 1024);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        in += n;
        len -= (size_t)n;
    }
    return 1;
}
