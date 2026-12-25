#include "net/MulticastSender.h"

#include "common/FpsLog.h"

#include <QAbstractSocket>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QThread>
#include <QUdpSocket>
#include <QVariant>

#include <cstring>
#include <chrono>
#include <vector>

MulticastSender::MulticastSender() {
    sessionId_ = QRandomGenerator::global()->generate() & 0xFFFFFFu;
    if (sessionId_ == 0) sessionId_ = 1;
}
MulticastSender::~MulticastSender() { close(); }

bool MulticastSender::setFec(int kData, int rParity) {
    ReedSolomon next;
    if (!next.init(kData, rParity)) return false;
    fecK_ = kData;
    fecR_ = rParity;
    rs_ = std::move(next);
    rsReady_ = true;
    return true;
}

bool MulticastSender::init(const QHostAddress& group, quint16 port, int interfaceIndex,
                           QString* err) {
    close();
    rsReady_ = false;
    if (group.protocol() != QAbstractSocket::IPv4Protocol || !group.isMulticast()) {
        if (err) *err = "invalid IPv4 multicast group";
        return false;
    }
    if (!rs_.init(fecK_, fecR_)) {
        if (err) *err = "invalid FEC parameters";
        return false;
    }
    rsReady_ = true;

    sock_ = new QUdpSocket();
    // Bind first: socket options and setMulticastInterface() are silently
    // ignored on an unbound socket, which would make the chosen outgoing NIC
    // have no effect at all.
    if (!sock_->bind(QHostAddress::AnyIPv4, 0)) {
        if (err) *err = "bind failed: " + sock_->errorString();
        delete sock_;
        sock_ = nullptr;
        return false;
    }
    sock_->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 8 * 1024 * 1024);
    sock_->setSocketOption(QAbstractSocket::MulticastTtlOption, QVariant(64));
    sock_->setSocketOption(QAbstractSocket::MulticastLoopbackOption, QVariant(true));
    if (interfaceIndex >= 0) {
        QNetworkInterface iface = QNetworkInterface::interfaceFromIndex(interfaceIndex);
        if (iface.isValid()) {
            sock_->setMulticastInterface(iface);
            fpslog::record("mcif", sock_->multicastInterface().index());
        }
    }
    group_ = group;
    port_  = port;
    dataSeq_ = 0;
    blockId_ = 0;
    frameId_ = 0;
    return true;
}

void MulticastSender::close() {
    if (sock_) { delete sock_; sock_ = nullptr; }
}

static QByteArray makeDatagram(const pkt::Header& h, const uint8_t* payload) {
    QByteArray dg(pkt::kHeaderSize + pkt::kSymbolSize, Qt::Uninitialized);
    pkt::writeHeader(dg, h);
    if (payload) std::memcpy(dg.data() + pkt::kHeaderSize, payload, pkt::kSymbolSize);
    return dg;
}

int MulticastSender::buildFrameDatagrams(const QByteArray& annexB, uint32_t timestampMs,
                                         bool keyframe, std::vector<QByteArray>& out) {
    out.clear();
    if (!rsReady_) {
        if (!rs_.init(fecK_, fecR_)) return 0;
        rsReady_ = true;
    }
    const int total = annexB.size();
    if (total <= 0 || total > static_cast<int>(pkt::kMaxFrameBytes)) return 0;

    const uint32_t frameId = frameId_++;
    const uint32_t frameLen = static_cast<uint32_t>(total);
    const uint8_t keyFlag = keyframe ? pkt::kFlagKeyframe : 0;

    const int numSymbols = (total + pkt::kSymbolSize - 1) / pkt::kSymbolSize;

    int sent = 0;
    int fullBlocks = numSymbols / fecK_;
    int used = 0;

    auto flushBlock = [&](const std::vector<std::vector<uint8_t>>& dataSym,
                          const std::vector<uint16_t>& lens,
                          const std::vector<uint8_t>& idxInBlock,
                          const std::vector<uint16_t>& frameSymPos,
                          uint8_t k, uint8_t r) {
        std::vector<std::vector<uint8_t>> parity;
        if (r > 0) {
            ReedSolomon blockRs;
            ReedSolomon* coder = &rs_;
            if (static_cast<int>(dataSym.size()) != fecK_ ||
                static_cast<int>(r) != fecR_) {
                if (!blockRs.init(static_cast<int>(dataSym.size()), static_cast<int>(r)))
                    return;
                coder = &blockRs;
            }
            coder->encode(dataSym, parity);
        }
        for (size_t d = 0; d < dataSym.size(); ++d) {
            pkt::Header h;
            h.type = pkt::kTypeData;
            h.flags = keyFlag;
            h.codec = codec_;
            pkt::setStreamSession(h, sessionId_);
            h.frameId = frameId;
            h.timestampMs = timestampMs;
            h.seq = dataSeq_++;
            h.blockId = blockId_;
            h.frameSymbol = frameSymPos[d];
            h.k = k;
            h.r = r;
            h.blockIdx = static_cast<uint8_t>(idxInBlock[d]);
            h.frameLen = frameLen;
            h.dataLen = lens[d];
            out.push_back(makeDatagram(h, dataSym[d].data()));
            ++sent;
        }
        if (r > 0) {
            for (size_t p = 0; p < parity.size(); ++p) {
                pkt::Header h;
                h.type = pkt::kTypeParity;
                h.flags = keyFlag;
                h.codec = codec_;
                pkt::setStreamSession(h, sessionId_);
                h.frameId = frameId;
                h.timestampMs = timestampMs;
                h.blockId = blockId_;
                // Lets the receiver recognise a block even when parity arrives
                // before any DATA packet for that block.
                h.frameSymbol = frameSymPos.empty() ? 0 : frameSymPos[0];
                h.k = k;
                h.r = r;
                h.blockIdx = static_cast<uint8_t>(p);
                h.frameLen = frameLen;
                h.dataLen = static_cast<uint16_t>(parity[p].size());
                out.push_back(makeDatagram(h, parity[p].data()));
                ++sent;
            }
        }
        ++blockId_;
    };

    int fi = 0;
    for (int b = 0; b < fullBlocks; ++b) {
        std::vector<std::vector<uint8_t>> ds(fecK_, std::vector<uint8_t>(pkt::kSymbolSize, 0));
        std::vector<uint16_t> lens(fecK_, 0);
        std::vector<uint8_t> idxb(fecK_);
        std::vector<uint16_t> fpos(fecK_);
        for (int d = 0; d < fecK_; ++d, ++fi) {
            int off = fi * pkt::kSymbolSize;
            int rem = total - off;
            int take = rem > pkt::kSymbolSize ? pkt::kSymbolSize : rem;
            std::memcpy(ds[d].data(), annexB.constData() + off, static_cast<size_t>(take));
            lens[d] = static_cast<uint16_t>(take);
            idxb[d] = static_cast<uint8_t>(d);
            fpos[d] = static_cast<uint16_t>(fi);
        }
        flushBlock(ds, lens, idxb, fpos, static_cast<uint8_t>(fecK_), static_cast<uint8_t>(fecR_));
        used += fecK_;
    }

    int remain = numSymbols - used;
    if (remain > 0) {
        std::vector<std::vector<uint8_t>> ds(remain, std::vector<uint8_t>(pkt::kSymbolSize, 0));
        std::vector<uint16_t> lens(remain, 0);
        std::vector<uint8_t> idxb(remain);
        std::vector<uint16_t> fpos(remain);
        for (int d = 0; d < remain; ++d, ++fi) {
            int off = fi * pkt::kSymbolSize;
            int rem2 = total - off;
            int take = rem2 > pkt::kSymbolSize ? pkt::kSymbolSize : rem2;
            std::memcpy(ds[d].data(), annexB.constData() + off, static_cast<size_t>(take));
            lens[d] = static_cast<uint16_t>(take);
            idxb[d] = static_cast<uint8_t>(d);
            fpos[d] = static_cast<uint16_t>(fi);
        }
        // Protect the tail block too. Small delta frames are often just one
        // partial block; leaving r=0 made FEC useless for them.
        flushBlock(ds, lens, idxb, fpos, static_cast<uint8_t>(remain),
                   static_cast<uint8_t>(fecR_));
    }
    return sent;
}

int MulticastSender::sendFrame(const QByteArray& annexB, uint32_t timestampMs, bool keyframe) {
    if (!sock_) return 0;
    std::vector<QByteArray> dgs;
    int n = buildFrameDatagrams(annexB, timestampMs, keyframe, dgs);
    // Only pace large keyframes (their burst can overflow lossy links). Small
    // delta frames are sent as fast as possible so the capture/encode loop is
    // not throttled below the target frame rate. Cap the total keyframe send
    // time so a big keyframe does not stall the pipeline for hundreds of ms.
    int paceUs = 0;
    if (keyframe && pacingUs_ > 0) {
        constexpr int kMaxKeyframeSendUs = 200'000; // safety cap (200 ms)
        const int n = static_cast<int>(dgs.size());
        paceUs = (n > 0) ? qMin(pacingUs_, kMaxKeyframeSendUs / n) : pacingUs_;
    }
    for (const auto& dg : dgs) {
        qint64 w = sock_->writeDatagram(dg, group_, port_);
        if (w <= 0) {
            // send buffer full / transient failure: wait for it to drain
            int tries = 0;
            while (w <= 0 && tries++ < 20000) {
                if (tries % 200 == 0) QThread::msleep(1);
                else QThread::yieldCurrentThread();
                w = sock_->writeDatagram(dg, group_, port_);
            }
        }
        if (w > 0) {
            ++datagrams_;
            bytes_ += w;
            if (paceUs > 0) {
                // spin-wait: sleep_for has ~15ms granularity on Windows which is
                // far too coarse for per-datagram pacing.
                auto deadline = std::chrono::steady_clock::now() +
                                std::chrono::microseconds(paceUs);
                while (std::chrono::steady_clock::now() < deadline)
                    ; // spin
            }
        } else {
            ++sendErrors_;
        }
    }
    return n;
}
