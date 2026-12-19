// DistExperimentGraph.h - Round Robin vs SJF graph drawn with QPainter
// Owner: Umair Aslam (242791)
//
// The experiment runs on a std::thread; results come back through a
// queued invokeMethod, so the GUI thread never blocks.
#pragma once

#include <QVector>
#include <QWidget>
#include <atomic>

class QComboBox;
class QPushButton;
class QLabel;

class DistExperimentGraph : public QWidget {
    Q_OBJECT
public:
    explicit DistExperimentGraph(QWidget *parent = nullptr);
    ~DistExperimentGraph() override;

public slots:
    void runExperiment();

protected:
    void paintEvent(QPaintEvent *) override;

private:
    struct Row { int n; double rr[2]; double sjf[2]; };   // wait, response
    void setResults(const QVector<Row> &rows);

    QVector<Row>  m_rows;
    int           m_metric = 0;
    QComboBox    *m_metricBox;
    QPushButton  *m_runBtn;
    QLabel       *m_status;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_alive{true};
};
