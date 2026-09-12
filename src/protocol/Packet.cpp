#include "protocol/Packet.h"
#include <cstring>

namespace pkt {

namespace {
void put32(QByteArray& d, int off, uint32_t v) {
    d[off]     = static_cast<char>(v & 0xFF);
    d[off + 1] = static_cast<char>((v >> 8) & 0xFF);
    d[off + 2] = static_cast<char>((v >> 16) & 0xFF);
    d[off + 3] = static_cast<char>((v >> 24) & 0xFF);
}
void put16(QByteArray& d, int off, uint16_t v) {
    d[off]     = static_cast<char>(v & 0xFF);
    d[off + 1] = static_cast<char>((v >> 8) & 0xFF);
}
uint32_t get32(const char* p) {
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    return b[0] | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
}
uint16_t get16(const char* p) {
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    return static_cast<uint16_t>(b[0] | (uint16_t(b[1]) << 8));
}
} // namespace

void writeHeader(QByteArray& d, const Header& h) {
    std::memcpy(d.data(), &h.magic, 4);
    d[4] = h.version;
    d[5] = h.type;
    d[6] = h.flags;
    d[7] = h.codec;
    put32(d, 8, h.frameId);
    put32(d, 12, h.timestampMs);
    put32(d, 16, h.seq);
    put16(d, 20, h.blockId);
    put16(d, 22, h.frameSymbol);
    d[24] = h.k;
    d[25] = h.r;
    d[26] = h.blockIdx;
    d[27] = h.reserved1;
    put32(d, 28, h.frameLen);
    put16(d, 32, h.dataLen);
    put16(d, 34, h.reserved2);
}

Header parseHeader(const QByteArray& d) {
    Header h;
    if (d.size() < kHeaderSize) return h;
    const char* p = d.constData();
    std::memcpy(&h.magic, p, 4);
    h.version     = static_cast<uint8_t>(p[4]);
    h.type        = static_cast<uint8_t>(p[5]);
    h.flags       = static_cast<uint8_t>(p[6]);
    h.codec       = static_cast<uint8_t>(p[7]);
    h.frameId     = get32(p + 8);
    h.timestampMs = get32(p + 12);
    h.seq         = get32(p + 16);
    h.blockId     = get16(p + 20);
    h.frameSymbol = get16(p + 22);
    h.k           = static_cast<uint8_t>(p[24]);
    h.r           = static_cast<uint8_t>(p[25]);
    h.blockIdx    = static_cast<uint8_t>(p[26]);
    h.reserved1   = static_cast<uint8_t>(p[27]);
    h.frameLen    = get32(p + 28);
    h.dataLen     = get16(p + 32);
    h.reserved2   = get16(p + 34);
    return h;
}

} // namespace pkt
