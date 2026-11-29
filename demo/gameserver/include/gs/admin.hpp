// Game server demo: the admin port of every process.
//
// A minimal HTTP/1.1 server on 127.0.0.1 only, on its own thread: one
// request per connection, the answer, then the connection closes. Operators
// and the fault tests use it with curl:
//
//   GET /metrics   Prometheus text format (metrics.hpp)
//   GET /healthz   200 "ok", or 503 with the reason
//   POST /migrate  the gateway: ?player=ID&to=NODE moves a player
//
// Handlers run on the admin thread: they read atomics, or post work to the
// thread that owns the state and wait for it.
#ifndef GS_ADMIN_HPP
#define GS_ADMIN_HPP

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace gs {

struct AdminRequest {
    std::string method;                        // GET, POST
    std::string path;                          // /metrics
    std::map<std::string, std::string> query;  // ?a=1&b=2
};

struct AdminResponse {
    int status = 200;
    std::string body;
    std::string content_type = "text/plain; charset=utf-8";
};

// Parses the request line and the query string of `head` (the bytes up to
// the blank line). False when it is not an HTTP request line.
bool parse_admin_request(const std::string& head, AdminRequest& out);

// The client side, for tools and the bots: one request to an admin port.
// Returns the status code (the body in `body`), or -1 when the server does
// not answer within timeout_ms.
int admin_call(const std::string& host, std::uint16_t port, const std::string& method, const std::string& target,
               std::string* body = nullptr, int timeout_ms = 2000);

class AdminServer {
public:
    using Handler = std::function<AdminResponse(const AdminRequest&)>;

    AdminServer() = default;
    ~AdminServer() { stop(); }
    AdminServer(const AdminServer&) = delete;
    AdminServer& operator=(const AdminServer&) = delete;

    // Before start(): METHOD and path, e.g. route("GET", "/metrics", ...).
    void route(std::string method, std::string path, Handler h);
    // Listens on 127.0.0.1:port and starts the thread; false when the port
    // cannot be bound.
    bool start(std::uint16_t port);
    void stop();

private:
    void run();
    void serve(int fd);

    struct Route {
        std::string method, path;
        Handler handler;
    };
    std::vector<Route> routes_;
    int listen_fd_ = -1;
    int wake_[2] = {-1, -1};
    std::thread thread_;
};

}  // namespace gs

#endif
