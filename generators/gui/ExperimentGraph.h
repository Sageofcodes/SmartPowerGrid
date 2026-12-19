// ExperimentGraph.h - FCFS vs Priority graph drawn with QPainter
// Owner: Hamza (242812)
//
// The experiment runs on a std::thread (not the GUI thread); results are
// handed back with a queued invokeMethod, so the panel never freezes.
#pragma once

#include <QWidget>
#include <QVector>
#include <atomic>

class QComboBox;
class QPushButton;
class QLabel;

class ExperimentGraph : public QWidget {
    Q_OBJECT
public:
    explicit ExperimentGraph(QWidget *parent = nullptr);
    ~ExperimentGraph() override;

public slots:
    void runExperiment();

protected:
    void paintEvent(QPaintEvent *) override;

private:
    struct Row { int n; double fcfs[3]; double prio[3]; };  // all, crit, low
    void setResults(const QVector<Row> &rows);

    QVector<Row>  m_rows;
    int           m_metric = 0;       // 0 all, 1 critical, 2 low priority
    QComboBox    *m_metricBox;
    QPushButton  *m_runBtn;
    QLabel       *m_status;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_alive{true};
};
