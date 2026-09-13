#include <QApplication>
#include <QIcon>

#include "ui/MainWindow.h"

#ifndef APP_VERSION
#  define APP_VERSION "unknown"
#endif

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("MutScrShare");
    QApplication::setOrganizationName("MutScrShare");
    QApplication::setApplicationVersion(APP_VERSION);
    // Embedded via res/app.qrc (AUTORCC), so it works from any directory.
    QApplication::setWindowIcon(QIcon(":/app.ico"));

    MainWindow w;
    w.show();
    return app.exec();
}
