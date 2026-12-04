// Trading demo: the replicas' checkpoints (README section 1).
//
// A replica writes the state's compact wire to <dir>/ckpt-<seq>.xb (a
// temporary file, then rename) and appends a line to <dir>/manifest.tsv:
// seq, digest, file, bytes, microseconds, node. The replay tool jumps from
// them; a replica that replays the feed starts from the newest one.
#ifndef TD_CHECKPOINTS_HPP
#define TD_CHECKPOINTS_HPP

#include "td/book.hpp"
#include "xbuffer_receiver.hpp"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>

namespace td {

struct Checkpoint {
    std::uint64_t seq = 0;
    std::uint64_t digest = 0;
    std::string file;
};

// The checkpoints of a directory by sequence number (a checkpoint written
// twice, by two replicas at one seq, is the same state).
inline std::map<std::uint64_t, Checkpoint> read_manifest(const std::string& dir) {
    std::map<std::uint64_t, Checkpoint> out;
    std::ifstream in(dir + "/manifest.tsv");
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream f(line);
        Checkpoint c;
        std::string digest;
        if (f >> c.seq >> digest >> c.file) {
            c.digest = std::strtoull(digest.c_str(), nullptr, 16);
            out[c.seq] = c;
        }
    }
    return out;
}

// Loads one into `buf` (XReceiver::reload: the server tier checks the
// wire). False when the file is missing or does not load.
inline bool load_checkpoint(const std::string& dir, const Checkpoint& c, XBuffer<ShardState>& buf) {
    std::ifstream in(dir + "/" + c.file, std::ios::binary);
    if (!in) return false;
    const std::string wire((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    XReceiver<XLink::server_peer> rx(state_capacity());
    return bool(rx.reload(buf, wire));
}

}  // namespace td

#endif
