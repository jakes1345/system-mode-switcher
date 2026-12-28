#include "tray.h"

#include "core/hubclient.h"
#include "core/livestate.h"
#include "core/modestatus.h"
#include "core/protocol.h"
#include "notify.h"
#include "widgets.h"

#include <QAction>
#include <QIcon>
#include <QMenu>
#include <QPainter>

namespace citadel::gui {

namespace {

constexpr int kSettleMs = 5000;
constexpr int kNoHubMs = 30000;

// The app icon, with a dot in `badge` when something needs attention
QIcon trayIcon(const QColor& badge = {})
{
    const QIcon icon(QStringLiteral(":/icon.png"));
    if (!badge.isValid())
        return icon;
    QPixmap pm = icon.pixmap(64, 64);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(Qt::white, 4));
    p.setBrush(badge);
    p.drawEllipse(QRectF(pm.width() * 0.45, pm.height() * 0.45, pm.width() * 0.5, pm.height() * 0.5));
    return pm;
}

}  // namespace

Tray::Tray(const Config& config, QObject* parent) : QObject(parent), m_config(config), m_menu(new QMenu)
{
    m_icon.setIcon(trayIcon());
    m_icon.setToolTip(QStringLiteral("Obsidian Citadel"));
    m_icon.setContextMenu(m_menu);
    rebuildMenu();
    connect(m_menu, &QMenu::aboutToShow, this, &Tray::refreshActive);
    m_recheck.setSingleShot(true);
    connect(&m_recheck, &QTimer::timeout, this, &Tray::refreshActive);
    connect(&m_icon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick)
            emit showDashboardRequested();
    });
}

Tray::~Tray() { delete m_menu; }  // QSystemTrayIcon doesn't own its menu

bool Tray::isAvailable() const { return QSystemTrayIcon::isSystemTrayAvailable(); }

void Tray::show()
{
    m_icon.show();
    refreshActive();  // a mode restored at boot may have failed before anyone looked
}

void Tray::rebuildMenu()
{
    m_menu->clear();
    m_items.clear();
    m_title = m_menu->addAction(QStringLiteral("Obsidian Citadel"));
    m_title->setEnabled(false);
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

void Tray::showHubState(const proto::SystemState& s)
{
    using Level = ModeStatus::Level;
    if (!m_icon.isVisible())
        return;
    const QString name = s.profileName();
    const ProfileConfig* prof = m_config.profiles.find(name);
    const ModeStatus m = describeMode(s, prof && prof->tweaks.stealthMode);
    const bool bad = m.level == Level::Failed || m.exposed;
    const bool calm = m.level == Level::Ok || m.level == Level::None;

    m_icon.setIcon(trayIcon(bad ? color::rose : calm ? QColor() : color::amber));
    m_icon.setToolTip(m.level == Level::None ? QStringLiteral("Obsidian Citadel")
                                             : QStringLiteral("Obsidian Citadel — %1\n%2").arg(m.headline, m.detail).trimmed());
    m_title->setText(calm ? QStringLiteral("Obsidian Citadel") : QStringLiteral("⚠ ") + m.headline);
    const QString label = m.level == Level::Ok       ? QStringLiteral("✓ Active: %1")
                          : m.level == Level::Busy   ? QStringLiteral("… Applying: %1")
                          : m.level == Level::Failed ? QStringLiteral("✗ FAILED: %1 (click to retry)")
                                                     : QStringLiteral("? Unconfirmed: %1");
    for (auto it = m_items.cbegin(); it != m_items.cend(); ++it)
        it.value()->setText((it.key() == name ? label : QStringLiteral("Switch to %1")).arg(it.key()));

    // Nobody clicked anything for a restore at boot, so say it once ourselves
    if (s.apply.retrying && m.level == Level::Failed && m_warnedAbout != name) {
        m_warnedAbout = name;
        notify(m.headline, m.detail);
    } else if (m.level == Level::Ok) {
        if (m_warnedAbout == name)
            notify(m.headline, QStringLiteral("%1 is now fully applied.").arg(name));
        m_warnedAbout.clear();
    }

    m_settled = m.level != Level::Busy && !s.apply.retrying;
    if (m_settled)
        m_recheck.stop();
    else
        m_recheck.start(kSettleMs);
}

void Tray::refreshActive()
{
    hubRequest(this, QStringLiteral("get_state"), {{QStringLiteral("include_services"), false}}, 3000,
               [this](bool ok, const QJsonObject& result, const QString&) {
                   if (!ok) {
                       if (!m_settled)
                           m_recheck.start(kNoHubMs);
                       return;
                   }
                   const proto::SystemState s = proto::SystemState::fromJson(result);
                   showHubState(s);
                   emit hubStateFetched(s);
               });
}

void Tray::activate(const QString& name)
{
    hubRequest(this, QStringLiteral("set_profile"), {{QStringLiteral("profile_name"), name}}, 180000,
               [this, name](bool ok, const QJsonObject& result, const QString& error) {
                   refreshActive();
                   if (!ok) {
                       notify(QStringLiteral("Obsidian Citadel"), QStringLiteral("Error switching profile: %1").arg(error));
                       return;
                   }
                   const proto::ProfileResponse r = proto::ProfileResponse::fromJson(result);
                   const ProfileConfig* prof = m_config.profiles.find(name);
                   if (r.success) {
                       notify(prof ? QStringLiteral("%1 %2 MODE").arg(prof->icon, prof->name.toUpper()) : name,
                              prof ? describeProfile(*prof, m_config).mid(0, 3).join(u'\n') : r.message);
                   } else if (prof) {
                       const ModeStatus m = describeFailure(*prof, r);
                       notify(prof->icon + u' ' + m.headline, m.detail);
                   } else {
                       notify(QStringLiteral("Obsidian Citadel"), r.message);
                   }
               });
    QTimer::singleShot(300, this, &Tray::refreshActive);  // show it as applying meanwhile
}

}  // namespace citadel::gui
