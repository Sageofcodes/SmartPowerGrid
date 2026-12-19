// main.cpp - stand-alone window for the Distribution tab
// Owner: Umair Aslam (242791)
//
// In the integrated application the group's MainWindow adds
// `new DistributionTab` to the shared QTabWidget; this file only lets the
// module be built, demonstrated and tested on its own.
//
//   ./distribution_gui [-s assumed_supply_mw] [--demo] [--screenshot out.png]
//   --demo  queues 10 random operations and isolates feeder 6 after 0.5 s
#include "DistributionTab.h"

extern "C" {
#include "distribution.h"
}

#include <QApplication>
#include <QMainWindow>
#include <QTabWidget>
#include <QTimer>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QStringList args = app.arguments();
    double supply = 0;
    QByteArray shot;
    for (int i = 1; i + 1 < args.size(); i++) {
        if (args[i] == "-s") supply = args[i + 1].toDouble();
        if (args[i] == "--screenshot") shot = args[i + 1].toLocal8Bit();
    }

    QMainWindow win;
    win.setWindowTitle("Smart Power Grid Controller");
    auto *tabs = new QTabWidget;
    auto *dist = new DistributionTab(nullptr, supply);
    tabs->addTab(dist, "Distribution");
    win.setCentralWidget(tabs);
    win.resize(1280, 860);

    // Ctrl+C -> module's SIGINT handler -> notify pipe -> this signal
    QObject::connect(dist, &DistributionTab::shutdownRequested, &win, [&] {
        dist->shutdownModule();
        app.quit();
    });
    QObject::connect(&app, &QApplication::aboutToQuit, dist,
                     &DistributionTab::shutdownModule);
    win.show();

    if (args.contains("--demo")) {
        QTimer::singleShot(500, dist, [] {
            dist_submit_random_burst(10, 11);
            dist_inject_fault(6);
            dist_shed_stage();
        });
    }
    if (!shot.isEmpty()) {
        QTimer::singleShot(3200, &win, [&] {
            win.grab().save(QString::fromLocal8Bit(shot));
            app.quit();
        });
    }
    return app.exec();
}
