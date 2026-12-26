#include "ui/MainWindow.h"
#include "ui/VideoViewWindow.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFont>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkInterface>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSizePolicy>
#include <QSize>
#include <QSpinBox>
#include <QTime>
#include <QTimer>
#include <QVBoxLayout>

#include "protocol/Packet.h"

namespace {

// Encoder combo entries are built at runtime from the encoders this machine
// actually supports (verified by opening each one), so hardware-specific
// encoders are never offered on machines without that hardware.
QString encoderLabel(EncoderKind k) {
    switch (k) {
        case EncoderKind::Amf: return "AMF (AMD)";
        case EncoderKind::MediaFoundation: return "MediaFoundation";
        case EncoderKind::Qsv: return "QSV (Intel)";
        case EncoderKind::Nvenc: return "NVENC (NVIDIA)";
        case EncoderKind::SvtAv1: return "SVT-AV1 (软件, 屏幕内容)";
        case EncoderKind::X264: return "libx264 (软件)";
        case EncoderKind::Auto: break;
    }
    return "自动 (硬件优先)";
}

bool isHardwareKind(EncoderKind k) {
    return k == EncoderKind::Amf || k == EncoderKind::Nvenc || k == EncoderKind::Qsv ||
           k == EncoderKind::MediaFoundation;
}

QLabel* fieldLabel(const QString& text) {
    auto* label = new QLabel(text);
    label->setMinimumWidth(58);
    label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    return label;
}

void applyElevation(QWidget* widget, int blur, int dy, int alpha) {
    auto* shadow = new QGraphicsDropShadowEffect(widget);
    shadow->setBlurRadius(blur);
    shadow->setOffset(0, dy);
    shadow->setColor(QColor(0, 0, 0, alpha));
    widget->setGraphicsEffect(shadow);
}

} // namespace

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QString("MutScrShare %1 - 局域网屏幕共享 (DXGI + FFmpeg + UDP组播)")
                       .arg(APP_VERSION));
    resize(560, 780);

    auto* central = new QWidget(this);
    central->setObjectName("centralWidget");
    setCentralWidget(central);
    auto* root = new QHBoxLayout(central);
    root->setContentsMargins(16, 12, 16, 14);

    // ---------------- left control panel ----------------
    auto* leftPanel = new QVBoxLayout;
    leftPanel->setSpacing(4);

    // Material Design top app bar
    auto* appBar = new QFrame;
    appBar->setObjectName("appBar");
    auto* header = new QHBoxLayout(appBar);
    header->setContentsMargins(16, 10, 16, 10);
    header->setSpacing(10);
    auto* logo = new QLabel;
    logo->setObjectName("appLogo");
    logo->setAlignment(Qt::AlignCenter);
    QPixmap logoPixmap(":/ui/logo.png");
    logo->setPixmap(logoPixmap.scaled(24, 24, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    logo->setFixedSize(36, 36);
    auto* titleCol = new QVBoxLayout;
    titleCol->setSpacing(0);
    auto* appTitle = new QLabel("MutScrShare");
    appTitle->setObjectName("appTitle");
    auto* subtitle = new QLabel("局域网屏幕共享 · DXGI + FFmpeg + UDP 组播");
    subtitle->setObjectName("appSubtitle");
    titleCol->addWidget(appTitle);
    titleCol->addWidget(subtitle);
    auto* versionBadge = new QLabel(QString("v%1").arg(APP_VERSION));
    versionBadge->setObjectName("versionBadge");
    versionBadge->setAlignment(Qt::AlignCenter);
    versionBadge->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    header->addWidget(logo);
    header->addLayout(titleCol, 1);
    header->addWidget(versionBadge, 0, Qt::AlignVCenter);
    leftPanel->addWidget(appBar);
    applyElevation(appBar, 18, 3, 55);

    // sharing group
    auto* shareBox = new QGroupBox("分享 (服务端)");
    applyElevation(shareBox, 18, 3, 40);
    auto* shareL = new QVBoxLayout(shareBox);
    shareL->setContentsMargins(12, 28, 12, 10);
    shareL->setSpacing(4);
    auto* monRow = new QHBoxLayout;
    monRow->addWidget(fieldLabel("屏幕:"));
    monitorCombo_ = new QComboBox;
    monRow->addWidget(monitorCombo_, 1);
    auto* refBtn = new QPushButton("刷新");
    connect(refBtn, &QPushButton::clicked, this, &MainWindow::refreshMonitors);
    monRow->addWidget(refBtn);
    shareL->addLayout(monRow);

    auto* encRow = new QHBoxLayout;
    encRow->addWidget(fieldLabel("编码器:"));
    encoderCombo_ = new QComboBox;
    {
        // Only offer encoders this machine can actually run; the default stays
        // "Auto" but shows which encoder it will resolve to.
        const auto& avail = VideoEncoder::availableBackends();
        QString resolved;
        for (const auto& a : avail) {
            if (isHardwareKind(a.kind)) {
                resolved = encoderLabel(a.kind);
                break;
            }
        }
        if (resolved.isEmpty() && !avail.isEmpty()) resolved = encoderLabel(avail.first().kind);

        QString autoLabel = "自动 (硬件优先)";
        if (!resolved.isEmpty()) autoLabel += QString(" → %1").arg(resolved);
        encoderCombo_->addItem(autoLabel, static_cast<int>(EncoderKind::Auto));
        for (const auto& a : avail)
            encoderCombo_->addItem(encoderLabel(a.kind), static_cast<int>(a.kind));
    }
    encRow->addWidget(encoderCombo_, 1);
    shareL->addLayout(encRow);

    auto* resRow = new QHBoxLayout;
    resRow->addWidget(fieldLabel("分辨率:"));
    resolutionCombo_ = new QComboBox;
    resolutionCombo_->addItem("原画（跟随屏幕）", QSize(0, 0));
    resolutionCombo_->addItem("3840×2160 (4K UHD)", QSize(3840, 2160));
    resolutionCombo_->addItem("2560×1440 (2K QHD)", QSize(2560, 1440));
    resolutionCombo_->addItem("1920×1080 (Full HD)", QSize(1920, 1080));
    resolutionCombo_->addItem("1280×720 (HD)", QSize(1280, 720));
    resolutionCombo_->setCurrentIndex(resolutionCombo_->findData(QSize(1920, 1080)));
    resolutionCombo_->setToolTip(
        "“原画”不缩放，直接使用屏幕原生分辨率；高分辨率建议相应提高码率");
    resRow->addWidget(resolutionCombo_, 1);
    shareL->addLayout(resRow);

    auto* pRow = new QHBoxLayout;
    pRow->addWidget(fieldLabel("帧率:"));
    fpsSpin_ = new QSpinBox; fpsSpin_->setRange(1, 60); fpsSpin_->setValue(30);
    pRow->addWidget(fpsSpin_);
    pRow->addWidget(new QLabel("码率:"));
    mbpsSpin_ = new QSpinBox; mbpsSpin_->setRange(1, 200); mbpsSpin_->setValue(4);
    mbpsSpin_->setSuffix(" Mbps");
    pRow->addWidget(mbpsSpin_, 1);
    shareL->addLayout(pRow);

    auto* srvIfRow = new QHBoxLayout;
    srvIfRow->addWidget(fieldLabel("网卡:"));
    srvNetIfCombo_ = new QComboBox;
    srvIfRow->addWidget(srvNetIfCombo_, 1);
    auto* srvIfBtn = new QPushButton("刷新");
    connect(srvIfBtn, &QPushButton::clicked, this, &MainWindow::refreshInterfaces);
    srvIfRow->addWidget(srvIfBtn);
    shareL->addLayout(srvIfRow);

    cursorCheck_ = new QCheckBox("显示鼠标指针");
    cursorCheck_->setChecked(true);
    shareL->addWidget(cursorCheck_);

    serverBtn_ = new QPushButton("开始分享");
    serverBtn_->setObjectName("primaryButton");
    serverBtn_->setCheckable(true);
    shareL->addWidget(serverBtn_);
    leftPanel->addWidget(shareBox);

    // viewing group
    auto* viewBox = new QGroupBox("观看 (客户端)");
    applyElevation(viewBox, 18, 3, 40);
    auto* viewL = new QVBoxLayout(viewBox);
    viewL->setContentsMargins(12, 28, 12, 10);
    viewL->setSpacing(4);
    hwDecodeCheck_ = new QCheckBox("硬件解码 (D3D11VA, 不可用时自动软解)");
    hwDecodeCheck_->setChecked(true);
    viewL->addWidget(hwDecodeCheck_);

    auto* ifRow = new QHBoxLayout;
    ifRow->addWidget(fieldLabel("网卡:"));
    netIfCombo_ = new QComboBox;
    ifRow->addWidget(netIfCombo_, 1);
    auto* ifBtn = new QPushButton("刷新");
    connect(ifBtn, &QPushButton::clicked, this, &MainWindow::refreshInterfaces);
    ifRow->addWidget(ifBtn);
    viewL->addLayout(ifRow);

    clientBtn_ = new QPushButton("开始观看");
    clientBtn_->setObjectName("primaryButton");
    clientBtn_->setCheckable(true);
    viewL->addWidget(clientBtn_);
    leftPanel->addWidget(viewBox);

    // session params
    auto* netBox = new QGroupBox("组播会话");
    applyElevation(netBox, 18, 3, 40);
    auto* netL = new QGridLayout(netBox);
    netL->setContentsMargins(12, 28, 12, 10);
    netL->setHorizontalSpacing(8);
    netL->setVerticalSpacing(4);
    groupEdit_ = new QLineEdit(pkt::kDefaultGroup);
    // port + 1 is used by the control channel; 65535 would wrap to 0.
    portSpin_  = new QSpinBox; portSpin_->setRange(1, 65534); portSpin_->setValue(pkt::kDefaultPort);
    netL->addWidget(fieldLabel("组播地址:"), 0, 0);
    netL->addWidget(groupEdit_, 0, 1);
    netL->addWidget(new QLabel("端口:"), 1, 0);
    netL->addWidget(portSpin_, 1, 1);
    leftPanel->addWidget(netBox);

    statusLabel_ = new QLabel("就绪");
    statusLabel_->setObjectName("statusLabel");
    statusLabel_->setWordWrap(true);
    leftPanel->addWidget(statusLabel_);

    statsLabel_ = new QLabel("-");
    statsLabel_->setObjectName("statsLabel");
    statsLabel_->setWordWrap(true);
    leftPanel->addWidget(statsLabel_);

    logView_ = new QPlainTextEdit;
    logView_->setObjectName("logView");
    logView_->setReadOnly(true);
    logView_->setMaximumBlockCount(500);
    logView_->setMinimumHeight(48);
    QFont logFont("Consolas");
    logFont.setStyleHint(QFont::Monospace);
    logFont.setPointSize(9);
    logView_->setFont(logFont);
    leftPanel->addWidget(logView_, 1);

    root->addLayout(leftPanel, 1);

    // ---------------- connections ----------------
    connect(&server_, &ScreenServer::messageLogged, this, &MainWindow::log);
    connect(&server_, &ScreenServer::stopped, this,
            [this](int code) {
                if (serverBtn_) {
                    serverBtn_->setChecked(false);
                    serverBtn_->setText("开始分享");
                }
                if (code != 0) log("服务端异常退出");
            });
    connect(serverBtn_, &QPushButton::clicked, this, &MainWindow::onServerToggle);

    connect(&client_, &ScreenClient::messageLogged, this, &MainWindow::log);
    connect(&client_, &ScreenClient::stopped, this,
            [this](int code) {
                if (clientBtn_) {
                    clientBtn_->setChecked(false);
                    clientBtn_->setText("开始观看");
                }
                if (code != 0) log("客户端异常退出");
                else log("客户端已停止");
                if (statusLabel_) statusLabel_->setText("就绪");
            });
    connect(clientBtn_, &QPushButton::clicked, this, &MainWindow::onClientToggle);

    statsTimer_ = new QTimer(this);
    statsTimer_->setInterval(500);
    connect(statsTimer_, &QTimer::timeout, this, &MainWindow::updateStats);
    statsTimer_->start();

    // GUI pulls the newest decoded frame at its own pace (robust against any
    // cross-thread event backlog).
    frameTimer_ = new QTimer(this);
    frameTimer_->setTimerType(Qt::PreciseTimer);
    frameTimer_->setInterval(5);
    connect(frameTimer_, &QTimer::timeout, this, &MainWindow::pullFrame);
    frameTimer_->start();

    refreshMonitors();
    refreshInterfaces();
    log(QString("MutScrShare %1 就绪。可在本机同时开启“分享”和“观看”进行回环测试。")
            .arg(APP_VERSION));

    // diagnostics/automation: MSS_AUTOSTART=1 starts share + watch
    if (qgetenv("MSS_AUTOSTART") == "1") {
        QTimer::singleShot(300, this, [this] {
            onServerToggle(); // share
            onClientToggle(); // watch
        });
    }
}

MainWindow::~MainWindow() = default;

void MainWindow::closeEvent(QCloseEvent* e) {
    // The viewer is a separate top-level window, so closing the main window
    // must close it explicitly or the process keeps running with an orphan view.
    closeViewer();
    if (client_.running()) client_.stop();
    if (server_.running()) server_.stop();
    QMainWindow::closeEvent(e);
}

// ---------------------------------------------------------------- toggles

void MainWindow::onServerToggle() {
    if (server_.running()) {
        server_.stop();
        serverBtn_->setChecked(false);
        serverBtn_->setText("开始分享");
        log("正在停止服务端...");
        return;
    }
    if (monitors_.isEmpty()) { log("未检测到可捕获的显示器"); serverBtn_->setChecked(false); return; }

    ServerSettings s;
    s.monitorDeviceName = monitors_[monitorCombo_->currentIndex()].name;
    s.encoder = static_cast<EncoderKind>(encoderCombo_->currentData().toInt());
    s.fps = fpsSpin_->value();
    s.bitrate = mbpsSpin_->value() * 1000000LL;
    const QSize maxRes = resolutionCombo_->currentData().toSize();
    s.maxWidth = maxRes.width();
    s.maxHeight = maxRes.height();
    s.group = QHostAddress(groupEdit_->text().trimmed());
    s.port = static_cast<quint16>(portSpin_->value());
    s.interfaceIndex = srvNetIfCombo_->currentData().toInt();
    s.showCursor = cursorCheck_->isChecked();

    QString err;
    if (!server_.start(s, &err)) {
        log("启动服务端失败: " + err);
        serverBtn_->setChecked(false);
        serverBtn_->setText("开始分享");
        return;
    }
    serverBtn_->setChecked(true);
    serverBtn_->setText("停止分享");
    log(QString("服务端启动: %1 (%2), 分辨率 %3, %4fps, %5 Mbps, FEC k=16 r=4")
            .arg(encoderCombo_->currentText())
            .arg(monitors_[monitorCombo_->currentIndex()].friendlyName)
            .arg(resolutionCombo_->currentText())
            .arg(s.fps).arg(mbpsSpin_->value()));
}

void MainWindow::onClientToggle() {
    if (client_.running()) {
        client_.stop();
        closeViewer();
        clientBtn_->setChecked(false);
        clientBtn_->setText("开始观看");
        log("正在停止客户端...");
        return;
    }
    ClientSettings s;
    s.group = QHostAddress(groupEdit_->text().trimmed());
    s.port = static_cast<quint16>(portSpin_->value());
    s.interfaceIndex = netIfCombo_->currentData().toInt();
    s.hardwareDecode = hwDecodeCheck_->isChecked();

    QString err;
    if (!client_.start(s, &err)) {
        log("启动客户端失败: " + err);
        clientBtn_->setChecked(false);
        clientBtn_->setText("开始观看");
        return;
    }
    clientBtn_->setChecked(true);
    clientBtn_->setText("停止观看");
    startViewer();
    displayClock_.restart();
    lastDisplayedCount_ = 0;
    displaySampleMs_ = 0;
    displayFpsX10_ = 0;
    log(QString("客户端启动: 监听 %1:%2").arg(s.group.toString()).arg(s.port));
}

void MainWindow::startViewer() {
    if (!viewer_) {
        viewer_ = new VideoViewWindow();
        connect(viewer_, &VideoViewWindow::closedByUser, this, [this] {
            // user closed the window -> stop receiving
            if (client_.running()) {
                client_.stop();
                clientBtn_->setChecked(false);
                clientBtn_->setText("开始观看");
                log("观看窗口已关闭，停止观看");
            }
        });
        connect(viewer_, &QObject::destroyed, this, [this] { viewer_ = nullptr; });
    }
    viewer_->show();
    viewer_->raise();
    viewer_->activateWindow();
}

void MainWindow::closeViewer() {
    if (viewer_) {
        viewer_->close(); // WA_DeleteOnClose -> destroyed -> viewer_ = nullptr
    }
}

// ---------------------------------------------------------------- refresh

void MainWindow::refreshMonitors() {
    int cur = monitorCombo_ ? monitorCombo_->currentIndex() : 0;
    monitors_ = DxgiScreenCapture::enumerateMonitors();
    if (!monitorCombo_) return;
    monitorCombo_->clear();
    for (const auto& m : monitors_)
        monitorCombo_->addItem(QString("屏幕 %1: %2").arg(m.adapterIndex).arg(m.friendlyName), m.key());
    if (monitors_.isEmpty())
        monitorCombo_->addItem("(无显示器)");
}

void MainWindow::refreshInterfaces() {
    struct IfEntry { QString text; int index; };
    QVector<IfEntry> entries;
    entries.append({"(默认路由)", -1});
    interfaces_.clear();
    const auto all = QNetworkInterface::allInterfaces();
    for (const auto& iface : all) {
        if (!(iface.flags() & QNetworkInterface::IsUp)) continue;
        if (iface.flags() & QNetworkInterface::IsLoopBack) continue;
        bool hasIpv4 = false;
        for (const auto& e : iface.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol) { hasIpv4 = true; break; }
        if (!hasIpv4) continue;
        entries.append({QString("%1  (%2)").arg(iface.humanReadableName()).arg(iface.name()),
                        iface.index()});
        interfaces_.append({iface.humanReadableName(), iface.index()});
    }

    // keep the current pick in both combos (share / watch)
    for (QComboBox* combo : {srvNetIfCombo_, netIfCombo_}) {
        if (!combo) continue;
        const int prev = combo->count() ? combo->currentData().toInt() : -1;
        combo->clear();
        for (const auto& e : entries) combo->addItem(e.text, e.index);
        const int sel = combo->findData(prev);
        combo->setCurrentIndex(sel >= 0 ? sel : 0);
    }
}

// ---------------------------------------------------------------- frame / stats

void MainWindow::pullFrame() {
    if (!viewer_) return;
    QImage img;
    quint32 latencyMs = 0;
    if (!client_.takeLatestFrame(img, latencyMs)) return;

    if (!img.isNull()) {
        viewer_->setFrame(img, latencyMs);
        statusLabel_->setText(QString("接收画面 %1x%2   延迟 ~%3 ms")
                                  .arg(img.width()).arg(img.height()).arg(latencyMs));
    }
}

void MainWindow::updateStats() {
    QString s;
    if (server_.running()) {
        auto st = server_.stats();
        double mb = st.bytesSent / 1e6;
        s += QString("服务端: %1 帧/捕获%2 · %3 MB · 包%4\n")
                 .arg(st.framesEncoded)
                 .arg(st.framesCaptured)
                 .arg(mb, 0, 'f', 1)
                 .arg(st.datagramsSent);
    }
    if (client_.running()) {
        auto st = client_.stats();
        // display rate = frames actually handed to the viewer
        const qint64 nowMs = displayClock_.elapsed();
        const qint64 dispCount = client_.displayedFrames();
        if (nowMs - displaySampleMs_ >= 500) {
            if (nowMs > displaySampleMs_)
                displayFpsX10_ = (dispCount - lastDisplayedCount_) * 10000 / (nowMs - displaySampleMs_);
            lastDisplayedCount_ = dispCount;
            displaySampleMs_ = nowMs;
        }
        if (viewer_) viewer_->setFps(displayFpsX10_);

        const double decFps = client_.fpsX10() / 10.0;
        const double dispFps = displayFpsX10_ / 10.0;
        s += QString("客户端: 收包%1 · 恢复%2 · 丢帧%3 · 解码%4(%5fps) · 显示%6fps · 延迟%7 ms")
                 .arg(st.packetsReceived)
                 .arg(st.symbolsRecovered)
                 .arg(st.drops)
                 .arg(st.framesDecoded)
                 .arg(decFps, 0, 'f', 1)
                 .arg(dispFps, 0, 'f', 1)
                 .arg(st.lastLatencyMs);
    }
    if (s.isEmpty()) s = "空闲";
    statsLabel_->setText(s);
}

void MainWindow::log(const QString& msg) {
    logView_->appendPlainText(QString("[%1] %2")
                                  .arg(QTime::currentTime().toString("hh:mm:ss.zzz"))
                                  .arg(msg));
}
