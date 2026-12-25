#include <QCoreApplication>
#include <QImage>
#include <QNetworkInterface>
#include <QTimer>
#include <crtdbg.h>
#include <cstdio>
#include <cstdlib>

#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include "capture/DxgiScreenCapture.h"
#include "codec/VideoEncoder.h"
#include "core/ScreenClient.h"
#include "core/ScreenServer.h"
#include "net/ControlChannel.h"
#include "protocol/Packet.h"

static void printStack() {
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);

    char mod[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, mod, MAX_PATH);
    char* slash = strrchr(mod, '\\');
    if (slash) *slash = 0;
    std::string search = mod;
    search += ";D:\\Programs\\vcpkg\\installed\\x64-windows\\debug\\bin";
    SymInitialize(proc, search.c_str(), TRUE);

    void* stack[48];
    USHORT frames = CaptureStackBackTrace(0, 48, stack, NULL);
    SYMBOL_INFO* sym = (SYMBOL_INFO*)std::calloc(sizeof(SYMBOL_INFO) + 512, 1);
    sym->MaxNameLen = 511;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    std::fprintf(stderr, "=== stack ===\n");
    for (int i = 0; i < frames; ++i) {
        DWORD64 disp = 0;
        if (SymFromAddr(proc, (DWORD64)stack[i], &disp, sym))
            std::fprintf(stderr, "  #%02d %s +0x%llx\n", i, sym->Name, (unsigned long long)disp);
        else
            std::fprintf(stderr, "  #%02d 0x%p\n", i, stack[i]);
    }
    std::free(sym);
    std::fflush(stderr);
}

// Intercept CRT debug reports (heap corruption etc.) and print them to stderr
// instead of showing a modal dialog / triggering a debug break.
static int crtReportHook(int type, char* msg, int* retVal) {
    std::fprintf(stderr, "[CRT%d] %s\n", type, msg);
    std::fflush(stderr);
    if (type == _CRT_ERROR || type == _CRT_ASSERT) printStack();
    *retVal = 0; // handled; do not break
    return 1;
}

// An access violation terminates the process silently otherwise; walk the
// stack from the exception context so the crashing frame is visible.
static LONG WINAPI crashHandler(EXCEPTION_POINTERS* ep) {
    std::fprintf(stderr, "[crash] code=0x%08lX addr=%p\n",
                 (unsigned long)ep->ExceptionRecord->ExceptionCode,
                 (void*)ep->ExceptionRecord->ExceptionAddress);
    HANDLE proc = GetCurrentProcess();
    HANDLE thread = GetCurrentThread();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    char mod[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, mod, MAX_PATH);
    char* slash = strrchr(mod, '\\');
    if (slash) *slash = 0;
    SymInitialize(proc, mod, TRUE);

    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 sf{};
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;

    SYMBOL_INFO* sym = (SYMBOL_INFO*)std::calloc(sizeof(SYMBOL_INFO) + 512, 1);
    sym->MaxNameLen = 511;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    std::fprintf(stderr, "=== stack ===\n");
    for (int i = 0; i < 40; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &sf, &ctx, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
            break;
        if (!sf.AddrPC.Offset) break;
        DWORD64 disp = 0;
        if (SymFromAddr(proc, sf.AddrPC.Offset, &disp, sym))
            std::fprintf(stderr, "  #%02d %s +0x%llx\n", i, sym->Name,
                         (unsigned long long)disp);
        else
            std::fprintf(stderr, "  #%02d 0x%llx\n", i, (unsigned long long)sf.AddrPC.Offset);
    }
    std::free(sym);
    std::fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char* argv[]) {
    SetUnhandledExceptionFilter(crashHandler);
    _CrtSetReportHook(crtReportHook);
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_CHECK_ALWAYS_DF);

    QCoreApplication app(argc, argv);

    const int seconds = argc > 1 ? std::atoi(argv[1]) : 12;

    auto monitors = DxgiScreenCapture::enumerateMonitors();
    if (monitors.isEmpty()) {
        std::fprintf(stderr, "[fatal] no monitors available\n");
        return 2;
    }

    ServerSettings ss;
    ss.monitorDeviceName = monitors.first().name;
    ss.encoder = EncoderKind::Auto;
    ss.fps = 30;
    ss.bitrate = 8'000'000;

    // pick a usable multicast interface (mirrors pipeline_selftest logic)
    int ifIdx = -1;
    QString ifName;
    for (const auto& iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp)) continue;
        if (iface.flags() & QNetworkInterface::IsLoopBack) continue;
        bool ipv4 = false;
        for (const auto& e : iface.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol) { ipv4 = true; break; }
        if (!ipv4) continue;
        ifIdx = iface.index();
        ifName = iface.humanReadableName();
        break;
    }
    std::fprintf(stderr, "[iface] index=%d name=%s\n", ifIdx, qPrintable(ifName));
    const QByteArray ifaceEnv = qgetenv("AUTOTEST_IFACE");
    if (!ifaceEnv.isEmpty()) ifIdx = ifaceEnv.toInt();

    // environment-driven bisection knobs
    const QByteArray hwEnv = qgetenv("AUTOTEST_HW");     // 0/1
    const QByteArray fecEnv = qgetenv("AUTOTEST_FECR");  // parity count
    const QByteArray encEnv = qgetenv("AUTOTEST_ENC");   // "x264" or "amf"/"auto"
    const QByteArray fpsEnv = qgetenv("AUTOTEST_FPS");
    const QByteArray brEnv  = qgetenv("AUTOTEST_BR");    // Mbps
    const QByteArray pacEnv = qgetenv("AUTOTEST_PACING");
    const int pacingUs = pacEnv.isEmpty() ? 0 : pacEnv.toInt();
    if (!fecEnv.isEmpty()) ss.fecR = fecEnv.toInt();
    if (!fpsEnv.isEmpty()) ss.fps = fpsEnv.toInt();
    if (!brEnv.isEmpty()) ss.bitrate = brEnv.toLongLong() * 1000000LL;
    if (encEnv == "x264") ss.encoder = EncoderKind::X264;
    else if (encEnv == "amf") ss.encoder = EncoderKind::Amf;
    else if (encEnv == "svtav1" || encEnv == "av1") ss.encoder = EncoderKind::SvtAv1;

    ss.interfaceIndex = ifIdx;
    ss.pacingUs = pacingUs;
    if (qgetenv("AUTOTEST_NOGPU") == "1") ss.gpuZeroCopy = false;
    if (qgetenv("AUTOTEST_NOCURSOR") == "1") ss.showCursor = false;

    ClientSettings cs;
    cs.interfaceIndex = ifIdx;
    if (hwEnv == "0") cs.hardwareDecode = false;

    ScreenServer server;
    ScreenClient client;

    QObject::connect(&server, &ScreenServer::messageLogged,
                     [](const QString& m) { std::fprintf(stderr, "[srv] %s\n", qPrintable(m)); });
    QObject::connect(&client, &ScreenClient::messageLogged,
                     [](const QString& m) { std::fprintf(stderr, "[cli] %s\n", qPrintable(m)); });

    QString err;
    const QByteArray delayEnv = qgetenv("AUTOTEST_CLIENT_DELAY"); // ms
    const int clientDelayMs = delayEnv.isEmpty() ? 0 : delayEnv.toInt();

    const bool clientOnly = qgetenv("AUTOTEST_CLIENT_ONLY") == "1";
    bool serverStarted = true;
    if (!clientOnly) {
        serverStarted = server.start(ss, &err);
        if (!serverStarted) std::fprintf(stderr, "[fatal] server start: %s\n", qPrintable(err));
    }
    const bool noClient = qgetenv("AUTOTEST_NOCLIENT") == "1";
    bool clientStarted = true;
    if (clientOnly) {
        clientStarted = client.start(cs, &err);
        if (!clientStarted) std::fprintf(stderr, "[fatal] client start: %s\n", qPrintable(err));
    } else if (noClient) {
        QTimer::singleShot(seconds * 1000, [&] { server.stop(); app.quit(); });
    } else if (clientDelayMs <= 0) {
        clientStarted = client.start(cs, &err);
        if (!clientStarted) std::fprintf(stderr, "[fatal] client start: %s\n", qPrintable(err));
    } else {
        QTimer::singleShot(clientDelayMs, [&] {
            QString e2;
            clientStarted = client.start(cs, &e2);
            if (!clientStarted)
                std::fprintf(stderr, "[fatal] client start: %s\n", qPrintable(e2));
        });
    }

    QTimer::singleShot(seconds * 1000, [&] {
        server.stop();
        client.stop();
        app.quit();
    });

    // emulate the GUI pull timer so the display-rate path is exercised
    QTimer pullTimer;
    QObject::connect(&pullTimer, &QTimer::timeout, [&] {
        QImage img; quint32 lat = 0;
        client.takeLatestFrame(img, lat);
    });
    pullTimer.start(5);

    // synthetic control-channel check: ask the server for a keyframe
    if (qgetenv("AUTOTEST_CTRL_TEST") == "1" && ss.port != 65535) {
        QTimer::singleShot(3000, [&] {
            ControlClient c;
            c.send(QHostAddress(QStringLiteral("127.0.0.1")),
                   static_cast<quint16>(ss.port + 1), ctrl::RequestKeyframe);
            std::fprintf(stderr, "[ctrl] sent synthetic keyframe request\n");
        });
    }

    int rc = app.exec();

    // dump CRT heap leaks (Debug build) to find unfreed allocations
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtDumpMemoryLeaks();

    auto st = server.stats();
    auto ct = client.stats();
    std::fprintf(stderr,
                 "[result] server captured=%lld encoded=%lld loop=%lld sent=%lld err=%lld kfreq=%lld kf=%lld | client packets=%lld "
                 "recovered=%lld delivered=%lld decoded=%lld err=%lld noframe=%lld drops=%lld | shown=%lld lat=%lldms\n",
                 (long long)st.framesCaptured, (long long)st.framesEncoded, (long long)st.loopIterations,
                 (long long)st.datagramsSent, (long long)st.sendErrors, (long long)st.keyframeRequests,
                 (long long)st.keyframesProduced,
                 (long long)ct.packetsReceived, (long long)ct.symbolsRecovered,
                 (long long)ct.framesDelivered, (long long)ct.framesDecoded,
                 (long long)ct.decodeErrors, (long long)ct.decodeNoFrame,
                 (long long)ct.drops, (long long)client.displayedFrames(),
                 (long long)ct.lastLatencyMs);
    std::fflush(stderr);

    int failures = 0;
    if (!clientOnly && !serverStarted) ++failures;
    if (!noClient && !clientStarted) ++failures;
    if (!clientOnly && st.framesEncoded <= 0) {
        std::fprintf(stderr, "[fail] server encoded no frames\n");
        ++failures;
    }
    if (!clientOnly && st.datagramsSent <= 0) {
        std::fprintf(stderr, "[fail] server sent no datagrams\n");
        ++failures;
    }
    if (!clientOnly && st.sendErrors != 0) {
        std::fprintf(stderr, "[fail] server send errors=%lld\n", (long long)st.sendErrors);
        ++failures;
    }
    if (!noClient) {
        const bool noDecode = qgetenv("AUTOTEST_NODECODE") == "1";
        if (ct.packetsReceived <= 0) {
            std::fprintf(stderr, "[fail] client received no packets\n");
            ++failures;
        }
        if (ct.framesDelivered <= 0) {
            std::fprintf(stderr, "[fail] client delivered no frames\n");
            ++failures;
        }
        if (ct.drops != 0) {
            std::fprintf(stderr, "[fail] client drops=%lld (expected 0 on loopback)\n",
                         (long long)ct.drops);
            ++failures;
        }
        if (!noDecode) {
            if (ct.framesDecoded <= 0) {
                std::fprintf(stderr, "[fail] client decoded no frames\n");
                ++failures;
            }
            if (ct.decodeErrors != 0) {
                std::fprintf(stderr, "[fail] client decode errors=%lld\n",
                             (long long)ct.decodeErrors);
                ++failures;
            }
            const qint64 shutdownBacklog = qMax<qint64>(4, ct.framesDelivered / 20);
            if (ct.framesDecoded + shutdownBacklog < ct.framesDelivered) {
                std::fprintf(stderr, "[fail] decoded %lld of %lld delivered frames\n",
                             (long long)ct.framesDecoded, (long long)ct.framesDelivered);
                ++failures;
            }
        }
    }
    std::fprintf(stderr, "[verdict] %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? (rc == 0 ? 0 : 2) : 1;
}
