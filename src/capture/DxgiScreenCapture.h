#pragma once
#include <QByteArray>
#include <QString>
#include <QRect>
#include <QVector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

using Microsoft::WRL::ComPtr;

struct MonitorInfo {
    int      adapterIndex = 0;
    int      outputIndex  = 0;
    QString  name;        // e.g. "\\\\.\\DISPLAY1"
    QString  friendlyName;
    QRect    geometry;
    bool     primary = false;
    QString  key() const; // stable id for the combo box
};

// Captures a single desktop output using DXGI Desktop Duplication.
class DxgiScreenCapture {
public:
    DxgiScreenCapture();
    ~DxgiScreenCapture();
    DxgiScreenCapture(const DxgiScreenCapture&) = delete;
    DxgiScreenCapture& operator=(const DxgiScreenCapture&) = delete;

    static QVector<MonitorInfo> enumerateMonitors();

    // open the output that reports the given device name (e.g. \\.\DISPLAY1)
    bool openByDeviceName(const QString& deviceName, QString* err = nullptr);

    // Status returned by capture()
    enum class Status { NewFrame, NoChange, AccessLost, Error, NotOpen };

    // Captures the current frame. Returns NewFrame and fills outBgra (pitch*height,
    // format B8G8R8A8) when the desktop changed within timeoutMs.
    Status capture(int timeoutMs, QByteArray& outBgra, int& width, int& height, int& rowPitch);

    void close();
    bool isOpen() const { return duplication_.Get() != nullptr; }

    // Draw the hardware mouse cursor into the captured frame (default on).
    void setCursorEnabled(bool on) { cursorEnabled_ = on; }
    bool cursorEnabled() const { return cursorEnabled_; }

    int  width()  const { return width_; }
    int  height() const { return height_; }
    QString lastError() const { return lastError_; }

    // diagnostics
    unsigned lastFormat() const { return lastFormat_; }
    unsigned lastAccumulated() const { return lastAccumulated_; }
    bool cursorVisible() const { return cursorVisible_; }
    bool cursorShapeValid() const { return cursorShapeValid_; }
    unsigned cursorType() const { return cursorInfo_.Type; }
    int cursorW() const { return static_cast<int>(cursorInfo_.Width); }
    int cursorH() const { return static_cast<int>(cursorInfo_.Height); }
    unsigned cursorPitch() const { return cursorInfo_.Pitch; }
    int cursorRawX() const { return cursorX_; }
    int cursorRawY() const { return cursorY_; }
    int cursorHotX() const { return static_cast<int>(cursorInfo_.HotSpot.x); }
    int cursorHotY() const { return static_cast<int>(cursorInfo_.HotSpot.y); }
    size_t cursorShapeBytes() const { return cursorShape_.size(); }

private:
    bool createDeviceForOutput(int adapterIndex, int outputIndex, QString* err);
    bool createStaging(int w, int h);
    void setError(const QString& s) { lastError_ = s; }

    ComPtr<ID3D11Device>          device_;
    ComPtr<ID3D11DeviceContext>   context_;
    ComPtr<IDXGIOutputDuplication>      duplication_;
    ComPtr<ID3D11Texture2D>       staging_;

    int      width_  = 0;
    int      height_ = 0;
    QString  lastError_;
    unsigned lastFormat_ = 0;
    unsigned lastAccumulated_ = 0;
    bool     deviceReady_ = false;

    // hardware cursor state (Desktop Duplication reports it separately)
    bool cursorEnabled_ = true;
    bool cursorVisible_ = false;
    bool cursorShapeValid_ = false;
    int  cursorX_ = 0, cursorY_ = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursorInfo_{};
    std::vector<uint8_t> cursorShape_;

    void drawCursor(uint8_t* dst, int w, int h, int pitch);
};
