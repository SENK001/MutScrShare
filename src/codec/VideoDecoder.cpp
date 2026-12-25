#include "codec/VideoDecoder.h"

#include <QDebug>

#include <d3d11.h>
#include <libavutil/imgutils.h>

namespace {

QString avErr2(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

// Can this machine's GPU decode the codec through D3D11? ffmpeg happily opens
// a D3D11VA decoder even when the driver has no decoder profile for the codec,
// and the failure then surfaces (or crashes) during the first decode. Asking
// the D3D11 video device up front keeps us on the software decoder instead.
bool gpuCanDecode(AVCodecID codecId) {
    const GUID* profile = nullptr;
    switch (codecId) {
        case AV_CODEC_ID_H264: profile = &D3D11_DECODER_PROFILE_H264_VLD_NOFGT; break;
        case AV_CODEC_ID_HEVC: profile = &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN; break;
        case AV_CODEC_ID_AV1:  profile = &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0; break;
        default: return false;
    }

    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &device, &fl, &context);
    if (FAILED(hr) || !device) return false;

    ID3D11VideoDevice* videoDev = nullptr;
    hr = device->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&videoDev));
    if (FAILED(hr) || !videoDev) {
        context->Release();
        device->Release();
        return false;
    }

    bool supported = false;
    const UINT count = videoDev->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count && !supported; ++i) {
        GUID p{};
        if (FAILED(videoDev->GetVideoDecoderProfile(i, &p))) continue;
        if (!IsEqualGUID(p, *profile)) continue;
        BOOL formatOk = FALSE;
        if (SUCCEEDED(videoDev->CheckVideoDecoderFormat(&p, DXGI_FORMAT_NV12, &formatOk)))
            supported = formatOk == TRUE;
    }

    videoDev->Release();
    context->Release();
    device->Release();
    return supported;
}

} // namespace

VideoDecoder::VideoDecoder() = default;
VideoDecoder::~VideoDecoder() { close(); }

static const char* codecName(AVCodecID id) {
    if (id == AV_CODEC_ID_HEVC) return "hevc";
    if (id == AV_CODEC_ID_AV1) return "av1";
    return "h264";
}

bool VideoDecoder::openWithDevice(AVCodecID codecId, AVHWDeviceType devType, QString* err) {
    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (!codec) {
        if (err) *err = QString("%1 decoder not found").arg(codecName(codecId));
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;

    AVBufferRef* dev = nullptr;
    if (av_hwdevice_ctx_create(&dev, devType, nullptr, nullptr, 0) < 0) {
        avcodec_free_context(&ctx);
        return false;
    }
    ctx->hw_device_ctx = av_buffer_ref(dev);
    ctx->thread_count  = 1;

    int r = avcodec_open2(ctx, codec, nullptr);
    if (r < 0) {
        avcodec_free_context(&ctx);
        av_buffer_unref(&dev);
        return false;
    }
    codecCtx_   = ctx;
    deviceRef_  = dev;
    usingHw_    = true;
    hwBackend_  = devType == AV_HWDEVICE_TYPE_D3D11VA ? "d3d11va" : "qsv";
    return true;
}

bool VideoDecoder::open(AVCodecID codecId, QString* err, bool preferHw) {
    close();
    // Try hardware decoders first (D3D11VA is vendor neutral on Windows), but
    // only when the GPU really advertises a decoder for this codec.
    hwNote_.clear();
    if (preferHw) {
        if (gpuCanDecode(codecId)) {
            if (openWithDevice(codecId, AV_HWDEVICE_TYPE_D3D11VA, nullptr)) return true;
            hwNote_ = "GPU 硬件解码初始化失败";
        } else {
            hwNote_ = "GPU 不支持该编码的硬件解码";
        }
    }

    // Software fallback
    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (!codec) {
        if (err) *err = QString("%1 decoder not found").arg(codecName(codecId));
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;
    ctx->thread_count = 1; // avoid frame-threading pool growth / keep latency low
    int r = avcodec_open2(ctx, codec, nullptr);
    if (r < 0) {
        const QString prefix = hwNote_.isEmpty() ? QString() : hwNote_ + "; ";
        if (err) *err = prefix + QString("software %1 decoder open failed: %2")
                                    .arg(codecName(codecId))
                                    .arg(avErr2(r));
        avcodec_free_context(&ctx);
        return false;
    }
    codecCtx_  = ctx;
    usingHw_   = false;
    hwBackend_ = "software";
    return true;
}

void VideoDecoder::close() {
    if (codecCtx_) avcodec_free_context(&codecCtx_);
    codecCtx_ = nullptr;
    if (deviceRef_) av_buffer_unref(&deviceRef_);
    deviceRef_ = nullptr;
    if (swsRgb_) { sws_freeContext(swsRgb_); swsRgb_ = nullptr; }
    swsRgbW_ = swsRgbH_ = 0;
    swsRgbFmt_ = AV_PIX_FMT_NONE;
    if (swFrame_) { av_frame_free(&swFrame_); swFrame_ = nullptr; }
    usingHw_ = false;
}

VideoDecoder::Result VideoDecoder::decode(const QByteArray& au) {
    Result res;
    if (!codecCtx_) { res.error = true; return res; }

    AVPacket* pkt = av_packet_alloc();
    pkt->data = reinterpret_cast<uint8_t*>(const_cast<char*>(au.constData()));
    pkt->size = au.size();

    int sr = avcodec_send_packet(codecCtx_, pkt);
    av_packet_free(&pkt);
    if (sr < 0 && sr != AVERROR(EAGAIN)) {
        static const bool dbg = [] { const char* v = getenv("AUTOTEST_DEBUG"); return v && *v; }();
        if (dbg) {
            fprintf(stderr, "[dec] send_packet err %d (%s) au=%d bytes:",
                    sr, avErr2(sr).toStdString().c_str(), static_cast<int>(au.size()));
            for (int k = 0; k < au.size() && k < 16; ++k)
                fprintf(stderr, " %02x", (unsigned char)au.at(k));
            fprintf(stderr, "\n");
        }
        res.error = true;
        return res;
    }

    // Drain all decoded frames (a hardware decoder may buffer several); keep
    // the most recent one and release each frame promptly so D3D11 surfaces
    // return to their pool instead of accumulating.
    AVFrame* frame = av_frame_alloc();
    while (true) {
        int rr = avcodec_receive_frame(codecCtx_, frame);
        if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF) break;
        if (rr < 0) {
            static const bool dbg = [] { const char* v = getenv("AUTOTEST_DEBUG"); return v && *v; }();
            if (dbg) fprintf(stderr, "[dec] receive_frame err %d (%s)\n", rr, avErr2(rr).toStdString().c_str());
            res.error = true;
            break;
        }

        const bool isHw = frame->format == AV_PIX_FMT_D3D11 ||
                          frame->format == AV_PIX_FMT_QSV ||
                          frame->format == AV_PIX_FMT_CUDA;
        AVFrame* sw = frame;
        if (isHw) {
            if (!swFrame_ || swFrame_->width != frame->width || swFrame_->height != frame->height) {
                av_frame_free(&swFrame_);
                swFrame_ = av_frame_alloc();
                swFrame_->format = AV_PIX_FMT_NV12;
                swFrame_->width  = frame->width;
                swFrame_->height = frame->height;
                av_frame_get_buffer(swFrame_, 32);
            }
            sw = swFrame_;
            if (av_hwframe_transfer_data(sw, frame, 0) < 0) {
                res.error = true;
                av_frame_unref(frame);
                continue;
            }
        }

        const AVPixelFormat srcPix = static_cast<AVPixelFormat>(sw->format);
        const int w = sw->width, h = sw->height;
        if (w <= 0 || h <= 0) {
            res.error = true;
            av_frame_unref(frame);
            continue;
        }

        static const bool noRgb = [] { const char* v = getenv("AUTOTEST_NORGB"); return v && *v == '1'; }();
        if (noRgb) {
            res.decoded = true;
            av_frame_unref(frame);
            continue;
        }

        // Convert into a QImage that owns its own buffer (avoids manual
        // allocation/cleanup entirely).
        QImage img(w, h, QImage::Format_RGB32);
        if (img.isNull()) {
            res.error = true;
            av_frame_unref(frame);
            continue;
        }

        if (!swsRgb_ || swsRgbW_ != w || swsRgbH_ != h || swsRgbFmt_ != srcPix) {
            if (swsRgb_) { sws_freeContext(swsRgb_); swsRgb_ = nullptr; }
            swsRgb_ = sws_getContext(w, h, srcPix, w, h, AV_PIX_FMT_RGB32, SWS_BILINEAR, nullptr, nullptr, nullptr);
            swsRgbW_ = w; swsRgbH_ = h;
            swsRgbFmt_ = swsRgb_ ? srcPix : AV_PIX_FMT_NONE;
        }
        if (!swsRgb_) {
            res.error = true;
            av_frame_unref(frame);
            continue;
        }
        uint8_t* dst[1] = {img.bits()};
        int dstStride[1] = {static_cast<int>(img.bytesPerLine())};
        if (sws_scale(swsRgb_, sw->data, sw->linesize, 0, h, dst, dstStride) < 0) {
            res.error = true;
            av_frame_unref(frame);
            continue;
        }

        res.decoded = true;
        res.image = img; // replaces any previous image; older one is freed
        av_frame_unref(frame); // release the D3D11 surface back to the pool
    }
    av_frame_free(&frame);
    return res;
}
