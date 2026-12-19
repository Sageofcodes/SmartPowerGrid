// GeneratorsTab.h - M7 Qt panel for the Generators module
// Owner: Hamza (242812)
//
// The panel never blocks: the module's threads write a byte to a notify
// pipe whenever state changes, a QSocketNotifier wakes the GUI thread,
// and the GUI copies a snapshot taken under the module mutex. Nothing in
// the GUI thread waits on a pipe, FIFO, semaphore or child process.
#pragma once

#include <QWidget>
#include <QVector>

class QLabel;
class QTableWidget;
class QListWidget;
class QPlainTextEdit;
class QComboBox;
class QSpinBox;
class QDoubleSpinBox;
class QSocketNotifier;
class QPushButton;
class ExperimentGraph;

class GeneratorsTab : public QWidget {
    Q_OBJECT
public:
    explicit GeneratorsTab(QWidget *parent = nullptr, const char *configPath = nullptr);
    ~GeneratorsTab() override;
    bool started() const { return m_started; }
    void shutdownModule();          // idempotent

signals:
    void shutdownRequested();       // SIGINT reached the module

private slots:
    void onNotify();
    void refresh();
    void onStart();
    void onStop();
    void onAlgo(int index);
    void onBurst();
    void onSigusr1();
    void onKillWorker();
    void onPeak();
    void onRelease();

private:
    void buildUi();
    QLabel *stat(const QString &caption, QLabel **value);

    bool              m_started = false;
    unsigned long     m_lastSeq = 0;
    QSocketNotifier  *m_notifier = nullptr;

    QLabel *m_available, *m_demand, *m_reserve, *m_standby, *m_worker,
           *m_dist, *m_usr1, *m_liveFcfs, *m_livePrio, *m_slots;
    QTableWidget   *m_units;
    QListWidget    *m_queue;
    QPlainTextEdit *m_log;
    QComboBox      *m_unitBox, *m_algoBox;
    QSpinBox       *m_prio;
    QDoubleSpinBox *m_deficit;
    ExperimentGraph *m_graph;
};
