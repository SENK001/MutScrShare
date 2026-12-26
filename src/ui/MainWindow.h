#pragma once
#include <QElapsedTimer>
#include <QMainWindow>

#include "capture/DxgiScreenCapture.h"
#include "codec/VideoEncoder.h"
#include "core/ScreenClient.h"
#include "core/ScreenServer.h"

class QComboBox;
class QLabel;
class QSpinBox;
class QCheckBox;
class QPushButton;
class QLineEdit;
class QTimer;
class QImage;
class QPlainTextEdit;
class QCloseEvent;
class VideoViewWindow;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

private slots:
    void onServerToggle();
    void onClientToggle();
    void refreshMonitors();
    void refreshInterfaces();
    void pullFrame();
    void log(const QString& msg);
    void updateStats();

private:
    void startViewer();
    void closeViewer();

protected:
    void closeEvent(QCloseEvent* e) override;

private:
    QComboBox*    monitorCombo_  = nullptr;
    QComboBox*    encoderCombo_  = nullptr;
    QComboBox*    resolutionCombo_ = nullptr;
    QComboBox*    srvNetIfCombo_ = nullptr; // share side outgoing interface
    QComboBox*    netIfCombo_    = nullptr; // watch side interface
    QSpinBox*     fpsSpin_       = nullptr;
    QSpinBox*     mbpsSpin_      = nullptr;
    QCheckBox*    hwDecodeCheck_ = nullptr;
    QLineEdit*    groupEdit_     = nullptr;
    QSpinBox*     portSpin_      = nullptr;
    QCheckBox*    cursorCheck_   = nullptr;
    QPushButton*  serverBtn_     = nullptr;
    QPushButton*  clientBtn_     = nullptr;
    QLabel*       statusLabel_   = nullptr;
    QLabel*       statsLabel_    = nullptr;
    VideoViewWindow* viewer_     = nullptr;
    QPlainTextEdit* logView_     = nullptr;
    QTimer*       statsTimer_    = nullptr;
    QTimer*       frameTimer_    = nullptr;

    ScreenServer server_;
    ScreenClient client_;

    // display-rate tracking (frames actually painted)
    QElapsedTimer displayClock_;
    qint64        lastDisplayedCount_ = 0;
    qint64        displayFpsX10_ = 0;
    qint64        displaySampleMs_ = 0;

    QVector<MonitorInfo> monitors_;
    QVector<QPair<QString, int>> interfaces_; // name -> interface index
};
