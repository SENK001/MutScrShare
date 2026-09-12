// Controlled cursor rendering test: installs a synthetic monochrome cursor,
// moves the mouse to a known position, captures and dumps the region so the
// shape rendering and the position semantics can be verified.
#include <QCoreApplication>
#include <QByteArray>
#include <cstdio>
#include <cstring>

#include <windows.h>

#include "capture/DxgiScreenCapture.h"

#ifndef OCR_NORMAL
#define OCR_NORMAL 32512 // IDC_ARROW
#endif

static void printRegion(const QByteArray& bgra, int pitch, int x0, int y0, int w, int h) {
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const uint8_t* p =
                reinterpret_cast<const uint8_t*>(bgra.constData()) + (int64_t)(y0 + y) * pitch +
                (x0 + x) * 4;
            const int lum = (p[0] + p[1] + p[2]) / 3; // BGR
            std::putchar(lum < 64 ? '#' : (lum < 192 ? '+' : '.'));
        }
        std::putchar('\n');
    }
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);

    // 16x16 fully-opaque monochrome cursor, 4x4 alternating black/white blocks
    const int CW = 16, CH = 16;
    BYTE andPlane[CH * (CW / 8)];
    BYTE xorPlane[CH * (CW / 8)];
    std::memset(andPlane, 0x00, sizeof(andPlane)); // 0 => drawn (opaque)
    std::memset(xorPlane, 0x00, sizeof(xorPlane));
    for (int y = 0; y < CH; ++y) {
        for (int x = 0; x < CW; ++x) {
            const bool white = ((x / 4 + y / 4) % 2) == 0;
            if (white) xorPlane[y * (CW / 8) + x / 8] |= (0x80 >> (x % 8));
        }
    }
    HCURSOR hc = CreateCursor(GetModuleHandle(nullptr), 2, 2, CW, CH, andPlane, xorPlane);
    if (!hc) {
        std::printf("CreateCursor failed %lu\n", GetLastError());
        return 1;
    }
    if (!SetSystemCursor(CopyIcon(hc), OCR_NORMAL)) {
        std::printf("SetSystemCursor failed %lu\n", GetLastError());
        DestroyCursor(hc);
        return 1;
    }
    DestroyCursor(hc);

    SetCursorPos(400, 400);
    Sleep(400);

    auto mons = DxgiScreenCapture::enumerateMonitors();
    if (mons.isEmpty()) {
        std::printf("no monitor\n");
        SystemParametersInfo(SPI_SETCURSORS, 0, nullptr, 0);
        return 1;
    }
    DxgiScreenCapture cap;
    QString err;
    if (!cap.openByDeviceName(mons.first().name, &err)) {
        std::printf("open failed: %s\n", qPrintable(err));
        SystemParametersInfo(SPI_SETCURSORS, 0, nullptr, 0);
        return 1;
    }
    cap.setCursorEnabled(true);

    QByteArray bgra;
    int w = 0, h = 0, pitch = 0;
    for (int i = 0; i < 40; ++i) {
        auto st = cap.capture(100, bgra, w, h, pitch);
        if (st == DxgiScreenCapture::Status::NewFrame && cap.cursorShapeValid()) break;
    }

    std::printf("cursor: type=%u  %dx%d pitch=%u bytes=%zu hotspot=(%d,%d) rawPos=(%d,%d) visible=%d\n",
                cap.cursorType(), cap.cursorW(), cap.cursorH(), cap.cursorPitch(),
                cap.cursorShapeBytes(), cap.cursorHotX(), cap.cursorHotY(), cap.cursorRawX(),
                cap.cursorRawY(), cap.cursorVisible());
    {
        const int bx = cap.cursorRawX() - 6;
        const int by = cap.cursorRawY() - 6;
        std::printf("mouse was set to (400,400); dumping %d..%d (rawPos-6):\n", bx, bx + 27);
        printRegion(bgra, pitch, bx, by, 28, 28);
    }

    cap.close();
    SystemParametersInfo(SPI_SETCURSORS, 0, nullptr, 0); // restore cursors
    return 0;
}
