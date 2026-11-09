// Small custom-painted widgets: cheaper than restyling stock widgets per update.
#pragma once

#include <QAbstractButton>
#include <QColor>
#include <QLabel>
#include <QList>
#include <QPropertyAnimation>
#include <QWidget>

namespace citadel::gui {

namespace color {
inline const QColor bgVoid{0x06, 0x0a, 0x10};
inline const QColor bgObsidian{0x0a, 0x0f, 0x1a};
inline const QColor bgSurface{0x11, 0x18, 0x27};
inline const QColor cyan{0x00, 0xd4, 0xff};
inline const QColor violet{0x8b, 0x5c, 0xf6};
inline const QColor rose{0xf4, 0x3f, 0x5e};
inline const QColor amber{0xf5, 0x9e, 0x0b};
inline const QColor green{0x10, 0xb9, 0x81};
inline const QColor textPrimary{0xf1, 0xf5, 0xf9};
inline const QColor textSecondary{0x94, 0xa3, 0xb8};
inline const QColor textMuted{0x47, 0x55, 0x69};
}  // namespace color

// Label with a QSS role and optional letter spacing (QSS has no letter-spacing)
QLabel* makeLabel(const QString& text, const char* role, qreal letterSpacing = 0, QWidget* parent = nullptr);
void setRole(QWidget* w, const char* role);
void repolish(QWidget* w);

// iOS/GTK-style on/off switch
class ToggleSwitch : public QAbstractButton {
    Q_OBJECT
    Q_PROPERTY(qreal knob READ knob WRITE setKnob)
public:
    explicit ToggleSwitch(QWidget* parent = nullptr);
    QSize sizeHint() const override { return {40, 22}; }
    qreal knob() const { return m_knob; }
    void setKnob(qreal k);

protected:
    void paintEvent(QPaintEvent*) override;
    void checkStateSet() override;
    void nextCheckState() override;

private:
    void animateTo(bool on, qreal from);
    qreal m_knob = 0;  // 0 = off, 1 = on
    QPropertyAnimation m_anim;
};

// Green/red status dot
class StatusDot : public QWidget {
    Q_OBJECT
public:
    explicit StatusDot(QWidget* parent = nullptr);
    void setOn(bool on);
    QSize sizeHint() const override { return {14, 14}; }

protected:
    void paintEvent(QPaintEvent*) override;

private:
    bool m_on = false;
};

// Per-core load tiles; repaints only when a tile changes bucket
class CoreGrid : public QWidget {
    Q_OBJECT
public:
    explicit CoreGrid(int cores, QWidget* parent = nullptr);
    void setLoads(const QList<double>& loads);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    static constexpr int kCols = 4;
    static constexpr int kTile = 56;
    static constexpr int kGap = 10;
    QList<int> m_buckets;  // 0 idle .. 5 max
};

}  // namespace citadel::gui
