#include <QApplication>

#include "ui/MainWindow.h"

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("MutScrShare");
    QApplication::setOrganizationName("MutScrShare");

    MainWindow w;
    w.show();
    return app.exec();
}
