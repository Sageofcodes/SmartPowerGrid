// GeneratorsTab.cpp - M7 Qt panel for the Generators module
// Owner: Hamza (242812)
#include "GeneratorsTab.h"
#include "ExperimentGraph.h"

extern "C" {
#include "generators.h"
}

#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QPushButton>
#include <QSocketNotifier>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <memory>
#include <signal.h>

static const char *kStateColor[] = {"#9e9e9e", "#d28e05", "#008a17", "#d28e05",
                                    "#d03238"};

GeneratorsTab::GeneratorsTab(QWidget *parent, const char *configPath)
    : QWidget(parent)
{
    buildUi();

    gen_config_t cfg = {nullptr, configPath, 1};
    if (gen_init(&cfg) != 0) {
        m_log->appendPlainText("ERROR: gen_init failed (is generator_worker "
                               "next to the executable?)");
        return;
    }
    m_started = true;

    // Wake-ups from module threads and signal handlers arrive on this fd.
    m_notifier = new QSocketNotifier(gen_notify_fd(), QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &GeneratorsTab::onNotify);

    // light periodic refresh as a safety net (snapshot copy is cheap)
    auto *t = new QTimer(this);
    connect(t, &QTimer::timeout, this, &GeneratorsTab::refresh);
    t->start(1000);
    refresh();
    m_graph->runExperiment();
}

GeneratorsTab::~GeneratorsTab() { shutdownModule(); }

void GeneratorsTab::shutdownModule()
{
    if (!m_started)
        return;
    m_started = false;
    if (m_notifier)
        m_notifier->setEnabled(false);  // fd is closed by gen_shutdown()
    gen_shutdown();                     // joins threads, reaps worker, unlinks FIFOs
}

QLabel *GeneratorsTab::stat(const QString &caption, QLabel **value)
{
    *value = new QLabel("-");
    (*value)->setStyleSheet("font-size:16px; font-weight:600;");
    auto *cap = new QLabel(caption);
    cap->setStyleSheet("color:#666;");
    return cap;
}

void GeneratorsTab::buildUi()
{
    // --- summary strip -------------------------------------------------
    auto *grid = new QGridLayout;
    QLabel **vals[] = {&m_available, &m_demand, &m_reserve, &m_standby,
                       &m_worker, &m_dist, &m_usr1, &m_slots};
    const char *caps[] = {"Available (online) MW", "Demand MW (Smart Meters)",
                          "Reserve MW", "Standby MW", "Worker process",
                          "Distribution FIFO", "SIGUSR1 updates", "Start slots in use"};
    for (int i = 0; i < 8; i++) {
        grid->addWidget(stat(caps[i], vals[i]), (i / 4) * 2, i % 4);
        grid->addWidget(*vals[i], (i / 4) * 2 + 1, i % 4);
    }

    // --- units table ---------------------------------------------------
    m_units = new QTableWidget(0, 6);
    m_units->setHorizontalHeaderLabels(
        {"ID", "Unit", "Capacity MW", "Output MW", "Ramp ms", "State"});
    m_units->verticalHeader()->hide();
    m_units->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_units->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_units->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);

    // --- controls ------------------------------------------------------
    m_unitBox = new QComboBox;
    m_prio = new QSpinBox;
    m_prio->setRange(SCHED_MIN_PRIO, SCHED_MAX_PRIO);
    m_prio->setValue(3);
    m_prio->setToolTip("1 = critical ... 5 = lowest");
    auto *startBtn = new QPushButton("Request start");
    auto *stopBtn = new QPushButton("Stop / cancel");
    m_algoBox = new QComboBox;
    m_algoBox->addItems({"FCFS", "Priority"});
    auto *burstBtn = new QPushButton("Request all (random priorities)");
    auto *usr1Btn = new QPushButton("Send SIGUSR1 (capacity update)");
    auto *killBtn = new QPushButton("Kill worker (test SIGCHLD)");
    m_deficit = new QDoubleSpinBox;
    m_deficit->setRange(0, 5000);
    m_deficit->setValue(300);
    m_deficit->setSuffix(" MW");
    auto *peakBtn = new QPushButton("Peak response");
    auto *relBtn = new QPushButton("Release peak units");

    auto *ctl = new QGroupBox("Operator controls");
    auto *form = new QFormLayout(ctl);
    auto *row1 = new QHBoxLayout;
    row1->addWidget(m_unitBox, 1);
    row1->addWidget(new QLabel("priority"));
    row1->addWidget(m_prio);
    form->addRow("Generator", row1);
    auto *row2 = new QHBoxLayout;
    row2->addWidget(startBtn);
    row2->addWidget(stopBtn);
    form->addRow("", row2);
    form->addRow("Scheduling", m_algoBox);
    form->addRow("", burstBtn);
    auto *row3 = new QHBoxLayout;
    row3->addWidget(usr1Btn);
    row3->addWidget(killBtn);
    form->addRow("Signals", row3);
    auto *row4 = new QHBoxLayout;
    row4->addWidget(m_deficit);
    row4->addWidget(peakBtn);
    row4->addWidget(relBtn);
    form->addRow("Extra feature", row4);

    // --- queue ----------------------------------------------------------
    m_queue = new QListWidget;
    m_liveFcfs = new QLabel("-");
    m_livePrio = new QLabel("-");
    auto *qbox = new QGroupBox("Start-request queue");
    auto *qv = new QVBoxLayout(qbox);
    qv->addWidget(m_queue);
    auto *qf = new QFormLayout;
    qf->addRow("Live avg wait FCFS:", m_liveFcfs);
    qf->addRow("Live avg wait Priority:", m_livePrio);
    qv->addLayout(qf);

    // --- log + graph ------------------------------------------------------
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    m_log->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_log->setFont(QFont("Monospace", 9));
    m_graph = new ExperimentGraph;

    auto *upper = new QHBoxLayout;
    auto *left = new QVBoxLayout;
    left->addWidget(m_units, 1);
    left->addWidget(ctl);
    upper->addLayout(left, 3);
    upper->addWidget(qbox, 1);
    auto *upperW = new QWidget;
    upperW->setLayout(upper);

    auto *lower = new QSplitter(Qt::Horizontal);
    lower->addWidget(m_log);
    lower->addWidget(m_graph);
    lower->setStretchFactor(0, 1);
    lower->setStretchFactor(1, 1);

    auto *split = new QSplitter(Qt::Vertical);
    split->addWidget(upperW);
    split->addWidget(lower);

    auto *v = new QVBoxLayout(this);
    v->addLayout(grid);
    v->addWidget(split, 1);

    connect(startBtn, &QPushButton::clicked, this, &GeneratorsTab::onStart);
    connect(stopBtn, &QPushButton::clicked, this, &GeneratorsTab::onStop);
    connect(m_algoBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &GeneratorsTab::onAlgo);
    connect(burstBtn, &QPushButton::clicked, this, &GeneratorsTab::onBurst);
    connect(usr1Btn, &QPushButton::clicked, this, &GeneratorsTab::onSigusr1);
    connect(killBtn, &QPushButton::clicked, this, &GeneratorsTab::onKillWorker);
    connect(peakBtn, &QPushButton::clicked, this, &GeneratorsTab::onPeak);
    connect(relBtn, &QPushButton::clicked, this, &GeneratorsTab::onRelease);
    connect(m_units, &QTableWidget::cellClicked, this,
            [this](int r, int) { m_unitBox->setCurrentIndex(r); });
}

void GeneratorsTab::onNotify()
{
    gen_drain_notify();
    refresh();
}

void GeneratorsTab::refresh()
{
    if (!m_started)
        return;
    auto s = std::make_unique<gen_snapshot_t>();   // ~25 KB, keep off stack
    gen_get_snapshot(s.get());

    if (s->shutdown_requested) {
        emit shutdownRequested();
        return;
    }

    // new log lines
    unsigned long first = s->last_event_seq > GEN_EVENT_RING
                              ? s->last_event_seq - GEN_EVENT_RING + 1 : 1;
    if (m_lastSeq + 1 > first)
        first = m_lastSeq + 1;
    for (unsigned long q = first; q <= s->last_event_seq; q++)
        m_log->appendPlainText(QString::fromUtf8(s->events[q % GEN_EVENT_RING].text));
    m_lastSeq = s->last_event_seq;
    m_log->horizontalScrollBar()->setValue(0);

    // summary
    m_available->setText(QString::number(s->online_mw, 'f', 0));
    m_demand->setText(s->demand_seen ? QString::number(s->demand_mw, 'f', 0)
                                     : QString("waiting"));
    m_reserve->setText(QString::number(s->reserve_mw, 'f', 0));
    m_reserve->setStyleSheet(QString("font-size:16px;font-weight:600;color:%1")
                                 .arg(s->reserve_mw < 0 ? "#d03238" : "#191919"));
    m_standby->setText(QString::number(s->standby_mw, 'f', 0));
    m_worker->setText(s->worker_alive
                          ? QString("pid %1 (restarts %2)").arg(s->worker_pid)
                                .arg(s->worker_restarts)
                          : QString("down"));
    m_dist->setText(s->dist_connected ? "connected" : "no reader");
    m_usr1->setText(QString::number(s->capacity_updates));
    m_slots->setText(QString("%1 / %2").arg(s->inflight).arg(GEN_START_SLOTS));

    // units table
    if (m_units->rowCount() != s->nunits) {
        m_units->setRowCount(s->nunits);
        m_unitBox->clear();
        for (int i = 0; i < s->nunits; i++)
            m_unitBox->addItem(QString("%1  %2").arg(s->units[i].id)
                                   .arg(s->units[i].name), s->units[i].id);
    }
    for (int i = 0; i < s->nunits; i++) {
        const gen_unit_t &u = s->units[i];
        QString state = gen_state_name(u.state);
        if (u.peak_dispatched)
            state += " (peak)";
        QStringList cells = {QString::number(u.id), u.name,
                             QString::number(u.capacity_mw, 'f', 0),
                             QString::number(u.output_mw, 'f', 0),
                             QString::number(u.ramp_ms), state};
        for (int c = 0; c < cells.size(); c++) {
            auto *it = m_units->item(i, c);
            if (!it) {
                it = new QTableWidgetItem;
                m_units->setItem(i, c, it);
            }
            it->setText(cells[c]);
            if (c == 5)
                it->setForeground(QColor(kStateColor[u.state]));
        }
    }

    // queue, in the order the current algorithm would serve it
    sched_job_t jobs[GEN_MAX_QUEUE];
    int idx[GEN_MAX_QUEUE];
    int n = s->qlen;
    for (int i = 0; i < n; i++) { jobs[i] = s->queue[i].job; idx[i] = i; }
    m_queue->clear();
    while (n > 0) {
        int k = sched_select(jobs, n, s->algo);
        const gen_request_t &r = s->queue[idx[k]];
        const char *name = "?";
        for (int u = 0; u < s->nunits; u++)
            if (s->units[u].id == r.unit_id) name = s->units[u].name;
        m_queue->addItem(QString("#%1  %2   prio %3   burst %4 ms")
                             .arg(r.req_id).arg(name).arg(r.job.priority)
                             .arg(r.job.burst_ms));
        jobs[k] = jobs[n - 1];
        idx[k] = idx[n - 1];
        n--;
    }
    for (int a = 0; a < 2; a++) {
        QLabel *l = a ? m_livePrio : m_liveFcfs;
        l->setText(s->live_wait_cnt[a]
                       ? QString("%1 ms (%2 req)")
                             .arg(s->live_wait_sum[a] / s->live_wait_cnt[a], 0, 'f', 0)
                             .arg(s->live_wait_cnt[a])
                       : QString("-"));
    }
    if (m_algoBox->currentIndex() != s->algo) {
        QSignalBlocker b(m_algoBox);
        m_algoBox->setCurrentIndex(s->algo);
    }
}

static QString errText(int code)
{
    switch (code) {
    case -1: return "unknown unit";
    case -2: return "unit is not in a state that allows this";
    case -3: return "a request for this unit is already queued";
    case -4: return "queue full";
    case -5: return "module not running";
    case -6: return "worker unavailable";
    }
    return QString("error %1").arg(code);
}

void GeneratorsTab::onStart()
{
    int r = gen_submit_start(m_unitBox->currentData().toInt(), m_prio->value());
    if (r < 0)
        m_log->appendPlainText("start rejected: " + errText(r));
}

void GeneratorsTab::onStop()
{
    int r = gen_submit_stop(m_unitBox->currentData().toInt());
    if (r < 0)
        m_log->appendPlainText("stop rejected: " + errText(r));
}

void GeneratorsTab::onAlgo(int i) { gen_set_algorithm(i ? SCHED_PRIORITY : SCHED_FCFS); }
void GeneratorsTab::onBurst() { gen_submit_random_burst(GEN_MAX_UNITS, 0); }
void GeneratorsTab::onSigusr1() { gen_request_capacity_update(); }

void GeneratorsTab::onKillWorker()
{
    gen_snapshot_t *s = new gen_snapshot_t;
    gen_get_snapshot(s);
    if (s->worker_alive)
        kill(s->worker_pid, SIGKILL);   // demo of test case 2
    delete s;
}

void GeneratorsTab::onPeak() { gen_peak_response(m_deficit->value()); }
void GeneratorsTab::onRelease() { gen_peak_release(); }
