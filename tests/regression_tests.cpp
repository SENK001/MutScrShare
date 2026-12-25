#include <QCoreApplication>
#include <QDateTime>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QThread>
#include <QTimer>

#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <vector>

#include "codec/AnnexB.h"
#include "core/ScreenClient.h"
#include "fec/ReedSolomon.h"
#include "net/MulticastReceiver.h"
#include "net/MulticastSender.h"
#include "net/ControlChannel.h"
#include "protocol/Packet.h"

static int failures = 0;

static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok) ++failures;
}

static QByteArray pattern(int size, unsigned seed = 0) {
    QByteArray b(size, '\0');
    for (int i = 0; i < size; ++i)
        b[i] = static_cast<char>((static_cast<unsigned>(i) * 37u + seed * 17u + 11u) & 0xFFu);
    return b;
}

static std::vector<QByteArray> build(MulticastSender& sender, const QByteArray& au,
                                     bool keyframe = false, uint32_t ts = 0) {
    std::vector<QByteArray> dgs;
    sender.buildFrameDatagrams(au, ts, keyframe, dgs);
    return dgs;
}

static void injectAll(MulticastReceiver& recv, const std::vector<QByteArray>& dgs,
                      ThreadQueue<ReceivedFrame>& q) {
    for (const auto& dg : dgs) recv.injectDatagram(dg, q);
}

static int countType(const std::vector<QByteArray>& dgs, uint8_t type) {
    int n = 0;
    for (const auto& dg : dgs) {
        if (dg.size() >= pkt::kHeaderSize && pkt::parseHeader(dg).type == type) ++n;
    }
    return n;
}

static void testFecTailAndReconfigure() {
    {
        MulticastSender sender;
        const QByteArray au = pattern(5 * pkt::kSymbolSize - 17, 1);
        auto dgs = build(sender, au, true, 1234);
        check(countType(dgs, pkt::kTypeData) == 5, "tail block has 5 DATA packets");
        check(countType(dgs, pkt::kTypeParity) == 4, "tail block now has 4 PARITY packets");

        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(8);
        for (const auto& dg : dgs) {
            const pkt::Header h = pkt::parseHeader(dg);
            if (h.type == pkt::kTypeData && h.blockIdx == 1) continue; // lose one symbol
            recv.injectDatagram(dg, q);
        }
        ReceivedFrame rf;
        check(q.pop(rf, 0) && rf.au == au, "FEC tail recovers a short delta frame byte-for-byte");
        check(recv.dataRecovered() == 1, "tail recovery counted exactly one symbol");
        QThread::msleep(600);
        recv.injectDatagram(QByteArray(), q); // trigger sweep
        check(!recv.takeLossEvent(),
              "late parity for an already completed block does not signal loss");
    }

    {
        MulticastSender sender;
        QString err;
        check(sender.init(QHostAddress(QStringLiteral("239.255.23.11")), 0, -1, &err),
              "sender init succeeds for FEC reconfiguration test");
        check(sender.setFec(16, 8), "setFec(16,8) after init succeeds");
        auto dgs = build(sender, pattern(16 * pkt::kSymbolSize, 2), true, 5678);
        int wrongHeader = 0;
        for (const auto& dg : dgs) {
            const pkt::Header h = pkt::parseHeader(dg);
            if (h.type == pkt::kTypeParity && (h.r != 8 || h.k != 16)) ++wrongHeader;
        }
        check(countType(dgs, pkt::kTypeParity) == 8,
              "FEC reconfigured after init emits the requested 8 parity packets");
        check(wrongHeader == 0, "reconfigured parity headers match k=16 r=8");
    }

    {
        MulticastSender sender;
        check(sender.setFec(16, 0), "r=0 unprotected FEC configuration is accepted");
        auto dgs = build(sender, pattern(3 * pkt::kSymbolSize + 9, 3), true, 0);
        check(countType(dgs, pkt::kTypeParity) == 0, "r=0 emits no parity packets");
        check(!sender.setFec(0, 4), "invalid k=0 FEC configuration is rejected");
        check(!sender.setFec(250, 10), "invalid k+r>255 FEC configuration is rejected");
    }
}

static void testOutOfOrderCompleteFrames() {
    MulticastSender sender;
    MulticastReceiver recv;
    recv.resetForTest();
    ThreadQueue<ReceivedFrame> q(16);

    std::vector<QByteArray> aus;
    std::vector<std::vector<QByteArray>> frames;
    for (int i = 0; i < 4; ++i) {
        aus.push_back(pattern(500 + i * 7, 10 + i));
        frames.push_back(build(sender, aus.back(), i == 0, i));
    }
    // Frame 2 completes before frame 1; it must be delivered once frame 1 fills the gap.
    injectAll(recv, frames[0], q);
    injectAll(recv, frames[2], q);
    injectAll(recv, frames[1], q);
    injectAll(recv, frames[3], q);

    std::vector<ReceivedFrame> got;
    ReceivedFrame rf;
    while (q.pop(rf, 0)) got.push_back(rf);
    check(got.size() == 4, "out-of-order gap fill drains all complete frames");
    bool orderAndBytes = got.size() == 4;
    for (size_t i = 0; orderAndBytes && i < got.size(); ++i)
        orderAndBytes = got[i].frameId == static_cast<uint32_t>(i) && got[i].au == aus[i];
    check(orderAndBytes, "delivered out-of-order frames are in order with intact bytes");
}

static void testRestartResync() {
    MulticastReceiver recv;
    recv.resetForTest();
    ThreadQueue<ReceivedFrame> q(16);

    MulticastSender first;
    for (int i = 0; i < 3; ++i)
        injectAll(recv, build(first, pattern(300 + i, 20 + i), i == 0, i), q);
    int firstCount = 0;
    ReceivedFrame rf;
    while (q.pop(rf, 0)) ++firstCount;
    check(firstCount == 3 && recv.framesDelivered() == 3, "first sender stream delivers 3 frames");

    MulticastSender restarted;
    const QByteArray key = pattern(777, 77);
    const QByteArray delta = pattern(555, 78);
    injectAll(recv, build(restarted, key, true, 0), q);
    injectAll(recv, build(restarted, delta, false, 1), q);
    std::vector<ReceivedFrame> got;
    while (q.pop(rf, 0)) got.push_back(rf);
    check(got.size() == 2 && got[0].keyframe && got[0].au == key && got[1].au == delta,
          "restarted sender with frameId 0 resynchronises immediately");
    check(recv.framesDelivered() == 5, "restart does not lose or duplicate receiver stats");
}

static void testHeaderValidationAndParity() {
    {
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(8);
        QByteArray dg(pkt::kHeaderSize + pkt::kSymbolSize, '\0');
        pkt::Header h;
        h.type = pkt::kTypeData;
        h.flags = pkt::kFlagKeyframe;
        h.frameId = 1;
        h.frameLen = 0x80000000u;
        h.k = 16;
        h.r = 4;
        h.blockIdx = 0;
        h.frameSymbol = 0;
        pkt::writeHeader(dg, h);
        recv.injectDatagram(dg, q);
        ReceivedFrame rf;
        check(!q.pop(rf, 0) && recv.framesDelivered() == 0,
              "huge frameLen packet is rejected without allocating/delivering");
    }

    const QByteArray au = pattern(16 * pkt::kSymbolSize, 30);
    MulticastSender sender;
    auto dgs = build(sender, au, true, 99);
    std::vector<QByteArray> data, parity;
    for (const auto& dg : dgs) {
        const pkt::Header h = pkt::parseHeader(dg);
        if (h.type == pkt::kTypeData) data.push_back(dg);
        if (h.type == pkt::kTypeParity) parity.push_back(dg);
    }
    check(data.size() == 16 && parity.size() == 4, "full block test has 16 DATA + 4 PARITY");

    {
        // Parity arrives before any DATA packet of its block.
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(8);
        for (const auto& dg : parity) recv.injectDatagram(dg, q);
        for (size_t i = 4; i < data.size(); ++i) recv.injectDatagram(data[i], q);
        ReceivedFrame rf;
        check(q.pop(rf, 0) && rf.au == au,
              "parity-first block recovers four lost DATA packets byte-for-byte");
        check(recv.dataRecovered() == 4, "parity-first recovery counted four symbols");
    }

    {
        // Forged parity headers with a different r/blockIdx must be ignored.
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(8);
        for (size_t i = 4; i < data.size(); ++i) recv.injectDatagram(data[i], q);

        QByteArray forged = parity[0];
        pkt::Header fh = pkt::parseHeader(forged);
        fh.r = 8;
        fh.blockIdx = 0;
        pkt::writeHeader(forged, fh);
        for (int i = pkt::kHeaderSize; i < forged.size(); ++i) forged[i] = 0;
        recv.injectDatagram(forged, q);

        QByteArray oob = parity[0];
        pkt::Header oh = pkt::parseHeader(oob);
        oh.r = 8;
        oh.blockIdx = 7; // old code indexed blk.haveParity[7] with only 4 entries
        pkt::writeHeader(oob, oh);
        recv.injectDatagram(oob, q);

        for (const auto& dg : parity) recv.injectDatagram(dg, q);
        ReceivedFrame rf;
        check(q.pop(rf, 0) && rf.au == au,
              "mismatched parity headers cannot poison or overrun a block");
    }
}

static void testAnnexBHelpers() {
    {
        QByteArray payload = pattern(288, 40);
        QByteArray avcc;
        avcc.append(char(0x00)).append(char(0x00)).append(char(0x01)).append(char(0x20));
        avcc.append(payload);
        const QByteArray out = toAnnexB(reinterpret_cast<const uint8_t*>(avcc.constData()),
                                         avcc.size());
        check(out.size() == 4 + payload.size() && out.startsWith(QByteArray::fromHex("00000001")) &&
                  out.mid(4) == payload,
              "AVCC with first NAL length 288 is not misdetected as Annex-B");
    }
    {
        const QByteArray three = QByteArray::fromHex("00000167010203");
        const QByteArray four = QByteArray::fromHex("00000001680102");
        check(toAnnexB(reinterpret_cast<const uint8_t*>(three.constData()), three.size()) == three,
              "3-byte Annex-B passthrough");
        check(toAnnexB(reinterpret_cast<const uint8_t*>(four.constData()), four.size()) == four,
              "4-byte Annex-B passthrough");
    }
    {
        // SPS + PPS at the very end of the AU: the old scanner dropped 3 bytes.
        const QByteArray au = QByteArray::fromHex("000000016742001e") +
                              QByteArray::fromHex("0000000168ce3c80");
        const QByteArray params = extractParameterSets(au, false);
        check(params == au, "last parameter-set NAL is extracted in full");
        const QByteArray mixed = QByteArray::fromHex("0000016742001e") +
                                 QByteArray::fromHex("00000168ce3c80") +
                                 QByteArray::fromHex("000001658884");
        const QByteArray expected = QByteArray::fromHex("0000016742001e") +
                                    QByteArray::fromHex("00000168ce3c80");
        check(extractParameterSets(mixed, false) == expected,
              "3-byte mixed Annex-B extracts only SPS/PPS without slice data");
    }
}

static void testClientFailureLifecycle() {
    ScreenClient client;
    ClientSettings cs;
    cs.group = QHostAddress(QStringLiteral("127.0.0.1")); // not a multicast group
    cs.port = 0;
    cs.hardwareDecode = false;
    QString err;
    const bool started = client.start(cs, &err);
    check(!started && !err.isEmpty() && !client.running(),
          "invalid multicast group is rejected synchronously without worker leak");
    client.stop();
}

static void testQueueCloseWakesAndClearReopens() {
    ThreadQueue<int> q(1);
    check(q.push(1), "queue accepts first item");
    bool pushed = true;
    std::thread waiter([&] { pushed = q.push(2); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.close();
    waiter.join();
    check(!pushed, "close() wakes a blocked push and makes it fail");
    q.clear();
    check(q.push(3), "clear() reopens a closed queue for reuse");
    int v = 0;
    check(q.pop(v, 0) && v == 3, "reopened queue preserves FIFO value");
}

static void testControlClockSync() {
    ControlServer server;
    QString err;
    check(server.init(0, &err) && server.port() != 0,
          "control server binds an ephemeral port");
    ControlClient client;
    const uint32_t t0 = static_cast<uint32_t>(QDateTime::currentMSecsSinceEpoch());
    check(client.sendClockSync(QHostAddress::LocalHost, server.port(), t0),
          "clock sync request sent");
    uint32_t rt0 = 0, t1 = 0, t2 = 0;
    bool got = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 1500 && !got) {
        server.poll();
        got = client.pollClockSync(rt0, t1, t2);
        if (!got) QThread::msleep(5);
    }
    check(got && rt0 == t0, "clock sync reply echoes t0");
    if (got) {
        const qint64 d1 = static_cast<int32_t>(t1 - rt0);
        const qint64 d2 = static_cast<int32_t>(t2 - t1);
        check(d1 >= 0 && d1 < 1500, "server receive timestamp is plausible");
        check(d2 >= 0 && d2 < 1500, "server send timestamp is plausible");
    }
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    testFecTailAndReconfigure();
    testOutOfOrderCompleteFrames();
    testRestartResync();
    testHeaderValidationAndParity();
    testAnnexBHelpers();
    testClientFailureLifecycle();
    testQueueCloseWakesAndClearReopens();
    testControlClockSync();
    std::printf(failures == 0 ? "\nREGRESSION TESTS PASSED\n"
                              : "\n%d REGRESSION TEST(S) FAILED\n",
                failures);
    return failures == 0 ? 0 : 1;
}
