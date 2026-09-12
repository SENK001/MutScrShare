#include <QCoreApplication>
#include <QElapsedTimer>
#include <cstdio>
#include "capture/DxgiScreenCapture.h"

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    Q_UNUSED(app);
    auto mons = DxgiScreenCapture::enumerateMonitors();
    if (mons.isEmpty()) { printf("no monitor\n"); return 1; }
    DxgiScreenCapture cap;
    QString err;
    if (!cap.openByDeviceName(mons.first().name, &err)) { printf("open fail %s\n", qPrintable(err)); return 1; }
    printf("opened %dx%d\n", cap.width(), cap.height());
    QElapsedTimer t;
    t.start();
    int frames = 0, nochange = 0;
    for (int i = 0; i < 40; ++i) {
        QByteArray bgra; int w=0,h=0,p=0;
        QElapsedTimer it; it.start();
        auto st = cap.capture(33, bgra, w, h, p);
        qint64 ms = it.elapsed();
        if (st == DxgiScreenCapture::Status::NewFrame) { frames++; if (ms > 40 || i < 5) printf("iter %2d: NewFrame  %3lld ms\n", i, ms); }
        else if (st == DxgiScreenCapture::Status::NoChange) { nochange++; if (i < 5) printf("iter %2d: NoChange  %3lld ms\n", i, ms); }
        else printf("iter %2d: status=%d %3lld ms\n", i, (int)st, ms);
    }
    printf("total: frames=%d nochange=%d in %lld ms\n", frames, nochange, t.elapsed());
    cap.close();
    return 0;
}
