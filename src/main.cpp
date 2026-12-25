#include <QApplication>
#include <QFile>
#include <QFont>
#include <QIcon>
#include <QPalette>
#include <QStyleFactory>

#include "ui/MainWindow.h"

#ifndef APP_VERSION
#  define APP_VERSION "unknown"
#endif

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);

    // Windows 10 Fluent inspired light theme (deterministic on Win10/Win11).
    QApplication::setStyle(QStyleFactory::create("Fusion"));
    QFont uiFont(QStringLiteral("Segoe UI"));
    uiFont.setPointSize(9);
    uiFont.setStyleHint(QFont::SansSerif);
    QApplication::setFont(uiFont);
    QPalette pal = QApplication::palette();
    pal.setColor(QPalette::Window, QColor(0xf3, 0xf3, 0xf3));
    pal.setColor(QPalette::WindowText, QColor(0x1f, 0x1f, 0x1f));
    pal.setColor(QPalette::Base, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::AlternateBase, QColor(0xf3, 0xf2, 0xf1));
    pal.setColor(QPalette::Text, QColor(0x1f, 0x1f, 0x1f));
    pal.setColor(QPalette::Button, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ButtonText, QColor(0x1f, 0x1f, 0x1f));
    pal.setColor(QPalette::Highlight, QColor(0x00, 0x78, 0xd4));
    pal.setColor(QPalette::HighlightedText, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ToolTipBase, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ToolTipText, QColor(0x1f, 0x1f, 0x1f));
    pal.setColor(QPalette::PlaceholderText, QColor(0xa1, 0x9f, 0x9d));
    QApplication::setPalette(pal);
    QFile qss(QStringLiteral(":/ui/win10.qss"));
    if (qss.open(QIODevice::ReadOnly | QIODevice::Text))
        app.setStyleSheet(QString::fromUtf8(qss.readAll()));

    QApplication::setApplicationName("MutScrShare");
    QApplication::setOrganizationName("MutScrShare");
    QApplication::setApplicationVersion(APP_VERSION);
    // Embedded via res/app.qrc (AUTORCC), so it works from any directory.
    QApplication::setWindowIcon(QIcon(":/app.ico"));

    MainWindow w;
    w.show();
    return app.exec();
}
