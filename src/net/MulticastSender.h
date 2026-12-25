#pragma once
#include <QByteArray>
#include <QHostAddress>
#include <QString>

#include <vector>

#include "fec/ReedSolomon.h"
#include "protocol/Packet.h"

class QUdpSocket;

// Packetizes encoded H.264 access units into fixed-size symbols, applies
// block-wise Reed-Solomon FEC and sends the datagrams to a multicast group.
class MulticastSender {
public:
    MulticastSender();
    ~MulticastSender();
    MulticastSender(const MulticastSender&) = delete;
    MulticastSender& operator=(const MulticastSender&) = delete;

    // kData symbols per FEC block, rParity parity symbols per block.
    // Reinitializes the Reed-Solomon codec; returns false for invalid values.
    bool setFec(int kData, int rParity);
    int  kData() const { return fecK_; }
    int  rParity() const { return fecR_; }

    // Optional per-datagram pacing (microseconds) to avoid burst loss.
    void setPacingUs(int us) { pacingUs_ = us; }

    // Codec carried by the stream (pkt::kCodecH264 / kCodecHevc / kCodecAv1).
    void setCodec(uint8_t codec) { codec_ = codec; }

    bool init(const QHostAddress& group, quint16 port, int interfaceIndex, QString* err = nullptr);
    void close();

    bool isActive() const { return sock_ != nullptr; }

    // Sends one encoded frame. Returns number of datagrams sent (>=0).
    int  sendFrame(const QByteArray& annexB, uint32_t timestampMs, bool keyframe);

    // Packetizes + FEC-encodes one frame into datagrams (used for tests).
    // Returns the number of datagrams produced.
    int  buildFrameDatagrams(const QByteArray& annexB, uint32_t timestampMs, bool keyframe,
                             std::vector<QByteArray>& out);

    // statistics
    qint64 datagramsSent() const { return datagrams_; }
    qint64 bytesSent() const { return bytes_; }
    qint64 sendErrors() const { return sendErrors_; }

private:
    void sendDatagram(const pkt::Header& h, const uint8_t* payload);

    QUdpSocket* sock_ = nullptr;
    QHostAddress group_;
    quint16      port_ = 0;

    int fecK_ = 16;
    int fecR_ = 4;
    int pacingUs_ = 0;
    uint8_t codec_ = pkt::kCodecH264;

    uint32_t dataSeq_  = 0;  // global data-packet seq
    uint16_t blockId_  = 0;
    uint32_t frameId_  = 0;
    uint32_t sessionId_ = 1; // distinguishes restarts with a fresh frameId sequence

    qint64 datagrams_ = 0;
    qint64 bytes_ = 0;
    qint64 sendErrors_ = 0;
    bool   rsReady_ = false;
    ReedSolomon rs_;
};
