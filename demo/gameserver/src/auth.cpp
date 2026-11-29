// Game server demo: secret files and random tokens (see auth.hpp).
#include "gs/auth.hpp"

#include <chrono>
#include <cstdio>
#include <random>
#if defined(__linux__)
#include <sys/random.h>
#elif defined(__APPLE__)
#include <sys/random.h>  // getentropy
#endif

namespace gs {

bool read_secret_file(const std::string& path, std::string& secret, std::string& error) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "cannot open " + path;
        return false;
    }
    secret.clear();
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && secret.size() < (1u << 20)) secret.append(buf, n);
    std::fclose(f);
    if (secret.size() < kMinSecretBytes) {
        error = path + " holds " + std::to_string(secret.size()) + " bytes; a secret needs at least " +
                std::to_string(kMinSecretBytes);
        return false;
    }
    return true;
}

std::uint64_t secure_random_u64() {
    std::uint64_t v = 0;
#if defined(__linux__)
    if (getrandom(&v, sizeof v, 0) == ssize_t(sizeof v)) return v;
#elif defined(__APPLE__)
    if (getentropy(&v, sizeof v) == 0) return v;
#endif
    std::random_device rd;  // the fallback: also the system's source on these platforms
    return (std::uint64_t(rd()) << 32) ^ rd();
}

std::uint64_t unix_seconds() {
    return std::uint64_t(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

}  // namespace gs
