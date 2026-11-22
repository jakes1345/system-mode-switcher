#include "tray.h"

#include "core/hubclient.h"
#include "core/livestate.h"
#include "core/protocol.h"
#include "notify.h"

#include <QAction>
#include <QIcon>
#include <QMenu>

namespace citadel::gui {

Tray::Tray(const Config& config, QObject* parent) : QObject(parent), m_config(config), m_menu(new QMenu)
{
    m_icon.setIcon(QIcon(QStringLiteral(":/icon.png")));
    m_icon.setToolTip(QStringLiteral("Obsidian Citadel"));
    m_icon.setContextMenu(m_menu);
    rebuildMenu();
    // No polling: the active profile is fetched when the menu opens
    connect(m_menu, &QMenu::aboutToShow, this, &Tray::refreshActive);
    connect(&m_icon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick)
            emit showDashboardRequested();
    });
}

Tray::~Tray() { delete m_menu; }  // QSystemTrayIcon doesn't own its menu

bool Tray::isAvailable() const { return QSystemTrayIcon::isSystemTrayAvailable(); }

void Tray::show() { m_icon.show(); }

void Tray::rebuildMenu()
{
    m_menu->clear();
    m_items.clear();
    QAction* title = m_menu->addAction(QStringLiteral("Obsidian Citadel"));
    title->setEnabled(false);
    m_menu->addSeparator();
    for (const auto& p : m_config.profiles.all()) {
        const QString name = p.name;
        QAction* a = m_menu->addAction(QStringLiteral("Activate: %1").arg(name));
        connect(a, &QAction::triggered, this, [this, name] { activate(name); });
        m_items.insert(name, a);
    }
    m_menu->addSeparator();
    connect(m_menu->addAction(QStringLiteral("Open Dashboard...")), &QAction::triggered, this,
            &Tray::showDashboardRequested);
    connect(m_menu->addAction(QStringLiteral("Quit")), &QAction::triggered, this, &Tray::quitRequested);
}

void Tray::setActiveProfile(const QString& name)
{
    m_active = name;
    for (auto it = m_items.cbegin(); it != m_items.cend(); ++it)
        it.value()->setText(it.key() == name ? QStringLiteral("✓ Active: %1").arg(it.key())
                                             : QStringLiteral("Switch to %1").arg(it.key()));
}

void Tray::refreshActive()
{
    hubRequest(this, QStringLiteral("get_state"), {{QStringLiteral("include_services"), false}}, 3000,
               [this](bool ok, const QJsonObject& result, const QString&) {
                   if (ok)
                       setActiveProfile(proto::SystemState::fromJson(result).activeProfile);
               });
}

void Tray::activate(const QString& name)
{
    hubRequest(this, QStringLiteral("set_profile"), {{QStringLiteral("profile_name"), name}}, 180000,
               [this, name](bool ok, const QJsonObject& result, const QString& error) {
                   if (!ok) {
                       notify(QStringLiteral("Obsidian Citadel"), QStringLiteral("Error switching profile: %1").arg(error));
                       return;
                   }
                   const proto::ProfileResponse r = proto::ProfileResponse::fromJson(result);
                   const ProfileConfig* prof = m_config.profiles.find(name);
                   if (r.success) {
                       setActiveProfile(name);
                       notify(prof ? QStringLiteral("%1 %2 MODE").arg(prof->icon, prof->name.toUpper()) : name,
                              prof ? describeProfile(*prof, m_config.services).mid(0, 3).join(u'\n') : r.message);
                   } else {
                       notify(QStringLiteral("Obsidian Citadel"), r.message);
                   }
               });
}

}  // namespace citadel::gui
