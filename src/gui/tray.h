// Tray icon: switch profiles straight through the hub, open the dashboard.
#pragma once

#include "core/config.h"
#include "core/protocol.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSystemTrayIcon>
#include <QTimer>

class QAction;
class QMenu;

namespace citadel::gui {

class Tray : public QObject {
    Q_OBJECT
public:
    explicit Tray(const Config& config, QObject* parent = nullptr);
    ~Tray() override;
    bool isAvailable() const;
    void show();
    void showHubState(const proto::SystemState& s);

signals:
    void hubStateFetched(const proto::SystemState& s);
    void showDashboardRequested();
    void quitRequested();

private:
    void rebuildMenu();
    // Asks the hub: at start, when the menu opens, and again soon only while a
    // mode is being applied or retried (or the hub hasn't answered yet)
    void refreshActive();
    void activate(const QString& name);

    Config m_config;
    QSystemTrayIcon m_icon;
    QMenu* m_menu;
    QHash<QString, QAction*> m_items;
    QAction* m_title = nullptr;
    QTimer m_recheck;
    bool m_settled = false;  // the hub answered, and has nothing in progress
    QString m_warnedAbout;  // profile whose failing restore the user was told about
};

}  // namespace citadel::gui
