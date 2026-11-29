// Game server demo: TCP framing and a poll() event loop (POSIX: Linux, macOS).
//
// Two framings (protocol.hpp):
//   client links  u32 length (of what follows) | u8 type | body
//   server links  u32 length (of what follows) | u8 type | u8 pad | u16 0 |
//                 body | pad zero bytes
// A server frame is a multiple of 8 bytes, so each body starts 8-byte
// aligned in the receive buffer. The receiver checks the length against the
// connection's limit before it buffers the body, so a peer cannot make it
// allocate more than the limit.
//
// Linux waits with epoll, so a wakeup costs the ready sockets, not all of
// them; other systems use poll().
//
// One Loop runs on one thread. Other threads hand it work with post(); the
// loop wakes through a pipe and runs the posted calls in order.
#ifndef GS_NET_HPP
#define GS_NET_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gs {

using Clock = std::chrono::steady_clock;

inline std::uint64_t now_us() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

// ---- Little-endian helpers -------------------------------------------------------

inline void put_u8(std::string& s, std::uint8_t v) { s.push_back(char(v)); }
inline void put_u32(std::string& s, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back(char((v >> (8 * i)) & 0xFF));
}
inline void put_u64(std::string& s, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) s.push_back(char((v >> (8 * i)) & 0xFF));
}

// Reads fixed-width fields from a body; every read is bounds-checked and a
// short body sets ok = false instead of reading past the end.
struct Reader {
    std::string_view s;
    std::size_t pos = 0;
    bool ok = true;

    std::uint64_t uint(int bytes) {
        if (s.size() - pos < std::size_t(bytes)) {
            ok = false;
            pos = s.size();
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= std::uint64_t(static_cast<unsigned char>(s[pos + std::size_t(i)])) << (8 * i);
        pos += std::size_t(bytes);
        return v;
    }
    std::uint8_t u8() { return std::uint8_t(uint(1)); }
    std::uint16_t u16() { return std::uint16_t(uint(2)); }
    std::uint32_t u32() { return std::uint32_t(uint(4)); }
    std::uint64_t u64() { return uint(8); }
    std::string_view rest() {
        std::string_view r = s.substr(pos);
        pos = s.size();
        return r;
    }
};

// ---- Frames ----------------------------------------------------------------------

// Appends one frame to `out`: u32 length | u8 type | head | body.
inline void append_frame(std::string& out, std::uint8_t type, std::string_view head, std::string_view body) {
    put_u32(out, std::uint32_t(1 + head.size() + body.size()));
    put_u8(out, type);
    out.append(head);
    out.append(body);
}

// Splits the complete frames off the front of `in` and calls
// on_frame(type, body) for each, until it returns false. Returns the bytes
// used. A header that claims a length of 0 or more than max_frame + 1 sets
// `bad` (the caller closes the connection): it is refused before its body is
// buffered.
template <typename OnFrame>
std::size_t split_frames(std::string_view in, std::size_t max_frame, bool& bad, OnFrame&& on_frame) {
    std::size_t pos = 0;
    bad = false;
    while (in.size() - pos >= 5) {
        Reader r{in.substr(pos, 4)};
        const std::uint32_t len = r.u32();
        if (len == 0 || len > max_frame + 1) {
            bad = true;
            return pos;
        }
        if (in.size() - pos - 4 < len) break;
        const std::uint8_t type = std::uint8_t(in[pos + 4]);
        const std::string_view body = in.substr(pos + 5, len - 1);
        pos += 4 + std::size_t(len);
        if (!on_frame(type, body)) break;
    }
    return pos;
}

enum class Framing : std::uint8_t { client, server };

constexpr std::size_t server_pad(std::size_t n) { return (8 - n % 8) % 8; }

// Appends one server frame to `out`: u32 length | u8 type | u8 pad | u16 0 |
// head | body | pad zero bytes.
inline void append_server_frame(std::string& out, std::uint8_t type, std::string_view head, std::string_view body) {
    const std::size_t n = head.size() + body.size();
    const std::size_t pad = server_pad(n);
    put_u32(out, std::uint32_t(4 + n + pad));
    put_u8(out, type);
    put_u8(out, std::uint8_t(pad));
    put_u8(out, 0);
    put_u8(out, 0);
    out.append(head);
    out.append(body);
    out.append(pad, '\0');
}

// split_frames for server frames. A header with a length that is not a
// multiple of 8 (with the length field), a body over max_frame, a pad over 7
// or longer than the frame, or nonzero reserved bytes sets `bad`.
template <typename OnFrame>
std::size_t split_server_frames(std::string_view in, std::size_t max_frame, bool& bad, OnFrame&& on_frame) {
    std::size_t pos = 0;
    bad = false;
    while (in.size() - pos >= 8) {
        Reader r{in.substr(pos, 8)};
        const std::uint32_t len = r.u32();
        const std::uint8_t type = r.u8();
        const std::uint8_t pad = r.u8();
        const std::uint16_t reserved = r.u16();
        if (len < 4 || (std::size_t(len) + 4) % 8 != 0 || pad > 7 || pad > len - 4 ||
            std::size_t(len - 4 - pad) > max_frame || reserved != 0) {
            bad = true;
            return pos;
        }
        if (in.size() - pos - 4 < len) break;
        const std::string_view body = in.substr(pos + 8, len - 4 - pad);
        pos += 4 + std::size_t(len);
        if (!on_frame(type, body)) break;
    }
    return pos;
}

// ---- Sockets -------------------------------------------------------------------

int listen_tcp(std::uint16_t port);  // -1 on failure
// Blocking connect, then non-blocking; -1 on failure. `rcvbuf` > 0 sets
// SO_RCVBUF before the connect (a small window: a client that reads slowly).
int connect_tcp(const std::string& host, std::uint16_t port, int rcvbuf = 0);
// Non-blocking connect: the socket, connected or still connecting (hand it to
// Loop::connect); -1 when it failed at once.
int connect_tcp_async(const std::string& host, std::uint16_t port);
bool parse_host_port(const std::string& text, std::string& host, std::uint16_t& port);

// When to try an outgoing link again: at once after a verified link drops,
// then 100 ms, doubling up to 2 s, until a link is verified (reset()).
struct Backoff {
    static constexpr std::uint64_t first_us = 100'000, max_us = 2'000'000;
    std::uint64_t next_us = 0;
    std::uint64_t delay_us = 0;
    bool due(std::uint64_t now) const { return now >= next_us; }
    // An attempt starts: the next one waits for the delay unless reset() comes first.
    void attempt(std::uint64_t now) {
        delay_us = delay_us == 0 ? first_us : (delay_us * 2 > max_us ? max_us : delay_us * 2);
        next_us = now + delay_us;
    }
    void reset() { next_us = delay_us = 0; }
};

// ---- Connections and the loop -----------------------------------------------------

struct Conn {
    std::uint64_t id = 0;
    int fd = -1;
    Framing framing = Framing::client;
    std::size_t max_frame = 1 << 20;  // the largest frame body this peer may send
    std::string in;
    std::string out;
    std::size_t out_pos = 0;
    bool connecting = false;  // a non-blocking connect not finished yet (Loop::connect)
    std::uint64_t connect_started_us = 0;
    bool closing = false;  // close once `out` is written
    bool dead = false;
    bool queued = false;      // on the loop's list of connections with output to write
    bool want_write = false;  // registered for writability (epoll)
    std::uint64_t last_recv_us = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_out = 0;
    void* user = nullptr;  // owner's per-connection state

    std::size_t pending() const { return out.size() - out_pos; }  // queued, not yet written
};

class Loop {
public:
    using OnAccept = std::function<void(Conn&)>;
    using OnFrame = std::function<void(Conn&, std::uint8_t type, std::string_view body)>;
    using OnClose = std::function<void(Conn&)>;

    Loop();
    ~Loop();
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    void listen(int fd, Framing framing, std::size_t max_frame, OnAccept on_accept);
    Conn& adopt(int fd, Framing framing, std::size_t max_frame);  // a connected socket
    // A socket from connect_tcp_async: frames sent before the connect
    // finishes wait for it; a connect that fails or takes longer than
    // `timeout_ms` closes the connection (on_close).
    Conn& connect(int fd, Framing framing, std::size_t max_frame, int timeout_ms = 2000);
    void on_frame(OnFrame f) { on_frame_ = std::move(f); }
    void on_close(OnClose f) { on_close_ = std::move(f); }

    // Queue a frame; written when the socket is writable.
    void send(Conn& c, std::uint8_t type, std::string_view body);
    void send(Conn& c, std::uint8_t type, std::string_view head, std::string_view body);
    void close(Conn& c);           // now
    void close_after_send(Conn& c);
    Conn* find(std::uint64_t id);

    // Any thread: run f on the loop thread.
    void post(std::function<void()> f);

    // Run until stop(); `tick` runs at least every tick_ms.
    void run(int tick_ms, const std::function<void()>& tick);
    void stop() { stopping_ = true; }

    std::size_t connections() const { return conns_.size(); }

    // Readable from any thread (for /metrics).
    // Bytes queued on all connections and not yet written to their sockets.
    std::uint64_t pending_out() const { return pending_out_.load(std::memory_order_relaxed); }
    // The longest loop iteration since start: the time from waking up to
    // waiting again (frames handled, posted work, the tick).
    std::uint64_t max_stall_us() const { return max_stall_us_.load(std::memory_order_relaxed); }
    std::uint64_t open_connections() const { return open_.load(std::memory_order_relaxed); }

private:
    void read_ready(Conn& c);
    void write_ready(Conn& c);
    void queue(Conn& c);
    void flush_queued();
    void set_write_interest(Conn& c, bool on);
    void accept_ready(std::size_t listener);
    void reap();
    void drain_posted();
    void expire_connects();

    struct Listener {
        int fd;
        Framing framing;
        std::size_t max_frame;
        OnAccept on_accept;
    };
    std::vector<Listener> listeners_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Conn>> conns_;
    std::uint64_t next_id_ = 1;
    OnFrame on_frame_;
    OnClose on_close_;
    int wake_[2] = {-1, -1};
    std::mutex posted_mutex_;
    std::vector<std::function<void()>> posted_;
    bool stopping_ = false;
    int ep_ = -1;                       // epoll on Linux; poll() elsewhere
    std::vector<std::uint64_t> queued_;  // connections with output (or a pending close)
    std::vector<std::uint64_t> dead_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> connects_;  // (conn, deadline) of connects in progress
    std::atomic<std::uint64_t> pending_out_{0};
    std::atomic<std::uint64_t> max_stall_us_{0};
    std::atomic<std::uint64_t> open_{0};
};

}  // namespace gs

#endif
