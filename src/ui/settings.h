#pragma once

#include "bittorrent/client.h"
#include "bittorrent/input.h"

int switch_keyboard(const char *label, const char *initial, char *out, size_t capacity);
int switch_sd_path(const char *text, char *path, size_t capacity);
SwitchOptions switch_default_options(void);
int switch_parse_settings(char *text, SwitchOptions *result);
