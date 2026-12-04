// Trading demo: the first exchange of every link (README section 3).
//
// The side that connects sends hello: its role, epoch and position (LinkHello)
// and the schema hello of the root types the link carries (the feed link:
// OrderUpdate and Fill; the replication and subscriber links: ShardState).
// The server answers ack (LinkAck and the schema ack) when every root type is
// the same as its own build's, and refuse otherwise, before a byte of state
// passes: a process built from another header cannot join.
#ifndef TD_LINK_HPP
#define TD_LINK_HPP

#include "td/net.hpp"
#include "td/protocol.hpp"
#include "xbuffer_handshake.hpp"

#include <algorithm>
#include <cstring>
#include <string>

namespace td {

inline void copy_name(char (&out)[16], const std::string& name) {
    std::memset(out, 0, sizeof out);
    std::memcpy(out, name.data(), (std::min)(name.size(), sizeof out - 1));
}

inline std::string name_of(const char (&n)[16]) { return std::string(n, strnlen(n, sizeof n)); }

template <class... Roots>
void send_hello(Conn& c, Role role, std::uint64_t epoch, std::uint64_t seq, const std::string& name,
                Replicate replicate = Replicate::replay) {
    const std::string hello = xbuffer::make_schema_hello<Roots...>(name, xbuffer::XSchemaRole::client);
    LinkHello h{};
    h.role = std::uint32_t(role);
    h.hello_bytes = std::uint32_t(hello.size());
    h.epoch = epoch;
    h.seq = seq;
    copy_name(h.name, name);
    h.replicate = std::uint32_t(replicate);
    c.send(f_hello, {bytes_of(h), hello});
}

// The server side: reads a hello, checks its schema hello against Roots.
// True: `h` holds the peer's hello and `ack` the schema ack to send back;
// false: `why` says what to refuse with.
template <class... Roots>
bool accept_hello(std::span<const std::byte> body, const std::string& server, LinkHello& h, std::string& ack,
                  std::string& why) {
    if (!read_head(body, h) || after_head<LinkHello>(body).size() < h.hello_bytes) {
        why = "malformed hello";
        return false;
    }
    const auto hello = after_head<LinkHello>(body).first(h.hello_bytes);
    const xbuffer::XSchemaHelloResult r = xbuffer::accept_schema_hello<Roots...>(hello, ack, server);
    if (!r.accepted()) {
        why = !r.valid ? "schema handshake: " + r.message
                       : std::string("schema handshake: ") +
                             (r.entries.empty() ? "no root type" : xbuffer::to_string(r.entries.front().verdict));
        return false;
    }
    return true;
}

template <class... Roots>
void send_ack(Conn& c, Role role, std::uint64_t epoch, std::uint64_t seq, const std::string& name,
              const std::string& ack) {
    LinkAck a{};
    a.role = std::uint32_t(role);
    a.ack_bytes = std::uint32_t(ack.size());
    a.epoch = epoch;
    a.seq = seq;
    copy_name(a.name, name);
    c.send(f_ack, {bytes_of(a), ack});
}

// The client side: reads the ack. False: `why` says why the link is unusable.
template <class... Roots>
bool read_ack(std::span<const std::byte> body, LinkAck& a, std::string& why) {
    if (!read_head(body, a) || after_head<LinkAck>(body).size() < a.ack_bytes) {
        why = "malformed ack";
        return false;
    }
    const auto r = xbuffer::read_schema_ack<Roots...>(after_head<LinkAck>(body).first(a.ack_bytes));
    if (!r) {
        why = "schema ack: " + r.message;
        return false;
    }
    return true;
}

inline void send_refuse(Conn& c, const std::string& why) {
    c.send(f_refuse, {why});
    c.closing = true;
}

}  // namespace td

#endif
