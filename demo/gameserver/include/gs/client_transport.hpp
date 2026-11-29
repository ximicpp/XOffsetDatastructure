// Game server demo: the socket under gs_client, one blocking TCP connection
// with timeouts. Two implementations: src/transport_posix.cpp (Linux,
// macOS) and src/transport_winsock.cpp (Windows). The client core
// (client_core.hpp) never sees a socket; gs_client moves bytes between the
// two.
#ifndef GS_CLIENT_TRANSPORT_HPP
#define GS_CLIENT_TRANSPORT_HPP

#include <cstdint>
#include <string>
#include <string_view>

namespace gs {

class Transport {
public:
    // Once per process before the first connection (WSAStartup on Windows).
    static bool startup();

    Transport() = default;
    ~Transport() { close(); }
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    // A numeric IPv4 address or a host name; false when no connection within
    // timeout_ms.
    bool connect(const std::string& host, std::uint16_t port, int timeout_ms);
    bool open() const { return handle_ != kNone; }
    // Writes all of `bytes`; false when the connection failed (then closed).
    bool send_all(std::string_view bytes, int timeout_ms = 5000);
    // Waits up to timeout_ms and appends what arrived to `in`: the byte
    // count, 0 on timeout, -1 when the peer closed or the connection failed
    // (then closed).
    int receive(std::string& in, int timeout_ms);
    void close();

    // The last error of the operating system, as text (for messages).
    static std::string last_error();

private:
    static constexpr std::uintptr_t kNone = ~std::uintptr_t{0};
    std::uintptr_t handle_ = kNone;  // an fd on POSIX, a SOCKET on Windows
};

}  // namespace gs

#endif
