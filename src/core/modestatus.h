// The one wording of "which mode are we in" for the dashboard, the tray and the
// CLI, so none of them can show a mode that isn't in place as if it were.
#pragma once

#include "core/protocol.h"

#include <QString>

namespace citadel {

struct ModeStatus {
    enum class Level { None, Ok, Busy, Unknown, Failed };
    Level level = Level::None;
    QString headline;  // short, upper case: "GAMING MODE", "RED TEAM FAILED · ASSUME NO TOR"
    QString detail;    // what went wrong and what it means; empty when there is nothing to add
    bool exposed = false;  // the mode promises Tor routing that is not known to be in place
};

// `stealth`: the client's own config says this is a stealth profile (an older
// hub doesn't report it)
ModeStatus describeMode(const proto::SystemState& s, bool stealth = false);
// The same for an unsuccessful set_profile reply
ModeStatus describeFailure(const ProfileConfig& p, const proto::ProfileResponse& r);

}  // namespace citadel
