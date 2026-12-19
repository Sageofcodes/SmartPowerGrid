#ifndef METER_DASHBOARD_H
#define METER_DASHBOARD_H

#include <QMap>
#include <QPixmap>
#include <QProcess>
#include <QString>
#include <QWidget>

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QPaintEvent;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

// Resizable image widget that paints a QPixmap centered while preserving its
// aspect ratio, or displays a clear error message if the image cannot be loaded.
class AspectImageWidget : public QWidget {
    Q_OBJECT

public:
    explicit AspectImageWidget(QWidget *parent = nullptr);

    bool loadImage(const QString &imagePath);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QPixmap m_pixmap;
    QString m_errorText;
};

// Meters & Billing tab. A QWidget so it can be one tab of the shared main
// window. It runs build/meter_controller with QProcess (so the GUI thread never
// blocks on pipes, FIFOs or waitpid) and parses the pipeline's output.
class MeterDashboard : public QWidget {
    Q_OBJECT

public:
    // projectRoot: the smart_meters/ folder; empty = find it automatically.
    explicit MeterDashboard(QWidget *parent = nullptr, const QString &projectRoot = QString());
    ~MeterDashboard() override;

    bool isRunning() const;

public slots:
    void startPipeline();               // same as pressing Start
    void stopPipeline(int waitMs = 0);  // SIGINT; optionally wait for exit
    void setDemandScale(double scale);  // sent to the controller's stdin

signals:
    // One per round in continuous mode: aggregated demand and curtailment.
    void gridStatus(double demandMw, double connectedMw, double servedMw,
                    double curtailedMw, double forecastMw, const QString &feeders);

private slots:
    void onStartClicked();
    void onStopClicked();
    void onProcessStarted();
    void onReadyReadStandardOutput();
    void onReadyReadStandardError();
    void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onProcessError(QProcess::ProcessError error);

private:
    void setupUi();
    void resetRunDisplay();
    void updateStatus(const QString &text, const QString &colorHex);
    void updateSummaryLabels(int count, double totalAmount);
    void updateCustomerRow(int meterId, int readings, double kwh, double amount);
    void processOutputBuffer(QString &buffer, bool isStderr);
    void handleOutputLine(const QString &line, bool isStderr);
    QString resolveProjectRoot(const QString &given) const;
    bool sendSigintToController();

    QString m_projectRoot;
    QStringList m_lastArgs;
    QProcess *m_process = nullptr;
    QString m_stdoutBuffer;
    QString m_stderrBuffer;

    bool m_stopRequested = false;
    int m_parsedReadings = 0;
    double m_runningTotal = 0.0;

    QPushButton *m_startButton = nullptr;
    QPushButton *m_stopButton = nullptr;
    QLabel *m_statusLabel = nullptr;
    QLabel *m_countValueLabel = nullptr;
    QLabel *m_totalBillValueLabel = nullptr;
    QTableWidget *m_readingsTable = nullptr;   // one row per customer (meter)
    QMap<int, int> m_customerRow;              // meter id -> table row
    QCheckBox *m_continuousBox = nullptr;
    QDoubleSpinBox *m_scaleSpin = nullptr;
    QLabel *m_gridLabel = nullptr;
    QPlainTextEdit *m_invoicesEdit = nullptr;
    QPlainTextEdit *m_logEdit = nullptr;
    AspectImageWidget *m_graphWidget = nullptr;
};

#endif // METER_DASHBOARD_H
