// Tray icon: switch profiles straight through the hub, open the dashboard.
#pragma once

#include "core/config.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSystemTrayIcon>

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
    void setActiveProfile(const QString& name);

signals:
    void showDashboardRequested();
    void quitRequested();

private:
    void rebuildMenu();
    void refreshActive();  // asks the hub, only when the menu is about to open
    void activate(const QString& name);

    Config m_config;
    QSystemTrayIcon m_icon;
    QMenu* m_menu;
    QHash<QString, QAction*> m_items;
    QString m_active;
};

}  // namespace citadel::gui
