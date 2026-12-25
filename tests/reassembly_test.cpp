#include <QCoreApplication>
#include <QImage>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "codec/VideoDecoder.h"
#include "codec/VideoEncoder.h"
#include "net/MulticastReceiver.h"
#include "net/MulticastSender.h"
#include "protocol/Packet.h"

static int failures = 0;

static void report(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

static QByteArray makePattern(int w, int h, int phase) {
    QByteArray bgra(w * 4 * h, 0);
    for (int y = 0; y < h; ++y) {
        uint8_t* row = reinterpret_cast<uint8_t*>(bgra.data()) + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 4 + 0] = static_cast<uint8_t>((x + phase) & 0xFF);
            row[x * 4 + 1] = static_cast<uint8_t>((y * 3 + phase) & 0xFF);
            row[x * 4 + 2] = static_cast<uint8_t>((x + y + phase) & 0xFF);
            row[x * 4 + 3] = 0xFF;
        }
    }
    return bgra;
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    Q_UNUSED(app);

    int w = argc > 1 ? std::atoi(argv[1]) : 1280;
    int h = argc > 2 ? std::atoi(argv[2]) : 720;
    if (w <= 0 || h <= 0) { w = 1280; h = 720; }
    int lossPct = argc > 3 ? std::atoi(argv[3]) : 30;
    if (lossPct < 0) lossPct = 0;
    if (lossPct > 90) lossPct = 90;

    VideoEncoder enc;
    EncoderOptions opt;
    opt.width = w;
    opt.height = h;
    opt.fps = 30;
    opt.bitrate = 4'000'000;
    const QByteArray encEnv = qgetenv("AUTOTEST_ENC");
    if (encEnv == "x264") opt.kind = EncoderKind::X264;
    else if (encEnv == "svtav1") opt.kind = EncoderKind::SvtAv1;
    else if (encEnv == "amf") opt.kind = EncoderKind::Amf;
    QString err;
    if (!enc.open(opt, &err)) {
        report("encoder open failed: %s\n", qPrintable(err));
        return 1;
    }
    const AVCodecID vcodec = enc.codecId();
    report("encoder: %s\n", qPrintable(enc.backendName()));

    // encode a keyframe + several delta frames
    std::vector<QByteArray> aus;
    std::vector<bool> isKey;
    for (int i = 0; i < 30; ++i) {
        QByteArray bgra = makePattern(w, h, i * 9);
        EncodedFrame ef;
        if (!enc.encodeFrame(reinterpret_cast<const uint8_t*>(bgra.constData()), w * 4, ef)) break;
        if (!ef.data.isEmpty()) { aus.push_back(ef.data); isKey.push_back(ef.keyframe); }
    }
    enc.close();
    report("encoded %d frames\n", (int)aus.size());
    if (aus.empty()) { report("no encoded frames\n"); return 1; }

    // Reuse one encoder-produced keyframe AU as the "lossless" reference
    VideoDecoder dec;
    if (!dec.open(vcodec, &err, true)) { report("decoder open failed: %s\n", qPrintable(err)); return 1; }
    report("decoder: %s\n", qPrintable(dec.hwBackend()));

    // --- lossless injection ---
    {
        MulticastSender sender;
        sender.setFec(16, 4);
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(64);

        for (size_t i = 0; i < aus.size(); ++i) {
            std::vector<QByteArray> dgs;
            sender.buildFrameDatagrams(aus[i], static_cast<uint32_t>(i * 33), isKey[i], dgs);
            for (const auto& dg : dgs) recv.injectDatagram(dg, q);
        }

        int delivered = 0;
        ReceivedFrame rf;
        while (q.pop(rf, 0)) ++delivered;
        report("lossless: delivered=%d (of %d)\n", delivered, (int)aus.size());

        if (delivered != (int)aus.size()) {
            ++failures;
            report("FAIL: not all frames delivered losslessly\n");
        } else {
            // decode every delivered frame again (reset decoder)
            VideoDecoder dec2;
            dec2.open(vcodec, &err, true);
            int decoded = 0, errs = 0, noframes = 0;
            MulticastReceiver recv2;
            recv2.resetForTest();
            MulticastSender s2;
            s2.setFec(16, 4);
            ThreadQueue<ReceivedFrame> q2(64);
            for (size_t i = 0; i < aus.size(); ++i) {
                std::vector<QByteArray> dgs;
                s2.buildFrameDatagrams(aus[i], 0, isKey[i], dgs);
                for (const auto& dg : dgs) recv2.injectDatagram(dg, q2);
            }
            ReceivedFrame r2;
            while (q2.pop(r2, 0)) {
                auto r = dec2.decode(r2.au);
                if (r.decoded) ++decoded;
                else if (r.error) ++errs;
                else ++noframes;
            }
            report("lossless decode: decoded=%d errors=%d noframe=%d\n", decoded, errs, noframes);
            if (decoded == 0) { ++failures; report("FAIL: no frames decoded\n"); }
        }
    }

    // --- lossy injection: drop 3 data packets per block to exercise FEC ---
    {
        MulticastSender sender;
        sender.setFec(16, 4);
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(64);

        for (size_t i = 0; i < aus.size(); ++i) {
            std::vector<QByteArray> dgs;
            sender.buildFrameDatagrams(aus[i], static_cast<uint32_t>(i * 33), isKey[i], dgs);
            // Drop up to 2 DATA symbols in every block (including tail blocks),
            // always leaving at least one DATA packet so the block exists.
            for (const auto& dg : dgs) {
                const pkt::Header h = pkt::parseHeader(dg);
                if (h.type == pkt::kTypeData) {
                    const int lose = std::min(2, std::max(0, int(h.k) - 1));
                    if (h.blockIdx < lose) continue;
                }
                recv.injectDatagram(dg, q);
            }
        }

        int delivered = 0;
        ReceivedFrame rf;
        while (q.pop(rf, 0)) ++delivered;
        report("lossy: delivered=%d recovered=%d drops=%d\n",
               delivered, (int)recv.dataRecovered(), (int)recv.drops());
        if (delivered != (int)aus.size()) {
            ++failures;
            report("FAIL: FEC did not recover every block / frame\n");
        }
        if (recv.dataRecovered() <= 0) {
            ++failures;
            report("FAIL: no symbols were recovered in the lossy case\n");
        }
        if (recv.drops() != 0) {
            ++failures;
            report("FAIL: recoverable losses were counted as dropped frames\n");
        }

        // decode the recovered frames to verify FEC recovery produced valid data
        VideoDecoder dec3;
        dec3.open(vcodec, &err, true);
        int decoded = 0, derr = 0;
        MulticastReceiver recv3;
        recv3.resetForTest();
        ThreadQueue<ReceivedFrame> q3(64);
        MulticastSender s3; s3.setFec(16, 4);
        for (size_t i = 0; i < aus.size(); ++i) {
            std::vector<QByteArray> dgs;
            s3.buildFrameDatagrams(aus[i], 0, isKey[i], dgs);
            for (const auto& dg : dgs) {
                const pkt::Header h = pkt::parseHeader(dg);
                if (h.type == pkt::kTypeData) {
                    const int lose = std::min(2, std::max(0, int(h.k) - 1));
                    if (h.blockIdx < lose) continue;
                }
                recv3.injectDatagram(dg, q3);
            }
        }
        ReceivedFrame r3;
        while (q3.pop(r3, 0)) {
            auto r = dec3.decode(r3.au);
            if (r.decoded) ++decoded;
            else if (r.error) ++derr;
        }
        report("lossy decode: decoded=%d errors=%d\n", decoded, derr);
        if (decoded != delivered || derr != 0) {
            ++failures;
            report("FAIL: recovered frames did not all decode cleanly\n");
        }
    }

    // --- random loss injection (fixed seed) to reproduce real-network behavior ---
    {
        MulticastSender sender;
        sender.setFec(16, 4);
        MulticastReceiver recv;
        recv.resetForTest();
        ThreadQueue<ReceivedFrame> q(64);
        std::mt19937 rng(12345);

        for (size_t i = 0; i < aus.size(); ++i) {
            std::vector<QByteArray> dgs;
            sender.buildFrameDatagrams(aus[i], static_cast<uint32_t>(i * 33), isKey[i], dgs);
            for (size_t j = 0; j < dgs.size(); ++j) {
                if ((rng() % 100u) < static_cast<unsigned>(lossPct)) continue; // ~30% random loss
                recv.injectDatagram(dgs[j], q);
            }
        }

        int delivered = 0;
        ReceivedFrame rf;
        while (q.pop(rf, 0)) ++delivered;
        report("random-loss: delivered=%d recovered=%d drops=%d%s\n",
               delivered, (int)recv.dataRecovered(), (int)recv.drops(),
               lossPct <= 10 ? "" : " (informational above 10% loss)");

        // decode delivered frames and report error bytes for the first error
        VideoDecoder dec4;
        dec4.open(vcodec, &err, true);
        int decoded = 0, derr = 0;
        MulticastReceiver recv4;
        recv4.resetForTest();
        ThreadQueue<ReceivedFrame> q4(64);
        MulticastSender s4; s4.setFec(16, 4);
        std::mt19937 rng2(12345);
        for (size_t i = 0; i < aus.size(); ++i) {
            std::vector<QByteArray> dgs;
            s4.buildFrameDatagrams(aus[i], 0, isKey[i], dgs);
            for (size_t j = 0; j < dgs.size(); ++j) {
                if ((rng2() % 100u) < static_cast<unsigned>(lossPct)) continue;
                recv4.injectDatagram(dgs[j], q4);
            }
        }
        ReceivedFrame r4;
        while (q4.pop(r4, 0)) {
            auto r = dec4.decode(r4.au);
            if (r.decoded) ++decoded;
            else if (r.error) {
                ++derr;
                if (derr == 1) {
                    report("  first error au=%d bytes:", (int)r4.au.size());
                    for (int k = 0; k < r4.au.size() && k < 16; ++k)
                        report(" %02x", (unsigned char)r4.au.at(k));
                    report("\n");
                }
            }
        }
        report("random-loss decode: decoded=%d errors=%d\n", decoded, derr);
        // At 30% independent packet loss a 4-parity block cannot guarantee a
        // multi-block keyframe; use the deterministic lossy section above for
        // the hard FEC assertions. Still check milder caller-selected rates.
        if (lossPct <= 10) {
            if (delivered <= 0) {
                ++failures;
                report("FAIL: mild random loss delivered no frames\n");
            }
        }
    }

    report(failures == 0 ? "REASSEMBLY TEST PASSED\n" : "REASSEMBLY TEST FAILED\n");
    return failures == 0 ? 0 : 1;
}
