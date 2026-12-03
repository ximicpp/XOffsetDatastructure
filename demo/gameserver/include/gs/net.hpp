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
// loop wakes through a pipe and runs the posted calls in order. A loop reads
// at most 256 KiB from one connection per wakeup (the rest waits for the
// next one), so one busy link does not hold up the others, and writes each
// connection's output once per wakeup. A connection can move to another
// loop (release(), then adopt() there), and a server frame can be written
// in place in a connection's output (begin_frame / end_frame).
#ifndef GS_NET_HPP
#define GS_NET_HPP

#include "gs/wire.hpp"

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

// A listening socket on `address` (an IPv4 address; the demo's servers take it from
// --bind and default to loopback); -1 on failure, an address that does not parse included.
int listen_tcp(std::uint16_t port, const std::string& address = "127.0.0.1");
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
    std::size_t frame_at = 0;  // begin_frame: where the open frame starts in `out`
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
    // Queue bytes that are already framed (a client core's output).
    void send_bytes(Conn& c, std::string_view framed);
    // A server frame written in place: begin_frame makes `room` bytes of
    // body at the end of c.out and returns the body's offset in c.out
    // (npos for a connection that is closing); the caller writes the body
    // at c.out.data() + offset, then end_frame(c, type, size) (size <= room)
    // writes the header and the pad and queues the frame, or cancel_frame
    // drops it. Nothing else may touch c.out in between.
    static constexpr std::size_t npos = ~std::size_t{0};
    std::size_t begin_frame(Conn& c, std::size_t room);
    void end_frame(Conn& c, std::uint8_t type, std::size_t size);
    void cancel_frame(Conn& c);
    // Hands the connection to `to` (called from this loop's thread after
    // the current wakeup's frames): the loop forgets it without closing the
    // socket or calling on_close, and gives `to` the socket and the input
    // not yet handled. Frames after the current one are not handled here.
    using OnRelease = std::function<void(int fd, std::string unread)>;
    void release(Conn& c, OnRelease to);
    void close(Conn& c);           // now
    void close_after_send(Conn& c);
    Conn* find(std::uint64_t id);

    // Any thread: run f on the loop thread.
    void post(std::function<void()> f);

    // Run until stop(); `tick` runs at least every tick_ms.
    void run(int tick_ms, const std::function<void()>& tick);
    void stop() { stopping_ = true; }
    // From the loop's thread (a tick, a frame): the next tick comes right
    // after the next wakeup's events, without waiting.
    void tick_soon() { tick_soon_ = true; }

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
    void forget(Conn& c);  // leaves the poll set; the socket stays open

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
    bool tick_soon_ = false;
    std::unordered_map<std::uint64_t, OnRelease> released_;  // conn -> where it goes (at reap)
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
