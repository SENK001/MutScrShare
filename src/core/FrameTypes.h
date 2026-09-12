#pragma once
#include <QByteArray>
#include <cstdint>

// A captured BGRA frame handed from the capture side to the encode side.
struct CaptureFrame {
    QByteArray bgra;   // row pitch = pitch
    int width  = 0;
    int height = 0;
    int pitch  = 0;
    uint32_t timestampMs = 0;
};
