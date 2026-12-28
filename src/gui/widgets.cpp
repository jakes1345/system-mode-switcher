#include "widgets.h"

#include <QPainter>
#include <QPainterPath>
#include <QStyle>

namespace citadel::gui {

void setRole(QWidget* w, const char* role) { w->setProperty("role", QString::fromLatin1(role)); }

void repolish(QWidget* w)
{
    w->style()->unpolish(w);
    w->style()->polish(w);
    w->update();
}

QLabel* makeLabel(const QString& text, const char* role, qreal letterSpacing, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    setRole(l, role);
    if (letterSpacing > 0) {
        QFont f = l->font();
        f.setLetterSpacing(QFont::AbsoluteSpacing, letterSpacing);
        l->setFont(f);
    }
    return l;
}

// ── ToggleSwitch ────────────────────────────────────────────────────────────

ToggleSwitch::ToggleSwitch(QWidget* parent) : QAbstractButton(parent), m_anim(this, "knob")
{
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_anim.setDuration(120);
}

void ToggleSwitch::setKnob(qreal k)
{
    m_knob = k;
    update();
}

void ToggleSwitch::animateTo(bool on, qreal from)
{
    m_anim.stop();
    if (!isVisible()) {
        setKnob(on ? 1 : 0);
        return;
    }
    m_anim.setStartValue(from);
    m_anim.setEndValue(on ? 1.0 : 0.0);
    m_anim.start();
}

void ToggleSwitch::checkStateSet()
{
    // setChecked() from code: jump, don't animate dozens of switches at once
    m_anim.stop();
    setKnob(isChecked() ? 1 : 0);
}

void ToggleSwitch::nextCheckState()
{
    const qreal from = m_knob;  // the base call jumps the knob via checkStateSet()
    QAbstractButton::nextCheckState();
    animateTo(isChecked(), from);
}

void ToggleSwitch::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    if (!isEnabled())
        p.setOpacity(0.35);
    const QRectF track = QRectF(rect()).adjusted(1, 2, -1, -2);
    const qreal r = track.height() / 2;
    QColor fill = color::bgSurface;
    QColor border = color::textMuted;
    if (m_knob > 0) {
        auto mix = [this](const QColor& a, const QColor& b) {
            return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * m_knob,
                                    a.greenF() + (b.greenF() - a.greenF()) * m_knob,
                                    a.blueF() + (b.blueF() - a.blueF()) * m_knob);
        };
        fill = mix(color::bgSurface, color::cyan);
        border = mix(color::textMuted, color::cyan);
    }
    p.setPen(QPen(border, 1));
    p.setBrush(fill);
    p.drawRoundedRect(track, r, r);
    const qreal d = track.height() - 4;
    const qreal x = track.left() + 2 + (track.width() - d - 4) * m_knob;
    p.setPen(Qt::NoPen);
    p.setBrush(color::textPrimary);
    p.drawEllipse(QRectF(x, track.top() + 2, d, d));
}

// ── StatusDot ───────────────────────────────────────────────────────────────

StatusDot::StatusDot(QWidget* parent) : QWidget(parent) { setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed); }

void StatusDot::setOn(bool on)
{
    if (on == m_on)
        return;
    m_on = on;
    update();
}

void StatusDot::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    if (!isEnabled())
        p.setOpacity(0.35);
    const QColor c = m_on ? color::green : color::rose;
    QColor glow = c;
    glow.setAlphaF(0.25);
    p.setPen(Qt::NoPen);
    p.setBrush(glow);
    p.drawEllipse(QRectF(rect()).adjusted(0, 0, 0, 0));
    p.setBrush(c);
    p.drawEllipse(QRectF(rect()).adjusted(3, 3, -3, -3));
}

// ── CoreGrid ────────────────────────────────────────────────────────────────

CoreGrid::CoreGrid(int cores, QWidget* parent) : QWidget(parent), m_buckets(qMax(1, cores), 0)
{
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QSize CoreGrid::sizeHint() const
{
    const int rows = (m_buckets.size() + kCols - 1) / kCols;
    const int cols = qMin<int>(kCols, m_buckets.size());
    return {cols * kTile + (cols - 1) * kGap, rows * kTile + (rows - 1) * kGap};
}

void CoreGrid::setLoads(const QList<double>& loads)
{
    bool changed = false;
    for (int i = 0; i < m_buckets.size() && i < loads.size(); ++i) {
        const double v = loads[i];
        const int b = v >= 90 ? 5 : v >= 65 ? 4 : v >= 30 ? 3 : v >= 10 ? 2 : v > 0 ? 1 : 0;
        if (b != m_buckets[i]) {
            m_buckets[i] = b;
            changed = true;
        }
    }
    if (changed)
        update();
}

void CoreGrid::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    for (int i = 0; i < m_buckets.size(); ++i) {
        const QRectF r((i % kCols) * (kTile + kGap) + 0.5, (i / kCols) * (kTile + kGap) + 0.5, kTile - 1, kTile - 1);
        QColor fill(2, 6, 23, 153), border(255, 255, 255, 20);
        switch (m_buckets[i]) {
        case 1: fill.setAlpha(204); border = QColor(255, 255, 255, 13); break;
        case 2: border = QColor(0, 212, 255, 26); break;
        case 3: fill = border = color::green; break;
        case 4: fill = border = color::amber; break;
        case 5: fill = border = color::rose; break;
        default: break;
        }
        if (m_buckets[i] >= 3) {
            QColor glow = fill;
            glow.setAlpha(60);
            p.setPen(Qt::NoPen);
            p.setBrush(glow);
            p.drawRoundedRect(r.adjusted(-3, -3, 3, 3), 10, 10);
        }
        p.setPen(QPen(border, 1));
        p.setBrush(fill);
        p.drawRoundedRect(r, 8, 8);
    }
}

}  // namespace citadel::gui
