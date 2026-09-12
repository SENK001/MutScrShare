#pragma once
#include <QByteArray>
#include <cstdint>

// Convert an ffmpeg AVPacket (which may be Annex-B or AVCC length-prefixed,
// depending on encoder) into pure Annex-B (start-code) form. Frames produced
// this way are self-contained (SPS/PPS are embedded on keyframes) so the
// receiver's decoder never needs out-of-band extradata.
inline QByteArray toAnnexB(const uint8_t* p, int size) {
    QByteArray out;
    if (size < 4) {
        out.append(reinterpret_cast<const char*>(p), size);
        return out;
    }
    const bool annexB =
        (p[0] == 0 && p[1] == 0 && p[2] == 1) ||
        (p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1);
    if (annexB) {
        out.append(reinterpret_cast<const char*>(p), size);
        return out;
    }
    // AVCC: 4-byte big-endian NAL length prefixes
    out.reserve(size + 16);
    int i = 0;
    while (i + 4 <= size) {
        uint32_t n = (uint32_t(p[i]) << 24) | (uint32_t(p[i + 1]) << 16) |
                     (uint32_t(p[i + 2]) << 8) | uint32_t(p[i + 3]);
        i += 4;
        if (n > uint32_t(size - i)) {
            // malformed; bail out with raw copy
            out.clear();
            out.append(reinterpret_cast<const char*>(p), size);
            return out;
        }
        out.append(char(0));
        out.append(char(0));
        out.append(char(0));
        out.append(char(1));
        out.append(reinterpret_cast<const char*>(p + i), n);
        i += n;
    }
    if (i < size) out.append(reinterpret_cast<const char*>(p + i), size - i);
    return out;
}
