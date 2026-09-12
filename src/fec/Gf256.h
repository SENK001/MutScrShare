#pragma once
#include <cstdint>
#include <vector>

namespace gf {

// GF(2^8) arithmetic with primitive polynomial 0x11D.
// exp table has 512 entries so sums of logs never need a modulo guard.

inline const std::vector<uint8_t>& expTable() {
    static const std::vector<uint8_t> t = [] {
        std::vector<uint8_t> e(512, 0);
        uint8_t x = 1;
        for (int i = 0; i < 255; ++i) {
            e[i] = x;
            x = static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1D : 0));
        }
        for (int i = 255; i < 512; ++i) e[i] = e[i - 255];
        return e;
    }();
    return t;
}

inline const std::vector<uint8_t>& logTable() {
    static const std::vector<uint8_t> t = [] {
        std::vector<uint8_t> l(256, 0);
        const auto& e = expTable();
        for (int i = 0; i < 255; ++i) l[e[i]] = static_cast<uint8_t>(i);
        return l;
    }();
    return t;
}

inline uint8_t add(uint8_t a, uint8_t b) { return static_cast<uint8_t>(a ^ b); }

inline uint8_t mul(uint8_t a, uint8_t b) {
    if (!a || !b) return 0;
    return expTable()[logTable()[a] + logTable()[b]]; // index up to 508 < 512
}

inline uint8_t inv(uint8_t a) {
    if (a == 0) return 0; // undefined; guarded by caller
    return expTable()[255 - logTable()[a]];
}

} // namespace gf
