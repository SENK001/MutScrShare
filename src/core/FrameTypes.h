#pragma once
#include <QByteArray>
#include <cstdint>

// Frame rates below this (in tenths of fps) are reported to the log so a
// struggling encoder/decoder/network does not go unnoticed. The first seconds
// after start are ignored: the stream needs to ramp up first.
constexpr qint64 kLowFpsX10 = 200; // 20.0 fps
constexpr qint64 kLowFpsWarmupMs = 3000;

// A captured BGRA frame handed from the capture side to the encode side.
struct CaptureFrame {
    QByteArray bgra;   // row pitch = pitch
    int width  = 0;
    int height = 0;
    int pitch  = 0;
    uint32_t timestampMs = 0;
};
