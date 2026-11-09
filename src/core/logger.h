// Hub log: stderr (journald) plus a rotating file in $CITADEL_LOG_DIR.
#pragma once

#include <QString>

namespace citadel::log {

// Opens $CITADEL_LOG_DIR/citadel.log (if set and writable). Call once at startup.
void init();
void info(const QString& module, const QString& message);
void warn(const QString& module, const QString& message);
void error(const QString& module, const QString& message);

}  // namespace citadel::log
