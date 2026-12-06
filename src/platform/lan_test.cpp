#include "lan_test.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
    struct Socket {
        int fd;
        ~Socket() { if (fd >= 0) close(fd); }
    };
}

LanTest::~LanTest()
{
    cancel();
    worker_join(worker);
}

bool LanTest::start(const char *host)
{
    in_addr parsed{};
    if (inet_pton(AF_INET, host, &parsed) != 1)
        return false;
    address = host;
    worker = worker_start(run, this);
    return worker != nullptr;
}

void LanTest::run(void *context)
{
    static_cast<LanTest *>(context)->receive();
}

void LanTest::receive()
{
    Socket socket{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in remote{};
    remote.sin_len = sizeof remote;
    remote.sin_family = AF_INET;
    remote.sin_port = htons(port);
    inet_pton(AF_INET, address.c_str(), &remote.sin_addr);
    const int flags = socket.fd >= 0 ? fcntl(socket.fd, F_GETFL) : -1;
    if (flags < 0 || fcntl(socket.fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        error = "Could not open a TCP socket.";
        return;
    }

    if (connect(socket.fd, reinterpret_cast<const sockaddr *>(&remote), sizeof remote) != 0) {
        bool connected = false;
        if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
            const auto deadline = monotonic_ms() + 5000;
            pollfd event{socket.fd, POLLOUT, 0};
            while (!cancelled.load() && monotonic_ms() < deadline) {
                const int ready = poll(&event, 1, 100);
                if (ready == 0 || (ready < 0 && errno == EINTR))
                    continue;
                int status = 0;
                socklen_t length = sizeof status;
                connected = ready > 0 && getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, &status, &length) == 0
                    && status == 0;
                break;
            }
        }
        if (!connected) {
            error = "Could not connect to the LAN test server.";
            return;
        }
    }

    unsigned char buffer[64 * 1024];
    uint64_t total = 0, started = 0;
    auto deadline = monotonic_ms() + 8000;
    while (!cancelled.load() && total < target_bytes && monotonic_ms() < deadline) {
        const auto count = recv(socket.fd, buffer, sizeof buffer, 0);
        if (count > 0) {
            const auto now = monotonic_ms();
            if (!total)
                started = now;
            total += static_cast<uint64_t>(count);
            received.store(total);
            elapsed_ms = now - started;
            if (elapsed_ms >= 120000)
                break;
            deadline = now + 8000;
        } else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            pollfd event{socket.fd, POLLIN, 0};
            poll(&event, 1, 100);
        } else {
            break;
        }
    }
    if (total != target_bytes)
        error = "LAN transfer stopped before 256 MiB were received.";
}
