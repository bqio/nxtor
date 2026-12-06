#pragma once

#include <stddef.h>

enum { INPUT_LIMIT = 32768 };

typedef struct {
    char **paths;
    size_t count;
} InputList;

/* Returns -1 on allocation failure or the number of directories opened. */
int input_list_load(InputList *list, const char *const *directories, size_t count);
void input_list_free(InputList *list);
int input_is_magnet_file(const char *path);
int input_read_magnet(const char *path, char out[INPUT_LIMIT]);
