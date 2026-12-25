#pragma once
#include <QByteArray>
#include <cstdint>

namespace annexb_detail {

inline bool isStartCodeAt(const uint8_t* p, int size, int pos, int& length) {
    if (pos + 4 <= size && p[pos] == 0 && p[pos + 1] == 0 && p[pos + 2] == 0 &&
        p[pos + 3] == 1) {
        length = 4;
        return true;
    }
    if (pos + 3 <= size && p[pos] == 0 && p[pos + 1] == 0 && p[pos + 2] == 1) {
        length = 3;
        return true;
    }
    return false;
}

} // namespace annexb_detail

// Convert an ffmpeg AVPacket (which may be Annex-B or AVCC length-prefixed,
// depending on encoder) into pure Annex-B (start-code) form. Frames produced
// this way are self-contained (SPS/PPS are embedded on keyframes) so the
// receiver's decoder never needs out-of-band extradata.
inline QByteArray toAnnexB(const uint8_t* p, int size) {
    QByteArray out;
    if (size <= 0) return out;
    if (size < 4) {
        out.append(reinterpret_cast<const char*>(p), size);
        return out;
    }

    // A leading 00 00 01 is ambiguous: it can be a 3-byte Annex-B start code
    // or the top bytes of an AVCC NAL length in 256..511. Only treat the
    // packet as AVCC when the whole buffer parses as a sequence of lengths.
    bool avcc = true;
    bool anyNal = false;
    int i = 0;
    while (i + 4 <= size) {
        const uint32_t n = (uint32_t(p[i]) << 24) | (uint32_t(p[i + 1]) << 16) |
                           (uint32_t(p[i + 2]) << 8) | uint32_t(p[i + 3]);
        if (n == 0 || n > static_cast<uint32_t>(size - i - 4)) {
            avcc = false;
            break;
        }
        i += 4 + static_cast<int>(n);
        anyNal = true;
    }
    if (i != size) avcc = false;

    if (avcc && anyNal) {
        out.reserve(size + 16);
        i = 0;
        while (i + 4 <= size) {
            const uint32_t n = (uint32_t(p[i]) << 24) | (uint32_t(p[i + 1]) << 16) |
                               (uint32_t(p[i + 2]) << 8) | uint32_t(p[i + 3]);
            i += 4;
            out.append(char(0));
            out.append(char(0));
            out.append(char(0));
            out.append(char(1));
            out.append(reinterpret_cast<const char*>(p + i), static_cast<int>(n));
            i += static_cast<int>(n);
        }
        return out;
    }

    int scLen = 0;
    if (annexb_detail::isStartCodeAt(p, size, 0, scLen)) {
        out.append(reinterpret_cast<const char*>(p), size);
        return out;
    }
    out.append(reinterpret_cast<const char*>(p), size);
    return out;
}

// Extract all H.264/HEVC parameter-set NALs (including their original 3- or
// 4-byte start codes) from an Annex-B access unit. The last NAL is kept in
// full; older code stopped three bytes early at the end of the buffer.
inline QByteArray extractParameterSets(const QByteArray& au, bool hevc) {
    QByteArray out;
    const int n = au.size();
    if (n <= 0) return out;
    const auto* p = reinterpret_cast<const uint8_t*>(au.constData());
    int i = 0;
    int nalStart = -1;
    int nalCodeStart = -1;

    auto appendPrevious = [&](int end) {
        if (nalCodeStart < 0 || nalCodeStart >= end) return;
        const uint8_t b = p[nalCodeStart];
        const bool isParam =
            hevc ? (((b >> 1) & 0x3F) == 32 || ((b >> 1) & 0x3F) == 33 ||
                    ((b >> 1) & 0x3F) == 34)
                 : ((b & 0x1F) == 7 || (b & 0x1F) == 8);
        if (isParam) out.append(reinterpret_cast<const char*>(p + nalStart), end - nalStart);
    };

    while (i < n) {
        int scLen = 0;
        if (annexb_detail::isStartCodeAt(p, n, i, scLen)) {
            if (nalCodeStart >= 0) appendPrevious(i);
            nalStart = i;
            nalCodeStart = i + scLen;
            i = nalCodeStart;
        } else {
            ++i;
        }
    }
    if (nalCodeStart >= 0 && nalCodeStart < n) appendPrevious(n);
    return out;
}
