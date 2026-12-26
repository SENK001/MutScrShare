#include <QApplication>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QIcon>
#include <QPalette>
#include <QStyleFactory>

#include "ui/MainWindow.h"

#ifndef APP_VERSION
#  define APP_VERSION "unknown"
#endif

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);

    // Material Design light theme (deterministic on Win10/Win11).
    QApplication::setStyle(QStyleFactory::create("Fusion"));
    const QString uiFamily = QFontDatabase::families().contains(QStringLiteral("Roboto"))
                                 ? QStringLiteral("Roboto")
                                 : QStringLiteral("Segoe UI");
    QFont uiFont(uiFamily);
    uiFont.setPointSizeF(uiFamily == QStringLiteral("Roboto") ? 9.5 : 9.0);
    uiFont.setStyleHint(QFont::SansSerif);
    QApplication::setFont(uiFont);
    QPalette pal = QApplication::palette();
    pal.setColor(QPalette::Window, QColor(0xfa, 0xfa, 0xfa));
    pal.setColor(QPalette::WindowText, QColor(0x21, 0x21, 0x21));
    pal.setColor(QPalette::Base, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::AlternateBase, QColor(0xf5, 0xf5, 0xf5));
    pal.setColor(QPalette::Text, QColor(0x21, 0x21, 0x21));
    pal.setColor(QPalette::Button, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ButtonText, QColor(0x21, 0x21, 0x21));
    pal.setColor(QPalette::Highlight, QColor(0x62, 0x00, 0xee));
    pal.setColor(QPalette::HighlightedText, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ToolTipBase, QColor(0xff, 0xff, 0xff));
    pal.setColor(QPalette::ToolTipText, QColor(0x21, 0x21, 0x21));
    pal.setColor(QPalette::PlaceholderText, QColor(0x9e, 0x9e, 0x9e));
    QApplication::setPalette(pal);
    QFile qss(QStringLiteral(":/ui/material.qss"));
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
