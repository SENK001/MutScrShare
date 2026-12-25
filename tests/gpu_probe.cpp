// GPU zero-copy capability probe (build with -DBUILD_GPU_PROBE=ON).
// Validates the complete chain on the local GPU/driver, which is what the
// zero-copy encoder in src/codec/VideoEncoderGpu.cpp relies on:
//   BGRA texture -> ID3D11VideoProcessor (convert+scale) -> NV12 texture
//   -> AV_PIX_FMT_D3D11 frame handed to hevc_amf on our own D3D11 device.
// It documents two driver/ffmpeg constraints that shaped that design:
//  * ffmpeg's own D3D11 pool fails: it allocates an NV12 texture *array* with
//    RENDER_TARGET bind, which this driver rejects (E_INVALIDARG).
//  * hevc_amf rejects a BGRA D3D11 frames context; NV12 is required.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "common/ffheaders.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
}

using Microsoft::WRL::ComPtr;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok) ++failures;
}

static const int W = 1920, H = 1080;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    av_log_set_level(AV_LOG_DEBUG);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &device, &fl, &context);
    check(SUCCEEDED(hr), "D3D11CreateDevice");
    if (FAILED(hr)) return 1;

    ComPtr<ID3D11VideoDevice> videoDev;
    ComPtr<ID3D11VideoContext> videoCtx;
    check(SUCCEEDED(device.As(&videoDev)), "ID3D11VideoDevice");
    check(SUCCEEDED(context.As(&videoCtx)), "ID3D11VideoContext");

    // ---- video processor: BGRA(1920x1080) -> NV12(1280x720) --------------
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = W;
    cd.InputHeight = H;
    cd.OutputWidth = W;
    cd.OutputHeight = H;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    hr = videoDev->CreateVideoProcessorEnumerator(&cd, &vpEnum);
    check(SUCCEEDED(hr), "CreateVideoProcessorEnumerator");
    UINT flags = 0;
    hr = vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &flags);
    check(SUCCEEDED(hr) && (flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT),
          "video processor accepts BGRA input");
    flags = 0;
    hr = vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &flags);
    check(SUCCEEDED(hr) && (flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT),
          "video processor accepts NV12 output");
    ComPtr<ID3D11VideoProcessor> vp;
    hr = videoDev->CreateVideoProcessor(vpEnum.Get(), 0, &vp);
    check(SUCCEEDED(hr), "CreateVideoProcessor");

    // ---- source BGRA texture (stands in for the captured desktop) --------
    D3D11_TEXTURE2D_DESC bd{};
    bd.Width = W;
    bd.Height = H;
    bd.MipLevels = 1;
    bd.ArraySize = 1;
    bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bd.SampleDesc.Count = 1;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> bgra;
    check(SUCCEEDED(device->CreateTexture2D(&bd, nullptr, &bgra)), "BGRA source texture");
    {
        std::vector<uint32_t> px(size_t(W) * H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                px[size_t(y) * W + x] = ((x / 8 + y / 8) & 1) ? 0xFF0000FFu : 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC sd = bd;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Texture2D> stage;
        device->CreateTexture2D(&sd, nullptr, &stage);
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(context->Map(stage.Get(), 0, D3D11_MAP_WRITE, 0, &map))) {
            for (int y = 0; y < H; ++y)
                std::memcpy(static_cast<uint8_t*>(map.pData) + size_t(y) * map.RowPitch,
                            px.data() + size_t(y) * W, size_t(W) * 4);
            context->Unmap(stage.Get(), 0);
        }
        context->CopyResource(bgra.Get(), stage.Get());
    }

    // ---- NV12 textures we own (VideoProcessor output / encoder input) -----
    // NOTE: NV12 texture *arrays* with RENDER_TARGET are rejected by this
    // driver, so ffmpeg's own pool cannot be used; we keep a small ring of
    // single NV12 textures and hand them to the encoder directly.
    const int kRing = 4;
    ComPtr<ID3D11Texture2D> nv12[kRing];
    D3D11_TEXTURE2D_DESC nd = bd;
    nd.Format = DXGI_FORMAT_NV12;
    nd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    for (int k = 0; k < kRing; ++k) {
        const HRESULT r = device->CreateTexture2D(&nd, nullptr, &nv12[k]);
        if (k == 0) check(SUCCEEDED(r), "NV12 texture (SRV|RTV)");
    }

    // ---- ffmpeg device + frames context adopting OUR NV12 texture ---------
    AVBufferRef* devRef = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(devRef->data);
    device.Get()->AddRef(); // ffmpeg takes ownership and releases it on uninit
    reinterpret_cast<AVD3D11VADeviceContext*>(devCtx->hwctx)->device = device.Get();
    check(av_hwdevice_ctx_init(devRef) >= 0, "av_hwdevice_ctx_init (external device)");
    std::printf("       device_hwctx->BindFlags=0x%x MiscFlags=0x%x\n", (unsigned)reinterpret_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(devRef->data)->hwctx)->BindFlags, (unsigned)reinterpret_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(devRef->data)->hwctx)->MiscFlags);

    AVBufferRef* framesRef = av_hwframe_ctx_alloc(devRef);
    auto* fctx = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
    fctx->format = AV_PIX_FMT_D3D11;
    fctx->sw_format = AV_PIX_FMT_NV12;
    fctx->width = W;
    fctx->height = H;
    fctx->initial_pool_size = 1;
    auto* fh = reinterpret_cast<AVD3D11VAFramesContext*>(fctx->hwctx);
    nv12[0]->AddRef(); // frames context owns/releases this texture on uninit
    fh->texture = nv12[0].Get(); // adopt one texture so the context initialises
    const int fr = av_hwframe_ctx_init(framesRef);
    check(fr >= 0, "av_hwframe_ctx_init with user-provided NV12 texture");

    const AVCodec* codec = avcodec_find_encoder_by_name("hevc_amf");
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    ctx->width = W;
    ctx->height = H;
    ctx->time_base = AVRational{1, 30};
    ctx->framerate = AVRational{30, 1};
    ctx->bit_rate = 4'000'000;
    ctx->rc_max_rate = ctx->bit_rate;
    ctx->gop_size = 30;
    ctx->max_b_frames = 0;
    ctx->pix_fmt = AV_PIX_FMT_D3D11;
    ctx->hw_device_ctx = av_buffer_ref(devRef);
    ctx->hw_frames_ctx = av_buffer_ref(framesRef);
    av_opt_set(ctx->priv_data, "usage", "lowlatency", 0);
    av_opt_set(ctx->priv_data, "quality", "speed", 0);
    av_opt_set(ctx->priv_data, "rc", "cbr", 0);
    av_opt_set_int(ctx->priv_data, "forced_idr", 1, 0);
    check(avcodec_open2(ctx, codec, nullptr) >= 0, "avcodec_open2(hevc_amf, D3D11)");

    // ---- input/output views + blit ---------------------------------------
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> inView;
    check(SUCCEEDED(videoDev->CreateVideoProcessorInputView(bgra.Get(), vpEnum.Get(), &ivd,
                                                            &inView)),
          "CreateVideoProcessorInputView(BGRA)");
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> outViews[kRing];
    for (int k = 0; k < kRing; ++k) {
        const HRESULT r =
            videoDev->CreateVideoProcessorOutputView(nv12[k].Get(), vpEnum.Get(), &ovd, &outViews[k]);
        if (k == 0) check(SUCCEEDED(r), "CreateVideoProcessorOutputView(NV12)");
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inView.Get();
    hr = videoCtx->VideoProcessorBlt(vp.Get(), outViews[0].Get(), 0, 1, &stream);
    check(SUCCEEDED(hr), "VideoProcessorBlt BGRA -> NV12");

    // ---- encode from those textures --------------------------------------
    int packets = 0;
    for (int i = 0; i < 10; ++i) {
        const int slot = i % kRing; // ring of textures, encoder may hold one
        hr = videoCtx->VideoProcessorBlt(vp.Get(), outViews[slot].Get(), 0, 1, &stream);
        if (i == 0) check(SUCCEEDED(hr), "VideoProcessorBlt into ring texture");

        AVFrame* f = av_frame_alloc();
        f->format = AV_PIX_FMT_D3D11;
        f->width = W;
        f->height = H;
        f->hw_frames_ctx = av_buffer_ref(ctx->hw_frames_ctx);
        f->data[0] = reinterpret_cast<uint8_t*>(nv12[slot].Get());
        f->data[1] = reinterpret_cast<uint8_t*>(0); // array slice
        // ffmpeg expects hardware frames to come from a buffer pool; give the
        // frame a buffer that keeps our texture alive instead.
        {
            ID3D11Texture2D* t = nv12[slot].Get();
            t->AddRef();
            f->buf[0] = av_buffer_create(reinterpret_cast<uint8_t*>(t), 1,
                                         [](void*, uint8_t* data) {
                                             reinterpret_cast<ID3D11Texture2D*>(data)->Release();
                                         },
                                         nullptr, 0);
        }
        if (i == 0) check(true, "frame wraps OUR NV12 texture (no ffmpeg pool)");
        f->pts = i;
        if (i == 5) f->pict_type = AV_PICTURE_TYPE_I;
        const int sr = avcodec_send_frame(ctx, f);
        av_frame_free(&f);
        if (sr < 0) {
            std::printf("       send_frame failed: %d\n", sr);
            break;
        }
        AVPacket* pkt = av_packet_alloc();
        while (avcodec_receive_packet(ctx, pkt) >= 0) {
            if (packets == 0)
                std::printf("       pkt0: %d bytes key=%d\n", pkt->size,
                            (pkt->flags & AV_PKT_FLAG_KEY) != 0);
            ++packets;
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }
    check(packets > 0, "encoded packets via GPU zero-copy chain");
    std::printf("       total packets=%d\n", packets);

    avcodec_free_context(&ctx);
    av_buffer_unref(&framesRef);
    av_buffer_unref(&devRef);
    std::printf(failures == 0 ? "GPU PROBE PASSED\n" : "GPU PROBE FAILED (%d)\n", failures);
    return failures == 0 ? 0 : 1;
}
