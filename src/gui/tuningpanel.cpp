#include "tuningpanel.h"

#include "widgets.h"

#include <QPainter>
#include <QPainterPath>

namespace citadel::gui {

namespace {

constexpr int kRowH = 30;
constexpr int kGroupH = 34;
constexpr int kHeaderH = 64;

QFont monoFont(int px, int weight = QFont::Normal)
{
    QFont f(QStringLiteral("JetBrains Mono"));
    f.setStyleHint(QFont::Monospace);
    f.setPixelSize(px);
    f.setWeight(static_cast<QFont::Weight>(weight));
    return f;
}

QFont uiFont(int px, int weight = QFont::Normal, qreal spacing = 0)
{
    QFont f(QStringLiteral("Inter"));
    f.setPixelSize(px);
    f.setWeight(static_cast<QFont::Weight>(weight));
    if (spacing)
        f.setLetterSpacing(QFont::AbsoluteSpacing, spacing);
    return f;
}

QColor statusColor(Knob::Status s)
{
    switch (s) {
    case Knob::Status::Match: return color::green;
    case Knob::Status::Mismatch: return color::rose;
    case Knob::Status::Absent: return color::textMuted;
    case Knob::Status::Neutral: break;
    }
    return color::textSecondary;
}

QString statusText(Knob::Status s)
{
    switch (s) {
    case Knob::Status::Match: return QStringLiteral("APPLIED");
    case Knob::Status::Mismatch: return QStringLiteral("NOT APPLIED");
    case Knob::Status::Absent: return QStringLiteral("N/A");
    case Knob::Status::Neutral: break;
    }
    return QStringLiteral("UNTOUCHED");
}

}  // namespace

TuningPanel::TuningPanel(QWidget* parent) : QWidget(parent)
{
    setAttribute(Qt::WA_OpaquePaintEvent);
    m_timer.setInterval(2000);
    connect(&m_timer, &QTimer::timeout, this, &TuningPanel::refresh);
}

void TuningPanel::setProfile(const ProfileConfig* p)
{
    m_profile = p ? std::optional<ProfileConfig>(*p) : std::nullopt;
    refresh();
}

void TuningPanel::refresh()
{
    m_knobs = m_probe.sample(m_profile ? &m_profile->tweaks : nullptr);
    QString group;
    int h = kHeaderH;
    for (const Knob& k : m_knobs) {
        if (k.group != group) {
            group = k.group;
            h += kGroupH;
        }
        h += kRowH;
    }
    setMinimumHeight(h + 16);
    update();
}

void TuningPanel::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    refresh();
    m_timer.start();
}

void TuningPanel::hideEvent(QHideEvent* e)
{
    QWidget::hideEvent(e);
    m_timer.stop();
}

void TuningPanel::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), color::bgObsidian);
    const int x0 = 24, w = width() - 48;

    // Summary: how many of the knobs this profile touches are really in place
    int touched = 0, ok = 0;
    for (const Knob& k : m_knobs) {
        if (k.status == Knob::Status::Match || k.status == Knob::Status::Mismatch)
            ++touched;
        ok += k.status == Knob::Status::Match;
    }
    p.setFont(uiFont(10, QFont::Black, 2));
    p.setPen(color::textMuted);
    p.drawText(QRect(x0, 14, w, 16), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("KERNEL STATE — READ LIVE FROM /sys AND /proc"));
    p.setFont(uiFont(20, QFont::Black));
    const QColor verdict = !m_profile ? color::textSecondary : ok == touched ? color::green : color::rose;
    p.setPen(verdict);
    const QString headline = !m_profile ? QStringLiteral("No profile active")
                             : touched == 0
                                 ? QStringLiteral("%1 leaves kernel tuning alone").arg(m_profile->name)
                                 : QStringLiteral("%1 / %2 settings applied").arg(ok).arg(touched);
    p.drawText(QRect(x0, 30, w, 28), Qt::AlignLeft | Qt::AlignVCenter, headline);
    if (m_profile) {
        p.setFont(uiFont(11, QFont::DemiBold));
        p.setPen(QColor(m_profile->color).isValid() ? QColor(m_profile->color) : color::cyan);
        p.drawText(QRect(x0, 30, w, 28), Qt::AlignRight | Qt::AlignVCenter, m_profile->icon + u' ' + m_profile->name.toUpper());
    }

    const int colLive = x0 + int(w * 0.40), colTarget = x0 + int(w * 0.66), colStatus = x0 + w - 104;
    int y = kHeaderH;
    QString group;
    for (const Knob& k : m_knobs) {
        if (k.group != group) {
            group = k.group;
            y += 10;
            p.setFont(uiFont(10, QFont::Black, 2));
            p.setPen(color::cyan);
            p.drawText(QRect(x0, y, w, 18), Qt::AlignLeft | Qt::AlignVCenter, group.toUpper());
            p.setPen(QColor(255, 255, 255, 14));
            p.drawLine(x0 + 90, y + 9, x0 + w, y + 9);
            y += kGroupH - 10;
        }
        const QRect row(x0, y, w, kRowH - 4);
        p.setPen(Qt::NoPen);
        p.setBrush(color::bgSurface);
        p.drawRoundedRect(row, 6, 6);
        const QColor sc = statusColor(k.status);
        p.setBrush(sc);
        p.drawRoundedRect(QRect(row.left(), row.top() + 5, 3, row.height() - 10), 1.5, 1.5);

        p.setFont(uiFont(12, QFont::DemiBold));
        p.setPen(color::textPrimary);
        p.drawText(row.adjusted(14, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, k.label);
        p.setFont(monoFont(12, QFont::Bold));
        p.setPen(k.status == Knob::Status::Mismatch ? color::rose : color::textPrimary);
        p.drawText(QRect(colLive, row.top(), colTarget - colLive - 8, row.height()), Qt::AlignLeft | Qt::AlignVCenter,
                   p.fontMetrics().elidedText(k.live.isEmpty() ? QStringLiteral("—") : k.live, Qt::ElideRight, colTarget - colLive - 8));
        p.setFont(monoFont(11));
        p.setPen(color::textMuted);
        if (!k.target.isEmpty())
            p.drawText(QRect(colTarget, row.top(), colStatus - colTarget - 8, row.height()), Qt::AlignLeft | Qt::AlignVCenter,
                       QStringLiteral("want ") + k.target);

        const QRect pill(colStatus, row.top() + 5, 96, row.height() - 10);
        QColor fill = sc;
        fill.setAlpha(36);
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);
        p.setFont(uiFont(9, QFont::Black, 1));
        p.setPen(sc);
        p.drawText(pill, Qt::AlignCenter, statusText(k.status));
        y += kRowH;
    }
}

// ── CoreMeter ───────────────────────────────────────────────────────────────

CoreMeter::CoreMeter(QWidget* parent) : QWidget(parent) {}

QSize CoreMeter::sizeHint() const
{
    return {290, qMax(1, int(m_mhz.size())) * 22};
}

void CoreMeter::setLoads(const QList<double>& loads)
{
    m_loads = loads;
    m_mhz = m_probe.coreMhz();
    m_shielded = m_probe.shieldedCpus();
    setMinimumHeight(int(m_mhz.size()) * 22);
    updateGeometry();
    update();
}

void CoreMeter::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const int n = qMax(m_mhz.size(), m_loads.size());
    const int barX = 92, barW = width() - barX - 58;
    for (int i = 0; i < n; ++i) {
        const int y = i * 22;
        const bool reserved = m_shielded.contains(i);
        const double load = qBound(0.0, m_loads.value(i), 100.0);
        p.setFont(monoFont(11, QFont::Bold));
        p.setPen(reserved ? color::amber : color::textSecondary);
        p.drawText(QRect(0, y, 42, 18), Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("CPU%1").arg(i));
        p.setFont(monoFont(11));
        p.setPen(color::textPrimary);
        p.drawText(QRect(40, y, 50, 18), Qt::AlignRight | Qt::AlignVCenter,
                   m_mhz.value(i) ? QString::number(m_mhz.value(i)) : QStringLiteral("—"));
        p.setPen(Qt::NoPen);
        p.setBrush(color::bgSurface);
        p.drawRoundedRect(QRect(barX, y + 5, barW, 8), 4, 4);
        const QColor c = load > 85 ? color::rose : load > 60 ? color::amber : color::cyan;
        p.setBrush(c);
        p.drawRoundedRect(QRectF(barX, y + 5, barW * load / 100.0, 8), 4, 4);
        p.setFont(monoFont(10, reserved ? QFont::Bold : QFont::Normal));
        p.setPen(reserved ? color::amber : color::textMuted);
        p.drawText(QRect(barX + barW + 6, y, 52, 18), Qt::AlignLeft | Qt::AlignVCenter,
                   reserved ? QStringLiteral("GAME") : QStringLiteral("%1%").arg(qRound(load)));
    }
}

}  // namespace citadel::gui
