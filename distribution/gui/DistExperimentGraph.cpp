// DistExperimentGraph.cpp - Owner: Umair Aslam (242791)
#include "DistExperimentGraph.h"

extern "C" {
#include "dist_sched.h"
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

static const QColor kRR("#257de0"), kSJF("#f47230"), kInk("#191919"),
    kInk2("#666666"), kGrid("#e6e6e6");

DistExperimentGraph::DistExperimentGraph(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(420, 260);
    auto *top = new QHBoxLayout;
    m_metricBox = new QComboBox;
    m_metricBox->addItems({"Average waiting time", "Average response time"});
    m_runBtn = new QPushButton("Run experiment");
    m_status = new QLabel("Not run yet");
    m_status->setStyleSheet("color:#666");
    top->addWidget(new QLabel("<b>M6: Round Robin vs SJF</b>"));
    top->addStretch();
    top->addWidget(m_metricBox);
    top->addWidget(m_runBtn);
    auto *v = new QVBoxLayout(this);
    v->addLayout(top);
    v->addWidget(m_status);
    v->addStretch();
    connect(m_runBtn, &QPushButton::clicked, this, &DistExperimentGraph::runExperiment);
    connect(m_metricBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int i) { m_metric = i; update(); });
}

DistExperimentGraph::~DistExperimentGraph()
{
    m_alive = false;
    while (m_running)                      // worker thread finishes quickly
        std::this_thread::yield();
}

void DistExperimentGraph::runExperiment()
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
            Row r{n, {0, 0}, {0, 0}};
            std::vector<dsched_job_t> a(n), b(n);
            for (int t = 0; t < trials && m_alive; t++) {
                dsched_make_workload(a.data(), n, unsigned(7000 * n + t), 2000.0);
                b = a;
                dsched_result_t x = dsched_simulate(a.data(), n, DSCHED_RR, DSCHED_QUANTUM_MS);
                dsched_result_t y = dsched_simulate(b.data(), n, DSCHED_SJF, DSCHED_QUANTUM_MS);
                r.rr[0] += x.avg_wait_ms;      r.sjf[0] += y.avg_wait_ms;
                r.rr[1] += x.avg_response_ms;  r.sjf[1] += y.avg_response_ms;
            }
            for (int k = 0; k < 2; k++) { r.rr[k] /= trials; r.sjf[k] /= trials; }
            rows.push_back(r);
        }
        if (m_alive)
            QMetaObject::invokeMethod(this, [this, rows] { setResults(rows); },
                                      Qt::QueuedConnection);
        m_running = false;
    }).detach();
}

void DistExperimentGraph::setResults(const QVector<Row> &rows)
{
    m_rows = rows;
    m_runBtn->setEnabled(true);
    const Row &last = rows.last();
    m_status->setText(QString("n=%1: avg wait RR %2 s, SJF %3 s; "
                              "avg response RR %4 s, SJF %5 s")
                          .arg(last.n)
                          .arg(last.rr[0] / 1000, 0, 'f', 1)
                          .arg(last.sjf[0] / 1000, 0, 'f', 1)
                          .arg(last.rr[1] / 1000, 0, 'f', 1)
                          .arg(last.sjf[1] / 1000, 0, 'f', 1));
    update();
}

void DistExperimentGraph::paintEvent(QPaintEvent *)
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
        ymax = std::max({ymax, r.rr[m_metric], r.sjf[m_metric]});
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
               Qt::AlignCenter, "Number of feeder service requests");
    p.save();
    p.translate(14, area.center().y());
    p.rotate(-90);
    p.drawText(QRectF(-80, -8, 160, 16), Qt::AlignCenter, m_metric ? "Avg response (s)" : "Avg waiting (s)");
    p.restore();

    struct S { const char *name; QColor c; bool prio; };
    double endF = m_rows.last().rr[m_metric], endP = m_rows.last().sjf[m_metric];
    bool close = std::fabs(Y(endF) - Y(endP)) < 16;
    for (S s : {S{"RR", kRR, false}, S{"SJF", kSJF, true}}) {
        QPainterPath path;
        for (int i = 0; i < m_rows.size(); i++) {
            double v = s.prio ? m_rows[i].sjf[m_metric] : m_rows[i].rr[m_metric];
            QPointF pt(X(i), Y(v));
            i ? path.lineTo(pt) : path.moveTo(pt);
        }
        p.setPen(QPen(s.c, 2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
        for (int i = 0; i < m_rows.size(); i++) {
            double v = s.prio ? m_rows[i].sjf[m_metric] : m_rows[i].rr[m_metric];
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
    for (S s : {S{"RR", kRR, false}, S{"SJF", kSJF, true}}) {
        p.setPen(QPen(s.c, 2));
        p.drawLine(QPointF(lx, area.top() + 6), QPointF(lx + 16, area.top() + 6));
        p.setPen(kInk);
        p.drawText(QPointF(lx + 20, area.top() + 10), s.name);
        lx += 90;
    }
}
