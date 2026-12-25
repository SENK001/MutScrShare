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

bool frameSymbolCount(uint32_t frameLen, int& expected) {
    if (frameLen == 0 || frameLen > pkt::kMaxFrameBytes) return false;
    const uint64_t n =
        (static_cast<uint64_t>(frameLen) + pkt::kSymbolSize - 1) / pkt::kSymbolSize;
    if (n == 0 || n > pkt::kMaxFrameSymbols) return false;
    expected = static_cast<int>(n);
    return true;
}

bool validBlockShape(const pkt::Header& h) {
    return h.k > 0 && static_cast<int>(h.k) + static_cast<int>(h.r) <= 255;
}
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
    if (group.protocol() != QAbstractSocket::IPv4Protocol || !group.isMulticast()) {
        if (err) *err = "invalid IPv4 multicast group";
        return false;
    }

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
    completedBlockOrder_.clear();
    completedBlocks_.clear();
    synced_ = false;
    lastDeliveredFrameId_ = 0;
    lastDeliveredMs_ = 0;
    newestAssembledFrameId_ = 0;
    sessionId_ = 0;
    lossEvent_.store(false);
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
    completedBlockOrder_.clear();
    completedBlocks_.clear();
    synced_ = false;
    lastDeliveredFrameId_ = 0;
    lastDeliveredMs_ = 0;
    newestAssembledFrameId_ = 0;
    sessionId_ = 0;
    lossEvent_.store(false);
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
    if (!validBlockShape(h) || h.frameLen == 0 || h.frameLen > pkt::kMaxFrameBytes) return;
    if (h.type == pkt::kTypeData) {
        if (h.blockIdx >= h.k) return;
    } else if (h.type == pkt::kTypeParity) {
        if (h.r == 0 || h.blockIdx >= h.r) return;
    } else {
        return;
    }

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

void MulticastReceiver::resetAssemblyState() {
    blocks_.clear();
    frames_.clear();
    evictedFrameIds_.clear();
    completedBlockOrder_.clear();
    completedBlocks_.clear();
    synced_ = false;
    lastDeliveredFrameId_ = 0;
    newestAssembledFrameId_ = 0;
    lossEvent_.store(false);
}

void MulticastReceiver::rememberCompletedBlock(uint16_t id) {
    if (!completedBlocks_.insert(id).second) return;
    completedBlockOrder_.push_back(id);
    constexpr size_t kCompletedHistory = 4096;
    while (completedBlockOrder_.size() > kCompletedHistory) {
        completedBlocks_.erase(completedBlockOrder_.front());
        completedBlockOrder_.pop_front();
    }
}

bool MulticastReceiver::resetForNewStreamIfNeeded(const pkt::Header& h) {
    const uint32_t sid = pkt::streamSession(h);
    if (sid != 0) {
        if (sessionId_ != 0 && sid != sessionId_) {
            resetAssemblyState();
            sessionId_ = sid;
            return true;
        }
        if (sessionId_ == 0) sessionId_ = sid;
        // Same session: reject old/duplicate frames.
        return !(synced_ &&
                 static_cast<int64_t>(h.frameId) <= static_cast<int64_t>(lastDeliveredFrameId_));
    }

    // Legacy stream without a session id: fall back to a keyframe after a gap.
    if (!synced_ ||
        static_cast<int64_t>(h.frameId) > static_cast<int64_t>(lastDeliveredFrameId_))
        return true;
    if (!pkt::isKeyframe(h)) return false;
    const qint64 gapMs = clock_.elapsed() - lastDeliveredMs_;
    if (gapMs < 500) return false;
    resetAssemblyState();
    return true;
}

MulticastReceiver::FrameState* MulticastReceiver::frameFor(const pkt::Header& h) {
    int expected = 0;
    if (!frameSymbolCount(h.frameLen, expected)) return nullptr;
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
    } else {
        FrameState& f = it->second;
        if (f.frameLen != h.frameLen) return nullptr;
        if (pkt::isKeyframe(h)) f.keyframe = true;
    }
    return &it->second;
}

void MulticastReceiver::handleData(const pkt::Header& h, const uint8_t* payload,
                                   ThreadQueue<ReceivedFrame>& out) {
    // Resync on a new sender session; ignore old/duplicate frames otherwise.
    if (!resetForNewStreamIfNeeded(h)) return;

    if (h.frameSymbol < h.blockIdx) return;
    const uint32_t base = static_cast<uint32_t>(h.frameSymbol) - h.blockIdx;
    if (base + h.k > pkt::kMaxFrameSymbols) return;
    int expected = 0;
    if (!frameSymbolCount(h.frameLen, expected) || h.frameSymbol >= expected) return;

    // Validate the block identity before touching receiver state. A stale or
    // forged packet with the same blockId must not mix symbols into a block.
    auto bit = blocks_.find(h.blockId);
    if (bit == blocks_.end() && completedBlocks_.count(h.blockId))
        return; // late/duplicate DATA for a block already finalized or timed out
    if (bit != blocks_.end()) {
        const BlockState& cb = bit->second;
        if (cb.finalized || cb.frameId != h.frameId || cb.k != h.k || cb.r != h.r ||
            cb.baseFrameSym != static_cast<uint16_t>(base) ||
            static_cast<uint32_t>(cb.baseFrameSym) + h.blockIdx != h.frameSymbol)
            return;
    }

    // Create the frame entry and accept the symbol (rejects duplicates).
    if (!addSymbolToFrame(h, payload, out)) return;

    // Record into the FEC block bookkeeping.
    if (bit == blocks_.end()) {
        BlockState nb;
        nb.id = h.blockId;
        nb.frameId = h.frameId;
        nb.baseFrameSym = static_cast<uint16_t>(base);
        nb.k = h.k;
        nb.r = h.r;
        nb.firstMs = clock_.elapsed();
        nb.haveData.assign(h.k, false);
        nb.data.resize(h.k);
        nb.haveParity.assign(h.r, false);
        nb.parity.resize(h.r);
        nb.frameSymPos.resize(h.k);
        bit = blocks_.emplace(h.blockId, std::move(nb)).first;
    }
    BlockState& blk = bit->second;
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
    int expected = 0;
    if (!frameSymbolCount(h.frameLen, expected)) return false;
    if (h.frameSymbol >= expected) {
        if (debugEnabled())
            fprintf(stderr, "[rx] reject frame=%u sym=%u expected=%d\n", h.frameId, h.frameSymbol, expected);
        return false;
    }
    if (debugEnabled() && h.frameId == 0)
        fprintf(stderr, "[rx] sym frame=0 idx=%u block=%u/%u\n", h.frameSymbol, h.blockId, h.blockIdx);

    FrameState* fp = frameFor(h);
    if (!fp) return false;
    FrameState& f = *fp;
    if (f.have[h.frameSymbol]) return false; // duplicate

    f.have[h.frameSymbol] = true;
    f.sym[h.frameSymbol].assign(payload, payload + pkt::kSymbolSize);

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
    if (!resetForNewStreamIfNeeded(h)) return;
    int expected = 0;
    if (!frameSymbolCount(h.frameLen, expected) || h.frameSymbol >= expected) return;
    if (static_cast<uint32_t>(h.frameSymbol) + h.k > pkt::kMaxFrameSymbols) return;

    auto bit = blocks_.find(h.blockId);
    if (bit == blocks_.end() && completedBlocks_.count(h.blockId))
        return; // late PARITY for a block that was already finalized or timed out
    if (bit != blocks_.end()) {
        const BlockState& cb = bit->second;
        if (cb.finalized || cb.frameId != h.frameId || cb.k != h.k || cb.r != h.r ||
            cb.baseFrameSym != h.frameSymbol)
            return;
    }
    // Parity may arrive before any DATA packet for the block. Remember the
    // frame/block metadata now so the later DATA packets can still recover.
    if (!frameFor(h)) return;
    if (bit == blocks_.end()) {
        BlockState nb;
        nb.id = h.blockId;
        nb.frameId = h.frameId;
        nb.baseFrameSym = h.frameSymbol;
        nb.k = h.k;
        nb.r = h.r;
        nb.firstMs = clock_.elapsed();
        nb.haveData.assign(h.k, false);
        nb.data.resize(h.k);
        nb.haveParity.assign(h.r, false);
        nb.parity.resize(h.r);
        nb.frameSymPos.resize(h.k);
        bit = blocks_.emplace(h.blockId, std::move(nb)).first;
    }
    BlockState& blk = bit->second;
    // Always validate against the stored block shape, never the wire header.
    if (h.blockIdx >= blk.r || h.blockIdx >= blk.haveParity.size()) return;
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
        rememberCompletedBlock(b.id);
        blocks_.erase(b.id);
        return;
    }

    if (b.haveParityCount() >= missing) {
        std::vector<std::vector<uint8_t>> outData;
        const bool recovered =
            rsFor(b.k, b.r).recover(b.data, b.haveData, b.parity, b.haveParity, outData);
        const uint32_t base = b.baseFrameSym;
        if (recovered && base + b.k <= pkt::kMaxFrameSymbols) {
            for (int d = 0; d < b.k; ++d) {
                if (!b.haveData[d]) {
                    ++symbolsRecovered_;
                    insertSymbol(b.frameId, static_cast<uint16_t>(base + d),
                                 outData[d].data(), out);
                }
            }
        } else {
            lossEvent_.store(true);
        }
        b.finalized = true;
        rememberCompletedBlock(b.id);
        blocks_.erase(b.id);
    }
}

// Insert a (possibly recovered) padded symbol into a frame; delivers when full.
void MulticastReceiver::insertSymbol(uint32_t frameId, uint16_t frameSymbol,
                                     const uint8_t* padded, ThreadQueue<ReceivedFrame>& out) {
    auto it = frames_.find(frameId);
    if (it == frames_.end()) return; // frame already delivered or dropped
    FrameState& f = it->second;
    int expected = 0;
    if (!frameSymbolCount(f.frameLen, expected)) return;
    if (frameSymbol >= expected) return;
    if (f.have[frameSymbol]) return;

    f.have[frameSymbol] = true;
    f.sym[frameSymbol].assign(padded, padded + pkt::kSymbolSize);

    for (bool b : f.have) {
        if (!b) return;
    }
    deliverFrame(f, out);
}

// ---------------------------------------------------------------- delivery

void MulticastReceiver::deliverEligible(FrameState& f, ThreadQueue<ReceivedFrame>& out) {
    const uint32_t id = f.frameId;
    const bool firstSync = !synced_;
    if (f.keyframe) {
        // Discard any pending older frames - they can never decode cleanly now.
        for (auto it = frames_.begin(); it != frames_.end();) {
            if (it->second.frameId < id) {
                // Pre-sync fragments on a mid-stream join are not user-visible
                // frame loss; do not make a clean first keyframe show drops.
                if (!firstSync) ++drops_;
                it = frames_.erase(it);
            } else {
                ++it;
            }
        }
        synced_ = true;
    }

    int expected = 0;
    if (!frameSymbolCount(f.frameLen, expected)) {
        frames_.erase(id);
        return;
    }
    ReceivedFrame rf;
    rf.frameId = id;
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
    lastDeliveredFrameId_ = id;
    lastDeliveredMs_ = clock_.elapsed();
    ++framesDelivered_;
    frames_.erase(id);
}

void MulticastReceiver::deliverFrame(FrameState& f, ThreadQueue<ReceivedFrame>& out) {
    if (f.complete) return; // already delivered
    if (debugEnabled())
        fprintf(stderr, "[rx] try frame=%u key=%d synced=%d last=%u have=%d/%d\n",
                f.frameId, (int)f.keyframe, (int)synced_, lastDeliveredFrameId_,
                (int)std::count(f.have.begin(), f.have.end(), true), (int)f.have.size());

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

    deliverEligible(f, out);

    // A later frame may already be complete (received out of order) while it
    // was waiting for the gap to be filled. Deliver the contiguous run now.
    while (synced_) {
        auto it = frames_.find(lastDeliveredFrameId_ + 1);
        if (it == frames_.end()) break;
        FrameState& next = it->second;
        bool complete = true;
        for (bool have : next.have) {
            if (!have) {
                complete = false;
                break;
            }
        }
        if (!complete) break;
        deliverEligible(next, out);
    }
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
        rememberCompletedBlock(id);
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
