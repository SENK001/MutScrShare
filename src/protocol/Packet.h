#pragma once
#include <cstdint>
#include <QByteArray>

namespace pkt {

// Network datagram framing for the UDP multicast stream.
// Little-endian byte order throughout (all supported targets are LE).

constexpr uint32_t kMagic   = 0x3153534D; // "MSS1"
constexpr uint8_t  kVersion = 1;

constexpr int    kHeaderSize    = 36;
constexpr int    kDatagramSize  = 1200;                  // total payload per UDP datagram
constexpr uint16_t kSymbolSize  = kDatagramSize - kHeaderSize; // 1164 bytes of symbol payload
// frameSymbol is a uint16_t; keep every sender/receiver allocation bounded by
// the same protocol limit instead of trusting the wire frameLen field.
constexpr uint32_t kMaxFrameSymbols = 60000;
constexpr uint32_t kMaxFrameBytes   = kMaxFrameSymbols * kSymbolSize;

constexpr uint8_t kTypeData   = 0;
constexpr uint8_t kTypeParity = 1;

constexpr uint8_t kFlagKeyframe = 0x01; // frame is a keyframe / IDR

// Video codec carried by the stream (header byte 7)
constexpr uint8_t kCodecH264 = 0;
constexpr uint8_t kCodecHevc = 1;
constexpr uint8_t kCodecAv1  = 2;

// Default multicast session parameters
constexpr const char* kDefaultGroup = "239.255.23.11";
constexpr quint16     kDefaultPort  = 6007;

struct Header {
    uint32_t magic        = kMagic;
    uint8_t  version      = kVersion;
    uint8_t  type         = kTypeData;
    uint8_t  flags        = 0;
    uint8_t  codec        = kCodecH264; // payload codec (kCodecH264 / kCodecHevc / kCodecAv1)
    uint32_t frameId      = 0;   // monotonic per encoded frame
    uint32_t timestampMs  = 0;   // capture timestamp (ms), used for latency stats
    uint32_t seq          = 0;   // global sequence over DATA packets
    uint16_t blockId      = 0;   // FEC block id (monotonic over stream)
    uint16_t frameSymbol  = 0;   // DATA: symbol index; PARITY: first DATA index of the block
    uint8_t  k            = 0;   // number of DATA symbols in this block
    uint8_t  r            = 0;   // number of PARITY symbols for this block (0 => unprotected)
    uint8_t  blockIdx     = 0;   // index within block: DATA 0..k-1, PARITY 0..r-1
    uint8_t  reserved1    = 0;
    uint32_t frameLen     = 0;   // encoded size (bytes) of the whole frame
    uint16_t dataLen      = 0;   // meaningful bytes carried in this symbol
    uint16_t reserved2    = 0;
};

static_assert(sizeof(Header) == kHeaderSize, "Header must be exactly 36 bytes");

Header      parseHeader(const QByteArray& d);
void        writeHeader(QByteArray& d, const Header& h); // d must be >= kHeaderSize

inline bool isKeyframe(const Header& h) { return (h.flags & kFlagKeyframe) != 0; }

// A non-zero 24-bit stream/session id packed into the reserved header bytes.
// Receivers use it to resynchronise immediately when a sender restarts (the
// frameId starts over at 0), without confusing late packets from the old run.
inline uint32_t streamSession(const Header& h) {
    return static_cast<uint32_t>(h.reserved1) | (static_cast<uint32_t>(h.reserved2) << 8);
}
inline void setStreamSession(Header& h, uint32_t session) {
    h.reserved1 = static_cast<uint8_t>(session & 0xFF);
    h.reserved2 = static_cast<uint16_t>((session >> 8) & 0xFFFF);
}

} // namespace pkt
