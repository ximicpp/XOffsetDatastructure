// Game server demo: gs_client's socket on POSIX (client_transport.hpp).
#include "gs/client_transport.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS: SO_NOSIGPIPE on the socket instead
#endif

namespace gs {

bool Transport::startup() { return true; }

std::string Transport::last_error() { return std::strerror(errno); }

bool Transport::connect(const std::string& host, std::uint16_t port, int timeout_ms) {
    close();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return false;
    const int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        ::freeaddrinfo(res);
        return false;
    }
    // Non-blocking for the connect timeout, and for every read and write after.
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    ::freeaddrinfo(res);
    if (rc != 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof err;
        rc = ::poll(&p, 1, timeout_ms) == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0 ? 0 : -1;
        if (err) errno = err;
    }
    if (rc != 0) {
        ::close(fd);
        return false;
    }
    handle_ = std::uintptr_t(fd);
    return true;
}

bool Transport::send_all(std::string_view bytes, int timeout_ms) {
    std::size_t pos = 0;
    while (open() && pos < bytes.size()) {
        const ssize_t n = ::send(int(handle_), bytes.data() + pos, bytes.size() - pos, MSG_NOSIGNAL);
        if (n > 0) {
            pos += std::size_t(n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            pollfd p{int(handle_), POLLOUT, 0};
            if (::poll(&p, 1, timeout_ms) == 1) continue;
        }
        close();
        return false;
    }
    return open();
}

int Transport::receive(std::string& in, int timeout_ms) {
    if (!open()) return -1;
    pollfd p{int(handle_), POLLIN, 0};
    const int ready = ::poll(&p, 1, timeout_ms);
    if (ready == 0 || (ready < 0 && errno == EINTR)) return 0;
    char buf[65536];
    const ssize_t n = ready > 0 ? ::recv(int(handle_), buf, sizeof buf, 0) : -1;
    if (n > 0) {
        in.append(buf, std::size_t(n));
        return int(n);
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    close();
    return -1;
}

void Transport::close() {
    if (!open()) return;
    ::close(int(handle_));
    handle_ = kNone;
}

}  // namespace gs
