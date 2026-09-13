#pragma once
#include <QHostAddress>
#include <QObject>
#include <QString>
#include <atomic>
#include <cstdint>

#include "codec/VideoEncoder.h"
#include "protocol/Packet.h"

class QThread;

struct ServerSettings {
    QString       monitorDeviceName; // e.g. \\.\DISPLAY1
    EncoderKind   encoder = EncoderKind::Auto;
    int           fps = 30;
    qint64        bitrate = 8'000'000;
    // Longer by default: clients request an on-demand IDR on loss, so the
    // periodic keyframe can be rarer (smaller average impact on frame rate).
    int           keyIntervalSec = 5;
    int           maxWidth  = 1920;
    int           maxHeight = 1080;
    QHostAddress  group = QHostAddress(QString::fromLatin1(pkt::kDefaultGroup));
    quint16       port  = pkt::kDefaultPort;
    int           interfaceIndex = -1;
    int           fecK = 16;
    int           fecR = 4;
    int           pacingUs = 0;   // per-datagram pacing to avoid burst loss
    bool          showCursor = true;
    bool          gpuZeroCopy = true; // use the D3D11 zero-copy path when possible
};

// Owns the capture/encode/send pipeline on a dedicated worker thread.
class ScreenServer : public QObject {
    Q_OBJECT
public:
    explicit ScreenServer(QObject* parent = nullptr);
    ~ScreenServer() override;

    bool start(const ServerSettings& s, QString* err = nullptr);
    void stop();
    bool running() const { return running_.load(); }

    struct Stats {
        qint64 framesCaptured = 0;
        qint64 framesEncoded  = 0;
        qint64 loopIterations = 0;
        qint64 datagramsSent  = 0;
        qint64 bytesSent      = 0;
        qint64 sendErrors     = 0;
        qint64 keyframeRequests = 0;
        qint64 keyframesProduced = 0;
        qint64 accessLostRecovers = 0;
    };
    Stats stats() const;

    int  outWidth() const { return outW_.load(); }
    int  outHeight() const { return outH_.load(); }

signals:
    void messageLogged(const QString& msg);
    void stopped(int code); // code: 0 normal stop, !=0 error

private:
    class HostWorker;
    HostWorker* worker_ = nullptr;
    QThread*    thread_ = nullptr;

    std::atomic<bool>  running_{false};
    std::atomic<qint64> framesCaptured_{0};
    std::atomic<qint64> framesEncoded_{0};
    std::atomic<qint64> loopIterations_{0};
    std::atomic<qint64> datagramsSent_{0};
    std::atomic<qint64> bytesSent_{0};
    std::atomic<qint64> sendErrors_{0};
    std::atomic<qint64> keyframeRequests_{0};
    std::atomic<qint64> keyframesProduced_{0};
    std::atomic<qint64> accessLostRecovers_{0};
    std::atomic<int>    outW_{0};
    std::atomic<int>    outH_{0};
    ServerSettings settings_;
};
