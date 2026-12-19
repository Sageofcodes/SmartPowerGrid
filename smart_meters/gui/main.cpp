// Stand-alone window for the Meters & Billing tab (Fahad, 242836).
// In the integrated application (../../integration) the same MeterDashboard
// widget is one tab of the shared main window.
#include "meter_dashboard.h"

#include <QApplication>
#include <QMainWindow>
#include <QTabWidget>

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QMainWindow window;
    window.setWindowTitle("Smart Power Grid — Smart Meters & Billing");
    auto *tabs = new QTabWidget(&window);
    auto *meters = new MeterDashboard(tabs);
    tabs->addTab(meters, "Meters && Billing");
    window.setCentralWidget(tabs);
    window.resize(1280, 820);
    QObject::connect(&app, &QApplication::aboutToQuit, meters, [meters] { meters->stopPipeline(3000); });
    window.show();
    return app.exec();
}
