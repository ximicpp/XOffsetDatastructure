// Trading demo: the frames between the processes (README section 3).
//
//   gateway -> primary    feed packets: one per 1 ms period, fixed-size messages
//   gateway -> replica    the same packets (replication by replay, the default)
//   primary -> replica    replay: a snapshot when the replica attaches, then digest
//                         checks; delta: deltas of the shard state (touched_only);
//                         both: heartbeats, handover, end
//   replica -> risk       shared deltas (one encoding for every subscriber)
//   every link            hello / ack first: the role, the epoch, and the schema
//                         handshake of the root types the link carries
//
// A frame's body starts with one of the records below, copied out with
// read_head (they are plain records of the demo's framing, not state). The
// state itself travels only as XBuffer bytes: fixed message batches, deltas
// and compact wires.
#ifndef TD_PROTOCOL_HPP
#define TD_PROTOCOL_HPP

#include <cstdint>

namespace td {

enum Frame : std::uint8_t {
    f_hello = 1,      // LinkHello, then the schema hello
    f_ack = 2,        // LinkAck, then the schema ack
    f_feed = 3,       // FeedHead, then the packet's batches
    f_delta = 4,      // DeltaHead, then a delta of the shard state
    f_heartbeat = 5,  // DeltaHead: a period that changed nothing
    f_resync = 6,     // (empty) the receiver lost the stream: send a key delta
    f_handover = 7,   // Handover: the primary steps down, the replica takes over now;
                      // (empty) primary -> gateway: mark the feed for a handover
    f_end = 8,        // End: the session is over
    f_fenced = 9,     // Fenced: a primary of a newer epoch took the feed
    f_refuse = 10,    // text: why the server closes the link
    f_check = 11,     // Check: the primary's digest at a sequence number (replay)
    f_mark = 12,      // Mark: gateway -> primary and replicas, right after a packet
};

// How a replica follows its primary (it asks in its hello).
enum class Replicate : std::uint32_t {
    replay = 1,  // the gateway feeds the replica too; it applies the same packets
    delta = 2,   // the primary touches what it changes and sends a delta per period
};

inline const char* replicate_name(Replicate m) { return m == Replicate::delta ? "delta" : "replay"; }

enum class Role : std::uint32_t { primary = 1, replica = 2, subscriber = 3 };

inline const char* role_name(Role r) {
    switch (r) {
        case Role::primary: return "primary";
        case Role::replica: return "replica";
        case Role::subscriber: return "subscriber";
    }
    return "?";
}

// The first frame of a link, from the side that connects.
struct LinkHello {
    std::uint32_t role;         // Role
    std::uint32_t hello_bytes;  // the schema hello that follows
    std::uint64_t epoch;        // a primary: its epoch; others: 0
    std::uint64_t seq;          // the last feed message its state holds (to the gateway)
    char name[16];
    std::uint32_t replicate;    // a replica to its primary: Replicate
    std::uint32_t reserved;
};

// The answer: the server's epoch and position, then the schema ack.
struct LinkAck {
    std::uint32_t role;       // the server's role
    std::uint32_t ack_bytes;  // the schema ack that follows
    std::uint64_t epoch;
    std::uint64_t seq;
    char name[16];
};

// A feed packet: the period's messages as fixed-size message batches, each
// preceded by its size (u64) and padded to 8 bytes (td/book.hpp, Packet).
struct FeedHead {
    std::uint64_t period;     // 0: the opening book
    std::uint64_t first_seq;  // the first message's sequence number
    std::uint64_t last_seq;   // the last one's
    std::uint64_t ref;        // the demo's check: the exchange's order set after last_seq (book.hpp)
    std::uint64_t sent_ns;    // when the gateway sent it (a period's time when it was produced)
    std::uint32_t messages;
    std::uint32_t replay;     // 1: a gap fill, sent again to a new primary
};

// A delta (or a heartbeat) of the shard state.
struct DeltaHead {
    std::uint64_t seq;      // the state's sequence number after it
    std::uint64_t period;   // the feed period it closes
    std::uint64_t sent_ns;  // when the feed packet of that period was sent by the gateway
    std::uint32_t key;      // 1: a key delta (the whole state)
    std::uint32_t digest;   // 1: it carries the state's digest (checked by the receiver)
};

struct Handover {
    std::uint64_t seq;
    std::uint64_t digest;  // td::digest() of the state at seq
    std::uint64_t epoch;
};

// Replay: the primary's digest after a period's packet; the replica compares
// its own at the same sequence number (a drift check).
struct Check {
    std::uint64_t seq;
    std::uint64_t period;
    std::uint64_t digest;
};

// Sent by the gateway to the primary and every replica right after one
// packet, so that all of them stop at the same sequence number: the
// primary's handover (replay) is compared there.
struct Mark {
    std::uint64_t seq;  // the packet's last_seq
    std::uint64_t period;
};

struct End {
    std::uint64_t seq;     // the last feed message
    std::uint64_t ref;     // the exchange's order set after it
    std::uint64_t digest;  // the state's digest at seq (0 from the gateway)
    std::uint64_t epoch;
};

struct Fenced {
    std::uint64_t epoch;  // the newer primary's
};

}  // namespace td

#endif
