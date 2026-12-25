#include "core/ScreenClient.h"
#include "codec/CodecMap.h"
#include "codec/VideoDecoder.h"
#include "core/FrameTypes.h"
#include "common/FpsLog.h"
#include "net/ControlChannel.h"
#include "net/MulticastReceiver.h"

#include <QDateTime>
#include <QAbstractSocket>
#include <QElapsedTimer>
#include <QThread>

#include <deque>

// ---------------------------------------------------------------- receive worker

class ScreenClient::RecvWorker : public QThread {
public:
    RecvWorker(ScreenClient* owner, ClientSettings s, ThreadQueue<ReceivedFrame>* out)
        : owner_(owner), settings_(std::move(s)), out_(out) {}

    void requestStop() { stop_.store(true); }

protected:
    void run() override {
        MulticastReceiver rx;
        QString err;
        if (!rx.init(settings_.group, settings_.port, settings_.interfaceIndex, &err)) {
            notify("接收初始化失败: " + err);
            finish(1);
            return;
        }
        notify(QString("已加入组播 %1:%2, 等待画面...")
                   .arg(settings_.group.toString())
                   .arg(settings_.port));

        ControlClient ctrl;
        const quint16 ctrlPort = static_cast<quint16>(settings_.port + 1);
        const bool ctrlAvailable = settings_.port != 65535;
        qint64 lastKeyReqMs = 0;
        bool requestedOnJoin = false;
        QElapsedTimer reqClock;
        reqClock.start();
        struct ClockSample {
            qint64 rttMs;
            qint64 offsetMs;
        };
        std::deque<ClockSample> clockSamples;
        QHostAddress clockServer;
        qint64 lastSyncSendMs = -1;

        while (!stop_.load()) {
            // wait for data with a bounded time slice so we can honour stop()
            rx.poll(*out_);

            // as soon as we learn the server address, ask for an IDR so a
            // mid-stream joiner syncs in ~1 RTT instead of waiting for the
            // next periodic keyframe
            if (ctrlAvailable && !requestedOnJoin && !rx.senderAddress().isNull()) {
                ctrl.send(rx.senderAddress(), ctrlPort, ctrl::RequestKeyframe);
                requestedOnJoin = true;
                lastKeyReqMs = reqClock.elapsed();
            }

            // unrecoverable loss (or decode error) -> ask the server for an
            // on-demand IDR
            const bool wantKey = rx.takeLossEvent() || owner_->needKeyframe_.exchange(false);
            if (ctrlAvailable && wantKey) {
                const QHostAddress srv = rx.senderAddress();
                const qint64 nowMs = reqClock.elapsed();
                if (!srv.isNull() && nowMs - lastKeyReqMs > 100) {
                    ctrl.send(srv, ctrlPort, ctrl::RequestKeyframe);
                    lastKeyReqMs = nowMs;
                }
            }

            // Estimate the sender/receiver wall-clock offset with an NTP-style
            // round trip over the control channel. Cross-machine latency is
            // meaningless without this because the two epoch clocks differ.
            const QHostAddress srvNow = rx.senderAddress();
            if (ctrlAvailable && !srvNow.isNull()) {
                if (clockServer != srvNow) {
                    clockServer = srvNow;
                    clockSamples.clear();
                    lastSyncSendMs = -1;
                    owner_->clockOffsetValid_.store(false);
                }
                uint32_t rt0 = 0, rt1 = 0, rt2 = 0;
                while (ctrl.pollClockSync(rt0, rt1, rt2)) {
                    const uint32_t t3 = static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch());
                    const qint64 rtt = static_cast<qint64>(static_cast<int32_t>(t3 - rt0)) -
                                       static_cast<qint64>(static_cast<int32_t>(rt2 - rt1));
                    const qint64 offset =
                        (static_cast<qint64>(static_cast<int32_t>(rt1 - rt0)) +
                         static_cast<qint64>(static_cast<int32_t>(rt2 - t3))) / 2;
                    if (rtt >= 0 && rtt <= 2000) {
                        clockSamples.push_back({rtt, offset});
                        while (clockSamples.size() > 5) clockSamples.pop_front();
                        const ClockSample* best = &clockSamples.front();
                        for (const auto& sample : clockSamples)
                            if (sample.rttMs < best->rttMs) best = &sample;
                        owner_->clockOffsetMs_.store(best->offsetMs);
                        owner_->clockOffsetValid_.store(true);
                    }
                }
                const qint64 syncNowMs = reqClock.elapsed();
                if (lastSyncSendMs < 0 || syncNowMs - lastSyncSendMs >= 1000) {
                    const uint32_t t0 = static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch());
                    if (ctrl.sendClockSync(srvNow, ctrlPort, t0)) lastSyncSendMs = syncNowMs;
                }
            }

            // refresh stats
            owner_->packetsReceived_.store(rx.packetsReceived());
            owner_->symbolsRecovered_.store(rx.dataRecovered());
            owner_->framesDelivered_.store(rx.framesDelivered());
            owner_->drops_.store(rx.drops());

            // bounded wait (MulticastReceiver::poll drains all pending, then sleep)
            for (int i = 0; i < 2 && !stop_.load(); ++i)
                msleep(1);
        }
        notify("接收已停止");
        finish(0);
    }

private:
    void notify(const QString& msg) {
        QMetaObject::invokeMethod(owner_, [owner = owner_, msg] { emit owner->messageLogged(msg); },
                                  Qt::QueuedConnection);
    }
    void finish(int code) {
        QMetaObject::invokeMethod(owner_, [owner = owner_, code] {
                                      owner->stop();
                                      if (!owner->stopNotified_.exchange(true))
                                          emit owner->stopped(code);
                                  },
                                  Qt::QueuedConnection);
    }
    ScreenClient* owner_;
    ClientSettings settings_;
    ThreadQueue<ReceivedFrame>* out_;
    std::atomic<bool> stop_{false};
};

// ---------------------------------------------------------------- decode worker

class ScreenClient::DecodeWorker : public QThread {
public:
    DecodeWorker(ScreenClient* owner, ThreadQueue<ReceivedFrame>* in, bool hw)
        : owner_(owner), in_(in), hwDecode_(hw) {}

    void requestStop() { stop_.store(true); }

protected:
    void run() override {
        VideoDecoder dec;
        QString err;
        bool decOpen = false;      // opened lazily with the codec of the first frame
        AVCodecID decCodec = AV_CODEC_ID_H264;
        bool trySoftwareFallback = false; // hw decoder may still fail at decode time
        int  hwErrStreak = 0;
        int  decodedSinceOpen = 0;

        QElapsedTimer fpsClock;
        fpsClock.start();
        qint64 lastFpsMs = 0;
        qint64 fpsCount = 0;
        bool   lowFpsActive = false;
        int    lowFpsStreak = 0;
        qint64 lastLowFpsLogMs = 0;
        qint64 lastDecodeLogMs = 0;

        while (!stop_.load()) {
            ReceivedFrame rf;
            if (!in_->pop(rf, 100)) continue; // timeout keeps the loop reactive

            static const bool noDecode = [] {
                const char* v = getenv("AUTOTEST_NODECODE");
                return v && *v == '1';
            }();
            if (noDecode) continue;

            // Open the decoder on the first frame, matching the stream codec.
            const AVCodecID frameCodec = codecIdFromPacketByte(rf.codec);
            if (!decOpen || decCodec != frameCodec) {
                decCodec = frameCodec;
                QString note;
                if (!dec.open(decCodec, &note, hwDecode_)) {
                    notify("解码器打开失败: " + note);
                    finish(1);
                    return;
                }
                decOpen = true;
                hwErrStreak = 0;
                decodedSinceOpen = 0;
                trySoftwareFallback = hwDecode_ && dec.isHardware();
                {
                    QMutexLocker lock(&owner_->backendMutex_);
                    owner_->decodeBackend_ = dec.hwBackend().toStdString();
                }
                const QString hwNote = dec.hwNote();
                notify(QString("解码器: %1 (%2)%3")
                           .arg(dec.hwBackend())
                           .arg(codecName(decCodec))
                           .arg(hwNote.isEmpty() ? QString()
                                                 : QString("  [%1]").arg(hwNote)));
            }

            auto res = dec.decode(rf.au);
            if (res.error) {
                owner_->decodeErrors_.fetch_add(1);
                // A hardware decoder that fails again and again on a fresh
                // stream means this GPU cannot really decode it; fall back to
                // software instead of asking for keyframes forever.
                if (trySoftwareFallback && decodedSinceOpen == 0 && ++hwErrStreak >= 3) {
                    trySoftwareFallback = false;
                    hwErrStreak = 0;
                    decodedSinceOpen = 0;
                    QString serr;
                    if (dec.open(decCodec, &serr, /*preferHw=*/false)) {
                        {
                            QMutexLocker lock(&owner_->backendMutex_);
                            owner_->decodeBackend_ = dec.hwBackend().toStdString();
                        }
                        notify("硬件解码不可用，已回退到软件解码");
                    } else {
                        notify("软件解码器打开失败: " + serr);
                        finish(1);
                        return;
                    }
                }
                owner_->needKeyframe_.store(true); // ask the server for an IDR
                continue; // corrupt data -> next keyframe will resync
            }
            hwErrStreak = 0;
            if (!res.decoded) {
                owner_->decodeNoFrame_.fetch_add(1);
                continue;
            }
            ++decodedSinceOpen;

            const uint32_t nowMs = static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch());
            qint64 latency = 0;
            if (owner_->clockOffsetValid_.load()) {
                // senderClock - receiverClock = offset, so
                // latency = (receiverNow - senderTs) + offset.
                const qint64 raw = static_cast<int32_t>(nowMs - rf.timestampMs);
                latency = qMax<qint64>(0, raw + owner_->clockOffsetMs_.load());
            } else {
                // Without a control-channel clock sync, avoid showing a huge
                // wrapped value when the two machines' clocks differ.
                const uint32_t raw = nowMs - rf.timestampMs;
                latency = raw < 5000 ? static_cast<qint64>(raw) : 0;
            }
            owner_->framesDecoded_.fetch_add(1);
            owner_->lastLatencyMs_.store(latency);
            owner_->lastFrameBytes_.store(rf.au.size());

            const qint64 dNow = fpsClock.elapsed();
            if (lastDecodeLogMs > 0) fpslog::record("dec", dNow - lastDecodeLogMs);
            lastDecodeLogMs = dNow;

            // rolling FPS (updated every 500 ms)
            ++fpsCount;
            const qint64 fpElapsed = fpsClock.elapsed();
            if (fpElapsed - lastFpsMs >= 500) {
                const qint64 fps10 = fpsCount * 10000 / qMax<qint64>(1, fpElapsed - lastFpsMs);
                owner_->fpsX10_.store(fps10);
                // Log when reception/decoding cannot keep up (below 20 fps) and
                // again when it recovers. Two consecutive windows (~1 s) are
                // required so a single hiccup does not raise a false alarm;
                // repeated every 5 s while it stays low.
                if (fpElapsed > kLowFpsWarmupMs && fps10 < kLowFpsX10) {
                    ++lowFpsStreak;
                    if (lowFpsStreak >= 2 &&
                        (!lowFpsActive || fpElapsed - lastLowFpsLogMs > 5000)) {
                        lowFpsActive = true;
                        lastLowFpsLogMs = fpElapsed;
                        fpslog::record("lowfps", fps10);
                        notify(QString("接收帧率偏低: %1 fps (低于 %2 fps)")
                                   .arg(fps10 / 10.0, 0, 'f', 1)
                                   .arg(kLowFpsX10 / 10));
                    }
                } else {
                    lowFpsStreak = 0;
                    if (lowFpsActive) {
                        lowFpsActive = false;
                        notify(QString("接收帧率恢复: %1 fps").arg(fps10 / 10.0, 0, 'f', 1));
                    }
                }
                fpsCount = 0;
                lastFpsMs = fpElapsed;
            }

            // Store into the single latest-frame slot (the GUI pulls it from
            // its own timer). No event queue, so delivery can never get stuck.
            {
                QMutexLocker lock(&owner_->latestMutex_);
                owner_->latestImage_ = res.image;
                owner_->latestLatency_ = static_cast<quint32>(latency);
                owner_->latestDirty_ = true;
            }
        }
        notify("解码已停止");
        finish(0);
    }

private:
    void notify(const QString& msg) {
        QMetaObject::invokeMethod(owner_, [owner = owner_, msg] { emit owner->messageLogged(msg); },
                                  Qt::QueuedConnection);
    }
    void finish(int code) {
        QMetaObject::invokeMethod(owner_, [owner = owner_, code] {
                                      owner->stop();
                                      if (!owner->stopNotified_.exchange(true))
                                          emit owner->stopped(code);
                                  },
                                  Qt::QueuedConnection);
    }
    ScreenClient* owner_;
    ThreadQueue<ReceivedFrame>* in_;
    bool hwDecode_;
    std::atomic<bool> stop_{false};
};

// ---------------------------------------------------------------- API

ScreenClient::ScreenClient(QObject* parent) : QObject(parent) {
    framesQueue_ = new ThreadQueue<ReceivedFrame>(24);
}

ScreenClient::~ScreenClient() { stop(); }

bool ScreenClient::start(const ClientSettings& s, QString* err) {
    if (running_.load()) return true;
    if (s.group.protocol() != QAbstractSocket::IPv4Protocol || !s.group.isMulticast()) {
        if (err) *err = "组播地址必须是 IPv4 组播地址";
        return false;
    }

    framesQueue_->clear();
    running_.store(true);
    stopNotified_.store(false);
    packetsReceived_.store(0);
    symbolsRecovered_.store(0);
    framesDelivered_.store(0);
    drops_.store(0);
    framesDecoded_.store(0);
    lastLatencyMs_.store(0);
    fpsX10_.store(0);
    needKeyframe_.store(false);
    clockOffsetValid_.store(false);
    clockOffsetMs_.store(0);

    decodeErrors_.store(0);
    decodeNoFrame_.store(0);
    {
        QMutexLocker lock(&latestMutex_);
        latestImage_ = QImage();
        latestLatency_ = 0;
        latestDirty_ = false;
    }
    displayedFrames_ = 0;

    decodeWorker_ = new DecodeWorker(this, framesQueue_, s.hardwareDecode);
    recvWorker_   = new RecvWorker(this, s, framesQueue_);

    decodeWorker_->start();
    recvWorker_->start();
    return true;
}

void ScreenClient::stop() {
    // Signal both workers first, then close the queue so a receiver blocked in
    // push() cannot deadlock the join when the decoder has already exited.
    if (recvWorker_) recvWorker_->requestStop();
    if (decodeWorker_) decodeWorker_->requestStop();
    framesQueue_->close();

    if (recvWorker_) {
        if (!recvWorker_->wait(3000)) { recvWorker_->terminate(); recvWorker_->wait(); }
        recvWorker_->deleteLater();
        recvWorker_ = nullptr;
    }
    if (decodeWorker_) {
        if (!decodeWorker_->wait(3000)) { decodeWorker_->terminate(); decodeWorker_->wait(); }
        decodeWorker_->deleteLater();
        decodeWorker_ = nullptr;
    }
    running_.store(false);
}

ScreenClient::Stats ScreenClient::stats() const {
    Stats st;
    st.packetsReceived  = packetsReceived_.load();
    st.symbolsRecovered = symbolsRecovered_.load();
    st.framesDelivered  = framesDelivered_.load();
    st.drops            = drops_.load();
    st.framesDecoded    = framesDecoded_.load();
    st.decodeErrors     = decodeErrors_.load();
    st.decodeNoFrame    = decodeNoFrame_.load();
    st.lastLatencyMs    = lastLatencyMs_.load();
    st.lastFrameBytes   = lastFrameBytes_.load();
    return st;
}

bool ScreenClient::takeLatestFrame(QImage& img, quint32& latencyMs) {
    QMutexLocker lock(&latestMutex_);
    if (!latestDirty_) return false;
    latestDirty_ = false;
    img = latestImage_;
    latencyMs = latestLatency_;
    ++displayedFrames_;
    return !img.isNull();
}
