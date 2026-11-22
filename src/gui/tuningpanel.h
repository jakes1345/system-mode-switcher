// Live kernel state vs. what the active profile wants, read straight from /sys and /proc
#pragma once

#include "core/config.h"
#include "core/livestate.h"

#include <QTimer>
#include <QWidget>

namespace citadel::gui {

class TuningPanel : public QWidget {
    Q_OBJECT
public:
    explicit TuningPanel(QWidget* parent = nullptr);
    void setProfile(const ProfileConfig* p);  // null = no profile active
    void refresh();
    QSize sizeHint() const override { return {560, 600}; }

protected:
    void paintEvent(QPaintEvent*) override;
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;

private:
    KernelProbe m_probe;
    std::optional<ProfileConfig> m_profile;
    QList<Knob> m_knobs;
    QTimer m_timer;
};

// One row per logical CPU: live MHz, load bar, and whether it is reserved by core shielding
class CoreMeter : public QWidget {
    Q_OBJECT
public:
    explicit CoreMeter(QWidget* parent = nullptr);
    void setLoads(const QList<double>& loads);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    KernelProbe m_probe;
    QList<double> m_loads;
    QList<int> m_mhz;
    QList<int> m_shielded;
};

}  // namespace citadel::gui
