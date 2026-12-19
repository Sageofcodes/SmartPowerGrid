// DistributionTab.cpp - M7 Qt panel for the Distribution Controller module
// Owner: Umair Aslam (242791)
#include "DistributionTab.h"
#include "DistExperimentGraph.h"

extern "C" {
#include "distribution.h"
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
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSocketNotifier>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <memory>
#include <signal.h>

// state colours: energized, undersupplied, shed, isolated, comm lost
static const char *kStateColor[] = {"#008a17", "#d28e05", "#d28e05", "#d03238",
                                    "#9e9e9e"};

DistributionTab::DistributionTab(QWidget *parent, double assumedSupplyMw)
    : QWidget(parent)
{
    buildUi();
    dist_config_t cfg = {nullptr, 1, assumedSupplyMw};
    if (dist_init(&cfg) != 0) {
        m_log->appendPlainText("ERROR: dist_init failed (is feeder_worker next "
                               "to the executable?)");
        return;
    }
    m_started = true;
    m_notifier = new QSocketNotifier(dist_notify_fd(), QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &DistributionTab::onNotify);
    auto *t = new QTimer(this);
    connect(t, &QTimer::timeout, this, &DistributionTab::refresh);
    t->start(1000);
    refresh();
    m_graph->runExperiment();
}

DistributionTab::~DistributionTab() { shutdownModule(); }

void DistributionTab::shutdownModule()
{
    if (!m_started)
        return;
    m_started = false;
    if (m_notifier)
        m_notifier->setEnabled(false);    // fd is closed by dist_shutdown()
    dist_shutdown();                      // joins threads, reaps all workers
}

static QLabel *bigValue()
{
    auto *l = new QLabel("-");
    l->setStyleSheet("font-size:16px; font-weight:600;");
    return l;
}

void DistributionTab::buildUi()
{
    // --- summary strip ---------------------------------------------------
    auto *grid = new QGridLayout;
    QLabel **vals[] = {&m_supply, &m_demand, &m_alloc, &m_unserved,
                       &m_gen, &m_meter, &m_queueLbl, &m_crew};
    const char *caps[] = {"Supply routed (MW)", "Feeder demand (MW)",
                          "Allocated (MW)", "Unserved / curtailed (MW)",
                          "Generators feed", "Smart Meters FIFO",
                          "Queued ops (semaphore)", "Crew (dispatcher)"};
    for (int i = 0; i < 8; i++) {
        *vals[i] = bigValue();
        auto *cap = new QLabel(caps[i]);
        cap->setStyleSheet("color:#666;");
        grid->addWidget(cap, (i / 4) * 2, i % 4);
        grid->addWidget(*vals[i], (i / 4) * 2 + 1, i % 4);
    }

    // --- feeder table ------------------------------------------------------
    m_feeders = new QTableWidget(0, 7);
    m_feeders->setHorizontalHeaderLabels({"ID", "Feeder", "Priority", "Demand MW",
                                          "Allocated MW", "State", "Worker PID"});
    m_feeders->verticalHeader()->hide();
    m_feeders->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_feeders->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_feeders->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);

    // --- controls ----------------------------------------------------------
    m_feederBox = new QComboBox;
    m_opBox = new QComboBox;
    for (int op = 0; op < OP_COUNT; op++)
        m_opBox->addItem(QString("%1 (%2 ms)").arg(dist_op_name(feeder_op_t(op)))
                             .arg(dist_op_burst_ms(feeder_op_t(op))));
    auto *opBtn = new QPushButton("Queue operation");
    m_algoBox = new QComboBox;
    m_algoBox->addItems({"Round Robin (500 ms quantum)", "SJF"});
    auto *burstBtn = new QPushButton("Queue 10 random operations");
    auto *faultBtn = new QPushButton("Fault on feeder (SIGUSR2)");
    auto *closeBtn = new QPushButton("Close feeder channel");
    auto *reconBtn = new QPushButton("Reconnect feeder");
    auto *shedBtn = new QPushButton("Shed next stage");
    auto *restBtn = new QPushButton("Restore next stage");
    m_assumed = new QDoubleSpinBox;
    m_assumed->setRange(0, 5000);
    m_assumed->setValue(900);
    m_assumed->setSuffix(" MW");
    m_assumed->setToolTip("Supply used while no data arrives from Generators");

    auto *ctl = new QGroupBox("Operator controls");
    auto *form = new QFormLayout(ctl);
    auto *r1 = new QHBoxLayout;
    r1->addWidget(m_feederBox, 1);
    r1->addWidget(m_opBox, 1);
    r1->addWidget(opBtn);
    form->addRow("Feeder / op", r1);
    auto *r2 = new QHBoxLayout;
    r2->addWidget(m_algoBox, 1);
    r2->addWidget(burstBtn);
    form->addRow("Scheduling", r2);
    auto *r3 = new QHBoxLayout;
    r3->addWidget(faultBtn);
    r3->addWidget(closeBtn);
    r3->addWidget(reconBtn);
    form->addRow("Faults / IPC", r3);
    auto *r4 = new QHBoxLayout;
    r4->addWidget(shedBtn);
    r4->addWidget(restBtn);
    r4->addWidget(new QLabel("assumed supply"));
    r4->addWidget(m_assumed);
    form->addRow("Load shedding", r4);

    // --- queue ---------------------------------------------------------------
    m_queue = new QListWidget;
    m_liveRR = new QLabel("-");
    m_liveSJF = new QLabel("-");
    m_counts = new QLabel("-");
    auto *qbox = new QGroupBox("Feeder operation queue");
    auto *qv = new QVBoxLayout(qbox);
    qv->addWidget(m_queue);
    auto *qf = new QFormLayout;
    qf->addRow("Live RR wait / response:", m_liveRR);
    qf->addRow("Live SJF wait / response:", m_liveSJF);
    qf->addRow("Done / failed / rejected:", m_counts);
    qv->addLayout(qf);

    // --- log + graph -----------------------------------------------------------
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    m_log->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_log->setFont(QFont("Monospace", 9));
    m_graph = new DistExperimentGraph;

    auto *upper = new QHBoxLayout;
    auto *left = new QVBoxLayout;
    left->addWidget(m_feeders, 1);
    left->addWidget(ctl);
    upper->addLayout(left, 3);
    upper->addWidget(qbox, 1);
    auto *upperW = new QWidget;
    upperW->setLayout(upper);
    auto *lower = new QSplitter(Qt::Horizontal);
    lower->addWidget(m_log);
    lower->addWidget(m_graph);
    auto *split = new QSplitter(Qt::Vertical);
    split->addWidget(upperW);
    split->addWidget(lower);
    auto *v = new QVBoxLayout(this);
    v->addLayout(grid);
    v->addWidget(split, 1);

    auto report = [this](const QString &what, int r) {
        if (r < 0)
            m_log->appendPlainText(QString("%1 rejected (%2)").arg(what).arg(
                r == -6 ? "feeder channel closed"
                : r == -4 ? "queue full" : r == -2 ? "worker still running"
                : QString::number(r)));
    };
    connect(opBtn, &QPushButton::clicked, this, [=] {
        report("operation", dist_submit_op(selectedFeeder(),
                                           feeder_op_t(m_opBox->currentIndex())));
    });
    connect(m_algoBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [](int i) { dist_set_algorithm(i ? DSCHED_SJF : DSCHED_RR); });
    connect(burstBtn, &QPushButton::clicked, this,
            [] { dist_submit_random_burst(10, 0); });
    connect(faultBtn, &QPushButton::clicked, this,
            [this] { dist_inject_fault(selectedFeeder()); });
    connect(closeBtn, &QPushButton::clicked, this,
            [=] { report("close channel", dist_close_comm(selectedFeeder())); });
    connect(reconBtn, &QPushButton::clicked, this,
            [=] { report("reconnect", dist_reconnect(selectedFeeder())); });
    connect(shedBtn, &QPushButton::clicked, this, [] { dist_shed_stage(); });
    connect(restBtn, &QPushButton::clicked, this, [] { dist_restore_stage(); });
    connect(m_assumed, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [](double mw) { dist_set_assumed_supply(mw); });
    connect(m_feeders, &QTableWidget::cellClicked, this,
            [this](int r, int) { m_feederBox->setCurrentIndex(r); });
}

int DistributionTab::selectedFeeder() const { return m_feederBox->currentData().toInt(); }

void DistributionTab::onNotify()
{
    dist_drain_notify();
    refresh();
}

void DistributionTab::refresh()
{
    if (!m_started)
        return;
    auto s = std::make_unique<dist_snapshot_t>();
    dist_get_snapshot(s.get());
    if (s->shutdown_requested) {
        emit shutdownRequested();
        return;
    }

    unsigned long first = s->last_event_seq > DIST_EVENT_RING
                              ? s->last_event_seq - DIST_EVENT_RING + 1 : 1;
    if (m_lastSeq + 1 > first)
        first = m_lastSeq + 1;
    for (unsigned long q = first; q <= s->last_event_seq; q++)
        m_log->appendPlainText(QString::fromUtf8(s->events[q % DIST_EVENT_RING].text));
    m_lastSeq = s->last_event_seq;
    m_log->horizontalScrollBar()->setValue(0);

    m_supply->setText(QString::number(s->supply_mw, 'f', 0));
    m_demand->setText(QString::number(s->total_demand_mw, 'f', 0));
    m_alloc->setText(QString::number(s->total_alloc_mw, 'f', 0));
    m_unserved->setText(QString::number(s->unserved_mw, 'f', 0));
    m_unserved->setStyleSheet(QString("font-size:16px;font-weight:600;color:%1")
                                  .arg(s->unserved_mw > 0.5 ? "#d03238" : "#191919"));
    m_gen->setText(s->gen_connected
                       ? QString("live (%1 MW)").arg(s->gen_available_mw, 0, 'f', 0)
                       : QString("none, assumed"));
    m_meter->setText(s->meter_connected ? "connected" : "no reader");
    m_queueLbl->setText(QString("%1 / %2").arg(s->qlen).arg(DIST_MAX_PENDING));
    m_crew->setText(s->busy_req ? QString("busy #%1 on F%2").arg(s->busy_req)
                                      .arg(s->busy_feeder)
                                : QString("idle"));

    if (m_feeders->rowCount() != s->nfeeders) {
        m_feeders->setRowCount(s->nfeeders);
        m_feederBox->clear();
        for (int i = 0; i < s->nfeeders; i++)
            m_feederBox->addItem(QString("%1  %2").arg(s->feeders[i].id)
                                     .arg(s->feeders[i].name), s->feeders[i].id);
    }
    for (int i = 0; i < s->nfeeders; i++) {
        const feeder_t &f = s->feeders[i];
        QStringList cells = {
            QString::number(f.id), f.name,
            QString("%1%2").arg(f.priority).arg(f.critical ? "  (critical)" : ""),
            QString::number(f.demand_mw, 'f', 0), QString::number(f.alloc_mw, 'f', 0),
            QString(dist_state_name(f.state)) +
                (f.shed_order ? QString(" (stage %1)").arg(f.shed_order) : QString()),
            f.worker_pid > 0 ? QString::number(f.worker_pid) : QString("-")};
        for (int c = 0; c < cells.size(); c++) {
            auto *it = m_feeders->item(i, c);
            if (!it) {
                it = new QTableWidgetItem;
                m_feeders->setItem(i, c, it);
            }
            it->setText(cells[c]);
            if (c == 5)
                it->setForeground(QColor(kStateColor[f.state]));
        }
    }

    // queue in the order the current algorithm will serve it next
    dsched_entry_t ent[DIST_MAX_PENDING];
    int idx[DIST_MAX_PENDING], n = s->qlen;
    for (int i = 0; i < n; i++) {
        ent[i].remaining_ms = s->queue[i].remaining_ms;
        ent[i].seq = s->queue[i].seq;
        idx[i] = i;
    }
    m_queue->clear();
    while (n > 0) {
        int k = dsched_select(ent, n, s->algo);
        const dist_request_t &r = s->queue[idx[k]];
        m_queue->addItem(QString("#%1  %2 on F%3   left %4 ms")
                             .arg(r.req_id).arg(dist_op_name(r.op))
                             .arg(r.feeder_id).arg(r.remaining_ms));
        ent[k] = ent[n - 1];
        idx[k] = idx[n - 1];
        n--;
    }
    for (int a = 0; a < 2; a++) {
        QLabel *l = a ? m_liveSJF : m_liveRR;
        l->setText(s->live_cnt[a]
                       ? QString("%1 / %2 ms (%3)")
                             .arg(s->live_wait_sum[a] / s->live_cnt[a], 0, 'f', 0)
                             .arg(s->live_resp_sum[a] / s->live_cnt[a], 0, 'f', 0)
                             .arg(s->live_cnt[a])
                       : QString("-"));
    }
    m_counts->setText(QString("%1 / %2 / %3   faults %4").arg(s->completed)
                          .arg(s->failed).arg(s->rejected).arg(s->faults_handled));
    if (m_algoBox->currentIndex() != s->algo) {
        QSignalBlocker b(m_algoBox);
        m_algoBox->setCurrentIndex(s->algo);
    }
}
