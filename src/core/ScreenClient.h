#pragma once
#include <QHostAddress>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QString>
#include <atomic>
#include <cstdint>

#include "common/ThreadQueue.h"
#include "net/MulticastReceiver.h"
#include "protocol/Packet.h"

class QThread;

struct ClientSettings {
    QHostAddress group = QHostAddress(QString::fromLatin1(pkt::kDefaultGroup));
    quint16      port  = pkt::kDefaultPort;
    int          interfaceIndex = -1;
    // true = try hardware (D3D11VA) decode first, falling back to software.
    bool         hardwareDecode = true;
};

// Receives the multicast stream on one worker thread and decodes on another.
// The most recent decoded frame is kept in a single slot that the GUI pulls
// from its own timer - no cross-thread event queue, so delivery can never get
// stuck behind a backlog.
class ScreenClient : public QObject {
    Q_OBJECT
public:
    explicit ScreenClient(QObject* parent = nullptr);
    ~ScreenClient() override;

    bool start(const ClientSettings& s, QString* err = nullptr);
    void stop();
    bool running() const { return running_.load(); }

    struct Stats {
        qint64 packetsReceived = 0;
        qint64 symbolsRecovered = 0;
        qint64 framesDelivered = 0;
        qint64 drops = 0;
        qint64 framesDecoded = 0;
        qint64 decodeErrors = 0;
        qint64 decodeNoFrame = 0;
        qint64 lastLatencyMs = 0;
        qint64 lastFrameBytes = 0;
    };
    Stats stats() const;

    QString decodeBackend() const {
        QMutexLocker lock(&backendMutex_);
        return QString::fromStdString(decodeBackend_);
    }

    // Current decode frame rate, fixed point (fps * 10).
    qint64 fpsX10() const { return fpsX10_.load(); }

    // GUI pulls the newest decoded frame. Returns false when no new frame has
    // arrived since the previous call.
    bool takeLatestFrame(QImage& img, quint32& latencyMs);

    // Number of frames actually handed to the GUI (display rate source).
    qint64 displayedFrames() const { return displayedFrames_; }

signals:
    void messageLogged(const QString& msg);
    void stopped(int code);

private:
    class RecvWorker;
    class DecodeWorker;

    RecvWorker*  recvWorker_ = nullptr;
    DecodeWorker* decodeWorker_ = nullptr;
    QThread*     recvThread_ = nullptr;
    QThread*     decodeThread_ = nullptr;
    ThreadQueue<ReceivedFrame>* framesQueue_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<qint64> packetsReceived_{0};
    std::atomic<qint64> symbolsRecovered_{0};
    std::atomic<qint64> framesDelivered_{0};
    std::atomic<qint64> drops_{0};
    std::atomic<qint64> framesDecoded_{0};
    std::atomic<qint64> decodeErrors_{0};
    std::atomic<qint64> decodeNoFrame_{0};
    std::atomic<qint64> lastLatencyMs_{0};
    std::atomic<qint64> lastFrameBytes_{0};
    std::atomic<qint64> fpsX10_{0};
    std::atomic<bool>   needKeyframe_{false}; // decode error -> ask server for IDR
    std::atomic<bool>   stopNotified_{false};
    std::atomic<bool>   clockOffsetValid_{false};
    std::atomic<qint64> clockOffsetMs_{0}; // senderClock - receiverClock
    std::string decodeBackend_;
    mutable QMutex backendMutex_;

    // latest-frame slot (decode worker writes, GUI thread reads)
    QMutex   latestMutex_;
    QImage   latestImage_;
    quint32  latestLatency_ = 0;
    bool     latestDirty_ = false;
    qint64   displayedFrames_ = 0; // GUI thread only
};
