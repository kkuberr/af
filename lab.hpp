#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace lab {

constexpr uint16_t EtherType = 0x88b5;
constexpr size_t Ethernet = 14, Header = 40, Payload = Ethernet + Header;
constexpr size_t MaxFrame = 1514;
constexpr uint64_t Limit = 200000, TimeoutFlag = 1ull << 63;
constexpr uint64_t BadDataFlag = 1ull << 62, TimeMask = BadDataFlag - 1;

enum Type : uint32_t { Ready = 1, Data = 2, Stop = 3, StopAck = 4 };

inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

inline void put(uint8_t *p, uint32_t x) {
    p[0] = uint8_t(x >> 24);
    p[1] = uint8_t(x >> 16);
    p[2] = uint8_t(x >> 8);
    p[3] = uint8_t(x);
}

inline uint32_t get(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

struct Config {
    uint32_t id = 1, nodes = 3, bytes = 1024, run = 1, seconds = 600;
    uint64_t timeout_ns = 1000000000ull, startup_ns = 120000000000ull;
};

struct Frame {
    std::array<uint8_t, MaxFrame> storage{};
    uint8_t *data = storage.data();

    Frame() = default;
    Frame(const Frame &f) { *this = f; }

    Frame &operator=(const Frame &f) {
        if (this != &f) {
            require(f.length <= MaxFrame, "Frame too large");
            data = storage.data();
            length = f.length;
            std::memcpy(data, f.data, length);
        }
        return *this;
    }

    uint32_t length = 0;
    uint32_t field(size_t i) const { return get(data + Ethernet + 4 * i); }
    void field(size_t i, uint32_t v) { put(data + Ethernet + 4 * i, v); }
};

} // namespace lab

struct Options {
    lab::Config config;
    std::string iface, out = "node1.csv";
    uint32_t queue = 0;
    size_t max_cycles = 32000000;
    int cpu = -1, rt = 0;
    bool automatic = false, diagnose = false, copy = false, skb = false, lock = true;
};
