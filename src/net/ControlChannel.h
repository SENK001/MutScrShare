#pragma once
#include <QHostAddress>
#include <QString>
#include <atomic>
#include <cstdint>

class QUdpSocket;

// Tiny unicast control channel used alongside the one-way multicast stream.
//   client -> server : RequestKeyframe (on unrecoverable loss), ReportLoss
// The multicast distribution itself stays one-way.
namespace ctrl {
constexpr uint16_t kMagic = 0x534D; // "MS"
enum Type : uint8_t {
    RequestKeyframe = 1,
    ReportLoss = 2,
    ClockSyncRequest = 3,
    ClockSyncReply = 4
};
constexpr int kMsgSize = 8; // magic(2) type(1) reserved(1) value(4)
constexpr int kClockSyncSize = 16; // magic(2) type(1) reserved(1) t0(4) t1(4) t2(4)
} // namespace ctrl

// Server side: bound to (multicast port + 1), polls requests from clients.
class ControlServer {
public:
    ~ControlServer();
    bool init(quint16 port, QString* err = nullptr);
    void close();
    bool isOpen() const { return sock_ != nullptr; }
    quint16 port() const;

    // Read pending datagrams (call from the worker thread).
    void poll();

    // Consume a pending keyframe request (returns true once per request).
    bool takeKeyframeRequest();
    // Latest reported packet-loss (permille, 0..1000).
    int lossPermille() const { return lossPermille_.load(); }

private:
    QUdpSocket* sock_ = nullptr;
    std::atomic<bool> keyframeRequest_{false};
    std::atomic<int>  lossPermille_{0};
};

// Client side: sends control messages to the server's unicast address.
class ControlClient {
public:
    ~ControlClient();
    void send(const QHostAddress& host, quint16 port, ctrl::Type type, uint32_t value = 0);
    bool sendClockSync(const QHostAddress& host, quint16 port, uint32_t t0);
    bool pollClockSync(uint32_t& t0, uint32_t& t1, uint32_t& t2);

private:
    bool ensureSocket();
    QUdpSocket* sock_ = nullptr;
};
