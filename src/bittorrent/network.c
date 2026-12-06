#include "network.h"

#include <errno.h>

int socket_wait(int socket, short events, int timeout_ms)
{
    struct pollfd ready = {.fd = socket, .events = events};
    int result = poll(&ready, 1, timeout_ms);
    if (result > 0 && (ready.revents & POLLNVAL)) {
        errno = EBADF;
        return -1;
    }
    return result;
}
