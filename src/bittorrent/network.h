#pragma once

#include <poll.h>

int socket_wait(int socket, short events, int timeout_ms);
