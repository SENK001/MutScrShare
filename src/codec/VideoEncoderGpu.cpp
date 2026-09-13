// GPU zero-copy encoder path.
//
// The capture device hands us the desktop frame as a BGRA D3D11 texture. A
// D3D11 video processor converts it to NV12 (scaling if the encoder downsizes),
// and that NV12 texture is wrapped in an AVFrame and given straight to AMF.
// Nothing touches system memory except the video processor setup.
//
// Findings that shaped this design (verified on an AMD Radeon iGPU):
//  * hevc_amf accepts AV_PIX_FMT_D3D11 input, but only with sw_format NV12
//    (a BGRA hw frames context is rejected).
//  * ffmpeg's own D3D11 frame pool cannot be used: it allocates one NV12
//    texture *array* with RENDER_TARGET bind, which the driver rejects
//    (E_INVALIDARG). Instead we create single NV12 textures ourselves and
//    adopt one of them as the frames context texture.
//  * Frames built on our own textures must carry a buf[0] that keeps the
//    texture alive, otherwise avcodec_send_frame() fails with EINVAL.
#include "codec/VideoEncoder.h"

#include <QDebug>

#include <cstring>

#include "common/FpsLog.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
}

namespace {
QString avErrStr(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}
} // namespace

bool VideoEncoder::openGpu(const EncoderOptions& opt, ID3D11Device* device, QString* err) {
    close();
    if (!device) {
        if (err) *err = "no D3D11 device";
        return false;
    }
    gpuDevice_ = device;

    srcW_ = opt.width;
    srcH_ = opt.height;
    if (srcW_ <= 0 || srcH_ <= 0) {
        if (err) *err = "invalid capture size";
        return false;
    }
    double scale = 1.0;
    if (opt.maxWidth > 0 && srcW_ > opt.maxWidth) scale = double(opt.maxWidth) / srcW_;
    if (opt.maxHeight > 0 && srcH_ > opt.maxHeight)
        scale = qMin(scale, double(opt.maxHeight) / srcH_);
    auto align2 = [](int v) { return (v + 1) & ~1; };
    outW_ = align2(int(srcW_ * scale + 0.5));
    outH_ = align2(int(srcH_ * scale + 0.5));
    if (outW_ > opt.maxWidth && opt.maxWidth > 0) outW_ = align2(opt.maxWidth);
    if (outH_ > opt.maxHeight && opt.maxHeight > 0) outH_ = align2(opt.maxHeight);

    if (!openGpuEncoder(opt, err)) {
        close();
        return false;
    }
    if (!initVideoProcessor(err)) {
        close();
        return false;
    }
    gpuActive_ = true;
    fpslog::record("gpu", 1);
    return true;
}

bool VideoEncoder::openGpuEncoder(const EncoderOptions& opt, QString* err) {
    // Zero copy is an AMF-specific path. Any other choice (software encoders,
    // NVENC, QSV, ...) must go through the normal open() so the user's encoder
    // selection is honoured instead of being silently overridden by AMF.
    if (opt.kind != EncoderKind::Auto && opt.kind != EncoderKind::Amf) {
        if (err) *err = "该编码器不支持 GPU 零拷贝";
        return false;
    }

    // Prefer AMF (the hardware encoder this machine has); otherwise give up and
    // let the caller use the CPU path.
    const char* name = nullptr;
    AVCodecID codecId = AV_CODEC_ID_NONE;
    if (avcodec_find_encoder_by_name("hevc_amf")) {
        name = "hevc_amf";
        codecId = AV_CODEC_ID_HEVC;
    } else if (avcodec_find_encoder_by_name("h264_amf")) {
        name = "h264_amf";
        codecId = AV_CODEC_ID_H264;
    } else {
        if (err) *err = "no D3D11 capable encoder (AMF) available";
        return false;
    }
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec) {
        if (err) *err = "encoder not found";
        return false;
    }

    // NV12 ring: input for the encoder, output of the video processor.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(outW_);
    td.Height = static_cast<UINT>(outH_);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    for (int i = 0; i < kGpuRing; ++i) {
        if (FAILED(gpuDevice_->CreateTexture2D(&td, nullptr, nv12Ring_[i].GetAddressOf()))) {
            if (err) *err = "NV12 texture creation failed";
            return false;
        }
    }

    // ffmpeg hardware device that wraps the capture's D3D11 device.
    AVBufferRef* devRef = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!devRef) {
        if (err) *err = "av_hwdevice_ctx_alloc failed";
        return false;
    }
    auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(devRef->data);
    // ffmpeg's D3D11VA device context takes ownership of the device pointer (it
    // releases it on uninit), so hand it its own reference.
    gpuDevice_->AddRef();
    reinterpret_cast<AVD3D11VADeviceContext*>(devCtx->hwctx)->device = gpuDevice_;
    int ret = av_hwdevice_ctx_init(devRef);
    if (ret < 0) {
        if (err) *err = "av_hwdevice_ctx_init: " + avErrStr(ret);
        av_buffer_unref(&devRef);
        return false;
    }

    AVBufferRef* framesRef = av_hwframe_ctx_alloc(devRef);
    auto* fctx = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
    fctx->format = AV_PIX_FMT_D3D11;
    fctx->sw_format = AV_PIX_FMT_NV12;
    fctx->width = outW_;
    fctx->height = outH_;
    fctx->initial_pool_size = 1;
    // ffmpeg's D3D11 frames context takes ownership of the texture (it releases
    // it in frames_uninit), so hand it its own reference.
    nv12Ring_[0]->AddRef();
    reinterpret_cast<AVD3D11VAFramesContext*>(fctx->hwctx)->texture = nv12Ring_[0].Get();
    ret = av_hwframe_ctx_init(framesRef);
    if (ret < 0) {
        if (err) *err = "av_hwframe_ctx_init: " + avErrStr(ret);
        av_buffer_unref(&framesRef);
        av_buffer_unref(&devRef);
        return false;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    ctx->width = outW_;
    ctx->height = outH_;
    ctx->time_base = AVRational{1, opt.fps};
    ctx->framerate = AVRational{opt.fps, 1};
    ctx->bit_rate = opt.bitrate;
    ctx->rc_max_rate = ctx->bit_rate;
    ctx->gop_size = opt.keyIntervalSec * opt.fps;
    ctx->max_b_frames = 0;
    ctx->thread_count = 1;
    ctx->pix_fmt = AV_PIX_FMT_D3D11;
    ctx->hw_device_ctx = av_buffer_ref(devRef);
    ctx->hw_frames_ctx = av_buffer_ref(framesRef);
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    applyEncoderTuning(ctx, name);

    const int openRet = avcodec_open2(ctx, codec, nullptr);
    av_buffer_unref(&framesRef);
    av_buffer_unref(&devRef);
    if (openRet < 0) {
        if (err) *err = QString("%1 open failed: %2").arg(name).arg(avErrStr(openRet));
        avcodec_free_context(&ctx);
        return false;
    }

    codecCtx_ = ctx;
    codecId_ = codecId;
    activeKind_ = EncoderKind::Amf;
    activeName_ = QString::fromLatin1(name) + " (GPU 零拷贝)";
    useHw_ = false;
    swFmt_ = AV_PIX_FMT_NV12;
    return true;
}

bool VideoEncoder::initVideoProcessor(QString* err) {
    if (FAILED(gpuDevice_->QueryInterface(IID_PPV_ARGS(&videoDev_))) || !videoDev_) {
        if (err) *err = "ID3D11VideoDevice unavailable";
        return false;
    }
    ComPtr<ID3D11DeviceContext> devCtx;
    gpuDevice_->GetImmediateContext(&devCtx);
    if (!devCtx) {
        if (err) *err = "device context unavailable";
        return false;
    }
    if (FAILED(devCtx->QueryInterface(IID_PPV_ARGS(&videoCtx_))) || !videoCtx_) {
        if (err) *err = "ID3D11VideoContext unavailable";
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = static_cast<UINT>(srcW_);
    cd.InputHeight = static_cast<UINT>(srcH_);
    cd.OutputWidth = static_cast<UINT>(outW_);
    cd.OutputHeight = static_cast<UINT>(outH_);
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(videoDev_->CreateVideoProcessorEnumerator(&cd, &vpEnum_))) {
        if (err) *err = "CreateVideoProcessorEnumerator failed";
        return false;
    }
    UINT flags = 0;
    if (FAILED(vpEnum_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &flags)) ||
        !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
        if (err) *err = "video processor cannot take BGRA";
        return false;
    }
    flags = 0;
    if (FAILED(vpEnum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &flags)) ||
        !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
        if (err) *err = "video processor cannot output NV12";
        return false;
    }
    if (FAILED(videoDev_->CreateVideoProcessor(vpEnum_.Get(), 0, &vp_))) {
        if (err) *err = "CreateVideoProcessor failed";
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (int i = 0; i < kGpuRing; ++i) {
        if (FAILED(videoDev_->CreateVideoProcessorOutputView(nv12Ring_[i].Get(), vpEnum_.Get(), &ovd,
                                                             &vpOut_[i]))) {
            if (err) *err = "CreateVideoProcessorOutputView failed";
            return false;
        }
    }
    return true;
}

bool VideoEncoder::encodeTexture(ID3D11Texture2D* bgra, EncodedFrame& out, QString* err) {
    out.data.clear();
    out.keyframe = false;
    if (!gpuActive_ || !codecCtx_ || !bgra) {
        if (err) *err = "GPU encoder not open";
        return false;
    }

    if (vpInFor_ != bgra) {
        vpIn_.Reset();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(videoDev_->CreateVideoProcessorInputView(bgra, vpEnum_.Get(), &ivd, &vpIn_))) {
            if (err) *err = "CreateVideoProcessorInputView failed";
            return false;
        }
        vpInFor_ = bgra;
    }

    const int slot = gpuSlot_;
    gpuSlot_ = (gpuSlot_ + 1) % kGpuRing;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = vpIn_.Get();
    const HRESULT hr = videoCtx_->VideoProcessorBlt(vp_.Get(), vpOut_[slot].Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        if (err) *err = "VideoProcessorBlt failed";
        return false;
    }

    swFrame_ = nullptr; // not used on this path
    AVFrame* f = av_frame_alloc();
    f->format = AV_PIX_FMT_D3D11;
    f->width = outW_;
    f->height = outH_;
    f->hw_frames_ctx = av_buffer_ref(codecCtx_->hw_frames_ctx);
    f->data[0] = reinterpret_cast<uint8_t*>(nv12Ring_[slot].Get());
    f->data[1] = reinterpret_cast<uint8_t*>(0); // array slice
    f->pts = pts_++;
    f->pict_type = forceKeyframe_.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    // Keep the texture alive for as long as ffmpeg holds the frame.
    nv12Ring_[slot]->AddRef();
    f->buf[0] = av_buffer_create(reinterpret_cast<uint8_t*>(nv12Ring_[slot].Get()), 1,
                                 [](void*, uint8_t* data) {
                                     reinterpret_cast<ID3D11Texture2D*>(data)->Release();
                                 },
                                 nullptr, 0);

    const int ret = avcodec_send_frame(codecCtx_, f);
    av_frame_free(&f);
    if (ret < 0 && ret != AVERROR(EAGAIN)) {
        if (err) *err = "avcodec_send_frame: " + avErrStr(ret);
        return false;
    }
    return drainPacket(out, err);
}
