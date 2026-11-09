// Centre pane — services, processes, hardware cockpit and system tweaks.
//
// Switches show the desired state; status dots show the live state.
#pragma once

#include "core/config.h"
#include "core/probes.h"

#include <QHash>
#include <QWidget>
#include <functional>
#include <optional>

class QComboBox;
class QLabel;
class QLineEdit;
class QSlider;
class QVBoxLayout;

namespace citadel::gui {

class StatusDot;
class ToggleSwitch;

class ServiceRow : public QWidget {
    Q_OBJECT
public:
    ServiceRow(const QString& key, const QString& display, const QString& description, QWidget* parent = nullptr);
    void setInstalled(bool installed);
    void setStatus(bool active);
    bool matches(const QString& query) const;

    const QString key;
    ToggleSwitch* toggle;

private:
    QLabel* m_name;
    QLabel* m_desc;
    StatusDot* m_dot;
    QString m_baseDesc;
};

struct DesiredState {
    BoolMap services;
    BoolMap processes;
    int swappiness = 30;
    bool unredirect = false;
    bool gpuPerf = false;
    QString cpuGov;
    std::optional<int> gpuPowerLimit;
    QString thp;
};

class ServicePanel : public QWidget {
    Q_OBJECT
public:
    explicit ServicePanel(const Config& config, QWidget* parent = nullptr);

    // Dots only, from live state. Never touches the switches.
    void refreshStatus();
    // Switches and dots from live state — unless a just-applied profile is
    // still converging (guard active), then dots only.
    void refreshSwitches(std::function<void()> onDone = {});
    // Switches and preview dots from a profile. Applies nothing.
    void applyProfile(const ProfileConfig& profile);
    DesiredState collectDesiredState() const;

    bool switchState(const QString& service, bool* found) const;
    bool processSwitchState(const QString& id, bool* found) const;

    bool applyGuard = false;  // true while a profile is being applied/converging

private:
    struct Probe {
        Snapshot snapshot;
        int swappiness = 30;
        bool unredirect = false;
        std::optional<bool> gpuPerf;
    };
    QWidget* addTweakRow(QVBoxLayout* box, const QString& label, QWidget* control);
    ToggleSwitch* addTweakSwitch(QVBoxLayout* box, const QString& label);
    QSlider* addTweakSlider(QVBoxLayout* box, const QString& label, int low, int high, int value, QLabel** valueLabel);
    QComboBox* addTweakCombo(QVBoxLayout* box, const QString& label, const QList<QPair<QString, QString>>& options,
                             const QString& active);
    void runProbe(bool full, std::function<void(const Probe&)> apply);
    void applySnapshot(const Snapshot& s, bool setSwitches);
    void onSearch(const QString& query);

    Config m_config;
    QHash<QString, ServiceRow*> m_serviceRows;
    QHash<QString, ServiceRow*> m_processRows;
    QStringList m_serviceOrder;
    QStringList m_processOrder;
    QLineEdit* m_search;
    QComboBox* m_govCombo;
    QComboBox* m_thpCombo;
    QSlider* m_plSlider = nullptr;
    QSlider* m_swapSlider;
    ToggleSwitch* m_unredirect;
    ToggleSwitch* m_gpuPerf;
};

}  // namespace citadel::gui
