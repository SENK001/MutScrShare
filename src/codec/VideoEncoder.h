#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>
#include <atomic>
#include <cstdint>

#include <d3d11.h>
#include <wrl/client.h>

#include "common/ffheaders.h"

using Microsoft::WRL::ComPtr;

enum class EncoderKind {
    Auto,
    Amf,          // AMD AMF      (h264_amf,   D3D11)
    MediaFoundation, // h264_mf     (D3D11)
    Qsv,          // Intel QSV    (h264_qsv,   QSV/D3D11)
    Nvenc,        // NVIDIA       (h264_nvenc, CUDA)
    X264,         // software fallback
    SvtAv1,       // software AV1 (libsvtav1, screen content mode)
};

struct EncoderOptions {
    int      width  = 0;    // capture source width  (BGRA)
    int      height = 0;    // capture source height
    int      maxWidth  = 1920;
    int      maxHeight = 1080;
    int      fps = 30;
    int64_t  bitrate = 8'000'000;
    int      keyIntervalSec = 2;
    EncoderKind kind = EncoderKind::Auto;
};

struct EncodedFrame {
    QByteArray data;     // one access unit, Annex-B, empty when none available
    bool       keyframe = false;
};

class VideoEncoder {
public:
    VideoEncoder();
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    // Encoder names that are *compiled in* (probed by avcodec_find_encoder_by_name)
    static QStringList availableBackendNames();

    // Kind -> human name
    static QString kindName(EncoderKind k);
    static EncoderKind kindFromName(const QString& n);

    // Encoders that actually work on this machine (hardware presence, not just
    // whether they were compiled into ffmpeg), hardware first. Probed once per
    // process by opening each backend with a tiny config, then cached.
    struct AvailableBackend {
        EncoderKind kind;
        QString     backend; // ffmpeg encoder name, e.g. "hevc_amf"
    };
    static const QVector<AvailableBackend>& availableBackends();

    bool open(const EncoderOptions& opt, QString* err = nullptr);
    void close();

    // GPU zero-copy: encode straight from a BGRA D3D11 texture that lives on
    // `device` (the capture device). Falls back to false when the platform
    // combination is unsupported; callers then use the CPU path.
    bool openGpu(const EncoderOptions& opt, ID3D11Device* device, QString* err = nullptr);
    bool encodeTexture(ID3D11Texture2D* bgra, EncodedFrame& out, QString* err = nullptr);
    bool gpuActive() const { return gpuActive_; }

    // Source is BGRA, srcLinesize bytes per row. Appends at most one encoded
    // access unit into `out` (may be empty when the encoder buffers the frame).
    bool encodeFrame(const uint8_t* bgra, int srcLinesize, EncodedFrame& out, QString* err = nullptr);

    // Request the next encoded frame to be an IDR (used by on-demand keyframe).
    void forceKeyframe() { forceKeyframe_.store(true); }

    // diagnostics: number of keyframes produced so far
    qint64 keyframesProduced() const { return keyframes_.load(); }

    bool        isOpen() const { return codecCtx_ != nullptr; }
    int         outWidth() const  { return outW_; }
    int         outHeight() const { return outH_; }
    QString     backendName() const { return activeName_; }
    EncoderKind activeKind() const { return activeKind_; }
    AVCodecID   codecId() const { return codecId_; }

private:
    struct BackendConfig {
        const char*     name;      // encoder name
        EncoderKind     kind;
        const char*     display;
        AVHWDeviceType  devType;   // hw device we create (or derive from)
        AVPixelFormat   hwFmt;     // pix fmt the encoder expects for input
        bool            deriveFromD3D11;
        AVCodecID       codecId;
    };

    static const BackendConfig kBackends[];

    bool tryOpenHw(const BackendConfig& cfg, const EncoderOptions& opt, QString* err);
    bool tryOpenSoftwareByName(const char* name, AVPixelFormat pixFmt, EncoderKind kind,
                               AVCodecID codecId, const EncoderOptions& opt, QString* err);
    bool finishSoftwareFrameEncode(EncodedFrame& out, QString* err);
    bool drainPacket(EncodedFrame& out, QString* err);
    static void applyEncoderTuning(AVCodecContext* ctx, const char* name);

    void freeInternal();

    // core ffmpeg state
    AVCodecContext*    codecCtx_ = nullptr;
    AVBufferRef*       hwFramesRef_ = nullptr; // hardware frames context (HW encoders)
    AVBufferRef*       hwDeviceRef_ = nullptr;
    AVPixelFormat      swFmt_ = AV_PIX_FMT_NONE; // NV12 (hw) or yuv420p (x264)

    // conversion state
    SwsContext*        sws_ = nullptr;
    AVFrame*           swFrame_ = nullptr; // one reusable software frame (dst)
    AVPixelFormat      srcFmt_ = AV_PIX_FMT_NONE;
    int                srcW_ = 0, srcH_ = 0;
    int                outW_ = 0, outH_ = 0;
    int64_t            pts_ = 0;
    QByteArray         spsPps_; // Annex-B SPS/PPS, prepended to keyframes that lack them

    EncoderKind        activeKind_ = EncoderKind::X264;
    QString            activeName_;
    AVCodecID          codecId_ = AV_CODEC_ID_H264;
    std::atomic<bool>  forceKeyframe_{false};
    std::atomic<qint64> keyframes_{0};
    bool               useHw_ = false;

    // ---- GPU zero-copy state (see VideoEncoderGpu.cpp) -------------------
    static constexpr int kGpuRing = 8;
    bool openGpuEncoder(const EncoderOptions& opt, QString* err);
    bool initVideoProcessor(QString* err);

    bool                                   gpuActive_ = false;
    ID3D11Device*                          gpuDevice_ = nullptr; // borrowed
    ComPtr<ID3D11VideoDevice>              videoDev_;
    ComPtr<ID3D11VideoContext>             videoCtx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor>           vp_;
    ComPtr<ID3D11Texture2D>                nv12Ring_[kGpuRing];
    ComPtr<ID3D11VideoProcessorOutputView> vpOut_[kGpuRing];
    ComPtr<ID3D11VideoProcessorInputView>  vpIn_;
    ID3D11Texture2D*                       vpInFor_ = nullptr; // texture vpIn_ was made for
    int                                    gpuSlot_ = 0;
};
