// main.cpp - stand-alone window for the Generators tab
// Owner: Hamza (242812)
//
// In the integrated application the group's MainWindow adds
// `new GeneratorsTab` as one tab of the shared QTabWidget; this file is only
// so the module can be built, demonstrated and tested on its own.
//
//   ./generators_gui [-c generators.conf] [--demo] [--screenshot out.png]
//   --demo  switches to Priority and requests every generator after 0.5 s
#include "GeneratorsTab.h"

extern "C" {
#include "generators.h"
}

#include <QApplication>
#include <QMainWindow>
#include <QScreen>
#include <QTabWidget>
#include <QTimer>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QByteArray config, shot;
    QStringList args = app.arguments();
    for (int i = 1; i + 1 < args.size(); i++) {
        if (args[i] == "-c") config = args[i + 1].toLocal8Bit();
        if (args[i] == "--screenshot") shot = args[i + 1].toLocal8Bit();
    }

    QMainWindow win;
    win.setWindowTitle("Smart Power Grid Controller");
    auto *tabs = new QTabWidget;
    auto *gen = new GeneratorsTab(nullptr, config.isEmpty() ? nullptr : config.constData());
    tabs->addTab(gen, "Generators");
    win.setCentralWidget(tabs);
    win.resize(1280, 860);

    // Ctrl+C in the terminal -> module's SIGINT handler -> notify pipe ->
    // this signal -> close the window -> module shuts down cleanly.
    QObject::connect(gen, &GeneratorsTab::shutdownRequested, &win, [&] {
        gen->shutdownModule();
        app.quit();
    });
    QObject::connect(&app, &QApplication::aboutToQuit, gen, &GeneratorsTab::shutdownModule);
    win.show();

    if (args.contains("--demo")) {
        QTimer::singleShot(500, gen, [] {
            gen_set_algorithm(SCHED_PRIORITY);
            gen_submit_random_burst(GEN_MAX_UNITS, 7);
        });
    }
    if (!shot.isEmpty()) {          // used to capture the report screenshot
        QTimer::singleShot(2600, &win, [&] {
            win.grab().save(QString::fromLocal8Bit(shot));
            app.quit();
        });
    }
    return app.exec();
}
