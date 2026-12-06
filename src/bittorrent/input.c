#include "input.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static int ends_with(const char *text, const char *extension)
{
    size_t length = strlen(text), tail = strlen(extension);
    return length >= tail && strcasecmp(text + length - tail, extension) == 0;
}

int input_is_magnet_file(const char *path)
{
    const char *name = strrchr(path, '/');
    name = name == NULL ? path : name + 1;
    return strcasecmp(name, "magnet.txt") == 0 || ends_with(name, ".magnet");
}

static int compare_paths(const void *left, const void *right)
{
    const char *a = *(char *const *)left, *b = *(char *const *)right;
    int order = strcasecmp(a, b);
    return order != 0 ? order : strcmp(a, b);
}

int input_list_load(InputList *list, const char *const *directories, size_t count)
{
    int scanned = 0;
    size_t capacity = 0;
    for (size_t i = 0; i < count; ++i) {
        DIR *dir = opendir(directories[i]);
        if (dir == NULL) {
            continue;
        }
        ++scanned;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (!ends_with(entry->d_name, ".torrent") && !input_is_magnet_file(entry->d_name)) {
                continue;
            }
            char path[1024];
            size_t len = strlen(directories[i]);
            int size = snprintf(path, sizeof path, "%s%s%s", directories[i],
                                len != 0 && directories[i][len - 1] == '/' ? "" : "/",
                                entry->d_name);
            struct stat info;
            if (size < 0 || (size_t)size >= sizeof path || stat(path, &info) != 0
                || !S_ISREG(info.st_mode)) {
                continue;
            }
            char *copy = strdup(path);
            if (list->count == capacity) {
                size_t next = capacity == 0 ? 16 : capacity * 2;
                char **paths = realloc(list->paths, next * sizeof *paths);
                if (paths == NULL) {
                    free(copy);
                    closedir(dir);
                    return -1;
                }
                list->paths = paths;
                capacity = next;
            }
            if (copy == NULL) {
                closedir(dir);
                return -1;
            }
            list->paths[list->count++] = copy;
        }
        closedir(dir);
    }
    if (list->count > 1) {
        qsort(list->paths, list->count, sizeof *list->paths, compare_paths);
    }
    return scanned;
}

void input_list_free(InputList *list)
{
    for (size_t i = 0; i < list->count; ++i) {
        free(list->paths[i]);
    }
    free(list->paths);
    *list = (InputList){0};
}

int input_read_magnet(const char *path, char out[INPUT_LIMIT])
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return 0;
    }
    int valid = fgets(out, INPUT_LIMIT, file) != NULL;
    if (valid) {
        size_t len = strcspn(out, "\r\n");
        valid = (out[len] != '\0' || (feof(file) && !ferror(file)));
        out[len] = '\0';
        if (len >= 3 && memcmp(out, "\xef\xbb\xbf", 3) == 0) {
            memmove(out, out + 3, len - 2);
        }
        valid = valid && strncasecmp(out, "magnet:?", 8) == 0;
    }
    fclose(file);
    return valid;
}
