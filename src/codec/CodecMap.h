#pragma once
#include <cstdint>

#include "common/ffheaders.h"
#include "protocol/Packet.h"

// Single place mapping the packet-header codec byte to an ffmpeg codec id
// (the server signals what it encodes, the client opens a matching decoder).
inline uint8_t packetCodecByte(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_HEVC: return pkt::kCodecHevc;
        case AV_CODEC_ID_AV1:  return pkt::kCodecAv1;
        default:               return pkt::kCodecH264;
    }
}

inline AVCodecID codecIdFromPacketByte(uint8_t b) {
    switch (b) {
        case pkt::kCodecHevc: return AV_CODEC_ID_HEVC;
        case pkt::kCodecAv1:  return AV_CODEC_ID_AV1;
        default:              return AV_CODEC_ID_H264;
    }
}

inline const char* codecName(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_HEVC: return "HEVC";
        case AV_CODEC_ID_AV1:  return "AV1";
        default:               return "H.264";
    }
}
