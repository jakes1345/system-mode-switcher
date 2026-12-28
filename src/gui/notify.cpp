#include "notify.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QVariantMap>

namespace citadel::gui {

void notify(const QString& title, const QString& body, int timeoutMs)
{
    QDBusMessage m = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
        QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("Notify"));
    QVariantMap hints;
    hints.insert(QStringLiteral("urgency"), QVariant::fromValue<uchar>(1));  // normal
    m << QStringLiteral("Obsidian Citadel") << uint(0) << QStringLiteral("obsidian-citadel") << title << body
      << QStringList() << hints << timeoutMs;
    QDBusConnection::sessionBus().asyncCall(m);
}

}  // namespace citadel::gui
