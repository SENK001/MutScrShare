#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  ifndef WDA_EXCLUDEFROMCAPTURE
#    define WDA_EXCLUDEFROMCAPTURE 0x00000011
#  endif
#endif

#include "ui/VideoViewWindow.h"

#include "common/FpsLog.h"

#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QTimer>

VideoViewWindow::VideoViewWindow(QWidget* parent) : QWidget(parent) {
    setWindowTitle("屏幕共享 - 观看画面");
    setAttribute(Qt::WA_DeleteOnClose);
    setStyleSheet("background-color: #fafafa;");
    setMinimumSize(320, 180);

    // marquee for latency values wider than the fixed 3-digit field
    scrollTimer_ = new QTimer(this);
    scrollTimer_->setInterval(250);
    connect(scrollTimer_, &QTimer::timeout, this, [this] {
        ++scrollOffset_;
        update();
    });
    scrollTimer_->start();

    // Start as large as fits (up to 1080p) so the video is shown near 1:1.
    int w = 1280, h = 720;
    if (QScreen* sc = QGuiApplication::primaryScreen()) {
        const QRect avail = sc->availableGeometry();
        w = qMin(avail.width(), 1920);
        h = w * 9 / 16;
        if (h > avail.height()) {
            h = avail.height();
            w = h * 16 / 9;
        }
    }
    resize(w, h);
}

void VideoViewWindow::setFrame(const QImage& img, quint32 latencyMs) {
    latencyMs_ = latencyMs;
    if (img.isNull()) {
        lastImage_ = QImage();
        frameScaled_ = QPixmap();
        update();
        return;
    }
    lastImage_ = img;
    rescaleToWindow();
    update();
}

void VideoViewWindow::rescaleToWindow() {
    if (lastImage_.isNull()) {
        frameScaled_ = QPixmap();
        return;
    }
    // Scale to PHYSICAL pixels (logical size * devicePixelRatio) and tag the
    // pixmap with the DPR. Scaling to the logical size would make Qt upscale
    // the pixmap by the DPR when painting, blurring the image on HiDPI screens.
    // Never upscale beyond the source: if the window is larger the video is
    // shown at its original size, centered.
    const qreal dpr = devicePixelRatioF();
    const QSize src = lastImage_.size();
    const QSize physTarget(qRound(width() * dpr), qRound(height() * dpr));

    const double sx = double(physTarget.width()) / qMax(1, src.width());
    const double sy = double(physTarget.height()) / qMax(1, src.height());
    const double s = qMin(1.0, qMin(sx, sy)); // cap at 1.0 -> no upscaling
    const QSize target(qMax(1, int(src.width() * s + 0.5)),
                       qMax(1, int(src.height() * s + 0.5)));

    if (target == src) {
        frameScaled_ = QPixmap::fromImage(lastImage_);
    } else {
        frameScaled_ = QPixmap::fromImage(
            lastImage_.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    }
    frameScaled_.setDevicePixelRatio(dpr);

    // rect in logical coordinates (the pixmap draws at size / dpr)
    const QSize logical(target.width() / dpr + 0.5, target.height() / dpr + 0.5);
    frameRect_ = QRect(QPoint((width() - logical.width()) / 2,
                              (height() - logical.height()) / 2),
                       logical);

    if (lastLoggedDpr_ != dpr) {
        lastLoggedDpr_ = dpr;
        fpslog::record("viewdpr", qRound(dpr * 100));
    }
}

void VideoViewWindow::resizeEvent(QResizeEvent* e) {
    rescaleToWindow();
    QWidget::resizeEvent(e);
}

// Keep this window out of every screen-capture path (DXGI Desktop Duplication
// included). It still renders normally on the monitor, but when the desktop is
// shared it is not part of the captured image, so the viewer never mirrors
// itself when the viewer and the shared screen are on the same machine.
// Re-applied on every show: toggling window flags recreates the native window.
void VideoViewWindow::showEvent(QShowEvent* e) {
    QWidget::showEvent(e);
#ifdef _WIN32
    const bool ok =
        SetWindowDisplayAffinity(reinterpret_cast<HWND>(winId()), WDA_EXCLUDEFROMCAPTURE);
    if (!displayAffinityLogged_) {
        displayAffinityLogged_ = true;
        fpslog::record("wda", ok ? 1 : -int(GetLastError()));
    }
    applyTopmost();
#endif
}

void VideoViewWindow::contextMenuEvent(QContextMenuEvent* e) {
    QMenu menu(this);
    // The window's own stylesheet is inherited by the menu, which leaves the
    // hovered item unreadable (highlight text turned white on the light menu).
    // Give the menu explicit colours: text keeps its colour, only the
    // background changes on hover.
    menu.setStyleSheet(
        "QMenu { background-color: #ffffff; color: #212121; border: 1px solid #e0e0e0; padding: 6px; }"
        "QMenu::item { padding: 7px 28px 7px 14px; border-radius: 4px; }"
        "QMenu::item:selected { background-color: #ede7f6; color: #6200ee; }");

    QAction* onTopAct = menu.addAction("窗口顶置");
    onTopAct->setCheckable(true);
    onTopAct->setChecked(alwaysOnTop_);
    QAction* fullAct = menu.addAction("全屏");
    fullAct->setCheckable(true);
    fullAct->setChecked(isFullScreen());

    QAction* chosen = menu.exec(e->globalPos());
    if (chosen == onTopAct)
        setAlwaysOnTop(!alwaysOnTop_);
    else if (chosen == fullAct)
        setFullScreenMode(!isFullScreen());
}

void VideoViewWindow::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton) setFullScreenMode(!isFullScreen());
    QWidget::mouseDoubleClickEvent(e);
}

void VideoViewWindow::setFullScreenMode(bool on) {
    if (on == isFullScreen()) return;
    fpslog::record("fullscreen", on ? 1 : 0);
    if (on) showFullScreen();
    else showNormal();
    applyTopmost(); // Qt re-shows the window; keep it above if requested
}

// Toggle always-on-top with SetWindowPos instead of Qt's setWindowFlag():
// the latter destroys and recreates the native window, which drops the
// WDA_EXCLUDEFROMCAPTURE exclusion. The capture path then sees the viewer
// window (and its own black output), turning the shared desktop black.
void VideoViewWindow::applyTopmost() {
#ifdef _WIN32
    ::SetWindowPos(reinterpret_cast<HWND>(winId()),
                   alwaysOnTop_ ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
#endif
}

void VideoViewWindow::setAlwaysOnTop(bool on) {
    if (alwaysOnTop_ == on) return;
    alwaysOnTop_ = on;
    fpslog::record("ontop", on ? 1 : 0);
    applyTopmost();
}

void VideoViewWindow::setFps(qint64 fpsX10) {
    if (fpsX10_ == fpsX10) return;
    fpsX10_ = fpsX10;
    // frame rate goes to the title bar
    setWindowTitle(QString("屏幕共享 - 观看画面  [%1 fps]").arg(fpsX10_ / 10.0, 0, 'f', 1));
}

// Fixed-width black translucent box with white text at the top-left.
// The number field is always 3 digits wide: shorter values are right-aligned,
// longer ones scroll through the field.
void VideoViewWindow::drawLatencyOverlay(QPainter& p) {
    const QFontMetrics fm(p.font());
    const qreal dpr = devicePixelRatioF();
    const int digitW = fm.horizontalAdvance(QLatin1Char('0'));
    const int numFieldW = digitW * 3;
    const QString suffix = QStringLiteral(" ms");
    const int padX = 8, padY = 4, margin = 10;

    // icon: three bars, tall -> short from left to right (replaces the "延迟"
    // label). The geometry is computed in *physical* pixels and rendered into a
    // small device-pixel image: painting straight at logical coordinates makes
    // the rasterizer round each bar edge independently, so under a fractional
    // DPR (e.g. 125%) the bars end up different widths.
    const int digitWDev = qMax(1, qRound(digitW * dpr));
    const int barWDev = qMax(4, digitWDev / 3);
    const int barGapDev = qMax(2, barWDev / 2);
    const int iconWDev = barWDev * 3 + barGapDev * 2;
    const int iconHDev = qMax(3, qRound(fm.height() * dpr));
    const int iconGapDev = qMax(4, digitWDev / 2);

    // Material Design semantic colors on a dark translucent chip.
    static const QColor kColors[3] = { QColor(0x03, 0xda, 0xc6),
                                       QColor(0xff, 0xab, 0x00),
                                       QColor(0xcf, 0x66, 0x79) };
    const int bucket = latencyMs_ < 100 ? 0 : (latencyMs_ < 500 ? 1 : 2);

    if (iconCacheKey_ != bucket || iconCache_.width() != iconWDev ||
        iconCache_.height() != iconHDev) {
        iconCache_ = QImage(iconWDev, iconHDev, QImage::Format_ARGB32_Premultiplied);
        iconCache_.fill(Qt::transparent);
        QPainter ip(&iconCache_);
        ip.setRenderHint(QPainter::Antialiasing, false);
        for (int i = 0; i < 3; ++i) {
            const int h = qMax(2, iconHDev * (3 - i) / 3); // 3/3, 2/3, 1/3
            ip.fillRect(QRect(i * (barWDev + barGapDev), iconHDev - h, barWDev, h),
                        kColors[bucket]);
        }
        iconCacheKey_ = bucket;
    }
    iconCache_.setDevicePixelRatio(dpr);

    const qreal iconW = iconWDev / dpr;
    const qreal iconGap = iconGapDev / dpr;

    const int boxW = qRound(iconW + iconGap) + numFieldW + fm.horizontalAdvance(suffix) + padX * 2;
    const int boxH = fm.height() + padY * 2;
    const QRect box(margin, margin, boxW, boxH); // top-left corner

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x21, 0x21, 0x21, 220));
    p.drawRoundedRect(QRectF(box), 12.0, 12.0);
    p.restore();
    p.drawImage(QPointF(box.left() + padX, box.top() + padY), iconCache_);

    p.setPen(Qt::white);
    const int textH = fm.height();
    const int textTop = box.top() + padY;
    int x = qRound(box.left() + padX + iconW + iconGap);

    const QString num = QString::number(latencyMs_);
    const QRect numRect(x, textTop, numFieldW, textH);
    if (num.size() <= 3) {
        p.drawText(numRect, Qt::AlignVCenter | Qt::AlignRight, num);
    } else {
        const int windows = num.size() - 3 + 1;
        const int off = windows > 0 ? (scrollOffset_ % windows) : 0;
        p.drawText(numRect, Qt::AlignVCenter | Qt::AlignLeft, num.mid(off, 3));
    }
    x += numFieldW;

    p.drawText(QRect(x, textTop, fm.horizontalAdvance(suffix), textH),
               Qt::AlignVCenter | Qt::AlignLeft, suffix);
}

void VideoViewWindow::paintEvent(QPaintEvent*) {
    QPainter p(this);

    if (frameScaled_.isNull()) {
        p.fillRect(rect(), QColor(0xfa, 0xfa, 0xfa));
        QFont waitingFont = font();
        waitingFont.setPointSizeF(12.0);
        p.setFont(waitingFont);
        p.setPen(QColor(0x75, 0x75, 0x75));
        p.drawText(rect(), Qt::AlignCenter, "等待画面...");
        return;
    }

    p.fillRect(rect(), QColor(0x00, 0x00, 0x00));
    p.drawPixmap(frameRect_.topLeft(), frameScaled_); // 1:1 blit
    drawLatencyOverlay(p);
}

void VideoViewWindow::closeEvent(QCloseEvent* e) {
    emit closedByUser();
    QWidget::closeEvent(e);
}
