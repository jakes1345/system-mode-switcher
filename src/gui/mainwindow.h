// Main window: header vitals, profile sidebar, service panel, telemetry, apply bar.
#pragma once

#include "core/config.h"
#include "core/hubclient.h"
#include "core/protocol.h"

#include <QMainWindow>
#include <QTimer>
#include <optional>

class QLabel;
class QPlainTextEdit;
class QProgressBar;
class QStackedWidget;
class QPushButton;
class QToolButton;

namespace citadel::gui {

class CoreMeter;
class ProfileSidebar;
class ServicePanel;
class TuningPanel;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(const Config& config, QWidget* parent = nullptr);
    // When the tray keeps the app alive, closing only hides the window
    void setHideOnClose(bool hide) { m_hideOnClose = hide; }
    void selectProfile(const QString& name);
    void log(const QString& message);
    void showHubState(const proto::SystemState& s);

signals:
    void hubStateFetched(const proto::SystemState& s);

protected:
    void showEvent(QShowEvent* e) override;
    void hideEvent(QHideEvent* e) override;
    void closeEvent(QCloseEvent* e) override;
    void changeEvent(QEvent* e) override;

private:
    QWidget* buildHeader();
    QWidget* buildTelemetry();
    QWidget* buildCenter();
    void syncAppliedProfile();  // ask the hub which profile it applied, and whether that worked
    QWidget* buildBottomBar();
    void setupShortcuts();
    void deleteProfile(const QString& name);
    void saveProfile();
    void detectActiveProfile();
    void onApply();
    void finishApply(bool ok, const std::optional<proto::ProfileResponse>& failure);
    void onPulse(const proto::TelemetryPulse& p);
    void onHubConnected(bool connected);
    void fullRefresh();
    void updateActivity();  // telemetry and auto-refresh only while visible

    Config m_config;
    QString m_activeProfile;
    bool m_hideOnClose = false;
    bool m_applying = false;

    ProfileSidebar* m_sidebar;
    ServicePanel* m_panel;
    TelemetryStream m_telemetry;
    QTimer m_autoRefresh;
    QTimer m_settle;  // asks again soon, only while an apply is running or being retried
    int m_syncSeq = 0;

    QLabel* m_hubStatus;
    QLabel* m_modeBanner;
    QLabel* m_alert;  // full-width warning under the header
    QLabel* m_gpuLabel;
    QLabel* m_ramCpuLabel;
    QLabel* m_pulseCpu;
    QLabel* m_pulseMem;
    QLabel* m_pulseNet;
    QLabel* m_heavyLoad;
    CoreMeter* m_cores;
    TuningPanel* m_tuning;
    QStackedWidget* m_centerStack;
    QProgressBar* m_diskBar;
    QProgressBar* m_progress;
    QPlainTextEdit* m_logView;
    QToolButton* m_logToggle;
    QPushButton* m_applyBtn;
};

}  // namespace citadel::gui
