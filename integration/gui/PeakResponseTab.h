// PeakResponseTab.h - group control for the Automatic Peak-Demand Response
// Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836
//
// Enable/disable the automatic response, set the reserve (shed threshold =
// available generation - reserve) and the recovery margin, set the demand
// level of the smart meters, and watch demand, available generation, the
// feeders selected for shedding and the restoration status. Refreshed by a
// QTimer from coord_get_snapshot(), which only copies data under a mutex,
// so the GUI never blocks.
#pragma once

#include <QVector>
#include <QWidget>

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QPlainTextEdit;
class MeterDashboard;
class AspectImageWidget;

class LiveChart : public QWidget {
    Q_OBJECT
public:
    explicit LiveChart(QWidget *parent = nullptr);
    void setData(const QVector<double> &demand, const QVector<double> &available,
                 double threshold);
protected:
    void paintEvent(QPaintEvent *) override;
private:
    QVector<double> m_demand, m_available;
    double m_threshold = 0;
};

class PeakResponseTab : public QWidget {
    Q_OBJECT
public:
    PeakResponseTab(MeterDashboard *meters, const QString &graphPath,
                    QWidget *parent = nullptr);

public slots:
    void startEverything();     // base generation + meter pipeline
    void refresh();

private slots:
    void onMeterStatus(double demand, double connected, double served,
                       double curtailed, double forecast, const QString &feeders);

private:
    MeterDashboard *m_meters;
    QCheckBox      *m_enable;
    QDoubleSpinBox *m_reserve, *m_recovery, *m_scale;
    QLabel *m_demand, *m_available, *m_threshold, *m_status, *m_shed,
           *m_restore, *m_peak, *m_rc, *m_curtail, *m_metrics;
    LiveChart         *m_chart;
    AspectImageWidget *m_graph;
    QPlainTextEdit    *m_log;
    unsigned long      m_lastSeq = 0;
};
