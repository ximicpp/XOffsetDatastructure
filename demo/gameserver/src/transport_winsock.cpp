// Game server demo: gs_client's socket on Windows, Winsock 2
// (client_transport.hpp).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "gs/client_transport.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <string>

namespace gs {

bool Transport::startup() {
    WSADATA data;
    return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

std::string Transport::last_error() { return "WSA error " + std::to_string(::WSAGetLastError()); }

namespace {

// Waits until the socket is readable (or writable); 1 ready, 0 timeout, -1 error.
int wait_socket(SOCKET s, bool write, int timeout_ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    fd_set fail;
    FD_ZERO(&fail);
    FD_SET(s, &fail);
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    const int n = ::select(0, write ? nullptr : &set, write ? &set : nullptr, &fail, &tv);
    if (n == SOCKET_ERROR) return -1;
    if (n == 0) return 0;
    return FD_ISSET(s, &fail) ? -1 : 1;
}

}  // namespace

bool Transport::connect(const std::string& host, std::uint16_t port, int timeout_ms) {
    close();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return false;
    const SOCKET s = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        ::freeaddrinfo(res);
        return false;
    }
    // Non-blocking for the connect timeout, and for every read and write after.
    u_long nonblocking = 1;
    ::ioctlsocket(s, FIONBIO, &nonblocking);
    const BOOL one = TRUE;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    int rc = ::connect(s, res->ai_addr, int(res->ai_addrlen));
    ::freeaddrinfo(res);
    if (rc == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK) rc = wait_socket(s, true, timeout_ms) == 1 ? 0 : -1;
    if (rc != 0) {
        ::closesocket(s);
        return false;
    }
    handle_ = std::uintptr_t(s);
    return true;
}

bool Transport::send_all(std::string_view bytes, int timeout_ms) {
    std::size_t pos = 0;
    while (open() && pos < bytes.size()) {
        const std::size_t left = bytes.size() - pos;
        const int n = ::send(SOCKET(handle_), bytes.data() + pos, int(left > (1u << 30) ? (1u << 30) : left), 0);
        if (n > 0) {
            pos += std::size_t(n);
            continue;
        }
        if (n == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK && wait_socket(SOCKET(handle_), true, timeout_ms) == 1)
            continue;
        close();
        return false;
    }
    return open();
}

int Transport::receive(std::string& in, int timeout_ms) {
    if (!open()) return -1;
    const int ready = wait_socket(SOCKET(handle_), false, timeout_ms);
    if (ready == 0) return 0;
    char buf[65536];
    const int n = ready > 0 ? ::recv(SOCKET(handle_), buf, int(sizeof buf), 0) : SOCKET_ERROR;
    if (n > 0) {
        in.append(buf, std::size_t(n));
        return n;
    }
    if (n == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK) return 0;
    close();
    return -1;
}

void Transport::close() {
    if (!open()) return;
    ::closesocket(SOCKET(handle_));
    handle_ = kNone;
}

}  // namespace gs
