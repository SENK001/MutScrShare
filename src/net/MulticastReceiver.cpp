#include "net/MulticastReceiver.h"

#include <QAbstractSocket>
#include <QNetworkInterface>
#include <QUdpSocket>
#include <QVariant>

#include <cstring>

namespace {
constexpr int kBlockTimeoutMs  = 500;  // wait for a block's packets before giving up
constexpr int kFrameTimeoutMs  = 1500; // incomplete / undeliverable frame lifetime
constexpr int kSweepIntervalMs = 25;
} // namespace

static bool debugEnabled() {
    static const bool e = [] {
        const char* v = getenv("AUTOTEST_DEBUG");
        return v && *v;
    }();
    return e;
}

MulticastReceiver::MulticastReceiver() { clock_.start(); }
MulticastReceiver::~MulticastReceiver() { close(); }

bool MulticastReceiver::init(const QHostAddress& group, quint16 port, int interfaceIndex,
                             QString* err) {
    close();

    sock_ = new QUdpSocket();
    if (!sock_->bind(QHostAddress::AnyIPv4, port,
                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (err) *err = "bind failed: " + sock_->errorString();
        delete sock_;
        sock_ = nullptr;
        return false;
    }
    // After bind: socket options are silently ignored on an unbound socket, so
    // the enlarged receive buffer (needed to absorb keyframe bursts) would not
    // take effect and datagrams would be dropped by the kernel.
    sock_->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption,
                           QVariant(8 * 1024 * 1024));
    bool joined = false;
    if (interfaceIndex >= 0) {
        QNetworkInterface iface = QNetworkInterface::interfaceFromIndex(interfaceIndex);
        if (iface.isValid()) joined = sock_->joinMulticastGroup(group, iface);
    }
    if (!joined) joined = sock_->joinMulticastGroup(group);
    if (!joined) {
        if (err) *err = "joinMulticastGroup failed";
        sock_->close();
        delete sock_;
        sock_ = nullptr;
        return false;
    }

    blocks_.clear();
    frames_.clear();
    rsCache_.clear();
    synced_ = false;
    lastDeliveredFrameId_ = 0;
    newestAssembledFrameId_ = 0;
    lastSweepMs_ = clock_.elapsed();
    return true;
}

void MulticastReceiver::close() {
    if (sock_) {
        sock_->close();
        delete sock_;
        sock_ = nullptr;
    }
    blocks_.clear();
    frames_.clear();
}

void MulticastReceiver::resetForTest() {
    blocks_.clear();
    frames_.clear();
    rsCache_.clear();
    synced_ = false;
    lastDeliveredFrameId_ = 0;
    newestAssembledFrameId_ = 0;
    lastSweepMs_ = clock_.elapsed();
}

void MulticastReceiver::injectDatagram(const QByteArray& dg, ThreadQueue<ReceivedFrame>& out) {
    handleDatagram(dg, out);
    sweep(out);
}

ReedSolomon& MulticastReceiver::rsFor(int k, int r) {    int key = (k << 8) | (r & 0xFF);
    auto it = rsCache_.find(key);
    if (it == rsCache_.end()) {
        ReedSolomon rs;
        rs.init(k, r);
        it = rsCache_.emplace(key, std::move(rs)).first;
    }
    return it->second;
}

void MulticastReceiver::poll(ThreadQueue<ReceivedFrame>& out) {
    if (!sock_) return;
    while (sock_->hasPendingDatagrams()) {
        QByteArray dg;
        dg.resize(static_cast<int>(sock_->pendingDatagramSize()));
        QHostAddress from;
        qint64 n = sock_->readDatagram(dg.data(), dg.size(), &from);
        if (n <= 0) continue;
        dg.resize(static_cast<int>(n));
        if (!from.isNull()) senderAddr_ = from;
        handleDatagram(dg, out);
    }
    qint64 now = clock_.elapsed();
    if (now - lastSweepMs_ >= kSweepIntervalMs) {
        lastSweepMs_ = now;
        sweep(out);
    }
}

void MulticastReceiver::handleDatagram(const QByteArray& dg, ThreadQueue<ReceivedFrame>& out) {
    if (dg.size() < pkt::kHeaderSize) return;
    pkt::Header h = pkt::parseHeader(dg);
    if (h.magic != pkt::kMagic || h.version != pkt::kVersion) return;
    if (dg.size() < pkt::kHeaderSize + pkt::kSymbolSize) return;

    ++packetsReceived_;
    const uint8_t* payload =
        reinterpret_cast<const uint8_t*>(dg.constData()) + pkt::kHeaderSize;

    if (h.type == pkt::kTypeData) {
        handleData(h, payload, out);
    } else if (h.type == pkt::kTypeParity) {
        handleParity(h, payload, out);
    }
}

// ---------------------------------------------------------------- data path

void MulticastReceiver::handleData(const pkt::Header& h, const uint8_t* payload,
                                   ThreadQueue<ReceivedFrame>& out) {
    // Ignore anything belonging to frames we have already delivered.
    if (synced_ && static_cast<int64_t>(h.frameId) <= static_cast<int64_t>(lastDeliveredFrameId_))
        return;

    // Create the frame entry and accept the symbol (rejects duplicates).
    if (!addSymbolToFrame(h, payload, out)) return;

    // Record into the FEC block bookkeeping.
    BlockState& blk = blocks_[h.blockId];
    if (!blk.k) {
        blk.id = h.blockId;
        blk.frameId = h.frameId;
        blk.baseFrameSym = static_cast<uint16_t>(h.frameSymbol - h.blockIdx);
        blk.k = h.k;
        blk.r = h.r;
        blk.firstMs = clock_.elapsed();
        blk.haveData.assign(h.k, false);
        blk.data.resize(h.k);
        blk.haveParity.assign(h.r, false);
        blk.parity.resize(h.r);
        blk.frameSymPos.resize(h.k);
    }
    const int d = h.blockIdx;
    if (d < blk.k && !blk.haveData[d]) {
        blk.haveData[d] = true;
        blk.data[d].assign(payload, payload + pkt::kSymbolSize);
        blk.frameSymPos[d] = h.frameSymbol;
    }

    finalizeBlock(blk, out);
}

bool MulticastReceiver::addSymbolToFrame(const pkt::Header& h, const uint8_t* payload,
                                         ThreadQueue<ReceivedFrame>& out) {
    if (h.frameLen == 0 || h.frameSymbol >= 60000) return false;
    const int expected = (static_cast<int>(h.frameLen) + pkt::kSymbolSize - 1) / pkt::kSymbolSize;
    if (h.frameSymbol >= static_cast<uint16_t>(expected)) {
        if (debugEnabled())
            fprintf(stderr, "[rx] reject frame=%u sym=%u expected=%d\n", h.frameId, h.frameSymbol, expected);
        return false;
    }
    if (debugEnabled() && h.frameId == 0)
        fprintf(stderr, "[rx] sym frame=0 idx=%u block=%u/%u\n", h.frameSymbol, h.blockId, h.blockIdx);

    auto it = frames_.find(h.frameId);
    if (it == frames_.end()) {
        FrameState f;
        f.frameId = h.frameId;
        f.frameLen = h.frameLen;
        f.tsMs = h.timestampMs;
        f.keyframe = pkt::isKeyframe(h);
        f.codec = h.codec;
        f.firstMs = clock_.elapsed();
        f.have.assign(expected, false);
        f.sym.resize(expected);
        it = frames_.emplace(h.frameId, std::move(f)).first;
        if (h.frameId > newestAssembledFrameId_) newestAssembledFrameId_ = h.frameId;
    }
    FrameState& f = it->second;
    if (f.have[h.frameSymbol]) return false; // duplicate

    f.have[h.frameSymbol] = true;
    f.sym[h.frameSymbol].assign(payload, payload + pkt::kSymbolSize);
    if (pkt::isKeyframe(h)) f.keyframe = true;

    // completion test
    for (bool b : f.have) {
        if (!b) return true;
    }
    deliverFrame(f, out);
    return true;
}

// ---------------------------------------------------------------- parity path

void MulticastReceiver::handleParity(const pkt::Header& h, const uint8_t* payload,
                                     ThreadQueue<ReceivedFrame>& out) {
    if (h.r == 0) return;
    auto bit = blocks_.find(h.blockId);
    if (bit == blocks_.end()) return; // no data seen for this block yet
    BlockState& blk = bit->second;
    if (blk.finalized || blk.r == 0) return;
    if (h.blockIdx >= blk.r) return;
    if (!blk.haveParity[h.blockIdx]) {
        blk.haveParity[h.blockIdx] = true;
        blk.parity[h.blockIdx].assign(payload, payload + pkt::kSymbolSize);
    }
    finalizeBlock(blk, out);
}

// Deliver a block when it is fully present, or recover erased symbols via parity.
void MulticastReceiver::finalizeBlock(BlockState& b, ThreadQueue<ReceivedFrame>& out) {
    if (b.finalized) return;
    const int missing = b.k - b.haveDataCount();

    if (missing == 0) {
        for (int d = 0; d < b.k; ++d)
            if (b.haveData[d])
                insertSymbol(b.frameId, b.frameSymPos[d], b.data[d].data(), out);
        b.finalized = true;
        blocks_.erase(b.id);
        return;
    }

    if (b.haveParityCount() >= missing) {
        std::vector<std::vector<uint8_t>> outData;
        if (rsFor(b.k, b.r).recover(b.data, b.haveData, b.parity, b.haveParity, outData)) {
            for (int d = 0; d < b.k; ++d) {
                if (!b.haveData[d]) {
                    ++symbolsRecovered_;
                    insertSymbol(b.frameId, static_cast<uint16_t>(b.baseFrameSym + d),
                                 outData[d].data(), out);
                }
            }
        }
        b.finalized = true;
        blocks_.erase(b.id);
    }
}

// Insert a (possibly recovered) padded symbol into a frame; delivers when full.
void MulticastReceiver::insertSymbol(uint32_t frameId, uint16_t frameSymbol,
                                     const uint8_t* padded, ThreadQueue<ReceivedFrame>& out) {
    auto it = frames_.find(frameId);
    if (it == frames_.end()) return; // frame already delivered or dropped
    FrameState& f = it->second;
    const int expected = (static_cast<int>(f.frameLen) + pkt::kSymbolSize - 1) / pkt::kSymbolSize;
    if (frameSymbol >= static_cast<uint16_t>(expected)) return;
    if (f.have[frameSymbol]) return;

    f.have[frameSymbol] = true;
    f.sym[frameSymbol].assign(padded, padded + pkt::kSymbolSize);

    for (bool b : f.have) {
        if (!b) return;
    }
    deliverFrame(f, out);
}

// ---------------------------------------------------------------- delivery

void MulticastReceiver::deliverFrame(FrameState& f, ThreadQueue<ReceivedFrame>& out) {
    if (f.complete) return; // already delivered

    const bool deliver =
        (!synced_ && f.keyframe) ||               // sync from first keyframe
        (synced_ && f.frameId == lastDeliveredFrameId_ + 1) || // in order
        (synced_ && f.keyframe);                  // resync after a loss

    if (!deliver) {
        if (debugEnabled())
            fprintf(stderr, "[rx] hold frame=%u key=%d synced=%d last=%u have=%d/%d\n",
                    f.frameId, (int)f.keyframe, (int)synced_, lastDeliveredFrameId_,
                    (int)std::count(f.have.begin(), f.have.end(), true), (int)f.have.size());
        // Out-of-order (a previous frame is missing). Keep it briefly; it will
        // be dropped on the next keyframe / timeout.
        return;
    }

    if (f.keyframe) {
        // Discard any pending older frames - they can never decode cleanly now.
        for (auto it = frames_.begin(); it != frames_.end();) {
            if (it->second.frameId < f.frameId) {
                ++drops_;
                it = frames_.erase(it);
            } else {
                ++it;
            }
        }
        synced_ = true;
    }

    const int expected = (static_cast<int>(f.frameLen) + pkt::kSymbolSize - 1) / pkt::kSymbolSize;
    ReceivedFrame rf;
    rf.frameId = f.frameId;
    rf.timestampMs = f.tsMs;
    rf.keyframe = f.keyframe;
    rf.codec = f.codec;
    rf.au.reserve(static_cast<int>(f.frameLen));
    for (int i = 0; i < expected; ++i) {
        int take = pkt::kSymbolSize;
        if (i == expected - 1) take = static_cast<int>(f.frameLen) - i * pkt::kSymbolSize;
        rf.au.append(reinterpret_cast<const char*>(f.sym[i].data()), take);
    }
    f.complete = true; // mark so erase below is consistent even if push drops
    out.push(std::move(rf));
    lastDeliveredFrameId_ = f.frameId;
    ++framesDelivered_;
    frames_.erase(f.frameId);
}

// ---------------------------------------------------------------- sweep

void MulticastReceiver::sweep(ThreadQueue<ReceivedFrame>& out) {
    qint64 now = clock_.elapsed();

    // Hopeless blocks: give them one final reconstruction attempt, then drop
    // them no matter what (otherwise unrecoverable blocks accumulate forever).
    std::vector<uint16_t> timedOut;
    for (auto& kv : blocks_) {
        if (!kv.second.finalized && now - kv.second.firstMs > kBlockTimeoutMs)
            timedOut.push_back(kv.first);
    }
    for (uint16_t id : timedOut) {
        auto it = blocks_.find(id);
        if (it == blocks_.end()) continue;
        BlockState b = std::move(it->second);
        blocks_.erase(it);
        if (b.haveDataCount() == b.k) {
            finalizeBlock(b, out); // complete after all
        } else if (b.haveParityCount() >= b.k - b.haveDataCount()) {
            finalizeBlock(b, out); // last-chance recovery
        } else {
            lossEvent_.store(true); // unrecoverable block -> request keyframe
        }
    }

    // Drop incomplete or undeliverable frames after their lifetime.
    for (auto it = frames_.begin(); it != frames_.end();) {
        FrameState& f = it->second;
        if (now - f.firstMs > kFrameTimeoutMs) {
            if (debugEnabled())
                fprintf(stderr, "[rx] drop frame=%u key=%d have=%d/%d\n", f.frameId,
                        (int)f.keyframe, (int)std::count(f.have.begin(), f.have.end(), true),
                        (int)f.have.size());
            ++drops_;
            lossEvent_.store(true);
            it = frames_.erase(it);
        } else {
            ++it;
        }
    }
}
