// Game server demo: the byte helpers every link uses, with no socket and no
// operating system header, so the client core (client_core.hpp) builds on
// every client platform (MSVC, no exceptions) with them.
//
//   little-endian put_u8 / put_u32 / put_u64 and a bounds-checked Reader;
//   client link frames: u32 length (of what follows) | u8 type | body.
#ifndef GS_WIRE_HPP
#define GS_WIRE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace gs {

using Clock = std::chrono::steady_clock;

inline std::uint64_t now_us() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

// ---- Little-endian helpers -------------------------------------------------------

inline void put_u8(std::string& s, std::uint8_t v) { s.push_back(char(v)); }
inline void put_u32(std::string& s, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back(char((v >> (8 * i)) & 0xFF));
}
inline void put_u64(std::string& s, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) s.push_back(char((v >> (8 * i)) & 0xFF));
}
// The same into memory the caller owns (a frame written in place).
inline void store_u32(char* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = char((v >> (8 * i)) & 0xFF);
}
inline void store_u64(char* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = char((v >> (8 * i)) & 0xFF);
}

// Reads fixed-width fields from a body; every read is bounds-checked and a
// short body sets ok = false instead of reading past the end.
struct Reader {
    std::string_view s;
    std::size_t pos = 0;
    bool ok = true;

    std::uint64_t uint(int bytes) {
        if (s.size() - pos < std::size_t(bytes)) {
            ok = false;
            pos = s.size();
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= std::uint64_t(static_cast<unsigned char>(s[pos + std::size_t(i)])) << (8 * i);
        pos += std::size_t(bytes);
        return v;
    }
    std::uint8_t u8() { return std::uint8_t(uint(1)); }
    std::uint16_t u16() { return std::uint16_t(uint(2)); }
    std::uint32_t u32() { return std::uint32_t(uint(4)); }
    std::uint64_t u64() { return uint(8); }
    std::string_view rest() {
        std::string_view r = s.substr(pos);
        pos = s.size();
        return r;
    }
};

// ---- Frames ----------------------------------------------------------------------

// Appends one frame to `out`: u32 length | u8 type | head | body.
inline void append_frame(std::string& out, std::uint8_t type, std::string_view head, std::string_view body) {
    put_u32(out, std::uint32_t(1 + head.size() + body.size()));
    put_u8(out, type);
    out.append(head);
    out.append(body);
}

// Splits the complete frames off the front of `in` and calls
// on_frame(type, body) for each, until it returns false. Returns the bytes
// used. A header that claims a length of 0 or more than max_frame + 1 sets
// `bad` (the caller closes the connection): it is refused before its body is
// buffered.
template <typename OnFrame>
std::size_t split_frames(std::string_view in, std::size_t max_frame, bool& bad, OnFrame&& on_frame) {
    std::size_t pos = 0;
    bad = false;
    while (in.size() - pos >= 5) {
        Reader r{in.substr(pos, 4)};
        const std::uint32_t len = r.u32();
        if (len == 0 || len > max_frame + 1) {
            bad = true;
            return pos;
        }
        if (in.size() - pos - 4 < len) break;
        const std::uint8_t type = std::uint8_t(in[pos + 4]);
        const std::string_view body = in.substr(pos + 5, len - 1);
        pos += 4 + std::size_t(len);
        if (!on_frame(type, body)) break;
    }
    return pos;
}

}  // namespace gs

#endif
