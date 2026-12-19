#include "meter_dashboard.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QDoubleSpinBox>
#include <QFont>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPainter>
#include <QPaintEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSplitter>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/types.h>

AspectImageWidget::AspectImageWidget(QWidget *parent)
    : QWidget(parent) {
    setMinimumSize(360, 240);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

bool AspectImageWidget::loadImage(const QString &imagePath) {
    QFileInfo info(imagePath);
    if (!info.exists() || !info.isFile()) {
        m_pixmap = QPixmap();
        m_errorText = QString("Scheduling graph not found:\n%1\n\nRun 'make schedule' in smart_meters/ to generate it.")
                          .arg(imagePath);
        update();
        return false;
    }

    QPixmap loaded;
    if (!loaded.load(imagePath) || loaded.isNull()) {
        m_pixmap = QPixmap();
        m_errorText = QString("Failed to decode scheduling graph image:\n%1").arg(imagePath);
        update();
        return false;
    }

    m_pixmap = loaded;
    m_errorText.clear();
    update();
    return true;
}

QSize AspectImageWidget::sizeHint() const {
    return QSize(560, 360);
}

void AspectImageWidget::paintEvent(QPaintEvent *event) {
    Q_UNUSED(event);

    QPainter painter(this);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.fillRect(rect(), QColor("#ffffff"));

    if (!m_pixmap.isNull()) {
        const QRect avail = rect().adjusted(8, 8, -8, -8);
        if (avail.width() > 0 && avail.height() > 0) {
            const QPixmap scaled = m_pixmap.scaled(avail.size(),
                                                   Qt::KeepAspectRatio,
                                                   Qt::SmoothTransformation);
            const int x = avail.x() + (avail.width() - scaled.width()) / 2;
            const int y = avail.y() + (avail.height() - scaled.height()) / 2;
            painter.drawPixmap(x, y, scaled);
        }
        return;
    }

    painter.setPen(QColor("#b91c1c"));
    painter.drawText(rect().adjusted(16, 16, -16, -16),
                     Qt::AlignCenter | Qt::TextWordWrap,
                     m_errorText.isEmpty() ? QString("No scheduling graph loaded.") : m_errorText);
}

MeterDashboard::MeterDashboard(QWidget *parent, const QString &projectRoot)
    : QWidget(parent),
      m_projectRoot(resolveProjectRoot(projectRoot)),
      m_process(new QProcess(this)) {
    m_process->setProcessChannelMode(QProcess::SeparateChannels);

    setupUi();

    connect(m_startButton, &QPushButton::clicked, this, &MeterDashboard::onStartClicked);
    connect(m_stopButton, &QPushButton::clicked, this, &MeterDashboard::onStopClicked);

    connect(m_process, &QProcess::started, this, &MeterDashboard::onProcessStarted);
    connect(m_process, &QProcess::readyReadStandardOutput,
            this, &MeterDashboard::onReadyReadStandardOutput);
    connect(m_process, &QProcess::readyReadStandardError,
            this, &MeterDashboard::onReadyReadStandardError);
    connect(m_process, &QProcess::finished, this, &MeterDashboard::onProcessFinished);
    connect(m_process, &QProcess::errorOccurred, this, &MeterDashboard::onProcessError);

    const QString graphPath = QDir(m_projectRoot).filePath("results/scheduling_comparison.png");
    if (!m_graphWidget->loadImage(graphPath)) {
        m_logEdit->appendPlainText(QString("[gui] Warning: unable to load %1").arg(graphPath));
    }
}

MeterDashboard::~MeterDashboard() {
    stopPipeline(3000);
    if (m_process != nullptr && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
        m_process->waitForFinished(1000);
    }
}

bool MeterDashboard::isRunning() const {
    return m_process != nullptr && m_process->state() != QProcess::NotRunning;
}

void MeterDashboard::startPipeline() { onStartClicked(); }

// SIGINT to meter_controller; with waitMs > 0 also wait for it to exit (used at
// application shutdown so its children are reaped and its FIFOs removed).
void MeterDashboard::stopPipeline(int waitMs) {
    if (!isRunning()) {
        return;
    }
    m_stopRequested = true;
    m_stopButton->setEnabled(false);
    updateStatus("Stopping (SIGINT sent)...", "#b45309");
    sendSigintToController();
    if (waitMs > 0) {
        m_process->waitForFinished(waitMs);
    }
}

void MeterDashboard::setDemandScale(double scale) {
    if (m_scaleSpin->value() != scale) {
        m_scaleSpin->setValue(scale);   // re-enters through valueChanged
        return;
    }
    if (m_process->state() == QProcess::Running) {
        m_process->write(QString("scale %1\n").arg(scale, 0, 'f', 2).toUtf8());
    }
}

QString MeterDashboard::resolveProjectRoot(const QString &given) const {
    if (!given.isEmpty()) {
        return QDir(given).absolutePath();
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir::cleanPath(QDir(appDir).filePath("../smart_meters")),     // integration/
        QDir::cleanPath(QDir(appDir).filePath("../../smart_meters")),
        QDir::cleanPath(QDir(appDir).filePath("..")),
        QDir::cleanPath(appDir),
        QDir::currentPath(),
        QDir::cleanPath(QDir(QDir::currentPath()).filePath("..")),
        QDir::cleanPath(QDir(QDir::currentPath()).filePath("smart_meters")),
    };

    for (const QString &candidate : candidates) {
        const QDir dir(candidate);
        if (QFileInfo::exists(dir.filePath("build/meter_controller")) ||
            QFileInfo::exists(dir.filePath("results/scheduling_comparison.png"))) {
            return dir.absolutePath();
        }
    }
    return QDir::cleanPath(QDir(appDir).filePath(".."));
}

void MeterDashboard::setupUi() {
    QWidget *central = this;
    auto *rootLayout = new QVBoxLayout(central);
    rootLayout->setContentsMargins(12, 12, 12, 12);
    rootLayout->setSpacing(10);

    // Top control bar
    auto *controlsGroup = new QGroupBox("Controller Pipeline Controls", central);
    auto *controlsLayout = new QHBoxLayout(controlsGroup);

    m_startButton = new QPushButton("Start Pipeline", controlsGroup);
    m_startButton->setMinimumWidth(140);
    m_stopButton = new QPushButton("Stop (SIGINT)", controlsGroup);
    m_stopButton->setMinimumWidth(140);
    m_stopButton->setEnabled(false);

    auto *statusTitle = new QLabel("Process Status:", controlsGroup);
    m_statusLabel = new QLabel("Idle", controlsGroup);
    m_statusLabel->setMinimumWidth(260);
    updateStatus("Idle", "#374151");

    m_continuousBox = new QCheckBox("Continuous (integrated) mode", controlsGroup);
    m_continuousBox->setChecked(true);
    m_continuousBox->setToolTip("12 meters, readings every second, linked to Distribution and Generators");
    m_scaleSpin = new QDoubleSpinBox(controlsGroup);
    m_scaleSpin->setRange(0.0, 5.0);
    m_scaleSpin->setSingleStep(0.05);
    m_scaleSpin->setValue(1.0);
    m_scaleSpin->setPrefix("demand x");
    connect(m_scaleSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this](double v) { setDemandScale(v); });

    controlsLayout->addWidget(m_startButton);
    controlsLayout->addWidget(m_stopButton);
    controlsLayout->addWidget(m_continuousBox);
    controlsLayout->addWidget(m_scaleSpin);
    controlsLayout->addSpacing(16);
    controlsLayout->addWidget(statusTitle);
    controlsLayout->addWidget(m_statusLabel);
    controlsLayout->addStretch(1);

    rootLayout->addWidget(controlsGroup);

    // Main horizontal splitter: Left (Billing & Readings) | Right (Graph & Output)
    auto *mainSplitter = new QSplitter(Qt::Horizontal, central);

    // Left panel
    auto *leftWidget = new QWidget(mainSplitter);
    auto *leftLayout = new QVBoxLayout(leftWidget);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(10);

    // Billing summary group
    auto *summaryGroup = new QGroupBox("Billing Summary", leftWidget);
    auto *summaryLayout = new QHBoxLayout(summaryGroup);

    auto *countTitle = new QLabel("Total Processed Readings:", summaryGroup);
    m_countValueLabel = new QLabel("0", summaryGroup);
    QFont boldFont = m_countValueLabel->font();
    boldFont.setPointSize(boldFont.pointSize() + 2);
    boldFont.setBold(true);
    m_countValueLabel->setFont(boldFont);

    auto *totalTitle = new QLabel("Total Billing Amount:", summaryGroup);
    m_totalBillValueLabel = new QLabel("$0.00", summaryGroup);
    m_totalBillValueLabel->setFont(boldFont);
    m_totalBillValueLabel->setStyleSheet("color: #047857;");

    summaryLayout->addWidget(countTitle);
    summaryLayout->addWidget(m_countValueLabel);
    summaryLayout->addSpacing(24);
    summaryLayout->addWidget(totalTitle);
    summaryLayout->addWidget(m_totalBillValueLabel);
    summaryLayout->addStretch(1);
    leftLayout->addWidget(summaryGroup);

    // Aggregated demand / curtailment (Fahad's part of the extra feature)
    auto *gridGroup = new QGroupBox("Aggregated Demand && Curtailment", leftWidget);
    auto *gridLayout = new QVBoxLayout(gridGroup);
    m_gridLabel = new QLabel("Start the pipeline in continuous mode to see live demand.", gridGroup);
    m_gridLabel->setWordWrap(true);
    m_gridLabel->setTextFormat(Qt::RichText);
    gridLayout->addWidget(m_gridLabel);
    leftLayout->addWidget(gridGroup);

    // Meter readings table
    auto *tableGroup = new QGroupBox("Customer Billing Summary (per meter)", leftWidget);
    auto *tableLayout = new QVBoxLayout(tableGroup);
    m_readingsTable = new QTableWidget(0, 4, tableGroup);
    m_readingsTable->setHorizontalHeaderLabels(
        {"Meter ID", "Readings", "Consumption (kWh)", "Amount Due ($)"});
    m_readingsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_readingsTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_readingsTable->setAlternatingRowColors(true);
    m_readingsTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_readingsTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_readingsTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_readingsTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    m_readingsTable->verticalHeader()->setVisible(false);
    tableLayout->addWidget(m_readingsTable);
    leftLayout->addWidget(tableGroup, 3);

    // Individual invoices panel
    auto *invoicesGroup = new QGroupBox("Individual Meter Invoices", leftWidget);
    auto *invoicesLayout = new QVBoxLayout(invoicesGroup);
    m_invoicesEdit = new QPlainTextEdit(invoicesGroup);
    m_invoicesEdit->setReadOnly(true);
    QFont monoFont("Monospace");
    monoFont.setStyleHint(QFont::TypeWriter);
    m_invoicesEdit->setFont(monoFont);
    m_invoicesEdit->setMaximumBlockCount(400);   // continuous mode: keep the latest
    invoicesLayout->addWidget(m_invoicesEdit);
    leftLayout->addWidget(invoicesGroup, 2);

    // Right panel
    auto *rightSplitter = new QSplitter(Qt::Vertical, mainSplitter);

    auto *graphGroup = new QGroupBox("Scheduling Comparison (SRTF vs HRRN)", rightSplitter);
    auto *graphLayout = new QVBoxLayout(graphGroup);
    m_graphWidget = new AspectImageWidget(graphGroup);
    graphLayout->addWidget(m_graphWidget);

    auto *logGroup = new QGroupBox("Controller && Worker Output Log", rightSplitter);
    auto *logLayout = new QVBoxLayout(logGroup);
    m_logEdit = new QPlainTextEdit(logGroup);
    m_logEdit->setReadOnly(true);
    m_logEdit->setFont(monoFont);
    m_logEdit->setMaximumBlockCount(1500);
    logLayout->addWidget(m_logEdit);

    rightSplitter->setStretchFactor(0, 3);
    rightSplitter->setStretchFactor(1, 2);

    mainSplitter->addWidget(leftWidget);
    mainSplitter->addWidget(rightSplitter);
    mainSplitter->setStretchFactor(0, 1);
    mainSplitter->setStretchFactor(1, 1);

    rootLayout->addWidget(mainSplitter, 1);
}

void MeterDashboard::resetRunDisplay() {
    m_stdoutBuffer.clear();
    m_stderrBuffer.clear();
    m_stopRequested = false;
    m_parsedReadings = 0;
    m_runningTotal = 0.0;

    m_readingsTable->setRowCount(0);
    m_customerRow.clear();
    m_invoicesEdit->clear();
    m_logEdit->clear();
    updateSummaryLabels(0, 0.0);
}

void MeterDashboard::updateStatus(const QString &text, const QString &colorHex) {
    m_statusLabel->setText(text);
    m_statusLabel->setStyleSheet(
        QString("font-weight: bold; color: %1; padding: 3px 8px; "
                "border: 1px solid %1; border-radius: 4px;")
            .arg(colorHex));
}

void MeterDashboard::updateSummaryLabels(int count, double totalAmount) {
    m_countValueLabel->setText(QString::number(count));
    m_totalBillValueLabel->setText(QString("$%1").arg(totalAmount, 0, 'f', 2));
}

void MeterDashboard::updateCustomerRow(int meterId, int readings, double kwh, double amount) {
    int row = m_customerRow.value(meterId, -1);
    if (row < 0) {
        row = m_readingsTable->rowCount();
        m_readingsTable->insertRow(row);
        m_customerRow.insert(meterId, row);
        for (int col = 0; col < 4; col++) {
            auto *item = new QTableWidgetItem;
            item->setTextAlignment(col == 0 ? Qt::AlignCenter : Qt::AlignRight | Qt::AlignVCenter);
            m_readingsTable->setItem(row, col, item);
        }
    }
    m_readingsTable->item(row, 0)->setText(QString::number(meterId));
    m_readingsTable->item(row, 1)->setText(QString::number(readings));
    m_readingsTable->item(row, 2)->setText(QString::number(kwh, 'f', 2));
    m_readingsTable->item(row, 3)->setText(QString("$%1").arg(amount, 0, 'f', 2));
}

bool MeterDashboard::sendSigintToController() {
    if (m_process == nullptr || m_process->state() != QProcess::Running) {
        return false;
    }

    const qint64 pid = m_process->processId();
    if (pid <= 0) {
        m_logEdit->appendPlainText("[gui] Error: invalid controller PID for SIGINT");
        return false;
    }

    if (::kill(static_cast<pid_t>(pid), SIGINT) == -1) {
        m_logEdit->appendPlainText(
            QString("[gui] Error sending SIGINT to PID %1: %2")
                .arg(pid)
                .arg(QString::fromLocal8Bit(std::strerror(errno))));
        return false;
    }

    m_logEdit->appendPlainText(QString("[gui] Sent SIGINT to meter_controller (PID %1)").arg(pid));
    return true;
}

void MeterDashboard::onStartClicked() {
    if (m_process->state() != QProcess::NotRunning) {
        m_logEdit->appendPlainText("[gui] Controller is already running; ignoring Start.");
        return;
    }

    const QString controllerPath = QDir(m_projectRoot).filePath("build/meter_controller");
    const QFileInfo controllerInfo(controllerPath);
    if (!controllerInfo.exists() || !controllerInfo.isExecutable()) {
        updateStatus("Error: Executable Missing", "#b91c1c");
        m_logEdit->appendPlainText(
            QString("[gui] Cannot launch %1 (missing or not executable). Run 'make' in smart_meters/.")
                .arg(controllerPath));
        return;
    }

    resetRunDisplay();

    m_startButton->setEnabled(false);
    m_stopButton->setEnabled(false);
    updateStatus("Starting...", "#1d4ed8");

    m_process->setWorkingDirectory(m_projectRoot);
    m_lastArgs = m_continuousBox->isChecked()
                     ? QStringList{"--continuous", "--interval-ms", "1000", "--scale",
                                   QString::number(m_scaleSpin->value(), 'f', 2)}
                     : QStringList{"--delay-ms", "500"};
    m_process->start(controllerPath, m_lastArgs);
}

void MeterDashboard::onStopClicked() {
    if (m_process->state() != QProcess::Running) {
        return;
    }

    m_stopRequested = true;
    m_stopButton->setEnabled(false);
    updateStatus("Stopping (SIGINT sent)...", "#b45309");
    sendSigintToController();
}

void MeterDashboard::onProcessStarted() {
    const qint64 pid = m_process->processId();
    m_startButton->setEnabled(false);
    m_stopButton->setEnabled(true);
    updateStatus(QString("Running (PID %1)").arg(pid), "#1d4ed8");
    m_logEdit->appendPlainText(
        QString("[gui] Launched build/meter_controller %1 (PID %2)").arg(m_lastArgs.join(' ')).arg(pid));
}

void MeterDashboard::onReadyReadStandardOutput() {
    m_stdoutBuffer.append(QString::fromUtf8(m_process->readAllStandardOutput()));
    processOutputBuffer(m_stdoutBuffer, false);
}

void MeterDashboard::onReadyReadStandardError() {
    m_stderrBuffer.append(QString::fromUtf8(m_process->readAllStandardError()));
    processOutputBuffer(m_stderrBuffer, true);
}

void MeterDashboard::processOutputBuffer(QString &buffer, bool isStderr) {
    int newlineIdx = -1;
    while ((newlineIdx = buffer.indexOf('\n')) != -1) {
        QString line = buffer.left(newlineIdx);
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        buffer.remove(0, newlineIdx + 1);
        if (!line.isEmpty()) {
            handleOutputLine(line, isStderr);
        }
    }
}

void MeterDashboard::handleOutputLine(const QString &line, bool isStderr) {
    m_logEdit->appendPlainText(isStderr ? QString("[stderr] %1").arg(line) : line);

    if (isStderr) {
        return;
    }

    static const QRegularExpression invoiceRe(
        R"(^\[billing_worker\]\s+Meter\s+(\d+)\s+\|\s+Consumption:\s+([0-9]+(?:\.[0-9]+)?)\s+kWh\s+\|\s+Rate:\s+\$([0-9]+(?:\.[0-9]+)?)/kWh\s+\|\s+Bill:\s+\$([0-9]+(?:\.[0-9]+)?)$)");
    const QRegularExpressionMatch invoiceMatch = invoiceRe.match(line);
    if (invoiceMatch.hasMatch()) {
        const QString meterId = invoiceMatch.captured(1);
        const double consumption = invoiceMatch.captured(2).toDouble();
        const double rate = invoiceMatch.captured(3).toDouble();
        const double bill = invoiceMatch.captured(4).toDouble();

        m_invoicesEdit->appendPlainText(
            QString("INVOICE #%1 | Meter %2 | %3 kWh @ $%4/kWh | Amount Due: $%5")
                .arg(m_parsedReadings + 1)
                .arg(meterId)
                .arg(consumption, 0, 'f', 2)
                .arg(rate, 0, 'f', 2)
                .arg(bill, 0, 'f', 2));

        m_parsedReadings++;
        m_runningTotal += bill;
        updateSummaryLabels(m_parsedReadings, m_runningTotal);
        return;
    }

    // Per-customer totals from the detached reporter thread.
    static const QRegularExpression customerRe(
        R"(^\[billing_worker\]\s+\[Customer\]\s+Meter\s+(\d+)\s+\|\s+readings\s+(\d+)\s+\|\s+([0-9.]+)\s+kWh\s+\|\s+\$([0-9.]+)$)");
    const QRegularExpressionMatch customerMatch = customerRe.match(line);
    if (customerMatch.hasMatch()) {
        updateCustomerRow(customerMatch.captured(1).toInt(), customerMatch.captured(2).toInt(),
                          customerMatch.captured(3).toDouble(), customerMatch.captured(4).toDouble());
        return;
    }

    // One status line per round in continuous mode.
    static const QRegularExpression gridRe(
        R"(^\[controller\] \[Grid\] round=\d+ demand=([0-9.]+) connected=([0-9.]+) served=([0-9.]+) curtailed=([0-9.]+) trend=(-?[0-9.]+) forecast=([0-9.]+) scale=[0-9.]+ dist=(\d) gen=(\d) feeders=(\S+)$)");
    const QRegularExpressionMatch gridMatch = gridRe.match(line);
    if (gridMatch.hasMatch()) {
        const double demand = gridMatch.captured(1).toDouble();
        const double connected = gridMatch.captured(2).toDouble();
        const double served = gridMatch.captured(3).toDouble();
        const double curtailed = gridMatch.captured(4).toDouble();
        const double trend = gridMatch.captured(5).toDouble();
        const double forecast = gridMatch.captured(6).toDouble();
        const QString feeders = gridMatch.captured(9);
        const double pct = demand > 0.0 ? 100.0 * curtailed / demand : 0.0;
        m_gridLabel->setText(
            QString("<b>Customer demand:</b> %1 MW &nbsp; <b>On grid:</b> %2 MW &nbsp; "
                    "<b>Served:</b> %3 MW<br><b>Curtailed:</b> <span style='color:%4'>%5 MW (%6%)</span>"
                    " &nbsp; <b>Trend:</b> %7 MW/min &nbsp; <b>Forecast:</b> %8 MW<br>"
                    "<b>Feeders:</b> %9<br><b>Links:</b> Distribution %10, Generators %11")
                .arg(demand, 0, 'f', 0).arg(connected, 0, 'f', 0).arg(served, 0, 'f', 0)
                .arg(curtailed > 0.5 ? "#b91c1c" : "#047857").arg(curtailed, 0, 'f', 0)
                .arg(pct, 0, 'f', 1).arg(trend, 0, 'f', 1).arg(forecast, 0, 'f', 0)
                .arg(QString(feeders).replace(',', ", "))
                .arg(gridMatch.captured(7) == "1" ? "connected" : "no data")
                .arg(gridMatch.captured(8) == "1" ? "connected" : "no reader"));
        emit gridStatus(demand, connected, served, curtailed, forecast, feeders);
        return;
    }

    static const QRegularExpression summaryRe(
        R"(^\[billing_worker\]\s+Processed\s+(\d+)\s+records\s+\|\s+Total Billing Amount:\s+\$([0-9]+(?:\.[0-9]+)?)$)");
    const QRegularExpressionMatch summaryMatch = summaryRe.match(line);
    if (summaryMatch.hasMatch()) {
        const int totalCount = summaryMatch.captured(1).toInt();
        const double totalAmount = summaryMatch.captured(2).toDouble();
        m_parsedReadings = totalCount;
        m_runningTotal = totalAmount;
        updateSummaryLabels(totalCount, totalAmount);

        m_invoicesEdit->appendPlainText(
            QString("------------------------------------------\n"
                    "SUMMARY: %1 invoices processed | Total Due: $%2")
                .arg(totalCount)
                .arg(totalAmount, 0, 'f', 2));
    }
}

void MeterDashboard::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    // Flush any remaining buffered output before updating final status.
    m_stdoutBuffer.append(QString::fromUtf8(m_process->readAllStandardOutput()));
    m_stderrBuffer.append(QString::fromUtf8(m_process->readAllStandardError()));
    if (!m_stdoutBuffer.isEmpty() && !m_stdoutBuffer.endsWith('\n')) {
        m_stdoutBuffer.append('\n');
    }
    if (!m_stderrBuffer.isEmpty() && !m_stderrBuffer.endsWith('\n')) {
        m_stderrBuffer.append('\n');
    }
    processOutputBuffer(m_stdoutBuffer, false);
    processOutputBuffer(m_stderrBuffer, true);

    m_startButton->setEnabled(true);
    m_stopButton->setEnabled(false);

    if (exitStatus == QProcess::CrashExit) {
        updateStatus(QString("Crashed (code %1)").arg(exitCode), "#b91c1c");
        m_logEdit->appendPlainText(QString("[gui] Controller crashed (code %1)").arg(exitCode));
    } else if (m_stopRequested && exitCode == 0) {
        updateStatus("Stopped Gracefully (Exit 0)", "#b45309");
        m_logEdit->appendPlainText("[gui] Graceful SIGINT shutdown completed (exit 0)");
    } else if (exitCode == 0) {
        updateStatus("Completed (Exit 0)", "#047857");
        m_logEdit->appendPlainText("[gui] Controller exited normally (exit 0)");
    } else {
        updateStatus(QString("Exited with Error (%1)").arg(exitCode), "#b91c1c");
        m_logEdit->appendPlainText(QString("[gui] Controller exited with status %1").arg(exitCode));
    }
}

void MeterDashboard::onProcessError(QProcess::ProcessError error) {
    m_startButton->setEnabled(true);
    m_stopButton->setEnabled(false);

    QString desc;
    switch (error) {
    case QProcess::FailedToStart:
        desc = "Failed to start meter_controller";
        break;
    case QProcess::Crashed:
        desc = "meter_controller crashed unexpectedly";
        break;
    case QProcess::Timedout:
        desc = "meter_controller timed out";
        break;
    case QProcess::WriteError:
        desc = "Write error communicating with meter_controller";
        break;
    case QProcess::ReadError:
        desc = "Read error reading meter_controller output";
        break;
    default:
        desc = "Unknown QProcess error";
        break;
    }

    updateStatus(QString("Error: %1").arg(desc), "#b91c1c");
    m_logEdit->appendPlainText(
        QString("[gui] QProcess error: %1 (%2)").arg(desc, m_process->errorString()));
}
