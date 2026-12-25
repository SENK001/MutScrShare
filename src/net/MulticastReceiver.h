#pragma once
#include <QByteArray>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QString>
#include <atomic>
#include <cstdint>

#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/ThreadQueue.h"
#include "fec/ReedSolomon.h"
#include "protocol/Packet.h"

class QUdpSocket;

// One fully reassembled, in-order access unit ready for decoding.
struct ReceivedFrame {
    QByteArray au;       // Annex-B
    uint32_t   frameId = 0;
    uint32_t   timestampMs = 0;
    bool       keyframe = false;
    uint8_t    codec = pkt::kCodecH264;
};

// Receives the multicast FEC stream, recovers erased symbols with Reed-Solomon,
// reassembles complete frames and hands them to the caller in decode order.
class MulticastReceiver {
public:
    MulticastReceiver();
    ~MulticastReceiver();
    MulticastReceiver(const MulticastReceiver&) = delete;
    MulticastReceiver& operator=(const MulticastReceiver&) = delete;

    bool init(const QHostAddress& group, quint16 port, int interfaceIndex, QString* err = nullptr);
    void close();

    // Reads any pending datagrams and pushes complete frames into `out`.
    // Call regularly from the owning thread.
    void poll(ThreadQueue<ReceivedFrame>& out);

    // Test-only helpers: feed a datagram directly (bypassing the socket) and
    // reset internal state without a socket.
    void resetForTest();
    void injectDatagram(const QByteArray& dg, ThreadQueue<ReceivedFrame>& out);

    qint64 packetsReceived() const { return packetsReceived_; }
    qint64 dataRecovered() const { return symbolsRecovered_; }
    qint64 framesDelivered() const { return framesDelivered_; }
    qint64 drops() const { return drops_; }

    // Unicast address the last datagram came from (for control feedback).
    QHostAddress senderAddress() const { return senderAddr_; }

    // True once after an unrecoverable loss (a frame was dropped / a block
    // could not be reconstructed). Used to request an on-demand keyframe.
    bool takeLossEvent() { return lossEvent_.exchange(false); }

private:
    struct BlockState {
        uint16_t id = 0;
        uint32_t frameId = 0;
        uint16_t baseFrameSym = 0; // frameSymbol of this block's data idx 0
        uint8_t  k = 0, r = 0;
        bool     finalized = false;
        qint64   firstMs = 0;
        std::vector<bool>     haveData;
        std::vector<std::vector<uint8_t>> data; // padded symbols
        std::vector<bool>     haveParity;
        std::vector<std::vector<uint8_t>> parity;
        std::vector<uint16_t> frameSymPos;      // per data index
        int haveDataCount() const { int n=0; for (bool b : haveData) if (b) ++n; return n; }
        int haveParityCount() const { int n=0; for (bool b : haveParity) if (b) ++n; return n; }
    };

    struct FrameState {
        uint32_t frameId = 0;
        uint32_t frameLen = 0;
        uint32_t tsMs = 0;
        bool     keyframe = false;
        bool     complete = false;
        uint8_t  codec = pkt::kCodecH264;
        qint64   firstMs = 0;
        std::vector<bool> have;
        std::vector<std::vector<uint8_t>> sym; // padded symbols by frame index
    };

    void handleDatagram(const QByteArray& dg, ThreadQueue<ReceivedFrame>& out);
    void handleData(const pkt::Header& h, const uint8_t* payload, ThreadQueue<ReceivedFrame>& out);
    void handleParity(const pkt::Header& h, const uint8_t* payload, ThreadQueue<ReceivedFrame>& out);
    bool addSymbolToFrame(const pkt::Header& h, const uint8_t* payload,
                          ThreadQueue<ReceivedFrame>& out);
    void finalizeBlock(BlockState& b, ThreadQueue<ReceivedFrame>& out);
    void insertSymbol(uint32_t frameId, uint16_t frameSymbol, const uint8_t* padded,
                      ThreadQueue<ReceivedFrame>& out);
    void deliverFrame(FrameState& f, ThreadQueue<ReceivedFrame>& out);
    void deliverEligible(FrameState& f, ThreadQueue<ReceivedFrame>& out);
    FrameState* frameFor(const pkt::Header& h);
    bool resetForNewStreamIfNeeded(const pkt::Header& h);
    void resetAssemblyState();
    void rememberCompletedBlock(uint16_t id);
    void sweep(ThreadQueue<ReceivedFrame>& out);
    ReedSolomon& rsFor(int k, int r);

    QUdpSocket* sock_ = nullptr;
    QElapsedTimer clock_;
    qint64 lastSweepMs_ = 0;
    QHostAddress senderAddr_;
    std::atomic<bool> lossEvent_{false};

    std::unordered_map<uint16_t, BlockState> blocks_;
    std::unordered_map<uint32_t, FrameState> frames_;
    std::vector<uint32_t>  evictedFrameIds_;      // recently delivered frame ids
    std::deque<uint16_t>   completedBlockOrder_;  // recently finalized/timed-out blocks
    std::unordered_set<uint16_t> completedBlocks_;

    bool     synced_ = false;         // have we decoded a keyframe yet
    uint32_t lastDeliveredFrameId_ = 0;
    qint64   lastDeliveredMs_ = 0;
    uint32_t newestAssembledFrameId_ = 0; // highest frameId whose symbols we accepted
    uint32_t sessionId_ = 0;

    // small RS cache keyed by (k<<8|r)
    std::unordered_map<int, ReedSolomon> rsCache_;

    qint64 packetsReceived_ = 0;
    qint64 symbolsRecovered_ = 0;
    qint64 framesDelivered_ = 0;
    qint64 drops_ = 0;
};
