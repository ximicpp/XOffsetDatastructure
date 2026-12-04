// Trading demo: sockets, poll(), signals and the statistics helpers (td/net.hpp).
#include "td/net.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace td {

namespace {

bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void set_nodelay(int fd) {
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

volatile std::sig_atomic_t g_term = 0;

extern "C" void on_term(int) { g_term = 1; }
volatile std::sig_atomic_t g_stats = 0;
extern "C" void on_stats(int) { g_stats = 1; }

}  // namespace

// ---- Connections -------------------------------------------------------------------

bool Conn::read_some() {
    if (fd < 0) return false;
    for (;;) {
        const std::size_t free_bytes = in.size() * 8 - in_bytes;
        if (free_bytes < 65536) in.resize(in.size() + 65536 / 8 + (in_bytes + 65536) / 8);
        const ssize_t n = ::recv(fd, reinterpret_cast<char*>(in.data()) + in_bytes, in.size() * 8 - in_bytes, 0);
        if (n > 0) {
            in_bytes += std::size_t(n);
            if (in_bytes >= max_frame + 64) return true;  // let frames() judge the head first
            continue;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }
}

bool Conn::flush() {
    while (fd >= 0 && out_sent < out.size()) {
        const ssize_t n = ::send(fd, out.data() + out_sent, out.size() - out_sent,
#ifdef MSG_NOSIGNAL
                                 MSG_NOSIGNAL
#else
                                 0
#endif
        );
        if (n > 0) {
            out_sent += std::size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return false;
    }
    if (out_sent == out.size()) {
        out.clear();
        out_sent = 0;
    } else if (out_sent > (std::size_t(1) << 20)) {
        out.erase(0, out_sent);
        out_sent = 0;
    }
    return fd >= 0;
}

bool Conn::flush_all(int timeout_ms) {
    const std::uint64_t until = now_ns() + std::uint64_t(timeout_ms) * 1000000u;
    while (want_write()) {
        if (!flush()) return false;
        if (!want_write()) break;
        const std::uint64_t now = now_ns();
        if (now >= until) return false;
        pollfd p{fd, POLLOUT, 0};
        (void)::poll(&p, 1, int((until - now) / 1000000u) + 1);
    }
    return true;
}

void Conn::close() {
    if (fd >= 0) ::close(fd);
    fd = -1;
    in_bytes = 0;
    out.clear();
    out_sent = 0;
    closing = false;
    bad = false;
}

// ---- Sockets -----------------------------------------------------------------------

int listen_tcp(std::uint16_t port, const std::string& address) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (::inet_pton(AF_INET, address.c_str(), &a.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 16) != 0 || !set_nonblocking(fd)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int accept_tcp(int listener) {
    const int fd = ::accept(listener, nullptr, nullptr);
    if (fd < 0) return -1;
    if (!set_nonblocking(fd)) {
        ::close(fd);
        return -1;
    }
    set_nodelay(fd);
    return fd;
}

int connect_tcp(const std::string& host, std::uint16_t port, int timeout_ms) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) return -1;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (!set_nonblocking(fd)) {
        ::close(fd);
        return -1;
    }
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        if (errno != EINPROGRESS) {
            ::close(fd);
            return -1;
        }
        pollfd p{fd, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof err;
        if (::poll(&p, 1, timeout_ms) != 1 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            ::close(fd);
            return -1;
        }
    }
    set_nodelay(fd);
    return fd;
}

bool parse_host_port(const std::string& text, std::string& host, std::uint16_t& port) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos) return false;
    host = text.substr(0, colon);
    const unsigned long p = std::strtoul(text.c_str() + colon + 1, nullptr, 10);
    if (p == 0 || p > 65535) return false;
    port = std::uint16_t(p);
    return true;
}

// ---- poll() ------------------------------------------------------------------------

std::size_t PollSet::add(int fd, bool write) {
    items.push_back(Item{fd, short(POLLIN | (write ? POLLOUT : 0)), 0});
    return items.size() - 1;
}

bool PollSet::wait(int timeout_ms) {
    std::vector<pollfd> p(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) p[i] = pollfd{items[i].fd, items[i].events, 0};
    const int n = ::poll(p.data(), nfds_t(p.size()), timeout_ms);
    if (n < 0 && errno != EINTR) return false;
    for (std::size_t i = 0; i < items.size(); ++i) items[i].revents = n > 0 ? p[i].revents : 0;
    return true;
}

bool PollSet::readable(std::size_t i) const {
    return i < items.size() && (items[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}
bool PollSet::writable(std::size_t i) const { return i < items.size() && (items[i].revents & POLLOUT) != 0; }

// ---- Signals -----------------------------------------------------------------------

void install_signals() {
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)::sigaction(SIGTERM, &sa, nullptr);
    (void)::sigaction(SIGINT, &sa, nullptr);
    sa.sa_handler = on_stats;
    (void)::sigaction(SIGUSR1, &sa, nullptr);
}

bool term_requested() { return g_term != 0; }

bool stats_requested() {
    if (g_stats == 0) return false;
    g_stats = 0;
    return true;
}

void sleep_ns(std::uint64_t ns) {
    timespec t{time_t(ns / 1000000000u), long(ns % 1000000000u)};
    while (::nanosleep(&t, &t) != 0 && errno == EINTR && !term_requested()) {
    }
}

// ---- Statistics --------------------------------------------------------------------

double Samples::percentile(double p) {
    if (v_.empty()) return 0;
    if (!sorted_) {
        std::sort(v_.begin(), v_.end());
        sorted_ = true;
    }
    const auto i = std::size_t(p * double(v_.size() - 1) + 0.5);
    return v_[std::min(i, v_.size() - 1)];
}

double Samples::max() const { return v_.empty() ? 0 : *std::max_element(v_.begin(), v_.end()); }

void StatsFile::put(const std::string& key, const std::string& value) {
    for (auto& kv : lines_)
        if (kv.first == key) {
            kv.second = value;
            return;
        }
    lines_.emplace_back(key, value);
}

void StatsFile::put(const std::string& key, double value) {
    char b[64];
    std::snprintf(b, sizeof b, "%.3f", value);
    put(key, std::string(b));
}

void StatsFile::write() const {
    if (path_.empty()) return;
    const std::string tmp = path_ + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    for (const auto& kv : lines_) std::fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    std::fclose(f);
    (void)std::rename(tmp.c_str(), path_.c_str());
}

std::string hex64(std::uint64_t v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

// ---- Arguments ---------------------------------------------------------------------

Args::Args(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) continue;
        std::string v = (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) ? argv[++i] : "1";
        kv_.emplace_back(k.substr(2), v);
    }
}

std::string Args::str(const char* name, const std::string& fallback) const {
    for (const auto& kv : kv_)
        if (kv.first == name) return kv.second;
    return fallback;
}

std::uint64_t Args::num(const char* name, std::uint64_t fallback) const {
    const std::string s = str(name);
    return s.empty() ? fallback : std::strtoull(s.c_str(), nullptr, 10);
}

bool Args::has(const char* name) const {
    for (const auto& kv : kv_)
        if (kv.first == name) return true;
    return false;
}

}  // namespace td
