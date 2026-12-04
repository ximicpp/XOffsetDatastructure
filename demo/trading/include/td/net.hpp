// Trading demo: TCP links, frames and the small helpers every process uses
// (POSIX: Linux and macOS).
//
// A frame is u32 length (of what follows) | u8 type | u8 pad | u16 0 | body |
// pad zero bytes, a multiple of 8 bytes in all. A connection keeps what it
// receives in 8-byte words and drops whole frames from the front, so every
// body starts 8-byte aligned: fixed-size message batches and wire headers
// are read where they arrived. The receiver checks a frame's length against
// the link's limit before it buffers the body.
//
// Each process is one thread with one poll() loop over a handful of links;
// the state service's buffer is used by that thread only.
#ifndef TD_NET_HPP
#define TD_NET_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace td {

using Clock = std::chrono::steady_clock;

// Monotonic nanoseconds; the processes of one machine share the clock, so a
// time written by one process can be compared with another's.
inline std::uint64_t now_ns() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

// ---- Frames ------------------------------------------------------------------------

constexpr std::size_t frame_pad(std::size_t n) { return (8 - n % 8) % 8; }

// A plain record (a frame's head) as bytes.
template <class T>
std::string_view bytes_of(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    return {reinterpret_cast<const char*>(&v), sizeof v};
}

// Appends one frame: u32 length | u8 type | u8 pad | u16 0 | parts... | pad.
inline void append_frame(std::string& out, std::uint8_t type, std::initializer_list<std::string_view> parts) {
    std::size_t n = 0;
    for (std::string_view p : parts) n += p.size();
    const std::size_t pad = frame_pad(n);
    const auto len = std::uint32_t(4 + n + pad);
    char head[8] = {};
    std::memcpy(head, &len, 4);
    head[4] = char(type);
    head[5] = char(pad);
    out.append(head, 8);
    for (std::string_view p : parts) out.append(p);
    out.append(pad, '\0');
}

// A frame's head record, copied out of its body (false: the body is short).
template <class T>
bool read_head(std::span<const std::byte> body, T& out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (body.size() < sizeof out) return false;
    std::memcpy(&out, body.data(), sizeof out);
    return true;
}
template <class T>
std::span<const std::byte> after_head(std::span<const std::byte> body) {
    return body.size() < sizeof(T) ? std::span<const std::byte>() : body.subspan(sizeof(T));
}
inline std::string_view as_chars(std::span<const std::byte> s) {
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

// ---- Connections -----------------------------------------------------------------

struct Conn {
    int fd = -1;
    std::size_t max_frame = std::size_t(64) << 20;  // the largest body this peer may send
    std::vector<std::uint64_t> in;                  // received bytes, 8-byte aligned
    std::size_t in_bytes = 0;
    std::string out;                                // queued for the socket
    std::size_t out_sent = 0;
    bool closing = false;                           // close once `out` is written
    bool bad = false;                               // the peer broke the framing

    bool open() const { return fd >= 0; }
    void send(std::uint8_t type, std::initializer_list<std::string_view> parts) { append_frame(out, type, parts); }
    bool want_write() const { return out_sent < out.size(); }

    // Reads what the socket has (non-blocking). False: the peer closed or the
    // link failed.
    bool read_some();
    // Writes what it can. False: the link failed.
    bool flush();
    // Writes everything, waiting up to timeout_ms (a process about to exit).
    bool flush_all(int timeout_ms);
    void close();

    // f(type, body) for each complete frame, in order, until f returns false;
    // the frames handled are dropped. A malformed head sets `bad`.
    template <class F>
    void frames(F&& f) {
        std::size_t pos = 0;
        const auto* base = reinterpret_cast<const std::byte*>(in.data());
        while (in_bytes - pos >= 8) {
            std::uint32_t len;
            std::memcpy(&len, base + pos, 4);
            const auto type = std::uint8_t(base[pos + 4]);
            const auto pad = std::uint8_t(base[pos + 5]);
            if (len < 4 || (std::size_t(len) + 4) % 8 != 0 || pad > 7 || pad > len - 4 ||
                std::size_t(len) - 4 - pad > max_frame) {
                bad = true;
                break;
            }
            if (in_bytes - pos - 4 < len) break;
            const std::span<const std::byte> body(base + pos + 8, len - 4 - pad);
            pos += 4 + std::size_t(len);
            const bool more = f(type, body);
            if (fd < 0) return;  // f closed the link (and dropped what it had received)
            if (!more) break;
        }
        if (pos > 0) {
            std::memmove(in.data(), reinterpret_cast<const char*>(in.data()) + pos, in_bytes - pos);
            in_bytes -= pos;
        }
    }
};

// A listening socket on address:port (loopback by default); -1 on failure.
int listen_tcp(std::uint16_t port, const std::string& address = "127.0.0.1");
// A non-blocking accepted socket, or -1.
int accept_tcp(int listener);
// Blocking connect with a timeout, then non-blocking; -1 on failure.
int connect_tcp(const std::string& host, std::uint16_t port, int timeout_ms = 500);
bool parse_host_port(const std::string& text, std::string& host, std::uint16_t& port);

// poll() on fds with events; returns false on a hard error. `revents` gets
// the results in the same order.
struct PollSet {
    struct Item {
        int fd;
        short events;
        short revents;
    };
    std::vector<Item> items;
    void clear() { items.clear(); }
    std::size_t add(int fd, bool write = false);
    bool wait(int timeout_ms);
    bool readable(std::size_t i) const;
    bool writable(std::size_t i) const;
};

// ---- Signals ---------------------------------------------------------------------

// SIGTERM and SIGINT set term_requested(); SIGPIPE is ignored (a write to a
// closed link fails instead). SIGUSR1 asks for the statistics now (of a
// process that run_demo.sh is about to kill): stats_requested() is true once
// per signal.
void install_signals();
bool term_requested();
bool stats_requested();

// Sleeps (a gateway waiting for its next period).
void sleep_ns(std::uint64_t ns);

// ---- Statistics ------------------------------------------------------------------

// Latency samples in microseconds; percentiles on demand.
class Samples {
public:
    void add(double us) {
        v_.push_back(us);
        sorted_ = false;
    }
    std::size_t count() const { return v_.size(); }
    double percentile(double p);  // p in [0, 1]; 0 without samples
    double max() const;

private:
    std::vector<double> v_;
    bool sorted_ = false;
};

// The key=value lines a process writes for tools/run_demo.sh: `put` adds a
// line, `write` replaces the file with all lines so far (atomically: a
// temporary file, then rename).
class StatsFile {
public:
    explicit StatsFile(std::string path) : path_(std::move(path)) {}
    void put(const std::string& key, const std::string& value);
    void put(const std::string& key, std::uint64_t value) { put(key, std::to_string(value)); }
    void put(const std::string& key, double value);
    void write() const;

private:
    std::string path_;
    std::vector<std::pair<std::string, std::string>> lines_;
};

std::string hex64(std::uint64_t v);

// Command line: --name value pairs.
class Args {
public:
    Args(int argc, char** argv);
    std::string str(const char* name, const std::string& fallback = "") const;
    std::uint64_t num(const char* name, std::uint64_t fallback) const;
    bool has(const char* name) const;

private:
    std::vector<std::pair<std::string, std::string>> kv_;
};

}  // namespace td

#endif
