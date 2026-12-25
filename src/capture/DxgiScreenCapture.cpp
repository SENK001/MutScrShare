#include "capture/DxgiScreenCapture.h"

#include <QGuiApplication>
#include <QCursor>
#include <QDebug>
#include <d3d10.h>

#include <cstring>
#include <cstdio>

namespace {

QString hresultToString(HRESULT hr) {
    char buf[128] = {0};
    snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return QString::fromLatin1(buf);
}

} // namespace

QString MonitorInfo::key() const {
    return QString("%1|%2|%3").arg(adapterIndex).arg(outputIndex).arg(name);
}

DxgiScreenCapture::DxgiScreenCapture() = default;
DxgiScreenCapture::~DxgiScreenCapture() { close(); }

QVector<MonitorInfo> DxgiScreenCapture::enumerateMonitors() {
    QVector<MonitorInfo> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(factory.GetAddressOf()))))
        return out;

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, adapter.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++a) {
        DXGI_ADAPTER_DESC1 adesc{};
        adapter->GetDesc1(&adesc);
        QString adapterName = QString::fromWCharArray(adesc.Description);

        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.GetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++o) {
            ComPtr<IDXGIOutput1> output1;
            if (FAILED(output.As(&output1))) { output.Reset(); continue; }
            DXGI_OUTPUT_DESC odesc{};
            output->GetDesc(&odesc);
            MonitorInfo mi;
            mi.adapterIndex = static_cast<int>(a);
            mi.outputIndex  = static_cast<int>(o);
            mi.name         = QString::fromWCharArray(odesc.DeviceName);
            mi.geometry     = QRect(odesc.DesktopCoordinates.left,
                                    odesc.DesktopCoordinates.top,
                                    odesc.DesktopCoordinates.right - odesc.DesktopCoordinates.left,
                                    odesc.DesktopCoordinates.bottom - odesc.DesktopCoordinates.top);
            mi.primary      = (odesc.AttachedToDesktop && odesc.DesktopCoordinates.left == 0 &&
                               odesc.DesktopCoordinates.top == 0);
            mi.friendlyName = QString("%1  [%2x%3]%4")
                                  .arg(adapterName)
                                  .arg(mi.geometry.width())
                                  .arg(mi.geometry.height())
                                  .arg(mi.primary ? "  (primary)" : "");
            out.push_back(mi);
            output.Reset();
        }
        adapter.Reset();
    }
    return out;
}

bool DxgiScreenCapture::createDeviceForOutput(int adapterIndex, int outputIndex, QString* err) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(factory.GetAddressOf())))) {
        if (err) *err = "CreateDXGIFactory1 failed";
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    HRESULT hr = factory->EnumAdapters1(static_cast<UINT>(adapterIndex), adapter.GetAddressOf());
    if (FAILED(hr)) {
        if (err) *err = "EnumAdapters1 failed " + hresultToString(hr);
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                  D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL fl{};
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                           levels, 4, D3D11_SDK_VERSION,
                           device_.GetAddressOf(), &fl, context_.GetAddressOf());
    if (SUCCEEDED(hr) && device_) {
        // The device is shared with the encoder (GPU zero-copy) and AMF runs on
        // its own threads, so protect it against concurrent use.
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&mt))) && mt)
            mt->SetMultithreadProtected(TRUE);
    }
    if (FAILED(hr)) {
        device_.Reset();
        context_.Reset();
        if (err) *err = "D3D11CreateDevice failed " + hresultToString(hr);
        return false;
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(static_cast<UINT>(outputIndex), output.GetAddressOf());
    if (FAILED(hr)) {
        if (err) *err = "EnumOutputs failed " + hresultToString(hr);
        return false;
    }
    ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        if (err) *err = "QueryInterface(IDXGIOutput1) failed";
        return false;
    }

    hr = output1->DuplicateOutput(device_.Get(), duplication_.GetAddressOf());
    if (FAILED(hr)) {
        duplication_.Reset();
        if (err) *err = "DuplicateOutput failed " + hresultToString(hr) +
                        " (target desktop may be locked or RDP-disconnected)";
        return false;
    }

    DXGI_OUTDUPL_DESC dd{};
    duplication_->GetDesc(&dd);
    width_  = static_cast<int>(dd.ModeDesc.Width);
    height_ = static_cast<int>(dd.ModeDesc.Height);

    // seed the initial cursor position (DXGI may report (0,0) until the first move)
    {
        POINT pt{};
        DXGI_OUTPUT_DESC od{};
        if (GetCursorPos(&pt) && SUCCEEDED(output->GetDesc(&od))) {
            cursorX_ = pt.x - od.DesktopCoordinates.left;
            cursorY_ = pt.y - od.DesktopCoordinates.top;
            cursorVisible_ = true;
        }
    }
    return true;
}

bool DxgiScreenCapture::resetDuplication(QString* err) {
    if (!device_) {
        if (err) *err = "no device";
        return false;
    }
    duplication_.Reset();
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(factory.GetAddressOf())))) {
        if (err) *err = "CreateDXGIFactory1 failed";
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(static_cast<UINT>(adapterIndex_),
                                      adapter.GetAddressOf()))) {
        if (err) *err = "adapter lookup failed";
        return false;
    }
    ComPtr<IDXGIOutput> output;
    if (FAILED(adapter->EnumOutputs(static_cast<UINT>(outputIndex_), output.GetAddressOf()))) {
        if (err) *err = "output lookup failed";
        return false;
    }
    ComPtr<IDXGIOutput1> output1;
    if (FAILED(output.As(&output1))) {
        if (err) *err = "QueryInterface(IDXGIOutput1) failed";
        return false;
    }
    const HRESULT hr = output1->DuplicateOutput(device_.Get(), duplication_.GetAddressOf());
    if (FAILED(hr)) {
        duplication_.Reset();
        if (err) *err = "DuplicateOutput failed " + hresultToString(hr);
        return false;
    }
    DXGI_OUTDUPL_DESC dd{};
    duplication_->GetDesc(&dd);
    width_ = static_cast<int>(dd.ModeDesc.Width);
    height_ = static_cast<int>(dd.ModeDesc.Height);
    return true;
}

bool DxgiScreenCapture::openByDeviceName(const QString& deviceName, QString* err) {
    close();
    auto monitors = enumerateMonitors();
    for (const auto& mi : monitors) {
        if (mi.name == deviceName) {
            adapterIndex_ = mi.adapterIndex;
            outputIndex_ = mi.outputIndex;
            if (!createDeviceForOutput(mi.adapterIndex, mi.outputIndex, err)) {
                if (err && err->isEmpty()) *err = "failed to open " + deviceName;
                return false;
            }
            deviceReady_ = true;
            if (!createStaging(width_, height_)) {
                if (err) *err = lastError_;
                close();
                return false;
            }
            return true;
        }
    }
    if (err) *err = "monitor not found: " + deviceName;
    return false;
}

bool DxgiScreenCapture::createStaging(int w, int h) {
    staging_.Reset();
    stagingW_ = stagingH_ = 0;
    D3D11_TEXTURE2D_DESC td{};
    td.Width          = static_cast<UINT>(w);
    td.Height         = static_cast<UINT>(h);
    td.MipLevels      = 1;
    td.ArraySize      = 1;
    td.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage          = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, staging_.GetAddressOf());
    if (FAILED(hr)) {
        setError("CreateTexture2D (staging) failed " + hresultToString(hr));
        return false;
    }
    stagingW_ = w;
    stagingH_ = h;
    return true;
}

DxgiScreenCapture::Status DxgiScreenCapture::capture(int timeoutMs, QByteArray& outBgra, int& width,
                                                     int& height, int& rowPitch) {
    if (!duplication_ || !deviceReady_ || !staging_)
        return Status::NotOpen;

    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = duplication_->AcquireNextFrame(static_cast<UINT>(timeoutMs), &fi, res.GetAddressOf());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return Status::NoChange;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        return Status::AccessLost;
    }
    if (FAILED(hr)) {
        setError("AcquireNextFrame failed " + hresultToString(hr));
        return Status::Error;
    }

    // The desktop texture does NOT contain the mouse cursor; the duplication
    // reports its shape and position separately. Capture them here (must be
    // done before ReleaseFrame).
    if (cursorEnabled_) {
        if (fi.LastMouseUpdateTime.QuadPart != 0) {
            cursorVisible_ = fi.PointerPosition.Visible != FALSE;
            cursorX_ = fi.PointerPosition.Position.x;
            cursorY_ = fi.PointerPosition.Position.y;
        }
        if (fi.PointerShapeBufferSize > 0) {
            cursorShape_.resize(fi.PointerShapeBufferSize);
            DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
            UINT required = 0;
            HRESULT cshr = duplication_->GetFramePointerShape(
                fi.PointerShapeBufferSize, cursorShape_.data(), &required, &info);
            if (SUCCEEDED(cshr)) {
                cursorInfo_ = info;
                cursorShapeValid_ = true;
            } else {
                cursorShapeValid_ = false;
            }
        }
    }

    ComPtr<ID3D11Texture2D> tex;
    hr = res.As(&tex);
    if (FAILED(hr)) {
        duplication_->ReleaseFrame();
        setError("texture query failed");
        return Status::Error;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    const bool sizeChanged = (desc.Width != static_cast<UINT>(width_) ||
                              desc.Height != static_cast<UINT>(height_));
    if (!sizeChanged) {
        if (gpuMode_ && gpuFrame_) {
            context_->CopyResource(gpuFrame_.Get(), tex.Get());
        } else {
            context_->CopyResource(staging_.Get(), tex.Get());
        }
    }
    duplication_->ReleaseFrame();
    if (sizeChanged) {
        // mode change without access-lost; recreate targets and skip this frame
        width_  = static_cast<int>(desc.Width);
        height_ = static_cast<int>(desc.Height);
        // Keep the CPU staging target in sync even while GPU mode is active:
        // a later GPU failure can switch this capture to the CPU path without
        // reopening the duplication.
        const bool ok =
            gpuMode_ ? (createGpuFrame(width_, height_) && createStaging(width_, height_))
                     : createStaging(width_, height_);
        if (!ok) {
            return Status::Error;
        }
        return Status::NoChange;
    }

    // diagnostics: expose the acquired surface format / accumulated frames
    lastFormat_ = static_cast<unsigned>(desc.Format);
    lastAccumulated_ = fi.AccumulatedFrames;

    const int w = static_cast<int>(desc.Width);
    const int h = static_cast<int>(desc.Height);

    if (gpuMode_ && gpuFrame_) {
        // zero copy: the frame stays on the GPU, so only the (tiny) cursor
        // region is touched on the CPU.
        if (cursorEnabled_ && !patchCursorGpu()) return Status::Error;
        width     = w;
        height    = h;
        rowPitch  = 0;
        width_    = w;
        height_   = h;
        return Status::NewFrame;
    }

    D3D11_MAPPED_SUBRESOURCE map{};
    hr = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) {
        setError("Map failed " + hresultToString(hr));
        return Status::Error;
    }

    const int pitch = static_cast<int>(map.RowPitch);
    outBgra.resize(pitch * h);
    const uint8_t* src = static_cast<const uint8_t*>(map.pData);
    uint8_t* dst = reinterpret_cast<uint8_t*>(outBgra.data());
    for (int y = 0; y < h; ++y) {
        std::memcpy(dst + y * static_cast<int64_t>(pitch), src + static_cast<int64_t>(y) * pitch,
                    static_cast<size_t>(pitch));
    }
    context_->Unmap(staging_.Get(), 0);

    if (cursorEnabled_) drawCursor(dst, pitch, 0, 0, w, h);

    width     = w;
    height    = h;
    rowPitch  = pitch;
    width_    = w;
    height_   = h;
    return Status::NewFrame;
}

bool DxgiScreenCapture::setGpuMode(bool on) {
    if (!on && width_ > 0 && height_ > 0 &&
        (!staging_ || stagingW_ != width_ || stagingH_ != height_)) {
        if (!createStaging(width_, height_)) {
            gpuMode_ = false;
            return false;
        }
    }
    gpuMode_ = on;
    if (on && width_ > 0 && height_ > 0 && !createGpuFrame(width_, height_)) {
        gpuMode_ = false;
        return false;
    }
    return true;
}

bool DxgiScreenCapture::createGpuFrame(int w, int h) {
    gpuFrame_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    // The video processor does not need this texture, but the cursor patch
    // copies into/out of it, so it stays a plain GPU texture.
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, gpuFrame_.GetAddressOf());
    if (FAILED(hr)) {
        setError("gpu frame texture failed " + hresultToString(hr));
        return false;
    }
    return true;
}

bool DxgiScreenCapture::patchCursorGpu() {
    if (!cursorVisible_ || !cursorShapeValid_ || cursorInfo_.Width == 0 || cursorInfo_.Height == 0)
        return true;

    const int cw = static_cast<int>(cursorInfo_.Width);
    const int ch = static_cast<int>(cursorInfo_.Height);
    // Rows that the cursor can touch (it is drawn with its top-left at the
    // reported position).
    const int x0 = qMax(0, cursorX_);
    const int y0 = qMax(0, cursorY_);
    const int x1 = qMin(width_, cursorX_ + cw);
    const int y1 = qMin(height_, cursorY_ + ch);
    if (x1 <= x0 || y1 <= y0) return true;

    const int bw = x1 - x0;
    const int bh = y1 - y0;
    if (!cursorStage_ || cursorStageW_ < bw || cursorStageH_ < bh) {
        cursorStage_.Reset();
        const int sw = qMax(bw, 128), sh = qMax(bh, 128);
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = static_cast<UINT>(sw);
        sd.Height = static_cast<UINT>(sh);
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateTexture2D(&sd, nullptr, cursorStage_.GetAddressOf()))) {
            setError("cursor staging texture failed");
            return false;
        }
        cursorStageW_ = sw;
        cursorStageH_ = sh;
    }

    D3D11_BOX box{};
    box.left = static_cast<UINT>(x0);
    box.top = static_cast<UINT>(y0);
    box.right = static_cast<UINT>(x1);
    box.bottom = static_cast<UINT>(y1);
    box.front = 0;
    box.back = 1;
    context_->CopySubresourceRegion(cursorStage_.Get(), 0, 0, 0, 0, gpuFrame_.Get(), 0, &box);

    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(context_->Map(cursorStage_.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        setError("cursor staging map(read) failed");
        return false;
    }
    std::vector<uint8_t> tmp(static_cast<size_t>(bw) * bh * 4);
    for (int y = 0; y < bh; ++y)
        std::memcpy(tmp.data() + static_cast<size_t>(y) * bw * 4,
                    static_cast<const uint8_t*>(map.pData) + static_cast<int64_t>(y) * map.RowPitch,
                    static_cast<size_t>(bw) * 4);
    context_->Unmap(cursorStage_.Get(), 0);

    // Same compositing as the CPU path, but into the small region.
    drawCursor(tmp.data(), bw * 4, x0, y0, bw, bh);

    if (FAILED(context_->Map(cursorStage_.Get(), 0, D3D11_MAP_WRITE, 0, &map))) {
        setError("cursor staging map(write) failed");
        return false;
    }
    for (int y = 0; y < bh; ++y)
        std::memcpy(static_cast<uint8_t*>(map.pData) + static_cast<int64_t>(y) * map.RowPitch,
                    tmp.data() + static_cast<size_t>(y) * bw * 4, static_cast<size_t>(bw) * 4);
    context_->Unmap(cursorStage_.Get(), 0);

    // copy back: destination is the same region of the frame, source is the
    // top-left corner of the staging texture
    D3D11_BOX srcBox{};
    srcBox.left = 0;
    srcBox.top = 0;
    srcBox.right = static_cast<UINT>(bw);
    srcBox.bottom = static_cast<UINT>(bh);
    srcBox.front = 0;
    srcBox.back = 1;
    context_->CopySubresourceRegion(gpuFrame_.Get(), 0, static_cast<UINT>(x0), static_cast<UINT>(y0),
                                    0, cursorStage_.Get(), 0, &srcBox);
    return true;
}

// Composite the hardware cursor onto the captured BGRA frame.
void DxgiScreenCapture::drawCursor(uint8_t* dst, int pitch, int originX, int originY, int clipW,
                                   int clipH) {
    if (!cursorVisible_ || !cursorShapeValid_ || cursorInfo_.Width == 0 || cursorInfo_.Height == 0)
        return;

    const int w = clipW, h = clipH;
    const int cw = static_cast<int>(cursorInfo_.Width);
    const int ch = static_cast<int>(cursorInfo_.Height);
    const int cpitch = static_cast<int>(cursorInfo_.Pitch);
    // Per the DXGI docs, PointerPosition is the cursor shape's TOP-LEFT corner
    // (the hot spot is NOT applied when drawing).
    const int ox = cursorX_ - originX;
    const int oy = cursorY_ - originY;

    const uint8_t* shape = cursorShape_.data();

    auto blendPixel = [&](int dx, int dy, const uint8_t* s, bool masked) {
        if (dx < 0 || dx >= w || dy < 0 || dy >= h) return;
        uint8_t* d = dst + static_cast<int64_t>(dy) * pitch + dx * 4;
        if (masked) {
            // alpha byte is a mask: 0 = copy color, non-zero = XOR color
            if (s[3] == 0) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
            else { d[0] ^= s[0]; d[1] ^= s[1]; d[2] ^= s[2]; }
        } else {
            const uint8_t a = s[3];
            if (a == 0) return;
            if (a == 255) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
            else {
                d[0] = static_cast<uint8_t>((s[0] * a + d[0] * (255 - a)) / 255);
                d[1] = static_cast<uint8_t>((s[1] * a + d[1] * (255 - a)) / 255);
                d[2] = static_cast<uint8_t>((s[2] * a + d[2] * (255 - a)) / 255);
            }
        }
    };

    if (cursorInfo_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        for (int y = 0; y < ch; ++y) {
            const uint8_t* srow = shape + static_cast<int64_t>(y) * cpitch;
            for (int x = 0; x < cw; ++x)
                blendPixel(ox + x, oy + y, srow + x * 4, false);
        }
    } else if (cursorInfo_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        for (int y = 0; y < ch; ++y) {
            const uint8_t* srow = shape + static_cast<int64_t>(y) * cpitch;
            for (int x = 0; x < cw; ++x)
                blendPixel(ox + x, oy + y, srow + x * 4, true);
        }
    } else if (cursorInfo_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        // AND mask rows followed by XOR mask rows, 1bpp.
        // Per CreateCursor:  AND=1,XOR=0 -> unchanged; AND=1,XOR=1 -> invert;
        //                    AND=0,XOR=0 -> black;     AND=0,XOR=1 -> white.
        // Height may be the per-mask height or the total (both masks); derive
        // it from the buffer size.
        int maskH = ch;
        if (!cursorShape_.empty() && cursorShape_.size() == static_cast<size_t>(cpitch) * ch)
            maskH = ch / 2;
        for (int y = 0; y < maskH; ++y) {
            const uint8_t* andRow = shape + static_cast<int64_t>(y) * cpitch;
            const uint8_t* xorRow = shape + static_cast<int64_t>(maskH + y) * cpitch;
            for (int x = 0; x < cw; ++x) {
                const int dx = ox + x, dy = oy + y;
                if (dx < 0 || dx >= w || dy < 0 || dy >= h) continue;
                const uint8_t am = (andRow[x / 8] >> (7 - (x % 8))) & 1;
                const uint8_t xm = (xorRow[x / 8] >> (7 - (x % 8))) & 1;
                uint8_t* d = dst + static_cast<int64_t>(dy) * pitch + dx * 4;
                if (am) {
                    if (xm) { d[0] ^= 0xFF; d[1] ^= 0xFF; d[2] ^= 0xFF; } // invert
                    // else: screen unchanged (transparent)
                } else {
                    if (xm) { d[0] = d[1] = d[2] = 255; } // white
                    else { d[0] = d[1] = d[2] = 0; }      // black
                }
            }
        }
    }
}

void DxgiScreenCapture::close() {
    duplication_.Reset();
    staging_.Reset();
    gpuFrame_.Reset();
    cursorStage_.Reset();
    cursorStageW_ = cursorStageH_ = 0;
    stagingW_ = stagingH_ = 0;
    context_.Reset();
    device_.Reset();
    deviceReady_ = false;
    width_ = height_ = 0;
}
