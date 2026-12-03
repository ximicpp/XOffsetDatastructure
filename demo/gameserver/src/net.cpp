// Game server demo: TCP framing and a poll() event loop (see net.hpp).
#include "gs/net.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif

namespace gs {

namespace {

bool set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void set_nodelay(int fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

#ifdef __linux__
constexpr std::uint64_t kWakeTag = ~std::uint64_t{0};
constexpr std::uint64_t kListenerTag = std::uint64_t{1} << 62;
#endif

// The most one connection's reads take per wakeup; level-triggered polling
// reports the rest at the next one.
constexpr std::size_t kReadPerWake = 256 << 10;

}  // namespace

int listen_tcp(std::uint16_t port, const std::string& address) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) return -1;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(fd, 1024) != 0 ||
        !set_nonblocking(fd)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int connect_tcp(const std::string& host, std::uint16_t port, int rcvbuf) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return -1;
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    if (rcvbuf > 0) (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    const int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 || !set_nonblocking(fd)) {
        ::close(fd);
        return -1;
    }
    set_nodelay(fd);
    return fd;
}

int connect_tcp_async(const std::string& host, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return -1;
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0 || !set_nonblocking(fd)) {
        if (fd >= 0) ::close(fd);
        freeaddrinfo(res);
        return -1;
    }
    const int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && errno != EINPROGRESS) {
        ::close(fd);
        return -1;
    }
    set_nodelay(fd);
    return fd;
}

bool parse_host_port(const std::string& text, std::string& host, std::uint16_t& port) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    host = text.substr(0, colon);
    const long p = std::strtol(text.c_str() + colon + 1, nullptr, 10);
    if (p <= 0 || p > 65535) return false;
    port = std::uint16_t(p);
    return true;
}

Loop::Loop() {
    signal(SIGPIPE, SIG_IGN);
    if (pipe(wake_) == 0) {
        set_nonblocking(wake_[0]);
        set_nonblocking(wake_[1]);
    }
#ifdef __linux__
    ep_ = epoll_create1(EPOLL_CLOEXEC);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = kWakeTag;
    epoll_ctl(ep_, EPOLL_CTL_ADD, wake_[0], &ev);
#endif
}

Loop::~Loop() {
    for (auto& [id, c] : conns_)
        if (c->fd >= 0) ::close(c->fd);
    for (auto& l : listeners_) ::close(l.fd);
    if (wake_[0] >= 0) ::close(wake_[0]);
    if (wake_[1] >= 0) ::close(wake_[1]);
    if (ep_ >= 0) ::close(ep_);
}

void Loop::listen(int fd, Framing framing, std::size_t max_frame, OnAccept on_accept) {
    listeners_.push_back(Listener{fd, framing, max_frame, std::move(on_accept)});
#ifdef __linux__
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = kListenerTag | (listeners_.size() - 1);
    epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
#endif
}

Conn& Loop::adopt(int fd, Framing framing, std::size_t max_frame) {
    auto c = std::make_unique<Conn>();
    c->id = next_id_++;
    c->fd = fd;
    c->framing = framing;
    c->max_frame = max_frame;
    c->last_recv_us = now_us();
    Conn& ref = *c;
    conns_.emplace(ref.id, std::move(c));
    open_.store(conns_.size(), std::memory_order_relaxed);
#ifdef __linux__
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = ref.id;
    epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
#endif
    return ref;
}

Conn& Loop::connect(int fd, Framing framing, std::size_t max_frame, int timeout_ms) {
    Conn& c = adopt(fd, framing, max_frame);
    c.connecting = true;
    c.connect_started_us = now_us();
    connects_.emplace_back(c.id, c.connect_started_us + std::uint64_t(timeout_ms) * 1000);
    set_write_interest(c, true);  // writable: the connect finished (or failed)
    return c;
}

void Loop::expire_connects() {
    if (connects_.empty()) return;
    const std::uint64_t now = now_us();
    std::size_t keep = 0;
    for (auto& [id, deadline] : connects_) {
        Conn* c = find(id);
        if (!c || !c->connecting) continue;
        if (now >= deadline) {
            close(*c);
            continue;
        }
        connects_[keep++] = {id, deadline};
    }
    connects_.resize(keep);
}

Conn* Loop::find(std::uint64_t id) {
    auto it = conns_.find(id);
    return it == conns_.end() || it->second->dead ? nullptr : it->second.get();
}

void Loop::queue(Conn& c) {
    if (c.queued) return;
    c.queued = true;
    queued_.push_back(c.id);
}

void Loop::send(Conn& c, std::uint8_t type, std::string_view body) { send(c, type, {}, body); }

void Loop::send(Conn& c, std::uint8_t type, std::string_view head, std::string_view body) {
    if (c.dead || c.closing) return;
    const std::size_t before = c.out.size();
    if (c.framing == Framing::server) append_server_frame(c.out, type, head, body);
    else append_frame(c.out, type, head, body);
    pending_out_.fetch_add(c.out.size() - before, std::memory_order_relaxed);
    queue(c);
}

void Loop::send_bytes(Conn& c, std::string_view framed) {
    if (c.dead || c.closing || framed.empty()) return;
    c.out.append(framed);
    pending_out_.fetch_add(framed.size(), std::memory_order_relaxed);
    queue(c);
}

std::size_t Loop::begin_frame(Conn& c, std::size_t room) {
    if (c.dead || c.closing) return npos;
    c.frame_at = c.out.size();
    c.out.resize(c.frame_at + 8 + room);
    return c.frame_at + 8;
}

void Loop::end_frame(Conn& c, std::uint8_t type, std::size_t size) {
    const std::size_t pad = server_pad(size);
    c.out.resize(c.frame_at + 8 + size + pad);
    char* f = c.out.data() + c.frame_at;
    const std::uint32_t len = std::uint32_t(4 + size + pad);
    store_u32(f, len);
    f[4] = char(type);
    f[5] = char(pad);
    f[6] = f[7] = 0;
    std::memset(f + 8 + size, 0, pad);
    pending_out_.fetch_add(8 + size + pad, std::memory_order_relaxed);
    queue(c);
}

void Loop::cancel_frame(Conn& c) { c.out.resize(c.frame_at); }

void Loop::release(Conn& c, OnRelease to) {
    if (c.dead) return;
    c.dead = true;
    dead_.push_back(c.id);
    released_.emplace(c.id, std::move(to));
}

void Loop::forget(Conn& c) {
#ifdef __linux__
    epoll_ctl(ep_, EPOLL_CTL_DEL, c.fd, nullptr);
#else
    (void)c;
#endif
}

void Loop::close(Conn& c) {
    if (c.dead) return;
    c.dead = true;
    dead_.push_back(c.id);
    if (on_close_) on_close_(c);
}

void Loop::close_after_send(Conn& c) {
    c.closing = true;
    queue(c);
}

void Loop::post(std::function<void()> f) {
    bool was_empty;
    {
        std::lock_guard<std::mutex> lock(posted_mutex_);
        was_empty = posted_.empty();
        posted_.push_back(std::move(f));
    }
    if (was_empty && wake_[1] >= 0) {
        const char b = 1;
        if (::write(wake_[1], &b, 1) < 0) {
            // the pipe is full: the loop is already awake
        }
    }
}

void Loop::drain_posted() {
    char buf[256];
    while (::read(wake_[0], buf, sizeof buf) > 0) {
    }
    std::vector<std::function<void()>> work;
    {
        std::lock_guard<std::mutex> lock(posted_mutex_);
        work.swap(posted_);
    }
    for (auto& f : work) f();
}

void Loop::read_ready(Conn& c) {
    char buf[64 * 1024];
    std::size_t got = 0;
    for (;;) {
        const ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
        if (n > 0) {
            c.in.append(buf, std::size_t(n));
            c.bytes_in += std::size_t(n);
            c.last_recv_us = now_us();
            got += std::size_t(n);
            if (std::size_t(n) < sizeof buf || got >= kReadPerWake) break;
            continue;
        }
        if (n == 0) {
            close(c);
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        close(c);
        return;
    }
    bool bad = false;
    auto handle = [&](std::uint8_t type, std::string_view body) {
        if (on_frame_) on_frame_(c, type, body);
        return !c.dead;
    };
    const std::size_t used = c.framing == Framing::server ? split_server_frames(c.in, c.max_frame, bad, handle)
                                                          : split_frames(c.in, c.max_frame, bad, handle);
    if (bad) {  // before buffering anything more
        close(c);
        return;
    }
    c.in.erase(0, used);
}

void Loop::set_write_interest(Conn& c, bool on) {
    if (c.want_write == on) return;
    c.want_write = on;
#ifdef __linux__
    epoll_event ev{};
    ev.events = EPOLLIN | (on ? EPOLLOUT : 0u);
    ev.data.u64 = c.id;
    epoll_ctl(ep_, EPOLL_CTL_MOD, c.fd, &ev);
#endif
}

void Loop::write_ready(Conn& c) {
    if (c.connecting) {
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close(c);
            return;
        }
        c.connecting = false;
    }
    while (c.out_pos < c.out.size()) {
        const ssize_t n = ::send(c.fd, c.out.data() + c.out_pos, c.out.size() - c.out_pos, kSendFlags);
        if (n > 0) {
            c.out_pos += std::size_t(n);
            c.bytes_out += std::size_t(n);
            pending_out_.fetch_sub(std::uint64_t(n), std::memory_order_relaxed);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        close(c);
        return;
    }
    if (c.out_pos == c.out.size()) {
        c.out.clear();
        c.out_pos = 0;
        set_write_interest(c, false);
        if (c.closing) close(c);
    } else {
        if (c.out_pos > (1 << 20)) {
            c.out.erase(0, c.out_pos);
            c.out_pos = 0;
        }
        set_write_interest(c, true);  // the socket is full: wait until it drains
    }
}

// Frames queued while handling input go out in the same iteration.
void Loop::flush_queued() {
    std::vector<std::uint64_t> ids;
    ids.swap(queued_);
    for (std::uint64_t id : ids) {
        auto it = conns_.find(id);
        if (it == conns_.end()) continue;
        Conn& c = *it->second;
        c.queued = false;
        if (c.dead || c.connecting) continue;  // a connect in progress: written when it finishes
        if (c.out_pos < c.out.size()) write_ready(c);
        else if (c.closing) close(c);
    }
}

void Loop::accept_ready(std::size_t i) {
    for (;;) {
        const int fd = ::accept(listeners_[i].fd, nullptr, nullptr);
        if (fd < 0) break;
        set_nonblocking(fd);
        set_nodelay(fd);
        Conn& c = adopt(fd, listeners_[i].framing, listeners_[i].max_frame);
        if (listeners_[i].on_accept) listeners_[i].on_accept(c);
    }
}

void Loop::reap() {
    for (std::uint64_t id : dead_) {
        auto it = conns_.find(id);
        if (it == conns_.end()) continue;
        if (auto r = released_.find(id); r != released_.end()) {  // handed to another loop: the socket stays open
            Conn& c = *it->second;
            forget(c);
            pending_out_.fetch_sub(c.out.size() - c.out_pos, std::memory_order_relaxed);
            const int fd = c.fd;
            std::string unread = std::move(c.in);
            OnRelease to = std::move(r->second);
            released_.erase(r);
            conns_.erase(it);
            to(fd, std::move(unread));
            continue;
        }
        ::close(it->second->fd);  // also leaves the epoll set
        pending_out_.fetch_sub(it->second->out.size() - it->second->out_pos, std::memory_order_relaxed);
        conns_.erase(it);
    }
    dead_.clear();
    open_.store(conns_.size(), std::memory_order_relaxed);
}

void Loop::run(int tick_ms, const std::function<void()>& tick) {
    std::uint64_t next_tick = now_us() + std::uint64_t(tick_ms) * 1000;
#ifdef __linux__
    std::vector<epoll_event> events(1024);
#else
    std::vector<pollfd> fds;
    std::vector<std::uint64_t> ids;
#endif
    while (!stopping_) {
        const std::uint64_t now = now_us();
        const int timeout = tick_soon_ || now >= next_tick ? 0 : int((next_tick - now) / 1000) + 1;
#ifdef __linux__
        const int n = epoll_wait(ep_, events.data(), int(events.size()), timeout);
        if (n < 0 && errno != EINTR) break;
        const std::uint64_t woke = now_us();
        for (int i = 0; i < n; ++i) {
            const std::uint64_t tag = events[std::size_t(i)].data.u64;
            const std::uint32_t re = events[std::size_t(i)].events;
            if (tag == kWakeTag) {
                drain_posted();
                continue;
            }
            if (tag & kListenerTag) {
                accept_ready(std::size_t(tag & ~kListenerTag));
                continue;
            }
            auto it = conns_.find(tag);
            if (it == conns_.end() || it->second->dead) continue;
            Conn& c = *it->second;
            if (re & (EPOLLIN | EPOLLHUP | EPOLLERR)) read_ready(c);
            if (!c.dead && (re & EPOLLOUT)) write_ready(c);
        }
#else
        fds.clear();
        ids.clear();
        fds.push_back(pollfd{wake_[0], POLLIN, 0});
        for (auto& l : listeners_) fds.push_back(pollfd{l.fd, POLLIN, 0});
        for (auto& [id, c] : conns_) {
            fds.push_back(pollfd{c->fd, short(POLLIN | (c->want_write ? POLLOUT : 0)), 0});
            ids.push_back(id);
        }
        const int rc = ::poll(fds.data(), nfds_t(fds.size()), timeout);
        if (rc < 0 && errno != EINTR) break;
        const std::uint64_t woke = now_us();
        if (fds[0].revents) drain_posted();
        for (std::size_t i = 0; i < listeners_.size(); ++i)
            if (fds[1 + i].revents) accept_ready(i);
        const std::size_t base = 1 + listeners_.size();
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const short re = fds[base + i].revents;
            if (!re) continue;
            auto it = conns_.find(ids[i]);
            if (it == conns_.end() || it->second->dead) continue;
            Conn& c = *it->second;
            if (re & (POLLIN | POLLHUP | POLLERR)) read_ready(c);
            if (!c.dead && (re & POLLOUT)) write_ready(c);
        }
#endif
        flush_queued();
        if (tick_soon_ || now_us() >= next_tick) {
            tick_soon_ = false;
            expire_connects();
            next_tick = now_us() + std::uint64_t(tick_ms) * 1000;
            if (tick) tick();  // may ask for the next one sooner (tick_soon)
            flush_queued();
        }
        reap();
        const std::uint64_t busy = now_us() - woke;
        if (busy > max_stall_us_.load(std::memory_order_relaxed)) max_stall_us_.store(busy, std::memory_order_relaxed);
    }
}

}  // namespace gs
