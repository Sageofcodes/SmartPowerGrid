// main.cpp - Smart Power Grid Controller: the shared Qt main window
// Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836
//
// One QTabWidget, one tab per module plus the group's Peak Response tab:
//   Generators       (Hamza)  in-process module, generators.c
//   Distribution     (Umair)  in-process module, distribution.c
//   Meters & Billing (Fahad)  meter_controller pipeline run with QProcess
//   Peak Response    (group)  coordinator + response_control process
//
// Start-up order: Generators, Distribution, coordinator (needs both).
// Shutdown order is the reverse, so every module restores the signal
// handlers it replaced, then all workers are reaped and all FIFOs removed.
// Ctrl+C in the terminal: the modules' SIGINT handlers wake the GUI through
// their notify pipes and the window closes cleanly.
//
//   ./grid_app [--demo] [--screenshot prefix]
#include "../../distribution/gui/DistributionTab.h"
#include "../../generators/gui/GeneratorsTab.h"
#include "../../smart_meters/gui/meter_dashboard.h"
#include "PeakResponseTab.h"

extern "C" {
#include "coordinator.h"
}

#include <QApplication>
#include <QDir>
#include <QMainWindow>
#include <QTabWidget>
#include <QTimer>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    const QStringList args = app.arguments();
    const QString root = QDir(QCoreApplication::applicationDirPath()).filePath("../..");
    const QByteArray conf = QDir(root).filePath("generators/generators.conf").toLocal8Bit();

    QMainWindow win;
    win.setWindowTitle("Smart Power Grid Controller");
    auto *tabs = new QTabWidget;

    auto *gen = new GeneratorsTab(nullptr, conf.constData());
    auto *dist = new DistributionTab(nullptr);
    auto *meters = new MeterDashboard(nullptr, QDir(root).filePath("smart_meters"));
    if (coord_init(nullptr) != 0)
        qWarning("coordinator failed to start (is response_control built?)");
    auto *peak = new PeakResponseTab(
        meters, QDir(root).filePath("integration/results/peak_response.png"));

    tabs->addTab(gen, "Generators");
    tabs->addTab(dist, "Distribution");
    tabs->addTab(meters, "Meters && Billing");
    tabs->addTab(peak, "Peak Response (group)");
    win.setCentralWidget(tabs);
    win.resize(1320, 900);

    bool stopped = false;
    auto shutdownAll = [&] {
        if (stopped)
            return;
        stopped = true;
        coord_shutdown();             // stop decisions, reap response_control
        meters->stopPipeline(5000);   // SIGINT to meter_controller, wait for it
        dist->shutdownModule();       // reverse order of init
        gen->shutdownModule();
    };
    auto quit = [&] { shutdownAll(); app.quit(); };
    QObject::connect(gen, &GeneratorsTab::shutdownRequested, &app, quit);
    QObject::connect(dist, &DistributionTab::shutdownRequested, &app, quit);
    QObject::connect(&app, &QApplication::aboutToQuit, &app, shutdownAll);
    win.show();

    if (args.contains("--demo")) {   // start everything and enable the response
        QTimer::singleShot(300, peak, [peak] { peak->startEverything(); });
        QTimer::singleShot(6500, peak, [] { coord_set_enabled(1); });
    }
    int i = args.indexOf("--screenshot");
    if (i > 0 && i + 1 < args.size()) {   // one PNG per tab, then quit
        const QString prefix = args[i + 1];
        QTimer::singleShot(args.contains("--demo") ? 14000 : 3000, &win, [&, prefix] {
            for (int t = 0; t < tabs->count(); t++) {
                tabs->setCurrentIndex(t);
                win.grab().save(QString("%1_%2.png").arg(prefix).arg(t + 1));
            }
            quit();
        });
    }
    return app.exec();
}
