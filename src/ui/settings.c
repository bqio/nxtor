#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

int switch_keyboard(const char *label, const char *initial, char *out, size_t capacity)
{
    SwkbdConfig config;
    if (R_FAILED(swkbdCreate(&config, 0))) {
        return 0;
    }
    swkbdConfigMakePresetDefault(&config);
    swkbdConfigSetHeaderText(&config, label);
    swkbdConfigSetInitialText(&config, initial);
    Result result = swkbdShow(&config, out, capacity);
    swkbdClose(&config);
    return R_SUCCEEDED(result) && out[0] != '\0';
}

int switch_sd_path(const char *text, char *path, size_t capacity)
{
    const char *prefix = strncmp(text, "sdmc:/", 6) == 0 ? "" : text[0] == '/' ? "sdmc:" : "sdmc:/";
    int length = snprintf(path, capacity, "%s%s", prefix, text);
    return length > 0 && (size_t)length < capacity;
}

static unsigned number(const char *text, unsigned max)
{
    if (text == NULL || text[0] == '\0' || text[strspn(text, "0123456789")] != '\0') {
        return 0;
    }
    unsigned long value = strtoul(text, NULL, 10);
    return value <= max ? (unsigned)value : 0;
}

static int parse_peer(const char *text, PeerAddress *peer)
{
    const char *colon = text == NULL ? NULL : strrchr(text, ':');
    if (colon == NULL || colon == text) {
        return 0;
    }
    unsigned port = number(colon + 1, 65535);
    const char *host_end = colon;
    if (*text == '[' && colon[-1] == ']') {
        ++text;
        --host_end;
    }
    size_t len = (size_t)(host_end - text);
    if (port == 0 || len == 0 || len >= sizeof peer->host) {
        return 0;
    }
    memcpy(peer->host, text, len);
    peer->host[len] = '\0';
    snprintf(peer->port, sizeof peer->port, "%u", port);
    return 1;
}

SwitchOptions switch_default_options(void)
{
    return (SwitchOptions){.swarm = {
        .peer_limit = DEFAULT_DOWNLOAD_PEERS, .dht = 1, .pex = 1, .webseed = 1,
        .idle_seconds = DEFAULT_IDLE_SECONDS
    }};
}

int switch_parse_settings(char *text, SwitchOptions *result)
{
    SwitchOptions settings = switch_default_options();
    const char spaces[] = " \t";
    char *next;
    for (char *option = strtok_r(text, spaces, &next); option != NULL;
         option = strtok_r(NULL, spaces, &next)) {
        if (strcmp(option, "--no-dht") == 0) {
            settings.swarm.dht = 0;
        } else if (strcmp(option, "--no-pex") == 0) {
            settings.swarm.pex = 0;
        } else if (strcmp(option, "--peers") == 0) {
            settings.swarm.peer_limit = number(strtok_r(NULL, spaces, &next), MAX_DOWNLOAD_PEERS);
            if (settings.swarm.peer_limit == 0) {
                return 0;
            }
        } else if (strcmp(option, "--idle-timeout") == 0) {
            settings.swarm.idle_seconds = number(strtok_r(NULL, spaces, &next), 3600);
            if (settings.swarm.idle_seconds == 0) {
                return 0;
            }
        } else if (strcmp(option, "--peer") == 0) {
            if (!parse_peer(strtok_r(NULL, spaces, &next), &settings.peer)) {
                return 0;
            }
        } else {
            return 0;
        }
    }
    *result = settings;
    return 1;
}
