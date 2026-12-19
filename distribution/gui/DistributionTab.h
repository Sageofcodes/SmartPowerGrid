// DistributionTab.h - M7 Qt panel for the Distribution Controller module
// Owner: Umair Aslam (242791)
//
// Non-blocking: module threads and signal handlers write a byte to a notify
// pipe; a QSocketNotifier wakes the GUI thread, which copies a snapshot
// taken under the module mutex. The GUI never waits on a pipe, FIFO,
// semaphore or child process (requests use sem_trywait inside the module).
#pragma once

#include <QWidget>

class QLabel;
class QTableWidget;
class QListWidget;
class QPlainTextEdit;
class QComboBox;
class QDoubleSpinBox;
class QSocketNotifier;
class DistExperimentGraph;

class DistributionTab : public QWidget {
    Q_OBJECT
public:
    explicit DistributionTab(QWidget *parent = nullptr, double assumedSupplyMw = 0);
    ~DistributionTab() override;
    bool started() const { return m_started; }
    void shutdownModule();            // idempotent

signals:
    void shutdownRequested();         // SIGINT reached the module

private slots:
    void onNotify();
    void refresh();

private:
    void buildUi();
    int  selectedFeeder() const;

    bool             m_started = false;
    unsigned long    m_lastSeq = 0;
    QSocketNotifier *m_notifier = nullptr;

    QLabel *m_supply, *m_demand, *m_alloc, *m_unserved, *m_gen, *m_meter,
           *m_queueLbl, *m_crew, *m_liveRR, *m_liveSJF, *m_counts;
    QTableWidget   *m_feeders;
    QListWidget    *m_queue;
    QPlainTextEdit *m_log;
    QComboBox      *m_feederBox, *m_opBox, *m_algoBox;
    QDoubleSpinBox *m_assumed;
    DistExperimentGraph *m_graph;
};
