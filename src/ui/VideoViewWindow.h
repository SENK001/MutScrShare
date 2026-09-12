#pragma once
#include <QWidget>
#include <QImage>
#include <QPixmap>

class QTimer;

// Standalone window that shows the received frame, keeping the aspect ratio
// and fitting the window. Closing the window emits closedByUser().
class VideoViewWindow : public QWidget {
    Q_OBJECT
public:
    explicit VideoViewWindow(QWidget* parent = nullptr);

    void setFrame(const QImage& img, quint32 latencyMs);
    void setFps(qint64 fpsX10);

signals:
    void closedByUser();

protected:
    void paintEvent(QPaintEvent*) override;
    void closeEvent(QCloseEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void showEvent(QShowEvent*) override;
    void contextMenuEvent(QContextMenuEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;

private:
    void rescaleToWindow();
    void drawLatencyOverlay(QPainter& p);
    void applyTopmost();
    void setAlwaysOnTop(bool on);
    void setFullScreenMode(bool on);

    QImage   lastImage_;
    QPixmap  frameScaled_;   // pre-scaled to the window size (physical pixels)
    QRect    frameRect_;
    quint32   latencyMs_ = 0;
    qint64    fpsX10_ = 0;
    qreal     lastLoggedDpr_ = 0;
    QTimer*   scrollTimer_ = nullptr;
    int       scrollOffset_ = 0; // marquee offset for latency > 3 digits
    QImage    iconCache_;        // latency bars, rendered on the physical pixel grid
    int       iconCacheKey_ = -1;
    bool      alwaysOnTop_ = false;
    bool      displayAffinityLogged_ = false;
};
