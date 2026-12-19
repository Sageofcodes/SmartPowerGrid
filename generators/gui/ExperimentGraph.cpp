// ExperimentGraph.cpp - Owner: Hamza (242812)
#include "ExperimentGraph.h"

extern "C" {
#include "generators.h"
#include "scheduling.h"
}

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QVBoxLayout>
#include <cmath>
#include <thread>
#include <vector>

static const QColor kFcfs("#257de0"), kPrio("#f47230"), kInk("#191919"),
    kInk2("#666666"), kGrid("#e6e6e6");

ExperimentGraph::ExperimentGraph(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(420, 260);
    auto *top = new QHBoxLayout;
    m_metricBox = new QComboBox;
    m_metricBox->addItems({"All requests", "Critical (priority 1)",
                           "Lowest priority (5)"});
    m_runBtn = new QPushButton("Run experiment");
    m_status = new QLabel("Not run yet");
    m_status->setStyleSheet("color:#666");
    top->addWidget(new QLabel("<b>M6: FCFS vs Priority</b>"));
    top->addStretch();
    top->addWidget(m_metricBox);
    top->addWidget(m_runBtn);
    auto *v = new QVBoxLayout(this);
    v->addLayout(top);
    v->addWidget(m_status);
    v->addStretch();
    connect(m_runBtn, &QPushButton::clicked, this, &ExperimentGraph::runExperiment);
    connect(m_metricBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int i) { m_metric = i; update(); });
}

ExperimentGraph::~ExperimentGraph()
{
    m_alive = false;
    while (m_running)                      // worker thread finishes quickly
        std::this_thread::yield();
}

void ExperimentGraph::runExperiment()
{
    if (m_running.exchange(true))
        return;
    m_runBtn->setEnabled(false);
    m_status->setText("Running 50 workloads per point in a background thread...");

    std::thread([this] {
        static const int sizes[] = {5, 10, 20, 40, 80, 160};
        const int trials = 50;
        QVector<Row> rows;
        for (int n : sizes) {
            Row r{n, {0, 0, 0}, {0, 0, 0}};
            std::vector<sched_job_t> a(n), b(n);
            int ct = 0, lt = 0;
            for (int t = 0; t < trials && m_alive; t++) {
                sched_make_workload(a.data(), n, unsigned(1000 * n + t), 1000.0);
                b = a;
                sched_result_t f = sched_simulate(a.data(), n, SCHED_FCFS, GEN_START_SLOTS);
                sched_result_t p = sched_simulate(b.data(), n, SCHED_PRIORITY, GEN_START_SLOTS);
                r.fcfs[0] += f.avg_wait_ms;  r.prio[0] += p.avg_wait_ms;
                if (f.critical_count) { r.fcfs[1] += f.avg_wait_critical_ms;
                                        r.prio[1] += p.avg_wait_critical_ms; ct++; }
                if (f.low_count)      { r.fcfs[2] += f.avg_wait_low_ms;
                                        r.prio[2] += p.avg_wait_low_ms; lt++; }
            }
            r.fcfs[0] /= trials; r.prio[0] /= trials;
            if (ct) { r.fcfs[1] /= ct; r.prio[1] /= ct; }
            if (lt) { r.fcfs[2] /= lt; r.prio[2] /= lt; }
            rows.push_back(r);
        }
        if (m_alive)
            QMetaObject::invokeMethod(this, [this, rows] { setResults(rows); },
                                      Qt::QueuedConnection);
        m_running = false;
    }).detach();
}

void ExperimentGraph::setResults(const QVector<Row> &rows)
{
    m_rows = rows;
    m_runBtn->setEnabled(true);
    const Row &last = rows.last();
    m_status->setText(QString("n=%1: avg wait FCFS %2 s, Priority %3 s; "
                              "critical %4 s vs %5 s")
                          .arg(last.n)
                          .arg(last.fcfs[0] / 1000, 0, 'f', 1)
                          .arg(last.prio[0] / 1000, 0, 'f', 1)
                          .arg(last.fcfs[1] / 1000, 0, 'f', 1)
                          .arg(last.prio[1] / 1000, 0, 'f', 1));
    update();
}

void ExperimentGraph::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QRectF area = rect().adjusted(56, 74, -90, -40);
    if (m_rows.isEmpty() || area.width() < 50 || area.height() < 50) {
        p.setPen(kInk2);
        p.drawText(area, Qt::AlignCenter, "Press \"Run experiment\"");
        return;
    }
    double ymax = 0;
    for (const Row &r : m_rows)
        ymax = std::max({ymax, r.fcfs[m_metric], r.prio[m_metric]});
    ymax = std::ceil(ymax / 1000.0 / 5.0) * 5.0;           // seconds, round up
    if (ymax <= 0) ymax = 1;
    auto X = [&](int i) { return area.left() + area.width() * i / (m_rows.size() - 1); };
    auto Y = [&](double ms) { return area.bottom() - area.height() * (ms / 1000.0) / ymax; };

    QFont small = font();
    small.setPointSizeF(font().pointSizeF() * 0.9);
    p.setFont(small);
    for (int k = 0; k <= 5; k++) {                          // grid + y labels
        double v = ymax * k / 5;
        double y = area.bottom() - area.height() * k / 5;
        p.setPen(QPen(kGrid, 1));
        p.drawLine(QPointF(area.left(), y), QPointF(area.right(), y));
        p.setPen(kInk2);
        p.drawText(QRectF(0, y - 8, area.left() - 8, 16),
                   Qt::AlignRight | Qt::AlignVCenter, QString::number(v, 'g', 3));
    }
    for (int i = 0; i < m_rows.size(); i++)
        p.drawText(QRectF(X(i) - 20, area.bottom() + 4, 40, 16), Qt::AlignCenter,
                   QString::number(m_rows[i].n));
    p.drawText(QRectF(area.left(), area.bottom() + 20, area.width(), 16),
               Qt::AlignCenter, "Number of generator start requests");
    p.save();
    p.translate(14, area.center().y());
    p.rotate(-90);
    p.drawText(QRectF(-80, -8, 160, 16), Qt::AlignCenter, "Avg waiting time (s)");
    p.restore();

    struct S { const char *name; QColor c; bool prio; };
    double endF = m_rows.last().fcfs[m_metric], endP = m_rows.last().prio[m_metric];
    bool close = std::fabs(Y(endF) - Y(endP)) < 16;
    for (S s : {S{"FCFS", kFcfs, false}, S{"Priority", kPrio, true}}) {
        QPainterPath path;
        for (int i = 0; i < m_rows.size(); i++) {
            double v = s.prio ? m_rows[i].prio[m_metric] : m_rows[i].fcfs[m_metric];
            QPointF pt(X(i), Y(v));
            i ? path.lineTo(pt) : path.moveTo(pt);
        }
        p.setPen(QPen(s.c, 2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
        for (int i = 0; i < m_rows.size(); i++) {
            double v = s.prio ? m_rows[i].prio[m_metric] : m_rows[i].fcfs[m_metric];
            p.setPen(QPen(Qt::white, 1.5));
            p.setBrush(s.c);
            p.drawEllipse(QPointF(X(i), Y(v)), 4, 4);
        }
        double end = s.prio ? endP : endF;
        double dy = close ? (s.prio ? 9 : -9) : 0;
        p.setPen(kInk);
        p.drawText(QPointF(area.right() + 8, Y(end) + 4 + dy),
                   QString("%1 %2s").arg(s.name).arg(end / 1000, 0, 'f', 1));
    }
    // legend
    double lx = area.left() + 8;
    for (S s : {S{"FCFS", kFcfs, false}, S{"Priority", kPrio, true}}) {
        p.setPen(QPen(s.c, 2));
        p.drawLine(QPointF(lx, area.top() + 6), QPointF(lx + 16, area.top() + 6));
        p.setPen(kInk);
        p.drawText(QPointF(lx + 20, area.top() + 10), s.name);
        lx += 90;
    }
}
