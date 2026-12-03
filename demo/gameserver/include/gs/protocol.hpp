// Game server demo: frame types and limits of every link (protocol 2).
//
//   client <-> gateway   untrusted: the gateway checks tickets, caps frames and
//                        rate-limits. Frame: u32 length | u8 type | body.
//   gateway <-> logic    server link. Frame: u32 length | u8 type | u8 pad |
//   logic  <-> logic     u16 0 | body | pad zero bytes, so every frame is a
//                        multiple of 8 bytes and every body starts 8-byte
//                        aligned in the receive buffer (net.hpp).
//
// Bodies are fixed-width little-endian fields followed by XBuffer bytes (a
// schema hello or ack, a command wire, a delta, a save). On the server links
// the fixed fields add up to a multiple of 8, so the XBuffer bytes are 8-byte
// aligned too. The XBuffer bytes travel unchanged from the process that wrote
// them to the one that reads them.
//
// Commands carry a sequence number per player (u32 seq, outside the command
// wire). The logic node keeps last_seq, the highest it has handled, while the
// player is loaded and moves it along with a migration:
//   1. a command with seq <= last_seq is not run again: result `duplicate`;
//   2. only commands from the gateway the player is bound to run; others get
//      `retry_later`;
//   3. the login answer and every key delta carry the node's last_seq. After
//      a reconnect the client drops in-flight commands with seq <= last_seq
//      (they ran) and sends the others again with the same seq (they never
//      arrived). On a live session a key delta ends the commands waiting for
//      an answer with seq <= last_seq the same way (they ran; their answers
//      were on deltas the client did not apply: a former owner's that the
//      gateway dropped after a migration, or ones skipped while resyncing)
//      and leaves the others alone. A g_login_ok on a live connection means the same: the
//      gateway logged the session in again (its link to the logic node came
//      back, or the node did not hold the player), and commands in flight
//      on the old link are lost. With the `rolled_back` flag the node had to load the player
//      again and set last_seq to the highest seq the gateway had forwarded:
//      in-flight commands with seq <= last_seq did not apply and never will,
//      the client reports them so; the others it sends again after a
//      reconnect, or keeps waiting for (they were forwarded after the load);
//      a new session (no token) sends nothing again. Seqs never go down;
//   4. a command turned away without running (busy, retry_later,
//      rate_limited) leaves last_seq alone; the client sends it again with a
//      new seq, unless a rolled_back key delta came first (it was chosen from
//      a state that is gone);
//   5. logic nodes never forward player commands to each other: a node that
//      does not hold the player answers `retry_later` and tells the gateway
//      (l_unknown), which logs the session in again where the player is.
//
// A migration is a two-step handoff between logic nodes (migrate.hpp): the
// source keeps the player, answers its commands `retry_later` and sends
// n_migrate; the target loads the images, moves the owner record in Redis
// (transfer) and only then takes the player over, answers n_migrate_ack and
// tells the gateway (l_moved). The source drops the player when the ack says
// ok, serves it again when it says fail, and asks Redis when no ack comes
// within 2 s or the link drops.
#ifndef GS_PROTOCOL_HPP
#define GS_PROTOCOL_HPP

#include <cstddef>
#include <cstdint>

namespace gs {

constexpr std::uint32_t kProtocolVersion = 2;

enum Frame : std::uint8_t {
    // client -> gateway
    c_hello = 1,    // u32 protocol version, then a schema hello (xbuffer_handshake.hpp)
    c_login = 2,    // u64 player, u64 resume token (0: new session), u64 ticket expiry (Unix s), 32 B ticket MAC
    c_command = 3,  // u32 seq, game::Command wire
    c_ping = 4,     // u64 client time
    c_logout = 5,   // (empty)
    c_resync = 6,   // (empty): a delta did not apply; send key deltas
    // gateway -> client
    g_ack = 20,         // schema ack
    g_login_ok = 21,    // u64 resume token, u32 logic node, u32 last_seq, u8 LoginFlags (again while live: rule 3)
    g_error = 22,       // text; the gateway closes the connection after it
    g_pong = 23,        // u64 client time
    g_downlink = 24,    // u8 stream, u8 DeltaFlags, [u32 seq when key or ack], delta
    g_result = 25,      // u32 seq, u8 Result
    g_login_fail = 26,  // u8 LoginFail, text; the gateway closes the connection after it
    // gateway -> logic (each body starts with u64 player, except l_hello)
    l_hello = 40,    // u32 gateway id, u32 shard index (the link is for that shard), then a schema hello (server role)
    l_login = 41,    // u64 player, u8 LoginRequest flags, 3 B 0, u32 seq floor (the highest seq forwarded)
    l_command = 42,  // u64 player, u32 seq, u32 0, command wire
    l_logout = 43,   // u64 player
    l_resync = 44,   // u64 player
    l_migrate = 45,  // u64 player, u32 target node, u32 0 (an operator action: the gateway's POST /migrate)
    // logic -> gateway
    l_ack = 60,         // u32 node id, u32 shards, u64 incarnation (new at every start), then a schema ack
    l_downlink = 61,    // u64 player, u8 stream, u8 DeltaFlags, u16 0, u32 seq, delta
    l_moved = 62,       // u64 player, u32 node now holding it, u32 node it came from (both ends of a migration send it)
    l_login_ok = 63,    // u64 player, u32 last_seq, u8 LoginFlags, 3 B 0
    l_login_fail = 64,  // u64 player, u8 LoginFail, 3 B 0, u32 node (for redirect)
    l_result = 65,      // u64 player, u32 seq, u8 Result, 3 B 0
    l_unknown = 66,     // u64 player: this node does not hold it; log the session in again
    l_kick = 67,        // u64 player: it logged in through another gateway
    // logic -> logic
    n_hello = 80,    // u32 node id, u32 0, then a schema hello (server role)
    n_ack = 81,      // u32 node id, u32 0, then a schema ack
    n_join = 82,     // u64 alliance, u64 player, u32 reply node, u32 0
    n_joined = 83,   // u64 player, u64 alliance (0: full; kJoinUnavailable: not loaded now)
    n_migrate = 84,  // u64 player, u64 migration, u32 source node, u32 gateway, u32 last_seq, u32 owner token
                     // size, u32 player wire size, u32 0, the source's owner token (store.hpp), zero bytes to
                     // a multiple of 8, player wire, zero bytes to a multiple of 8, city wire (migrate.hpp)
    n_migrate_ack = 85,  // u64 player, u64 migration, u8 1 (taken over) or 0 (refused: the source keeps it), 3 B 0, u32 0
};

// n_joined: the alliance is not loaded on its node now (its claim is in
// flight, or Redis did not answer): the join did not run, retry_later.
constexpr std::uint64_t kJoinUnavailable = ~std::uint64_t{0};

enum class Stream : std::uint8_t { player = 0, city = 1 };

// g_downlink / l_downlink flags.
enum DeltaFlags : std::uint8_t {
    delta_key = 1,          // a key delta: the whole state; seq is the node's last_seq
    delta_ack = 2,          // the last delta of command `seq`: it ran and this is its effect
    delta_rolled_back = 4,  // with delta_key: the state went back; in-flight commands did not apply
};

// The result of a command that no delta acknowledges.
enum class Result : std::uint8_t {
    accepted = 0,      // ran; nothing changed at this moment (an alliance join completes later)
    malformed = 1,     // the command wire failed the bounds check
    refused = 2,       // the game rules or the session refused it
    rate_limited = 3,  // over the session's rate; not run
    busy = 4,          // the server is overloaded; not run
    retry_later = 5,   // the player is moving or not loaded here; not run
    duplicate = 6,     // seq <= last_seq: handled before
};
constexpr std::size_t kResultCodes = 7;

inline const char* result_name(Result r) {
    switch (r) {
        case Result::accepted: return "accepted";
        case Result::malformed: return "malformed";
        case Result::refused: return "refused";
        case Result::rate_limited: return "rate_limited";
        case Result::busy: return "busy";
        case Result::retry_later: return "retry_later";
        case Result::duplicate: return "duplicate";
    }
    return "unknown";
}

// g_login_ok / l_login_ok flags.
enum LoginFlags : std::uint8_t {
    login_resumed = 1,  // g_login_ok: the session was resumed with its token
    // The node did not hold the player and loaded it (from storage, or new):
    // last_seq is the gateway's seq floor, and in-flight commands up to it did
    // not apply (sequence rule 3). Its key deltas carry delta_rolled_back.
    login_rolled_back = 2,
    login_created = 4,  // a new player
};

// l_login flags.
enum LoginRequest : std::uint8_t {
    login_request_resume = 1,  // the client holds state from this session (a resume, or a login again after l_unknown)
};

enum class LoginFail : std::uint8_t {
    bad_ticket = 1,           // the MAC does not match (forged, or for another player)
    expired_ticket = 2,
    unavailable = 3,          // no link to the player's logic node, or it did not answer
    full = 4,                 // the node admits no more players
    storage_unavailable = 5,  // the node cannot load the player now
    redirect = 6,             // l_login_fail only: another node holds the player
};
constexpr std::size_t kLoginFailCodes = 7;

inline const char* login_fail_name(LoginFail f) {
    switch (f) {
        case LoginFail::bad_ticket: return "bad_ticket";
        case LoginFail::expired_ticket: return "expired_ticket";
        case LoginFail::unavailable: return "unavailable";
        case LoginFail::full: return "full";
        case LoginFail::storage_unavailable: return "storage_unavailable";
        case LoginFail::redirect: return "redirect";
    }
    return "unknown";
}

// Limits: a frame longer than its link's limit closes the connection before
// its body is buffered.
constexpr std::size_t kClientFrameLimit = 4096;     // client -> gateway
constexpr std::size_t kCommandLimit = 4096;         // a command wire
constexpr std::size_t kServerFrameLimit = 1 << 20;  // server links
// A buffer whose limit fits a slot (XBUFFER_SLOT_MAX_BYTES, 256 KiB, less the
// slot's 64-byte header) lives in a slot of the library's slab and grows in
// place, instead of in a mapping of its own: 40,000 players stay far below
// vm.max_map_count. These limits fill the 128 KiB and 64 KiB slots. A limit
// above a slot needs a larger vm.max_map_count (README).
constexpr std::size_t kSlotHeader = 64;
constexpr std::size_t kPlayerLimit = (128 << 10) - kSlotHeader;
constexpr std::size_t kCityLimit = (64 << 10) - kSlotHeader;
constexpr std::size_t kAllianceLimit = 1 << 20;
constexpr std::size_t kConfigLimit = 64 << 10;
constexpr std::size_t kTicketMacBytes = 32;

// Unsent bytes a connection may hold in the gateway.
constexpr std::size_t kClientOutLimit = 256 << 10;  // a client that does not read: closed, its session kept
// The kernel send buffer of a client socket, fixed (no autotuning, which
// grows it to 4 MiB): with kClientOutLimit it bounds the memory per client.
constexpr int kClientSendBuffer = 64 << 10;
constexpr std::size_t kLinkBusyBytes = 4 << 20;     // a logic node link: new commands to it get `busy`
constexpr std::size_t kLinkFailBytes = 64 << 20;    // a logic node link: closed, like a link failure

// Game rules shared by the logic nodes and the bots (the bots choose valid
// commands from their replica).
constexpr std::int32_t kFarmMaxLevel = 20;
constexpr std::int64_t kFarmGoldPerLevel = 100;
constexpr std::uint64_t kAllianceCount = 16;  // alliances 1..16, each owned by node (id % nodes)

}  // namespace gs

#endif
