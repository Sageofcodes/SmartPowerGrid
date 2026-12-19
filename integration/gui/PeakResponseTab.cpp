// PeakResponseTab.cpp - group control for the Automatic Peak-Demand Response
// Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836
#include "PeakResponseTab.h"
#include "meter_dashboard.h"     // Fahad's MeterDashboard + AspectImageWidget

extern "C" {
#include "coordinator.h"
#include "generators.h"
}

#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSplitter>
#include <QTimer>
#include <QVBoxLayout>

#include <memory>

static const QColor kDemand("#f47230"), kAvail("#257de0"), kInk("#191919"),
    kInk2("#666666"), kGrid("#e6e6e6");

// --------------------------------------------------------------------------
LiveChart::LiveChart(QWidget *parent) : QWidget(parent) { setMinimumHeight(200); }

void LiveChart::setData(const QVector<double> &d, const QVector<double> &a, double thr)
{
    m_demand = d;
    m_available = a;
    m_threshold = thr;
    update();
}

void LiveChart::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QRectF r = rect().adjusted(52, 44, -16, -26);
    p.setPen(kInk);
    p.drawText(QPointF(r.left(), 16), "Live: demand vs available generation (last 2 min)");
    if (m_demand.size() < 2 || r.width() < 50) {
        p.setPen(kInk2);
        p.drawText(r, Qt::AlignCenter, "Waiting for data...");
        return;
    }
    double ymax = 0;
    for (int i = 0; i < m_demand.size(); i++)
        ymax = std::max({ymax, m_demand[i], m_available[i]});
    ymax = std::ceil(ymax / 250.0) * 250.0 + 250.0;
    auto X = [&](int i) { return r.left() + r.width() * i / double(COORD_HISTORY - 1); };
    auto Y = [&](double v) { return r.bottom() - r.height() * v / ymax; };
    for (int k = 0; k <= 4; k++) {
        double v = ymax * k / 4, y = Y(v);
        p.setPen(QPen(kGrid, 1));
        p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        p.setPen(kInk2);
        p.drawText(QRectF(0, y - 8, r.left() - 6, 16), Qt::AlignRight | Qt::AlignVCenter,
                   QString::number(v, 'f', 0));
    }
    p.drawText(QRectF(r.left(), r.bottom() + 4, r.width(), 18), Qt::AlignCenter, "time  →  MW");
    int off = COORD_HISTORY - m_demand.size();          // right-align newest
    auto draw = [&](const QVector<double> &v, const QColor &c) {
        QPainterPath path;
        for (int i = 0; i < v.size(); i++) {
            QPointF pt(X(off + i), Y(v[i]));
            i ? path.lineTo(pt) : path.moveTo(pt);
        }
        p.setPen(QPen(c, 2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
    };
    draw(m_available, kAvail);
    draw(m_demand, kDemand);
    p.setPen(QPen(kInk2, 1, Qt::DashLine));
    p.drawLine(QPointF(r.left(), Y(m_threshold)), QPointF(r.right(), Y(m_threshold)));
    // legend
    double lx = r.left();                   // legend on its own line
    struct { const char *n; QColor c; } L[] = {{"Demand (meters)", kDemand},
                                               {"Available generation", kAvail}};
    for (auto &l : L) {
        p.setPen(QPen(l.c, 2));
        p.drawLine(QPointF(lx, 30), QPointF(lx + 16, 30));
        p.setPen(kInk);
        p.drawText(QPointF(lx + 20, 34), l.n);
        lx += 150;
    }
    p.setPen(kInk2);
    p.drawText(QPointF(r.left() + 4, Y(m_threshold) - 4), "shed threshold");
}

// --------------------------------------------------------------------------
static QLabel *value()
{
    auto *l = new QLabel("-");
    l->setStyleSheet("font-weight:600;");
    l->setWordWrap(true);
    return l;
}

PeakResponseTab::PeakResponseTab(MeterDashboard *meters, const QString &graphPath,
                                 QWidget *parent)
    : QWidget(parent), m_meters(meters)
{
    // --- group control (enable + threshold) ---------------------------------
    auto *ctl = new QGroupBox("Automatic Peak-Demand Response: group control");
    auto *form = new QFormLayout(ctl);
    m_enable = new QCheckBox("Enable automatic response");
    m_reserve = new QDoubleSpinBox;
    m_reserve->setRange(0, 1000);
    m_reserve->setValue(50);
    m_reserve->setSuffix(" MW");
    m_reserve->setToolTip("Shed when demand > available generation - reserve");
    m_recovery = new QDoubleSpinBox;
    m_recovery->setRange(0, 1000);
    m_recovery->setValue(50);
    m_recovery->setSuffix(" MW");
    m_recovery->setToolTip("Restore only if demand + restored load + reserve + this margin fits");
    m_scale = new QDoubleSpinBox;
    m_scale->setRange(0.0, 3.0);
    m_scale->setSingleStep(0.05);
    m_scale->setValue(1.0);
    m_scale->setPrefix("x ");
    m_scale->setToolTip("Demand level of the smart meters (1.0 = about 1110 MW)");
    auto *startBtn = new QPushButton("Start base generation + meters");
    form->addRow(m_enable);
    form->addRow("Required reserve", m_reserve);
    form->addRow("Recovery margin", m_recovery);
    form->addRow("Meter demand level", m_scale);
    auto *resetBtn = new QPushButton("Reset metrics");
    form->addRow(startBtn);
    form->addRow(resetBtn);
    connect(resetBtn, &QPushButton::clicked, this, [] { coord_reset_metrics(); });

    // --- status ----------------------------------------------------------------
    auto *st = new QGroupBox("Status");
    auto *sf = new QFormLayout(st);
    m_demand = value(); m_available = value(); m_threshold = value(); m_status = value();
    m_shed = value(); m_restore = value(); m_peak = value(); m_rc = value();
    m_curtail = value(); m_metrics = value();
    sf->addRow("Current demand:", m_demand);
    sf->addRow("Available generation:", m_available);
    sf->addRow("Shed threshold:", m_threshold);
    sf->addRow("Response status:", m_status);
    sf->addRow("Shed low-priority feeders:", m_shed);
    sf->addRow("Restoration:", m_restore);
    sf->addRow("Standby units started:", m_peak);
    sf->addRow("Curtailment (meters):", m_curtail);
    sf->addRow("Since last reset:", m_metrics);
    sf->addRow("Response-control process:", m_rc);

    auto *top = new QHBoxLayout;
    top->addWidget(ctl, 2);
    top->addWidget(st, 3);

    m_chart = new LiveChart;
    m_graph = new AspectImageWidget;
    m_graph->loadImage(graphPath);
    auto *graphBox = new QGroupBox("Experiment: response disabled vs enabled (make experiment)");
    auto *gl = new QVBoxLayout(graphBox);
    gl->addWidget(m_graph);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(1000);
    m_log->setFont(QFont("Monospace", 9));

    auto *lower = new QSplitter(Qt::Horizontal);
    auto *left = new QSplitter(Qt::Vertical);
    left->addWidget(m_chart);
    left->addWidget(m_log);
    lower->addWidget(left);
    lower->addWidget(graphBox);
    lower->setStretchFactor(0, 1);
    lower->setStretchFactor(1, 1);
    auto *v = new QVBoxLayout(this);
    v->addLayout(top);
    v->addWidget(lower, 1);

    connect(m_enable, &QCheckBox::toggled, this, [](bool on) { coord_set_enabled(on); });
    connect(m_reserve, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [](double mw) { coord_set_reserve(mw); });
    connect(m_recovery, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [](double mw) { coord_set_recovery(mw); });
    connect(m_scale, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this](double s) { if (m_meters) m_meters->setDemandScale(s); });
    connect(startBtn, &QPushButton::clicked, this, &PeakResponseTab::startEverything);
    if (m_meters)
        connect(m_meters, &MeterDashboard::gridStatus, this, &PeakResponseTab::onMeterStatus);

    auto *t = new QTimer(this);
    connect(t, &QTimer::timeout, this, &PeakResponseTab::refresh);
    t->start(500);
}

void PeakResponseTab::startEverything()
{
    gen_submit_start(1, 1);      // Hydro-1   300 MW
    gen_submit_start(2, 1);      // Coal-1    500 MW
    gen_submit_start(3, 1);      // Gas-CCGT  350 MW
    if (m_meters && !m_meters->isRunning()) {
        m_meters->setDemandScale(m_scale->value());
        m_meters->startPipeline();
    }
}

void PeakResponseTab::onMeterStatus(double demand, double, double, double curtailed,
                                    double forecast, const QString &)
{
    m_curtail->setText(QString("%1 MW of %2 MW customer demand (%3%), forecast %4 MW")
                           .arg(curtailed, 0, 'f', 0).arg(demand, 0, 'f', 0)
                           .arg(demand > 0 ? 100 * curtailed / demand : 0, 0, 'f', 1)
                           .arg(forecast, 0, 'f', 0));
}

void PeakResponseTab::refresh()
{
    auto s = std::make_unique<coord_snapshot_t>();
    coord_get_snapshot(s.get());
    m_demand->setText(QString("%1 MW %2").arg(s->demand_mw, 0, 'f', 0)
                          .arg(s->demand_seen ? "(from Smart Meters via Generators)"
                                              : "(feeder estimate: start the meters)"));
    m_available->setText(QString("%1 MW").arg(s->available_mw, 0, 'f', 0));
    m_threshold->setText(QString("%1 MW (available - %2 MW reserve)")
                             .arg(s->shed_threshold_mw, 0, 'f', 0).arg(s->reserve_mw, 0, 'f', 0));
    bool bad = s->status[0] == 'O' || strstr(s->status, "OVERLOAD");
    m_status->setText(s->status);
    m_status->setStyleSheet(QString("font-weight:600;color:%1")
                                .arg(bad ? "#d03238" : s->shed_count ? "#d28e05" : "#008a17"));
    m_shed->setText(s->shed_list);
    m_restore->setText(QString("%1 shed now, %2 eligible; %3 sheds, %4 restores, %5 releases")
                           .arg(s->shed_count).arg(s->eligible_count).arg(s->sheds)
                           .arg(s->restores).arg(s->releases));
    m_peak->setText(QString("%1 MW online").arg(s->peak_online_mw, 0, 'f', 0));
    m_rc->setText(s->rc_pid > 0 ? QString("pid %1 (restarts %2)").arg(s->rc_pid).arg(s->rc_restarts)
                                : QString("not running"));
    m_metrics->setText(QString("overload %1 s of %2 s, average unserved+curtailed %3 MW")
                           .arg(s->overload_s, 0, 'f', 1).arg(s->measured_s, 0, 'f', 0)
                           .arg(s->measured_s > 0 ? s->unserved_mw_s / s->measured_s : 0, 0, 'f', 0));
    if (m_enable->isChecked() != bool(s->enabled)) {
        QSignalBlocker b(m_enable);
        m_enable->setChecked(s->enabled);
    }

    QVector<double> d, a;
    for (int i = 0; i < s->nhistory; i++) {
        d << s->history[i].demand_mw;
        a << s->history[i].available_mw;
    }
    m_chart->setData(d, a, s->shed_threshold_mw);

    unsigned long first = s->last_event_seq > COORD_EVENT_RING
                              ? s->last_event_seq - COORD_EVENT_RING + 1 : 1;
    if (m_lastSeq + 1 > first)
        first = m_lastSeq + 1;
    for (unsigned long q = first; q <= s->last_event_seq; q++)
        m_log->appendPlainText(QString::fromUtf8(s->events[q % COORD_EVENT_RING]));
    m_lastSeq = s->last_event_seq;
}
