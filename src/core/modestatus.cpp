#include "core/modestatus.h"

#include "core/applyscript.h"

namespace citadel {

ModeStatus describeMode(const proto::SystemState& s, bool stealth)
{
    using State = proto::ApplyStatus::State;
    using Level = ModeStatus::Level;
    const proto::ApplyStatus& a = s.apply;
    const QString name = s.profileName();
    if (name.isEmpty() && a.state == State::Idle)
        return {Level::None, QStringLiteral("NO MODE APPLIED"), QString(), false};
    if (name.isEmpty())
        return {Level::Unknown, QStringLiteral("MODE UNKNOWN"),
                QStringLiteral("The hub does not report which mode is in place; it may be an older version."), false};
    if (a.state == State::Ok)
        return {Level::Ok, QStringLiteral("%1 MODE").arg(name.toUpper()), QString(), false};

    // Until a stealth profile is known to be in place, the safe reading is that nothing is hidden
    const bool exposed = a.stealth || stealth;
    QString warning, advice;
    if (exposed) {
        warning = QStringLiteral(" · ASSUME NO TOR");
        advice = QStringLiteral(" Assume your traffic is going out directly, not through Tor.");
    }
    const QString steps = a.failedSteps.join(QStringLiteral("; "));
    if (a.state == State::Applying) {
        QString detail = QStringLiteral("%1 is still being applied.").arg(name);
        if (!steps.isEmpty())
            detail += QStringLiteral(" The last attempt failed: %1.").arg(steps);
        return {Level::Busy, QStringLiteral("APPLYING %1").arg(name.toUpper()) + warning, detail + advice, exposed};
    }
    if (a.state == State::Failed)
        return {Level::Failed, QStringLiteral("%1 FAILED").arg(name.toUpper()) + warning,
                QStringLiteral("%1 did not fully apply: %2.").arg(name, steps) + advice
                    + (a.retrying ? QStringLiteral(" The hub keeps retrying.") : QStringLiteral(" Apply it again to retry.")),
                exposed};
    return {Level::Unknown, QStringLiteral("%1 UNCONFIRMED").arg(name.toUpper()) + warning,
            QStringLiteral("The running hub does not report whether %1 applied; it may be an older version.").arg(name) + advice,
            exposed};
}

ModeStatus describeFailure(const ProfileConfig& p, const proto::ProfileResponse& r)
{
    proto::SystemState s;
    s.apply.state = proto::ApplyStatus::State::Failed;
    s.apply.profile = p.name;
    s.apply.stealth = p.tweaks.stealthMode;
    s.apply.failedSteps = failedSteps({false, r.output.isEmpty() ? r.message : r.output});
    return describeMode(s);
}

}  // namespace citadel
