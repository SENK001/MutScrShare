#include "codec/VideoEncoder.h"
#include "codec/AnnexB.h"

#include <QDebug>

#include <libavutil/avassert.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>

#include <d3d11.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------- backend table

const VideoEncoder::BackendConfig VideoEncoder::kBackends[] = {
    //{ name,            kind,                      display,                    devType,                      hwFmt,              derive, codecId }
    {"hevc_nvenc", EncoderKind::Nvenc, "NVENC HEVC (NVIDIA)",  AV_HWDEVICE_TYPE_CUDA,    AV_PIX_FMT_CUDA,  false, AV_CODEC_ID_HEVC},
    {"hevc_qsv",   EncoderKind::Qsv,   "QSV HEVC (Intel)",     AV_HWDEVICE_TYPE_QSV,     AV_PIX_FMT_QSV,   true,  AV_CODEC_ID_HEVC},
    {"hevc_mf",    EncoderKind::MediaFoundation, "MediaFoundation HEVC", AV_HWDEVICE_TYPE_D3D11VA, AV_PIX_FMT_D3D11, false, AV_CODEC_ID_HEVC},
    {"h264_nvenc", EncoderKind::Nvenc, "NVENC H.264 (NVIDIA)", AV_HWDEVICE_TYPE_CUDA,    AV_PIX_FMT_CUDA,  false, AV_CODEC_ID_H264},
    {"h264_qsv",   EncoderKind::Qsv,   "QSV H.264 (Intel)",    AV_HWDEVICE_TYPE_QSV,     AV_PIX_FMT_QSV,   true,  AV_CODEC_ID_H264},
    {"h264_mf",    EncoderKind::MediaFoundation, "MediaFoundation H.264", AV_HWDEVICE_TYPE_D3D11VA, AV_PIX_FMT_D3D11, false, AV_CODEC_ID_H264},
};

// Encoders that accept ordinary CPU frames (the ffmpeg wrapper uploads them to
// the hardware itself). h264_amf/hevc_amf consume NV12 software frames and
// encode on the GPU; libx264 is the software fallback.
struct SwBackend {
    const char* name;
    EncoderKind kind;
    const char* display;
    AVPixelFormat pixFmt;
    AVCodecID codecId;
};
static const SwBackend kSwBackends[] = {
    {"hevc_amf", EncoderKind::Amf, "AMF HEVC (AMD)", AV_PIX_FMT_NV12, AV_CODEC_ID_HEVC},
    {"h264_amf", EncoderKind::Amf, "AMF H.264 (AMD)", AV_PIX_FMT_NV12, AV_CODEC_ID_H264},
    {"libsvtav1", EncoderKind::SvtAv1, "SVT-AV1 (软件, 屏幕内容优化)", AV_PIX_FMT_YUV420P,
     AV_CODEC_ID_AV1},
    {"libx264",  EncoderKind::X264, "libx264 (software)", AV_PIX_FMT_YUV420P, AV_CODEC_ID_H264},
};

// Extract parameter-set NAL units from an Annex-B access unit.
// H.264: SPS(7)/PPS(8);  HEVC: VPS(32)/SPS(33)/PPS(34).
// Hardware encoders often only emit them on the very first keyframe, so we
// cache them and re-prepend them to every later keyframe (a mid-stream client
// needs them to start decoding).
static QByteArray extractSpsPps(const QByteArray& au, AVCodecID codecId) {
    static const bool dbg = [] { const char* v = getenv("AUTOTEST_DEBUG"); return v && *v; }();
    QByteArray out;
    const int n = au.size();
    int i = 0;
    while (i + 4 <= n) {
        // 4-byte start code (toAnnexB always emits 00 00 00 01)
        if ((unsigned char)au.at(i) == 0 && (unsigned char)au.at(i + 1) == 0 &&
            (unsigned char)au.at(i + 2) == 0 && (unsigned char)au.at(i + 3) == 1) {
            const int nalStart = i + 4;
            if (nalStart >= n) break;
            const uint8_t b = static_cast<uint8_t>(au.at(nalStart));
            const bool isParam = (codecId == AV_CODEC_ID_HEVC)
                                     ? ((b >> 1) & 0x3F) == 32 || ((b >> 1) & 0x3F) == 33 ||
                                           ((b >> 1) & 0x3F) == 34
                                     : (b & 0x1F) == 7 || (b & 0x1F) == 8;
            int j = nalStart;
            while (j + 4 <= n) {
                if ((unsigned char)au.at(j) == 0 && (unsigned char)au.at(j + 1) == 0 &&
                    (unsigned char)au.at(j + 2) == 0 && (unsigned char)au.at(j + 3) == 1)
                    break;
                ++j;
            }
            if (isParam) out.append(au.constData() + i, j - i);
            i = j;
        } else {
            ++i;
        }
    }
    if (dbg && codecId == AV_CODEC_ID_HEVC && !out.isEmpty())
        fprintf(stderr, "[enc] cached HEVC params %d bytes\n", static_cast<int>(out.size()));
    return out;
}

// Low-latency tuning per vendor. Unknown options are ignored.
void VideoEncoder::applyEncoderTuning(AVCodecContext* ctx, const char* name) {
    if (!ctx->priv_data) return;
    const char* n = name ? name : "";
    if (strstr(n, "amf")) {
        // NOTE: usage=lowlatency_high_quality crashes the HEVC encoder in some
        // older AMD drivers (amfrt64.dll access violation). "lowlatency" is safe.
        av_opt_set(ctx->priv_data, "usage", "lowlatency", 0);
        av_opt_set(ctx->priv_data, "quality", "speed", 0);
        av_opt_set(ctx->priv_data, "rc", "cbr", 0);
        // Without this, a forced I frame (pict_type=I, used for on-demand
        // keyframes) becomes a non-IDR I frame and does NOT reset the decoder.
        av_opt_set_int(ctx->priv_data, "forced_idr", 1, 0);
    } else if (strstr(n, "nvenc")) {
        av_opt_set(ctx->priv_data, "preset", "p1", 0); // fastest
        av_opt_set(ctx->priv_data, "tune", "ll", 0);   // low latency
        av_opt_set(ctx->priv_data, "rc", "cbr", 0);
    } else if (strstr(n, "qsv")) {
        av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
    } else if (strstr(n, "mf")) {
        av_opt_set(ctx->priv_data, "scenario", "display_remoting", 0);
    } else if (strstr(n, "x264")) {
        // Software fallback: without this it runs at the default preset
        // (medium, frame-lookahead) and cannot keep up with 1080p real time.
        av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(ctx->priv_data, "rc", "cbr", 0);
    } else if (strstr(n, "svtav1")) {
        // Low-latency screen-content configuration. svtav1-params takes the
        // SVT-AV1 configuration keys and is applied after the wrapper's own
        // defaults (so it overrides them):
        //   rtc=1         real-time communication settings
        //   pred-struct=1 low-delay P (no B frames)
        //   scm=3         screen content mode (sharp text/UI edges)
        //   lookahead=0   no look-ahead buffering
        av_opt_set_int(ctx->priv_data, "preset", 10, 0);
        av_opt_set(ctx->priv_data, "svtav1-params",
                   "rtc=1:pred-struct=1:scm=3:lookahead=0", 0);
        // The wrapper picks CBR only when rc_max_rate == bit_rate.
        ctx->rc_max_rate = ctx->bit_rate;
    }
}

VideoEncoder::VideoEncoder() = default;
VideoEncoder::~VideoEncoder() { close(); }

QStringList VideoEncoder::availableBackendNames() {
    QStringList names;
    for (const auto& b : kBackends) {
        if (avcodec_find_encoder_by_name(b.name)) names << QString::fromLatin1(b.name);
    }
    for (const auto& b : kSwBackends) {
        if (avcodec_find_encoder_by_name(b.name) && !names.contains(QString::fromLatin1(b.name)))
            names << QString::fromLatin1(b.name);
    }
    return names;
}

const QVector<VideoEncoder::AvailableBackend>& VideoEncoder::availableBackends() {
    // Probing opens each encoder once, which is the only reliable way to know
    // whether the *machine* supports it (a compiled-in nvenc/qsv/amf encoder is
    // useless without the matching hardware). Cached: callers use it for UI
    // setup, not on a hot path.
    static const QVector<AvailableBackend> list = [] {
        QVector<AvailableBackend> out;
        const EncoderKind order[] = {EncoderKind::Amf,  EncoderKind::Nvenc,
                                     EncoderKind::Qsv,  EncoderKind::MediaFoundation,
                                     EncoderKind::X264, EncoderKind::SvtAv1};
        for (EncoderKind kind : order) {
            EncoderOptions opt;
            opt.width = 320;
            opt.height = 180;
            opt.maxWidth = 320;
            opt.maxHeight = 180;
            opt.fps = 30;
            opt.bitrate = 1'000'000;
            opt.keyIntervalSec = 1;
            opt.kind = kind;
            VideoEncoder probe;
            QString err;
            if (probe.open(opt, &err) && probe.isOpen()) {
                out.push_back({kind, probe.backendName()});
                probe.close();
            }
        }
        return out;
    }();
    return list;
}

QString VideoEncoder::kindName(EncoderKind k) {
    switch (k) {
        case EncoderKind::Amf: return "AMF (AMD)";
        case EncoderKind::Nvenc: return "NVENC (NVIDIA)";
        case EncoderKind::Qsv: return "QSV (Intel)";
        case EncoderKind::MediaFoundation: return "MediaFoundation";
        case EncoderKind::X264: return "libx264 (software)";
        case EncoderKind::SvtAv1: return "SVT-AV1 (software)";
        case EncoderKind::Auto: return "Auto";
    }
    return "Auto";
}

EncoderKind VideoEncoder::kindFromName(const QString& n) {
    if (n == "AMF (AMD)") return EncoderKind::Amf;
    if (n == "NVENC (NVIDIA)") return EncoderKind::Nvenc;
    if (n == "QSV (Intel)") return EncoderKind::Qsv;
    if (n == "MediaFoundation") return EncoderKind::MediaFoundation;
    if (n == "libx264 (software)") return EncoderKind::X264;
    if (n == "SVT-AV1 (software)") return EncoderKind::SvtAv1;
    return EncoderKind::Auto;
}

// ---------------------------------------------------------------- helpers

namespace {

// Even dimensions so hw encoders stay happy; keep 4:2:0 alignment.
int alignEven(int v) { return (v + 1) & ~1; }

QString avErr(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

} // namespace

// ---------------------------------------------------------------- open

bool VideoEncoder::open(const EncoderOptions& opt, QString* err) {
    close();

    srcW_ = opt.width;
    srcH_ = opt.height;
    if (srcW_ <= 0 || srcH_ <= 0) {
        if (err) *err = "invalid capture size";
        return false;
    }

    // target size: downscale to fit within max, keep aspect, even dims
    double scale = 1.0;
    if (opt.maxWidth > 0 && srcW_ > opt.maxWidth) scale = double(opt.maxWidth) / srcW_;
    if (opt.maxHeight > 0 && srcH_ > opt.maxHeight) scale = qMin(scale, double(opt.maxHeight) / srcH_);
    outW_ = alignEven(int(srcW_ * scale + 0.5));
    outH_ = alignEven(int(srcH_ * scale + 0.5));
    if (outW_ <= 0) outW_ = 2;
    if (outH_ <= 0) outH_ = 2;
    if (outW_ > opt.maxWidth && opt.maxWidth > 0) outW_ = alignEven(opt.maxWidth);
    if (outH_ > opt.maxHeight && opt.maxHeight > 0) outH_ = alignEven(opt.maxHeight);

    QString e1;
    bool ok = false;

    auto tryHwByName = [&](const BackendConfig& b) -> bool {
        if (!avcodec_find_encoder_by_name(b.name)) return false;
        return tryOpenHw(b, opt, &e1);
    };
    auto trySwByName = [&](const SwBackend& b) -> bool {
        if (!avcodec_find_encoder_by_name(b.name)) return false;
        return tryOpenSoftwareByName(b.name, b.pixFmt, b.kind, b.codecId, opt, &e1);
    };

    if (opt.kind == EncoderKind::Auto) {
        // Hardware first: the AMF wrapper (software frames, hardware encode)
        // then the NVENC/QSV/MediaFoundation backends.
        for (const auto& b : kSwBackends) {
            if (b.kind != EncoderKind::Amf) continue;
            if (trySwByName(b)) { ok = true; break; }
        }
        if (!ok) {
            for (const auto& b : kBackends)
                if (tryHwByName(b)) { ok = true; break; }
        }
        // Software fallbacks only when no hardware encoder is usable; the
        // order follows the backend table (SVT-AV1 before libx264).
        if (!ok) {
            for (const auto& b : kSwBackends) {
                if (b.kind != EncoderKind::SvtAv1 && b.kind != EncoderKind::X264) continue;
                if (trySwByName(b)) { ok = true; break; }
            }
        }
    } else {
        // explicit kind: try every backend of that kind (HEVC first)
        for (const auto& b : kSwBackends)
            if (b.kind == opt.kind && trySwByName(b)) { ok = true; break; }
        if (!ok)
            for (const auto& b : kBackends)
                if (b.kind == opt.kind && tryHwByName(b)) { ok = true; break; }

        bool matched = false;
        for (const auto& b : kSwBackends) if (b.kind == opt.kind) matched = true;
        for (const auto& b : kBackends) if (b.kind == opt.kind) matched = true;
        if (!matched) {
            if (err) *err = "unknown encoder kind";
            return false;
        }
        if (!ok && err) *err = "encoder failed to open: " + e1;
    }

    if (!ok) {
        if (err && err->isEmpty()) *err = e1.isEmpty() ? "no usable encoder" : e1;
        close();
        return false;
    }
    return true;
}

bool VideoEncoder::tryOpenHw(const BackendConfig& cfg, const EncoderOptions& opt, QString* err) {
    const AVCodec* codec = avcodec_find_encoder_by_name(cfg.name);
    if (!codec) return false;

    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;

    ctx->width     = outW_;
    ctx->height    = outH_;
    ctx->time_base = AVRational{1, opt.fps};
    ctx->framerate = AVRational{opt.fps, 1};
    ctx->bit_rate  = opt.bitrate;
    ctx->gop_size  = opt.keyIntervalSec * opt.fps;
    ctx->max_b_frames = 0;
    ctx->thread_count = 1;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    applyEncoderTuning(ctx, cfg.name);

    // create hw device (directly, or derived from a D3D11VA device)
    AVBufferRef* dev = nullptr;
    if (cfg.deriveFromD3D11) {
        AVBufferRef* base = nullptr;
        if (av_hwdevice_ctx_create(&base, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0) {
            avcodec_free_context(&ctx);
            return false;
        }
        if (av_hwdevice_ctx_create_derived(&dev, cfg.devType, base, 0) < 0) {
            av_buffer_unref(&base);
            avcodec_free_context(&ctx);
            return false;
        }
        av_buffer_unref(&base);
    } else {
        if (av_hwdevice_ctx_create(&dev, cfg.devType, nullptr, nullptr, 0) < 0) {
            avcodec_free_context(&ctx);
            return false;
        }
    }

    // hardware frames context
    AVBufferRef* frames = av_hwframe_ctx_alloc(dev);
    av_buffer_unref(&dev);
    if (!frames) {
        avcodec_free_context(&ctx);
        return false;
    }
    AVHWFramesContext* fctx = reinterpret_cast<AVHWFramesContext*>(frames->data);
    fctx->format    = cfg.hwFmt;
    fctx->sw_format = AV_PIX_FMT_NV12;
    fctx->width     = outW_;
    fctx->height    = outH_;
    fctx->initial_pool_size = 12;
    if (cfg.devType == AV_HWDEVICE_TYPE_D3D11VA) {
        // NV12 supports shader-resource binding (render-target is not valid
        // for NV12 on most drivers).
        auto* d3d = reinterpret_cast<AVD3D11VAFramesContext*>(fctx->hwctx);
        d3d->BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d3d->MiscFlags = 0;
    }
    if (av_hwframe_ctx_init(frames) < 0) {
        av_buffer_unref(&frames);
        avcodec_free_context(&ctx);
        return false;
    }
    ctx->pix_fmt       = cfg.hwFmt;
    ctx->hw_frames_ctx = av_buffer_ref(frames);

    int openRet = avcodec_open2(ctx, codec, nullptr);
    if (openRet < 0) {
        if (err && err->isEmpty()) *err = QString("%1 open failed: %2").arg(cfg.name).arg(avErr(openRet));
        av_buffer_unref(&frames);
        avcodec_free_context(&ctx);
        return false;
    }

    codecCtx_     = ctx;
    hwFramesRef_  = frames; // owns frames
    useHw_        = true;
    swFmt_        = AV_PIX_FMT_NV12;
    activeKind_   = cfg.kind;
    activeName_   = QString::fromLatin1(cfg.name);
    codecId_      = cfg.codecId;

    // swscale for BGRA -> swFmt_ at target size
    srcFmt_ = AV_PIX_FMT_BGRA;
    sws_ = sws_getContext(srcW_, srcH_, srcFmt_, outW_, outH_, swFmt_, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) {
        if (err) *err = "sws_getContext failed";
        close();
        return false;
    }
    swFrame_ = av_frame_alloc();
    swFrame_->format = swFmt_;
    swFrame_->width  = outW_;
    swFrame_->height = outH_;
    if (av_frame_get_buffer(swFrame_, 32) < 0) {
        if (err) *err = "av_frame_get_buffer failed";
        close();
        return false;
    }
    return true;
}

bool VideoEncoder::tryOpenSoftwareByName(const char* name, AVPixelFormat pixFmt, EncoderKind kind,
                                         AVCodecID codecId, const EncoderOptions& opt, QString* err) {
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;

    ctx->width     = outW_;
    ctx->height    = outH_;
    ctx->time_base = AVRational{1, opt.fps};
    ctx->framerate = AVRational{opt.fps, 1};
    ctx->bit_rate  = opt.bitrate;
    ctx->gop_size  = opt.keyIntervalSec * opt.fps;
    ctx->max_b_frames = 0;
    ctx->thread_count = 1;
    ctx->pix_fmt      = pixFmt;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    applyEncoderTuning(ctx, name);

    int openRet = avcodec_open2(ctx, codec, nullptr);
    if (openRet < 0) {
        if (err && err->isEmpty()) *err = QString("%1 open failed: %2").arg(name).arg(avErr(openRet));
        avcodec_free_context(&ctx);
        return false;
    }

    codecCtx_   = ctx;
    useHw_      = false;
    swFmt_      = pixFmt;
    activeKind_ = kind;
    activeName_ = QString::fromLatin1(name);
    codecId_    = codecId;

    srcFmt_ = AV_PIX_FMT_BGRA;
    sws_ = sws_getContext(srcW_, srcH_, srcFmt_, outW_, outH_, swFmt_, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) {
        if (err) *err = "sws_getContext failed";
        close();
        return false;
    }
    swFrame_ = av_frame_alloc();
    swFrame_->format = swFmt_;
    swFrame_->width  = outW_;
    swFrame_->height = outH_;
    if (av_frame_get_buffer(swFrame_, 32) < 0) {
        if (err) *err = "av_frame_get_buffer failed";
        close();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- encode

bool VideoEncoder::encodeFrame(const uint8_t* bgra, int srcLinesize, EncodedFrame& out, QString* err) {
    out.data.clear();
    out.keyframe = false;
    if (!codecCtx_ || !sws_ || !swFrame_) {
        if (err) *err = "encoder not open";
        return false;
    }

    // BGRA -> software frame (yuv420p / NV12) with scaling
    const uint8_t* srcSlice[1] = {bgra};
    int srcStride[1] = {srcLinesize};
    sws_scale(sws_, srcSlice, srcStride, 0, srcH_, swFrame_->data, swFrame_->linesize);

    swFrame_->pts = pts_++;
    swFrame_->pict_type = forceKeyframe_.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    int ret = AVERROR(EAGAIN);
    if (useHw_) {
        AVFrame* hw = av_frame_alloc();
        if (!hw) return false;
        hw->format = static_cast<AVPixelFormat>(reinterpret_cast<AVHWFramesContext*>(hwFramesRef_->data)->format);
        hw->width  = outW_;
        hw->height = outH_;
        hw->pict_type = swFrame_->pict_type;
        if (av_hwframe_get_buffer(hwFramesRef_, hw, 0) < 0) {
            av_frame_free(&hw);
            return false;
        }
        if (av_hwframe_transfer_data(hw, swFrame_, 0) < 0) {
            av_frame_free(&hw);
            return false;
        }
        ret = avcodec_send_frame(codecCtx_, hw);
        av_frame_free(&hw);
    } else {
        ret = avcodec_send_frame(codecCtx_, swFrame_);
    }
    if (ret < 0 && ret != AVERROR(EAGAIN)) {
        if (err) *err = "avcodec_send_frame: " + avErr(ret);
        return false;
    }
    return drainPacket(out, err);
}

// Pull at most one access unit out of the encoder.
bool VideoEncoder::drainPacket(EncodedFrame& out, QString* err) {
    (void)err;
    AVPacket* pkt = av_packet_alloc();
    bool sawPkt = false;
    while (true) {
        int r = avcodec_receive_packet(codecCtx_, pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
        if (r < 0) break;
        if (codecId_ == AV_CODEC_ID_AV1) {
            // AV1 has no Annex-B format and no SPS/PPS: forward the OBUs as-is
            // (each keyframe carries its own sequence header).
            out.data = QByteArray(reinterpret_cast<const char*>(pkt->data), pkt->size);
        } else {
            out.data = toAnnexB(pkt->data, pkt->size);
        }
        out.keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        if (out.keyframe) {
            keyframes_.fetch_add(1);
            if (codecId_ != AV_CODEC_ID_AV1) {
                const QByteArray sps = extractSpsPps(out.data, codecId_);
                if (!sps.isEmpty()) {
                    spsPps_ = sps; // refresh (may change on resolution change)
                } else if (!spsPps_.isEmpty()) {
                    out.data.prepend(spsPps_); // keyframe missing SPS/PPS: re-add them
                }
            }
        }
        sawPkt = true;
        av_packet_unref(pkt);
        break; // one packet per access unit
    }
    av_packet_free(&pkt);
    if (!sawPkt) out.data.clear();
    return true;
}

// ---------------------------------------------------------------- close

void VideoEncoder::freeInternal() {
    if (codecCtx_) {
        // flush remaining buffered frames
        avcodec_send_frame(codecCtx_, nullptr);
        avcodec_free_context(&codecCtx_);
    }
    codecCtx_ = nullptr;
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    if (swFrame_) { av_frame_free(&swFrame_); swFrame_ = nullptr; }
    if (hwFramesRef_) { av_buffer_unref(&hwFramesRef_); hwFramesRef_ = nullptr; }
    if (hwDeviceRef_) { av_buffer_unref(&hwDeviceRef_); hwDeviceRef_ = nullptr; }
    // GPU zero-copy state (all ComPtrs release automatically)
    gpuActive_ = false;
    gpuDevice_ = nullptr;
    vpInFor_ = nullptr;
    gpuSlot_ = 0;
    videoDev_.Reset();
    videoCtx_.Reset();
    vpEnum_.Reset();
    vp_.Reset();
    vpIn_.Reset();
    for (auto& t : nv12Ring_) t.Reset();
    for (auto& v : vpOut_) v.Reset();
    useHw_ = false;
    activeName_.clear();
    spsPps_.clear();
    codecId_ = AV_CODEC_ID_H264;
    pts_ = 0;
}

void VideoEncoder::close() { freeInternal(); }
