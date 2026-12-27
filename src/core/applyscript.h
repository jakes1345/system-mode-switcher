// Builds the root bash script for a profile switch or a drift correction.
#pragma once

#include "core/config.h"
#include "core/probes.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace citadel {

struct DesktopAccount {
    uint uid = 0;
    uint gid = 0;
    QString name;
    QString home;
};

// The user host processes are started/stopped as: $CITADEL_USER (set in
// citadel-hub.service for the root hub), else whoever builds the script.
std::optional<DesktopAccount> desktopAccount();

struct ApplyRequest {
    QStringList servicesToStart;
    QStringList servicesToStop;
    QStringList servicesToFreeze;
    QList<ProcessConfig> processesToStart;
    QList<ProcessConfig> processesToKill;
    QList<ProcessConfig> processesToFreeze;

    TweakConfig tweaks;
    // true: full profile apply (kernel/hardware tuning + services)
    // false: drift correction, only the listed services/processes
    bool fullApply = true;
    // Another attempt at a full apply that failed: leaves out what must not
    // happen over and over (reconnecting links, cycling swap)
    bool retry = false;
    // Units whose runtime mask from an earlier profile should be lifted
    QStringList servicesToUnmask;

    // Injected so tests don't depend on the machine they run on
    GpuVendor gpu = GpuVendor::Unknown;
    std::optional<DesktopAccount> account;
    QString shadowRoot;   // ShadowCypher checkout put on the user's PYTHONPATH, if it exists
};

// Request with gpu/account/shadowRoot filled in from this machine
ApplyRequest applyRequestForThisHost();

QString buildApplyScript(const ApplyRequest& req);

// The network part of a full apply: MAC, Tor routing, SSH reject and Bluetooth for
// a stealth profile, or undoing them for any other. Needs the prelude.
QString networkStep(const ApplyRequest& req);

// The bash prelude every script starts with (helpers: citadel_fail, citadel_pids...)
QString scriptPrelude();

struct ApplyResult {
    bool ok = false;
    QString output;
};

// What went wrong, in the script's own words; never empty for a failed result
QStringList failedSteps(const ApplyResult& r);

// Run a script as root: directly when we are root, else through
// `pkexec /usr/local/bin/citadel-apply` (admin password required).
ApplyResult runApplyScript(const QString& script, int timeoutMs = 120000);

}  // namespace citadel
