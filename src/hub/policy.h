// Hub trust policy — what the root daemon accepts from where.
//
// Anything that becomes a shell command (process start/stop/grep, the set of
// manageable services) comes only from a root-owned system config or the
// built-in defaults. The desktop user's file and dashboard requests contribute
// data only: booleans for known services/processes and validated tweak values.
#pragma once

#include "core/config.h"
#include "core/protocol.h"

#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <optional>

namespace citadel::policy {

extern const QSet<QString> kValidGovernors;
extern const QSet<QString> kValidThp;

// Why `path` can't be trusted to hold root commands, or empty if it can: the
// file and every parent directory must be owned by a trusted uid and not
// group/world-writable (a root-owned sticky directory like /tmp is fine).
QString untrustedReason(const QString& path, const QList<uint>& trustedUids = {0});

TweakConfig sanitizeTweaks(const TweakConfig& t);
// Only known services/processes and safe tweak values survive
ProfileConfig sanitizeProfile(const ProfileConfig& profile, const Config& config, QStringList* notes);

// Services/processes from the root-owned system config (or defaults);
// profiles from the user's file, sanitized.
Config loadHubConfig(const QString& userPath, const QString& systemPath, QStringList* notes,
                     const QList<uint>& trustedUids = {0});

// Named profile with the dashboard's switch state layered on top, sanitized.
// nullopt (with the reason in *notes) when the profile is unknown.
std::optional<ProfileConfig> resolveProfile(const Config& config, const QString& name,
                                            const std::optional<proto::Overrides>& overrides, QStringList* notes);

}  // namespace citadel::policy
