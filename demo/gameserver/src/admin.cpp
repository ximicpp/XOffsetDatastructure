// Game server demo: the admin port (see admin.hpp) and the process metrics
// (see metrics.hpp).
#include "gs/admin.hpp"
#include "gs/metrics.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace gs {

// ---- Process metrics ------------------------------------------------------------------

double process_cpu_seconds() {
    rusage u{};
    if (getrusage(RUSAGE_SELF, &u) != 0) return 0;
    return double(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + double(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

std::uint64_t process_rss_bytes() {
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long long size = 0, resident = 0;
    const int n = std::fscanf(f, "%llu %llu", &size, &resident);
    std::fclose(f);
    return n == 2 ? std::uint64_t(resident) * std::uint64_t(sysconf(_SC_PAGESIZE)) : 0;
}

std::uint64_t process_maps() {
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return 0;
    std::uint64_t lines = 0;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        for (std::size_t i = 0; i < n; ++i) lines += buf[i] == '\n';
    std::fclose(f);
    return lines;
}

std::uint64_t process_open_fds() {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return 0;
    std::uint64_t n = 0;
    while (dirent* e = readdir(d))
        if (e->d_name[0] != '.') ++n;
    closedir(d);
    return n > 0 ? n - 1 : 0;  // the directory itself
}

void process_metrics(PromText& m) {
    m.counter("process_cpu_seconds_total", "User and system CPU time of this process.", process_cpu_seconds());
    m.gauge("process_resident_memory_bytes", "Resident set size.", double(process_rss_bytes()));
    m.gauge("process_memory_maps", "Memory mappings of this process (vm.max_map_count limits them).",
            double(process_maps()));
    m.gauge("process_open_fds", "Open file descriptors.", double(process_open_fds()));
}

// ---- Requests --------------------------------------------------------------------------

namespace {

int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string unescape(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
            out += char(hex(s[i + 1]) * 16 + hex(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

const char* reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 503: return "Service Unavailable";
        default: return "Error";
    }
}

}  // namespace

bool parse_admin_request(const std::string& head, AdminRequest& out) {
    const auto eol = head.find("\r\n");
    const std::string line = head.substr(0, eol);
    const auto sp1 = line.find(' ');
    const auto sp2 = sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos || line.compare(sp2 + 1, 5, "HTTP/") != 0) return false;
    out.method = line.substr(0, sp1);
    const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (target.empty() || target[0] != '/') return false;
    const auto q = target.find('?');
    out.path = target.substr(0, q);
    out.query.clear();
    if (q != std::string::npos) {
        std::size_t start = q + 1;
        while (start <= target.size()) {
            auto amp = target.find('&', start);
            if (amp == std::string::npos) amp = target.size();
            const std::string pair = target.substr(start, amp - start);
            if (!pair.empty()) {
                const auto eq = pair.find('=');
                out.query[unescape(pair.substr(0, eq))] = eq == std::string::npos ? "" : unescape(pair.substr(eq + 1));
            }
            start = amp + 1;
        }
    }
    return true;
}

int admin_call(const std::string& host, std::uint16_t port, const std::string& method, const std::string& target,
               std::string* body, int timeout_ms) {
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
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) {
        ::close(fd);
        return -1;
    }
    const std::string req = method + " " + target + " HTTP/1.1\r\nHost: " + host + "\r\nContent-Length: 0\r\n\r\n";
    std::size_t pos = 0;
    while (pos < req.size()) {
        const ssize_t n = ::send(fd, req.data() + pos, req.size() - pos, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return -1;
        }
        pos += std::size_t(n);
    }
    std::string in;
    char buf[4096];
    for (;;) {  // the server closes the connection after the answer
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            ::close(fd);
            return -1;
        }
        if (n == 0 || in.size() > (1u << 24)) break;
        in.append(buf, std::size_t(n));
    }
    ::close(fd);
    int status = -1;
    if (in.compare(0, 9, "HTTP/1.1 ") == 0) status = std::atoi(in.c_str() + 9);
    if (body) {
        const auto blank = in.find("\r\n\r\n");
        *body = blank == std::string::npos ? std::string() : in.substr(blank + 4);
    }
    return status;
}

// ---- Server ----------------------------------------------------------------------------

void AdminServer::route(std::string method, std::string path, Handler h) {
    routes_.push_back(Route{std::move(method), std::move(path), std::move(h)});
}

bool AdminServer::start(std::uint16_t port) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;
    int one = 1;
    (void)setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // operators only: never on a public interface
    addr.sin_port = htons(port);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(listen_fd_, 64) != 0 ||
        pipe(wake_) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    thread_ = std::thread([this] { run(); });
    return true;
}

void AdminServer::stop() {
    if (!thread_.joinable()) return;
    const char b = 1;
    if (::write(wake_[1], &b, 1) < 0) {
        // the thread wakes up on the next request at the latest
    }
    thread_.join();
    ::close(listen_fd_);
    ::close(wake_[0]);
    ::close(wake_[1]);
    listen_fd_ = wake_[0] = wake_[1] = -1;
}

void AdminServer::run() {
    for (;;) {
        pollfd fds[2] = {{listen_fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        if (::poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (fds[1].revents) return;
        if (fds[0].revents) {
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd >= 0) {
                serve(fd);
                ::close(fd);
            }
        }
    }
}

void AdminServer::serve(int fd) {
    timeval tv{2, 0};  // a stuck client cannot hold the admin thread
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    std::string head;
    char buf[2048];
    while (head.find("\r\n\r\n") == std::string::npos && head.size() < 8192) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        head.append(buf, std::size_t(n));
    }
    AdminRequest req;
    AdminResponse res;
    if (!parse_admin_request(head, req)) {
        res.status = 400;
        res.body = "bad request\n";
    } else {
        bool path_known = false;
        const Route* match = nullptr;
        for (const Route& r : routes_) {
            if (r.path != req.path) continue;
            path_known = true;
            if (r.method == req.method) match = &r;
        }
        if (match) {
            res = match->handler(req);
        } else {
            res.status = path_known ? 405 : 404;
            res.body = path_known ? "method not allowed\n" : "not found\n";
        }
    }
    std::string out = "HTTP/1.1 " + std::to_string(res.status) + " " + reason(res.status) +
                      "\r\nContent-Type: " + res.content_type + "\r\nContent-Length: " + std::to_string(res.body.size()) +
                      "\r\nConnection: close\r\n\r\n" + res.body;
    std::size_t pos = 0;
    while (pos < out.size()) {
        const ssize_t n = ::send(fd, out.data() + pos, out.size() - pos, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        pos += std::size_t(n);
    }
}

}  // namespace gs
