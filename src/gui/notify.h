#pragma once

#include <QString>

namespace citadel::gui {

// Desktop notification via org.freedesktop.Notifications. Fire-and-forget: a
// missing notification daemon is not an error (the log has the result).
void notify(const QString& title, const QString& body, int timeoutMs = 5000);

}  // namespace citadel::gui
