#include "core/ScreenServer.h"
#include "capture/DxgiScreenCapture.h"
#include "codec/CodecMap.h"
#include "core/FrameTypes.h"
#include "common/FpsLog.h"
#include "net/ControlChannel.h"
#include "net/MulticastSender.h"

#include <QDateTime>
#include <QAbstractSocket>
#include <QElapsedTimer>
#include <QNetworkInterface>
#include <QThread>

#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include <thread>

// ---------------------------------------------------------------- worker thread

class ScreenServer::HostWorker : public QThread {
public:
    HostWorker(ScreenServer* owner, ServerSettings s) : owner_(owner), settings_(std::move(s)) {}

    void requestStop() { stop_.store(true); }

protected:
    void run() override {
        owner_->outW_.store(0);
        owner_->outH_.store(0);

        DxgiScreenCapture capture;
        VideoEncoder      encoder;
        MulticastSender   sender;

        QString err;
        if (!capture.openByDeviceName(settings_.monitorDeviceName, &err)) {
            notify("捕获设备打开失败: " + err);
            finish(1);
            return;
        }
        const int srcW = capture.width();
        const int srcH = capture.height();
        capture.setCursorEnabled(settings_.showCursor);
        owner_->outW_.store(srcW);
        owner_->outH_.store(srcH);

        notify(QString("已打开屏幕 %1x%2").arg(srcW).arg(srcH));

        auto makeEncoderOptions = [&](int w, int h) {
            EncoderOptions opt;
            opt.width  = w;
            opt.height = h;
            opt.maxWidth  = settings_.maxWidth;
            opt.maxHeight = settings_.maxHeight;
            opt.fps       = settings_.fps;
            opt.bitrate   = settings_.bitrate;
            opt.keyIntervalSec = settings_.keyIntervalSec;
            opt.kind      = settings_.encoder;
            return opt;
        };
        EncoderOptions eopt = makeEncoderOptions(srcW, srcH);
        int encoderSrcW = srcW;
        int encoderSrcH = srcH;

        // GPU zero copy first: the desktop texture is converted to NV12 by a
        // D3D11 video processor and encoded straight off the GPU. It only exists
        // for the AMF hardware encoder, so an explicit software encoder choice
        // goes straight to the CPU path. Falls back to CPU on any failure.
        const bool gpuEligible = settings_.encoder == EncoderKind::Auto ||
                                 settings_.encoder == EncoderKind::Amf;
        bool gpuPath = false;
        if (settings_.gpuZeroCopy && gpuEligible) {
            QString gpuErr;
            if (capture.setGpuMode(true) && encoder.openGpu(eopt, capture.device(), &gpuErr)) {
                gpuPath = true;
            } else {
                capture.setGpuMode(false);
                notify("GPU 零拷贝不可用, 使用 CPU 路径" +
                       (gpuErr.isEmpty() ? QString() : QString(": ") + gpuErr));
            }
        }
        if (!gpuPath) {
            if (!encoder.open(eopt, &err)) {
                notify("编码器打开失败: " + err);
                finish(1);
                return;
            }
        }
        notify(QString("编码器: %1  (%2x%3)")
                   .arg(encoder.backendName())
                   .arg(encoder.outWidth())
                   .arg(encoder.outHeight()));

        // setFec() rebuilds the Reed-Solomon codec, so configure it before init.
        if (!sender.setFec(settings_.fecK, settings_.fecR)) {
            notify("FEC 参数无效");
            finish(1);
            return;
        }
        if (!sender.init(settings_.group, settings_.port, settings_.interfaceIndex, &err)) {
            notify("组播发送初始化失败: " + err);
            finish(1);
            return;
        }
        sender.setCodec(packetCodecByte(encoder.codecId()));
        int pacingUs = settings_.pacingUs;
        if (pacingUs <= 0) {
            // Auto: space datagrams to match the target bitrate so bursts
            // (keyframes) do not overflow lossy links.
            pacingUs = static_cast<int>(
                1'000'000.0 * pkt::kSymbolSize * 8.0 / qMax<qint64>(1, settings_.bitrate));
        }
        sender.setPacingUs(pacingUs);
        QString ifName = "(默认路由)";
        if (settings_.interfaceIndex >= 0) {
            const QNetworkInterface iface =
                QNetworkInterface::interfaceFromIndex(settings_.interfaceIndex);
            if (iface.isValid()) ifName = iface.humanReadableName();
        }
        notify(QString("组播发送: %1:%2  网卡: %3  FEC k=%4 r=%5  pacing=%6us")
                   .arg(settings_.group.toString())
                   .arg(settings_.port)
                   .arg(ifName)
                   .arg(settings_.fecK)
                   .arg(settings_.fecR)
                   .arg(pacingUs));

        // Unicast control channel for on-demand keyframe requests (port + 1).
        ControlServer ctrl;
        if (settings_.port == 65535) {
            notify("控制信道不可用(端口 65535 无法保留 +1 端口)");
        } else if (ctrl.init(static_cast<quint16>(settings_.port + 1), &err)) {
            notify(QString("控制信道: 监听端口 %1").arg(settings_.port + 1));
        } else {
            notify("控制信道不可用(无按需关键帧): " + err);
        }

        // Main loop: sleep until the next frame tick, then acquire the
        // accumulated latest desktop frame ONCE (a single GPU readback per
        // frame) and encode it. Polling AcquireNextFrame in a tight loop would
        // do one readback per desktop change, which is much slower.
        const int framePeriodMs = qMax(1, 1000 / qMax(1, settings_.fps));
        CaptureFrame cache;
        bool haveCache = false;
        QElapsedTimer clock;
        clock.start();
        qint64 nextTick = clock.elapsed();
        qint64 lastEncodeLogMs = 0;
        qint64 lastNewFrameMs = clock.elapsed();
        qint64 lastNewFrameLogMs = 0;
        unsigned lastCursorType_ = 0xFFFFFFFF;
        // encode-rate watchdog state (see the check at the end of the loop)
        qint64 fpsSampleMs = clock.elapsed();
        qint64 fpsSampleFrames = 0;
        bool   lowFpsActive = false;
        int    lowFpsStreak = 0;
        qint64 lastLowFpsLogMs = 0;

        constexpr int kReopenRetryMs = 500;
        constexpr qint64 kCaptureStallMs = 3000; // reopen duplication if no new frame for this long
        timeBeginPeriod(1); // 1ms timer resolution so msleep is accurate

        // The capture owns the D3D11 device the GPU encoder is built on. Before
        // the capture is closed, every other user of that device (the AMF
        // encoder, its textures) must be torn down - releasing the device while
        // the encoder still references it crashes inside the driver.
        bool encoderDetached = false;
        auto detachEncoderBeforeCaptureReset = [&]() {
            encoderDetached = false;
            if (!encoder.gpuActive()) return;
            encoder.close();
            capture.setGpuMode(false);
            encoderDetached = true;
        };
        auto rebuildAfterCaptureReset = [&]() {
            if (!encoderDetached) return;
            encoderDetached = false;
            const int curW = capture.width();
            const int curH = capture.height();
            eopt = makeEncoderOptions(curW, curH);
            encoderSrcW = curW;
            encoderSrcH = curH;
            owner_->outW_.store(curW);
            owner_->outH_.store(curH);
            bool reopened = false;
            QString gpuErr;
            if (capture.setGpuMode(true) && encoder.openGpu(eopt, capture.device(), &gpuErr)) {
                reopened = true;
                notify("GPU 零拷贝已在新的捕获设备上重建");
            } else {
                capture.setGpuMode(false);
                QString cpuErr;
                if (encoder.open(eopt, &cpuErr)) reopened = true;
                else notify("编码器重开失败: " + cpuErr);
                notify("GPU 零拷贝重建失败, 改用 CPU 路径" +
                       (gpuErr.isEmpty() ? QString() : QString(": ") + gpuErr));
            }
            if (reopened) {
                encoder.forceKeyframe(); // the new encoder must emit an IDR
            } else {
                encoderSrcW = encoderSrcH = -1;
            }
        };


        while (!stop_.load()) {
            ++owner_->loopIterations_;

            // on-demand keyframe requests from clients (loss recovery)
            ctrl.poll();
            if (ctrl.takeKeyframeRequest()) {
                encoder.forceKeyframe();
                ++owner_->keyframeRequests_;
            }

            const qint64 now = clock.elapsed();
            if (now < nextTick) {
                const qint64 wait = nextTick - now;
                if (wait > 2) {
                    // sleep most of the gap, then spin the last ~1ms for accuracy
                    QThread::msleep(static_cast<unsigned long>(wait - 1));
                } else {
                    while (clock.elapsed() < nextTick && !stop_.load()) {
                        // brief spin for tick accuracy
                    }
                }
                continue;
            }

            QByteArray bgra;
            int w = 0, h = 0, pitch = 0;
            QElapsedTimer capTimer;
            capTimer.start();
            auto st = capture.capture(1, bgra, w, h, pitch); // latest accumulated frame
            fpslog::record("capdur", capTimer.elapsed());
            fpslog::record("capst", static_cast<long long>(st));
            if (st == DxgiScreenCapture::Status::NewFrame) {
                fpslog::record("capfmt", static_cast<long long>(capture.lastFormat()));
                fpslog::record("capacc", static_cast<long long>(capture.lastAccumulated()));
                fpslog::record("cursor", (capture.cursorVisible() ? 1 : 0) |
                                             (capture.cursorShapeValid() ? 2 : 0));
                if (capture.cursorShapeValid() && capture.cursorType() != lastCursorType_) {
                    lastCursorType_ = capture.cursorType();
                    fpslog::record("curtype", capture.cursorType());
                    notify(QString("光标形状: type=%1 %2x%3 pitch=%4")
                               .arg(capture.cursorType())
                               .arg(capture.cursorW())
                               .arg(capture.cursorH())
                               .arg(capture.cursorPitch()));
                }
                cache.bgra = bgra; // empty on the GPU path (frame stays on the GPU)
                cache.width = w;
                cache.height = h;
                cache.pitch = pitch;
                cache.timestampMs = static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch());
                haveCache = true;
                ++owner_->framesCaptured_;
                const qint64 nfNow = clock.elapsed();
                if (lastNewFrameLogMs > 0) fpslog::record("capnew", nfNow - lastNewFrameLogMs);
                lastNewFrameLogMs = nfNow;
                lastNewFrameMs = nfNow;

                // Display mode / rotation changed while sharing. The capture
                // targets have already been rebuilt for the new size; rebuild
                // the encoder too so swscale/VideoProcessor never sees a
                // buffer with different dimensions than it was configured for.
                if (w != encoderSrcW || h != encoderSrcH) {
                    const int oldW = encoderSrcW;
                    const int oldH = encoderSrcH;
                    const bool wasGpu = encoder.gpuActive();
                    if (encoder.isOpen()) encoder.close();
                    if (wasGpu) capture.setGpuMode(false);

                    eopt = makeEncoderOptions(w, h);
                    encoderSrcW = w;
                    encoderSrcH = h;
                    owner_->outW_.store(w);
                    owner_->outH_.store(h);

                    bool reopened = false;
                    if (wasGpu && settings_.gpuZeroCopy && gpuEligible) {
                        QString gpuErr;
                        if (capture.setGpuMode(true) &&
                            encoder.openGpu(eopt, capture.device(), &gpuErr)) {
                            reopened = true;
                        } else {
                            capture.setGpuMode(false);
                            notify("分辨率变化后 GPU 零拷贝不可用: " +
                                   (gpuErr.isEmpty() ? QString("未知错误") : gpuErr));
                        }
                    } else {
                        QString cpuErr;
                        if (encoder.open(eopt, &cpuErr)) {
                            reopened = true;
                        } else {
                            notify("分辨率变化后编码器重开失败: " + cpuErr);
                        }
                    }
                    if (reopened) {
                        encoder.forceKeyframe();
                        notify(QString("分辨率变化 %1x%2 -> %3x%4，编码器已重开")
                                   .arg(oldW).arg(oldH).arg(w).arg(h));
                    } else {
                        // For a GPU->CPU fallback the cached frame is still
                        // GPU-only; wait for the next CPU-mode capture and retry.
                        encoderSrcW = encoderSrcH = -1;
                        haveCache = false;
                    }
                }
            } else if (st == DxgiScreenCapture::Status::AccessLost) {
                ++owner_->accessLostRecovers_;
                notify("桌面会话断开, 尝试重新捕获...");
                const int oldW = capture.width(), oldH = capture.height();
                QString rerr;
                if (capture.resetDuplication(&rerr) && capture.width() == oldW &&
                    capture.height() == oldH) {
                    // device (and the GPU encoder on it) stays valid
                    notify("已重新获取桌面复制");
                } else {
                    detachEncoderBeforeCaptureReset();
                    capture.close();
                    if (capture.openByDeviceName(settings_.monitorDeviceName, &err)) {
                        rebuildAfterCaptureReset();
                    } else {
                        notify("重新打开捕获失败: " + err);
                        std::this_thread::sleep_for(std::chrono::milliseconds(kReopenRetryMs));
                    }
                }
                haveCache = false;
                nextTick = clock.elapsed() + framePeriodMs;
                continue;
            } else if (st == DxgiScreenCapture::Status::Error) {
                notify("捕获错误: " + capture.lastError());
                nextTick = clock.elapsed() + kReopenRetryMs;
                continue;
            }

            // NoChange: if the duplication has gone quiet for a suspiciously
            // long time (a stuck duplication produces no AccessLost), reset it
            // so the stream does not freeze on the last captured frame.
            if (clock.elapsed() - lastNewFrameMs > kCaptureStallMs) {
                notify("捕获长时间无更新，重置捕获以恢复");
                const int oldW = capture.width(), oldH = capture.height();
                QString rerr;
                if (capture.resetDuplication(&rerr) && capture.width() == oldW &&
                    capture.height() == oldH) {
                    // keep the cached frame: the device did not change
                } else {
                    detachEncoderBeforeCaptureReset();
                    capture.close();
                    haveCache = false;
                    if (capture.openByDeviceName(settings_.monitorDeviceName, &err)) {
                        rebuildAfterCaptureReset();
                    } else {
                        notify("重置捕获失败: " + err);
                    }
                }
                lastNewFrameMs = clock.elapsed();
            }

            if (haveCache) {
                EncodedFrame ef;
                QElapsedTimer encTimer;
                encTimer.start();
                const bool encOk =
                    encoder.gpuActive()
                        ? encoder.encodeTexture(capture.frameTexture(), ef, &err)
                        : encoder.encodeFrame(
                              reinterpret_cast<const uint8_t*>(cache.bgra.constData()),
                              cache.pitch, ef, &err);
                if (encOk) {
                    const qint64 encMs = encTimer.elapsed();
                    fpslog::record("encdur", encMs);
                    if (!ef.data.isEmpty()) {
                        sender.sendFrame(ef.data, cache.timestampMs, ef.keyframe);
                        ++owner_->framesEncoded_;
                        if (ef.keyframe) owner_->keyframesProduced_.store(encoder.keyframesProduced());
                        const qint64 eNow = clock.elapsed();
                        if (lastEncodeLogMs > 0) fpslog::record("enc", eNow - lastEncodeLogMs);
                        lastEncodeLogMs = eNow;
                    } else {
                        fpslog::record("empty", encTimer.elapsed());
                    }
                } else {
                    notify("编码失败: " + err);
                }
                owner_->datagramsSent_.store(sender.datagramsSent());
                owner_->bytesSent_.store(sender.bytesSent());
                owner_->sendErrors_.store(sender.sendErrors());
            }

            // Encode-rate watchdog: report when the encoder cannot keep up with
            // the requested frame rate (below 20 fps), and again when it
            // recovers. Repeated every 5 s while it stays low.
            const qint64 nowMs = clock.elapsed();
            if (nowMs - fpsSampleMs >= 1000) {
                const qint64 frames = owner_->framesEncoded_.load();
                const qint64 fps10 = (frames - fpsSampleFrames) * 10000 /
                                     qMax<qint64>(1, nowMs - fpsSampleMs);
                fpsSampleMs = nowMs;
                fpsSampleFrames = frames;
                if (nowMs > kLowFpsWarmupMs && fps10 < kLowFpsX10) {
                    ++lowFpsStreak;
                    if (lowFpsStreak >= 2 &&
                        (!lowFpsActive || nowMs - lastLowFpsLogMs > 5000)) {
                        lowFpsActive = true;
                        lastLowFpsLogMs = nowMs;
                        fpslog::record("lowfps", fps10);
                        notify(QString("编码帧率偏低: %1 fps (目标 %2 fps)")
                                   .arg(fps10 / 10.0, 0, 'f', 1)
                                   .arg(settings_.fps));
                    }
                } else {
                    lowFpsStreak = 0;
                    if (lowFpsActive) {
                        lowFpsActive = false;
                        notify(QString("编码帧率恢复: %1 fps").arg(fps10 / 10.0, 0, 'f', 1));
                    }
                }
            }

            // advance to the next tick; if we fell behind, do not burst catch-up
            nextTick += framePeriodMs;
            if (nextTick <= clock.elapsed()) nextTick = clock.elapsed() + framePeriodMs;
        }

        // stop requested
        timeEndPeriod(1);
        sender.close();
        encoder.close();
        capture.close();
        notify("服务端已停止");
        finish(0);
    }

private:
    void notify(const QString& msg) {
        QMetaObject::invokeMethod(owner_, [owner = owner_, msg] { emit owner->messageLogged(msg); },
                                  Qt::QueuedConnection);
    }
    void finish(int code) {
        owner_->running_.store(false);
        QMetaObject::invokeMethod(owner_, [owner = owner_, code] { emit owner->stopped(code); },
                                  Qt::QueuedConnection);
    }

    ScreenServer* owner_;
    ServerSettings settings_;
    std::atomic<bool> stop_{false};
};

// ---------------------------------------------------------------- API

ScreenServer::ScreenServer(QObject* parent) : QObject(parent) {}
ScreenServer::~ScreenServer() { stop(); }

bool ScreenServer::start(const ServerSettings& s, QString* err) {
    if (running_.load()) return true;
    if (s.group.protocol() != QAbstractSocket::IPv4Protocol || !s.group.isMulticast()) {
        if (err) *err = "组播地址必须是 IPv4 组播地址";
        return false;
    }
    // A failed worker can clear running_ just before it actually returns; join
    // it before deleteLater so QThread is never destroyed while still running.
    if (worker_) stop();

    settings_ = s;
    running_.store(true);
    framesCaptured_.store(0);
    framesEncoded_.store(0);
    datagramsSent_.store(0);
    bytesSent_.store(0);
    accessLostRecovers_.store(0);

    worker_ = new HostWorker(this, settings_);
    worker_->start();
    return true;
}

void ScreenServer::stop() {
    if (worker_) {
        worker_->requestStop();
        if (!worker_->wait(4000)) {
            worker_->terminate();
            worker_->wait();
        }
        worker_->deleteLater();
        worker_ = nullptr;
    }
    running_.store(false);
}

ScreenServer::Stats ScreenServer::stats() const {
    Stats st;
    st.framesCaptured = framesCaptured_.load();
    st.framesEncoded  = framesEncoded_.load();
    st.loopIterations = loopIterations_.load();
    st.datagramsSent  = datagramsSent_.load();
    st.bytesSent      = bytesSent_.load();
    st.sendErrors     = sendErrors_.load();
    st.keyframeRequests = keyframeRequests_.load();
    st.keyframesProduced = keyframesProduced_.load();
    st.accessLostRecovers = accessLostRecovers_.load();
    return st;
}
