#include <QCoreApplication>
#include <QHostAddress>
#include <QImage>
#include <QNetworkInterface>
#include <QThread>
#include <QElapsedTimer>
#include <cstdio>

#include "capture/DxgiScreenCapture.h"
#include "codec/VideoDecoder.h"
#include "codec/VideoEncoder.h"
#include "net/MulticastReceiver.h"
#include "net/MulticastSender.h"
#include "protocol/Packet.h"

namespace {

void print(const QString& s) {
    std::printf("%s\n", qPrintable(s));
    std::fflush(stdout);
}

QByteArray makePattern(int w, int h, int phase) {
    QByteArray bgra(w * 4 * h, 0);
    for (int y = 0; y < h; ++y) {
        uint8_t* row = reinterpret_cast<uint8_t*>(bgra.data()) + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 4 + 0] = static_cast<uint8_t>((x + phase) & 0xFF);       // B
            row[x * 4 + 1] = static_cast<uint8_t>((y * 3 + phase) & 0xFF);   // G
            row[x * 4 + 2] = static_cast<uint8_t>((x + y + phase) & 0xFF);   // R
            row[x * 4 + 3] = 0xFF;                                            // A
        }
    }
    return bgra;
}

QImage decodeToImage(VideoDecoder& dec, const QByteArray& au) {
    auto r = dec.decode(au);
    if (r.decoded) return r.image;
    return QImage();
}

} // namespace

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    Q_UNUSED(app);
    int failures = 0;

    print("=== MutScrShare pipeline self test ===");

    // --- 1. encoder + decoder roundtrip using a synthetic BGRA frame ---
    int w = 1280, h = 720;
    QByteArray frame = makePattern(w, h, 0);

    VideoEncoder enc;
    EncoderOptions eopt;
    eopt.width = w;
    eopt.height = h;
    eopt.fps = 30;
    eopt.bitrate = 6'000'000;
    QString err;
    if (!enc.open(eopt, &err)) {
        print("ERROR opening encoder: " + err);
        ++failures;
    } else {
        print(QString("encoder backend: %1  out=%2x%3")
                  .arg(enc.backendName())
                  .arg(enc.outWidth())
                  .arg(enc.outHeight()));
        // feed a few frames to force a keyframe out
        QByteArray keyAU, deltaAU;
        for (int i = 0; i < 3; ++i) {
            EncodedFrame ef;
            if (!enc.encodeFrame(reinterpret_cast<const uint8_t*>(frame.constData()), w * 4, ef)) {
                print("ERROR encodeFrame");
                ++failures;
                break;
            }
            if (!ef.data.isEmpty()) {
                if (ef.keyframe) keyAU = ef.data;
                else if (deltaAU.isEmpty()) deltaAU = ef.data;
            }
            // vary pattern
            frame = makePattern(w, h, i * 7);
        }
        if (keyAU.isEmpty()) {
            // force flush-ish by feeding more frames
            for (int i = 0; i < 5; ++i) {
                EncodedFrame ef;
                frame = makePattern(w, h, i * 13);
                enc.encodeFrame(reinterpret_cast<const uint8_t*>(frame.constData()), w * 4, ef);
                if (!ef.data.isEmpty() && ef.keyframe) { keyAU = ef.data; break; }
            }
        }
        print(QString("keyframe AU size = %1").arg(keyAU.size()));

        VideoDecoder dec;
        if (!dec.open(enc.codecId(), &err)) {
            print("ERROR opening decoder: " + err);
            ++failures;
        } else {
            print("decoder backend: " + dec.hwBackend());
            QImage img = decodeToImage(dec, keyAU);
            if (img.isNull()) {
                print("ERROR: keyframe did not decode to an image");
                ++failures;
            } else {
                print(QString("decoded keyframe %1x%2").arg(img.width()).arg(img.height()));
            }
            if (!deltaAU.isEmpty()) {
                QImage img2 = decodeToImage(dec, deltaAU);
                if (img2.isNull()) print("note: delta AU produced no frame yet (normal)");
            }
        }
        enc.close();
    }

    // --- 2. real capture (may fail on headless sessions) ---
    QByteArray capBgra;
    int cw = 0, ch = 0, cpitch = 0;
    DxgiScreenCapture cap;
    auto monitors = DxgiScreenCapture::enumerateMonitors();
    print(QString("monitors found: %1").arg(monitors.size()));
    if (!monitors.isEmpty()) {
        if (cap.openByDeviceName(monitors.first().name, &err)) {
            auto st = cap.capture(1000, capBgra, cw, ch, cpitch);
            print(QString("capture: %1  size=%2x%3").arg(int(st)).arg(cw).arg(ch));
            if (st == DxgiScreenCapture::Status::NewFrame)
                print(QString("captured %1 bytes").arg(capBgra.size()));
        } else {
            print("capture open failed: " + err);
        }
        cap.close();
    }

    // --- 3. UDP multicast loopback + FEC + reassembly ---
    QNetworkInterface chosen;
    for (const auto& iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp)) continue;
        if (iface.flags() & QNetworkInterface::IsLoopBack) continue;
        bool ipv4 = false;
        for (const auto& e : iface.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol) { ipv4 = true; break; }
        if (!ipv4) continue;
        chosen = iface;
        break;
    }
    if (!chosen.isValid()) {
        print("no suitable network interface for multicast test");
        ++failures;
    } else {
        print("multicast interface: " + chosen.humanReadableName());
        QHostAddress group(QStringLiteral("239.255.23.222"));
        quint16 port = 6017;
        int ifIdx = chosen.index();
        const QByteArray ifaceEnv = qgetenv("SELFTEST_IFACE");
        if (!ifaceEnv.isEmpty()) ifIdx = ifaceEnv.toInt();

        MulticastSender sender;
        sender.setFec(16, 4);
        if (!sender.init(group, port, ifIdx, &err)) {
            print("sender init error: " + err);
            ++failures;
        }
        ThreadQueue<ReceivedFrame> q(64);
        MulticastReceiver recv;
        if (!recv.init(group, port, ifIdx, &err)) {
            print("receiver init error: " + err);
            ++failures;
        } else {
            // Build a source frame set from the real capture if available, else pattern.
            VideoEncoder enc2;
            EncoderOptions o2;
            o2.width  = capBgra.isEmpty() ? 640 : cw;
            o2.height = capBgra.isEmpty() ? 480 : ch;
            o2.fps = 25;
            o2.bitrate = 4'000'000;
            if (!enc2.open(o2, &err)) {
                print("encoder2 open error: " + err);
                ++failures;
            } else {
                int sentFrames = 0;
                for (int i = 0; i < 45 && sentFrames < 45; ++i) {
                    EncodedFrame ef;
                    if (!capBgra.isEmpty()) {
                        enc2.encodeFrame(reinterpret_cast<const uint8_t*>(capBgra.constData()),
                                         cpitch, ef);
                    } else {
                        QByteArray pat = makePattern(o2.width, o2.height, i * 5);
                        enc2.encodeFrame(reinterpret_cast<const uint8_t*>(pat.constData()),
                                         o2.width * 4, ef);
                    }
                    if (!ef.data.isEmpty()) {
                        sender.sendFrame(ef.data, static_cast<uint32_t>(i * 40), ef.keyframe);
                        ++sentFrames;
                    }
                }
                print(QString("sent frames=%1").arg(sentFrames));

                // drain
                QElapsedTimer t;
                t.start();
                int delivered = 0;
                while (t.elapsed() < 2500 && delivered < sentFrames) {
                    recv.poll(q);
                    ReceivedFrame rf;
                    while (q.pop(rf, 0)) {
                        ++delivered;
                    }
                    QThread::msleep(5);
                }
                // final drain
                recv.poll(q);
                ReceivedFrame rf;
                while (q.pop(rf, 0)) ++delivered;

                print(QString("delivered=%1 recovered=%2 drops=%3 packets=%4")
                          .arg(delivered)
                          .arg(recv.dataRecovered())
                          .arg(recv.drops())
                          .arg(recv.packetsReceived()));
                if (delivered < sentFrames * 8 / 10) {
                    print("WARNING: delivery ratio below 80%");
                }
                if (delivered == 0) {
                    print("ERROR: no frames delivered over multicast");
                    ++failures;
                }
            }
        }
        sender.close();
        recv.close();
    }

    print(failures == 0 ? "PIPELINE SELFTEST PASSED"
                        : QString("PIPELINE SELFTEST FAILED (%1)").arg(failures).toStdString().c_str());
    return failures == 0 ? 0 : 1;
}
