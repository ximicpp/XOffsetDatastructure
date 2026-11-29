// Game server demo: login tickets and random tokens.
//
// A login service (not part of the demo) authenticates the player and hands
// the client a ticket: the player id, an expiry time and
//     HMAC-SHA-256(secret, "gs-ticket-v1" | u64 player | u64 expiry)
// The gateway checks the ticket with the same secret and keeps no state for
// it. In the demo the bots sign their own tickets with the secret file the
// gateway reads (--auth-secret-file).
#ifndef GS_AUTH_HPP
#define GS_AUTH_HPP

#include "gs/sha256.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace gs {

constexpr std::size_t kMinSecretBytes = 16;

inline std::string ticket_message(std::uint64_t player, std::uint64_t expiry) {
    std::string m = "gs-ticket-v1";
    for (int i = 0; i < 8; ++i) m.push_back(char((player >> (8 * i)) & 0xFF));
    for (int i = 0; i < 8; ++i) m.push_back(char((expiry >> (8 * i)) & 0xFF));
    return m;
}

inline Digest sign_ticket(std::string_view secret, std::uint64_t player, std::uint64_t expiry) {
    return hmac_sha256(secret, ticket_message(player, expiry));
}

enum class TicketCheck : std::uint8_t { ok, forged, expired };

// `mac` is 32 bytes. Expiry is in Unix seconds.
inline TicketCheck check_ticket(std::string_view secret, std::uint64_t player, std::uint64_t expiry,
                                const std::uint8_t* mac, std::uint64_t now_unix_s) {
    const Digest want = sign_ticket(secret, player, expiry);
    if (!equal_constant_time(want.data(), mac, want.size())) return TicketCheck::forged;
    if (expiry < now_unix_s) return TicketCheck::expired;
    return TicketCheck::ok;
}

// The whole file is the secret (at least kMinSecretBytes bytes). False with
// a reason in `error`.
bool read_secret_file(const std::string& path, std::string& secret, std::string& error);

// From the operating system's random source (getrandom on Linux).
std::uint64_t secure_random_u64();

std::uint64_t unix_seconds();

}  // namespace gs

#endif
