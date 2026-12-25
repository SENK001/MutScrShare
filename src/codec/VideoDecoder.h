#pragma once
#include <QByteArray>
#include <QImage>
#include <QString>
#include <cstdint>

#include "common/ffheaders.h"

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();
    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // Opens a decoder for the given codec (H.264 / HEVC / AV1). Attempts D3D11VA
    // hardware decode first (unless preferHw is false) and transparently falls
    // back to the software decoder.
    bool open(AVCodecID codecId, QString* err = nullptr, bool preferHw = true);
    void close();
    bool isOpen() const { return codecCtx_ != nullptr; }

    struct Result {
        bool    decoded = false;   // produced an image
        bool    error   = false;   // stream corrupted (need keyframe)
        QImage  image;             // owns its pixel buffer
    };

    // Feed one Annex-B access unit.
    Result decode(const QByteArray& au);

    QString hwBackend() const { return hwBackend_; }
    bool isHardware() const { return usingHw_; }

    // Reason the decoder fell back to software (empty when not applicable).
    QString hwNote() const { return hwNote_; }

private:
    bool openWithDevice(AVCodecID codecId, AVHWDeviceType devType, QString* err);

    AVCodecContext*  codecCtx_ = nullptr;
    AVBufferRef*     deviceRef_ = nullptr;
    SwsContext*      swsRgb_ = nullptr;
    int              swsRgbW_ = 0;
    int              swsRgbH_ = 0;
    AVPixelFormat    swsRgbFmt_ = AV_PIX_FMT_NONE;
    AVFrame*         swFrame_ = nullptr; // reusable software frame for hw download
    QString          hwBackend_;
    QString          hwNote_;
    bool             usingHw_ = false;
};
