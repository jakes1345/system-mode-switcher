#include "core/applyscript.h"

#include "core/shell.h"

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryFile>
#include <pwd.h>
#include <unistd.h>

namespace citadel {

namespace {

const char* const kPrelude = R"BASH(
# No `set -e`: every step runs. Failures of the steps that matter are counted
# and turned into a non-zero exit so the caller gets a real result.
CITADEL_FAILURES=0
citadel_fail() { echo "FAILED: $*" >&2; CITADEL_FAILURES=$((CITADEL_FAILURES + 1)); }

# Write a value to a kernel/cgroup file that may not exist here, quietly.
# (`echo v > f 2>/dev/null` still prints the error: the redirect to f fails
# before stderr points at /dev/null.)
citadel_write() { { echo "$1" > "$2"; } 2>/dev/null; }

# pgrep -f minus processes living inside containers (Docker restarts those).
citadel_pids() {
    local pid
    for pid in $(pgrep -f -- "$1" 2>/dev/null); do
        grep -qsE 'docker|containerd|libpod' "/proc/$pid/cgroup" || echo "$pid"
    done
}

# Units that can wake a service back up: sockets, paths, timers.
citadel_triggers() { systemctl show -p TriggeredBy --value "$1" 2>/dev/null; }

# Stop a service and keep it stopped: stop its triggers and mask it for this boot
# so socket, D-Bus and dependency activation can't bring it straight back.
citadel_stop_unit() {
    local t
    for t in $(citadel_triggers "$1"); do systemctl stop "$t" 2>/dev/null || true; done
    systemctl mask --runtime "$1" >/dev/null 2>&1 || true
    systemctl stop "$1" || citadel_fail "stop $1"
}

citadel_start_unit() {
    local t
    systemctl unmask --runtime "$1" >/dev/null 2>&1 || true
    systemctl thaw "$1" 2>/dev/null || true
    for t in $(citadel_triggers "$1"); do systemctl start "$t" 2>/dev/null || true; done
    systemctl start "$1" || citadel_fail "start $1"
}
)BASH";

QString q(const QString& s) { return shellQuote(s); }

// Command prefix that runs the rest of the line as the desktop user, with the
// environment `systemctl --user` and ShadowCypher modules need.
QString asUserPrefix(const ApplyRequest& req)
{
    if (!req.account)
        return {};
    const DesktopAccount& a = *req.account;
    QStringList env{QStringLiteral("XDG_RUNTIME_DIR=/run/user/%1").arg(a.uid),
                    QStringLiteral("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/%1/bus").arg(a.uid)};
    // User-owned code goes on the user's PYTHONPATH only, never on root's
    if (!req.shadowRoot.isEmpty()) {
        env << QStringLiteral("PYTHONPATH=") + q(req.shadowRoot) << QStringLiteral("SHADOW_ROOT=") + q(req.shadowRoot);
    }
    return QStringLiteral("setpriv --reuid=%1 --regid=%2 --init-groups --reset-env env %3")
        .arg(a.uid)
        .arg(a.gid)
        .arg(env.join(u' '));
}

// GPU power limit in watts, or the card's default when unset. A requested
// limit that can't be set counts as a failure.
QString gpuPowerLimitStep(GpuVendor gpu, std::optional<int> watts)
{
    if (gpu == GpuVendor::Nvidia) {
        if (watts && *watts > 0)
            return QStringLiteral("nvidia-smi -pl %1 >/dev/null || citadel_fail 'GPU power limit %1 W'").arg(*watts);
        return QStringLiteral(
            "nvidia-smi --query-gpu=index,power.default_limit --format=csv,noheader,nounits 2>/dev/null"
            " | while IFS=', ' read -r i w; do nvidia-smi -i \"$i\" -pl \"${w%.*}\" >/dev/null 2>&1; done");
    }
    if (gpu == GpuVendor::Amd) {
        const QString caps = QStringLiteral("/sys/class/drm/card*/device/hwmon/hwmon*/power1_cap");  // microwatts
        if (watts && *watts > 0)
            return QStringLiteral("for f in %1; do citadel_write %2 \"$f\" || citadel_fail 'GPU power limit %3 W'; done")
                .arg(caps)
                .arg(qint64(*watts) * 1000000)
                .arg(*watts);
        return QStringLiteral("for f in %1; do [ -r \"${f}_default\" ] && citadel_write \"$(cat \"${f}_default\")\" \"$f\"; done")
            .arg(caps);
    }
    return {};
}

// Kernel/hardware tuning of a full apply. Values are interpolated into a root
// script, so the hub sanitizes them first (governor/THP from fixed sets, ints).
void appendTuning(QStringList& L, const TweakConfig& t)
{
    // CPU frequency governor and energy/performance preference
    if (!t.cpuGovernor.isEmpty()) {
        const QString gov = t.cpuGovernor;
        const QString epp = gov == u"performance" ? QStringLiteral("performance")
                          : gov == u"schedutil"   ? QStringLiteral("balance_performance")
                                                  : QStringLiteral("power");
        L << QStringLiteral("echo \"CPU_GOVERNOR: Applying %1 to all logical CPUs...\"").arg(gov.toUpper())
          << QStringLiteral("for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do")
          << QStringLiteral("    citadel_write %1 \"$f\" || true").arg(gov) << QStringLiteral("done")
          << QStringLiteral("for f in /sys/devices/system/cpu/cpu*/cpufreq/energy_performance_preference; do")
          << QStringLiteral("    citadel_write %1 \"$f\" || true").arg(epp) << QStringLiteral("done")
          << QStringLiteral("echo \"CPU_GOVERNOR: Done — governor=%1, epp=%2\"").arg(gov, epp);
    }

    // CPU shielding: keep system tasks off the last two CPUs, or undo it
    if (t.cpuShielding) {
        L << QStringLiteral("echo \"CPU_SHIELDING: Dynamically calculating CPU topology...\"")
          << QStringLiteral("total_cpus=$(nproc 2>/dev/null || echo 4)")
          << QStringLiteral("if [ \"$total_cpus\" -gt 4 ]; then")
          << QStringLiteral("    sys_max=$((total_cpus - 3))") << QStringLiteral("    game_min=$((total_cpus - 2))")
          << QStringLiteral("    game_max=$((total_cpus - 1))")
          << QStringLiteral("    citadel_write \"0-$sys_max\" /sys/fs/cgroup/system.slice/cpuset.cpus || true")
          << QStringLiteral("    citadel_write \"0-$sys_max\" /sys/fs/cgroup/user.slice/cpuset.cpus || true")
          << QStringLiteral("    for f in /proc/irq/*/smp_affinity_list; do citadel_write \"0-$sys_max\" \"$f\" || true; done")
          << QStringLiteral("    echo \"CPU_SHIELDING: Isolated game CPUs $game_min-$game_max. System tasks on 0-$sys_max.\"")
          << QStringLiteral("fi");
    } else {
        // Empty cpuset.cpus means "inherit all CPUs from parent"
        L << QStringLiteral("citadel_write \"\" /sys/fs/cgroup/system.slice/cpuset.cpus || true")
          << QStringLiteral("citadel_write \"\" /sys/fs/cgroup/user.slice/cpuset.cpus || true")
          << QStringLiteral("all_cpus=\"0-$(( $(nproc 2>/dev/null || echo 1) - 1 ))\"")
          << QStringLiteral("for f in /proc/irq/*/smp_affinity_list; do citadel_write \"$all_cpus\" \"$f\" || true; done");
    }

    // NVMe I/O scheduler
    if (t.gpuPerformance)
        L << QStringLiteral("echo \"NVMe Scheduler: none (Gaming — zero overhead)\"")
          << QStringLiteral("for d in /sys/block/nvme*n*/queue/scheduler; do citadel_write none \"$d\" || true; done");
    else
        L << QStringLiteral("echo \"NVMe Scheduler: mq-deadline (Default)\"")
          << QStringLiteral("for d in /sys/block/nvme*n*/queue/scheduler; do citadel_write mq-deadline \"$d\" || true; done");

    // Red Team: drop the page cache and cycle swap
    if (t.clearRamOnExit)
        L << QStringLiteral("echo \"SHADOW PROTOCOL: Wiping PageCache and Swap Space to eliminate forensics...\"")
          << QStringLiteral("sync && echo 3 > /proc/sys/vm/drop_caches || true")
          << QStringLiteral("{ swapoff -a && swapon -a; } || true");

    L << QStringLiteral("echo \"TUNING I/O: dirty_ratio=%1, dirty_background=%2\"").arg(t.dirtyRatio).arg(t.dirtyBackgroundRatio)
      << QStringLiteral("sysctl -w vm.dirty_ratio=%1 || true").arg(t.dirtyRatio)
      << QStringLiteral("sysctl -w vm.dirty_background_ratio=%1 || true").arg(t.dirtyBackgroundRatio);

    L << QStringLiteral("citadel_write %1 /sys/module/pcie_aspm/parameters/policy || true")
             .arg(t.gpuPerformance ? QStringLiteral("performance") : QStringLiteral("default"));

    // Gaming: keep USB controllers awake (input lag). Other modes leave autosuspend alone.
    if (t.gpuPerformance)
        L << QStringLiteral("echo \"USB_POWER: Forcing ON — preventing controller suspend during gaming\"")
          << QStringLiteral("for f in /sys/bus/usb/devices/*/power/control; do citadel_write on \"$f\" || true; done");

    L << QStringLiteral("sysctl -w vm.swappiness=%1 || true").arg(t.swappiness);
    if (!t.thpMode.isEmpty())
        L << QStringLiteral("citadel_write %1 /sys/kernel/mm/transparent_hugepage/enabled || true").arg(t.thpMode)
          << QStringLiteral("citadel_write %1 /sys/kernel/mm/transparent_hugepage/defrag || true").arg(t.thpMode);

    // Stealth: browser cache on tmpfs
    if (t.stealthMode)
        L << QStringLiteral("echo \"Storage: Ephemeral mode (Browser Cache in tmpfs)...\"")
          << QStringLiteral("mkdir -p /tmp/ephemeral_browsing")
          << QStringLiteral("mountpoint -q /tmp/ephemeral_browsing || mount -t tmpfs -o size=2G tmpfs /tmp/ephemeral_browsing 2>/dev/null || true");
    L << QStringLiteral("sysctl -w fs.inotify.max_user_watches=1048576 2>/dev/null || true");

    // GPU performance level (amdgpu) and gamescope priority
    if (t.gpuPerformance)
        L << QStringLiteral("echo \"GPU_PERF: Setting AMD power_dpm_force_performance_level=high\"")
          << QStringLiteral("for f in /sys/class/drm/card*/device/power_dpm_force_performance_level; do citadel_write high \"$f\" || true; done")
          << QStringLiteral("echo \"Gamescope: Elevating priority...\"")
          << QStringLiteral("for pid in $(pgrep gamescope); do") << QStringLiteral("    renice -n -10 -p $pid 2>/dev/null || true")
          << QStringLiteral("done");
    else
        L << QStringLiteral("for f in /sys/class/drm/card*/device/power_dpm_force_performance_level; do citadel_write auto \"$f\" || true; done");

    // Network stealth: MAC, transparent Tor routing, SSH reject, Bluetooth radio
    static const char* const torRules[] = {"-p tcp --syn -j REDIRECT --to-ports 9040",
                                           "-p udp --dport 53 -j REDIRECT --to-ports 5353"};
    const QString sshRule = QStringLiteral("-p tcp --dport 22 -j REJECT --reject-with tcp-reset");
    const QString nmConn = QStringLiteral(
        "$(nmcli -t -f NAME,DEVICE connection show active | grep wlan0 | cut -d: -f1)");
    if (t.stealthMode) {
        L << QStringLiteral("echo \"STEALTH_MODE ACTIVE: Randomizing MAC...\"")
          << QStringLiteral("nmcli connection modify %1 802-11-wireless.cloned-mac-address random 2>/dev/null || true").arg(nmConn)
          << QStringLiteral("nmcli device disconnect wlan0 2>/dev/null || true")
          << QStringLiteral("nmcli device connect wlan0 2>/dev/null || true");
        L << QStringLiteral("echo \"Network: Transparent Tor Routing Active...\"");
        for (const char* r : torRules)
            L << QStringLiteral("iptables -t nat -C OUTPUT %1 2>/dev/null || iptables -t nat -A OUTPUT %1 2>/dev/null || true")
                     .arg(QLatin1String(r));
        L << QStringLiteral("iptables -C INPUT %1 2>/dev/null || iptables -A INPUT %1 2>/dev/null || true").arg(sshRule);
        L << QStringLiteral("rfkill block bluetooth 2>/dev/null || true");
    } else {
        L << QStringLiteral("nmcli connection modify %1 802-11-wireless.cloned-mac-address permanent 2>/dev/null || true").arg(nmConn);
        L << QStringLiteral("echo \"Network: Normal routing (No Tor)...\"");
        for (const char* r : torRules)
            L << QStringLiteral("while iptables -t nat -D OUTPUT %1 2>/dev/null; do :; done").arg(QLatin1String(r));
        L << QStringLiteral("while iptables -D INPUT %1 2>/dev/null; do :; done").arg(sshRule);
        L << QStringLiteral("rfkill unblock bluetooth 2>/dev/null || true");
    }

    // Gaming: protect games from the OOM killer
    if (t.gpuPerformance)
        L << QStringLiteral("echo \"OOM Killer: Protecting Steam/Games...\"")
          << QStringLiteral("for pid in $(pgrep -f \"steam|hl2_linux|csgo|dota2\"); do")
          << QStringLiteral("    citadel_write -1000 /proc/$pid/oom_score_adj || true") << QStringLiteral("done");

    // Audio priority
    if (t.gpuPerformance || t.gamingAudio)
        L << QStringLiteral("echo \"Pipewire: Increasing gaming audio priority...\"")
          << QStringLiteral("for pid in $(pgrep pipewire); do") << QStringLiteral("    renice -n -15 -p $pid 2>/dev/null || true")
          << QStringLiteral("    ionice -c 1 -n 0 -p $pid 2>/dev/null || true") << QStringLiteral("done")
          << QStringLiteral("for pid in $(pgrep wireplumber); do") << QStringLiteral("    renice -n -15 -p $pid 2>/dev/null || true")
          << QStringLiteral("done");
    else
        L << QStringLiteral("for pid in $(pgrep pipewire wireplumber); do renice -n 0 -p $pid 2>/dev/null || true; done");
}

}  // namespace

QString scriptPrelude() { return QString::fromUtf8(kPrelude); }

std::optional<DesktopAccount> desktopAccount()
{
    struct passwd* pw = nullptr;
    QByteArray name = qgetenv("CITADEL_USER");
    if (!name.isEmpty())
        pw = getpwnam(name.constData());
    else if (geteuid() != 0)
        pw = getpwuid(geteuid());
    if (!pw)
        return std::nullopt;
    return DesktopAccount{pw->pw_uid, pw->pw_gid, QString::fromLocal8Bit(pw->pw_name), QString::fromLocal8Bit(pw->pw_dir)};
}

ApplyRequest applyRequestForThisHost()
{
    ApplyRequest req;
    req.gpu = gpuVendor();
    req.account = desktopAccount();
    if (req.account) {
        QString shadow = qEnvironmentVariable("SHADOW_ROOT");
        if (shadow.isEmpty())
            shadow = req.account->home + QStringLiteral("/ShadowCypher");
        if (QFileInfo(shadow).isDir())
            req.shadowRoot = shadow;
    }
    return req;
}

QString buildApplyScript(const ApplyRequest& req)
{
    QStringList L{QStringLiteral("#!/bin/bash"), scriptPrelude()};
    // Host processes belong to the desktop user: root only finds and signals them
    const QString asUser = asUserPrefix(req);
    const QString noUser = QStringLiteral("no desktop user to run as (set CITADEL_USER)");
    auto userCmd = [&](const QString& cmd) { return asUser + QStringLiteral(" bash -c ") + q(cmd); };

    if (req.fullApply) {
        L << QStringLiteral("echo 'CITADEL ORCHESTRATION STARTING...'");
        appendTuning(L, req.tweaks);
        // Lift runtime masks left by earlier profiles on units this one doesn't stop
        if (!req.servicesToUnmask.isEmpty()) {
            QStringList units;
            for (const QString& u : req.servicesToUnmask)
                units << q(u);
            L << QStringLiteral("systemctl unmask --runtime %1 >/dev/null 2>&1 || true").arg(units.join(u' '));
        }
        QString pl = gpuPowerLimitStep(req.gpu, req.tweaks.gpuPowerLimit);
        if (!pl.isEmpty())
            L << pl;
    }

    // Processes go first so compose stacks are stopped while Docker is still up
    for (const auto& proc : req.processesToKill) {
        const QString cryo = cryoCgroup(proc.id);
        L << QStringLiteral("citadel_write 0 %1/cgroup.freeze || true").arg(cryo);
        if (proc.kind == u"compose") {
            // By container name if the compose file is gone or its stop fails
            const QString byName = QStringLiteral("docker ps --format '{{.Names}}' 2>/dev/null | grep -E %1 "
                                                  "| xargs -r docker stop >/dev/null")
                                       .arg(q(proc.grep));
            const QString stop = proc.stopCmd.isEmpty() ? byName : QStringLiteral("{ %1; } || %2").arg(proc.stopCmd, byName);
            L << QStringLiteral("%1 || citadel_fail %2").arg(stop, q(QStringLiteral("stop ") + proc.id));
        } else if (!proc.stopCmd.isEmpty()) {
            if (!asUser.isEmpty())
                L << QStringLiteral("%1 || citadel_fail %2").arg(userCmd(proc.stopCmd), q(QStringLiteral("stop ") + proc.id));
            else
                L << QStringLiteral("citadel_fail %1").arg(q(QStringLiteral("stop %1: %2").arg(proc.id, noUser)));
        } else {
            L << QStringLiteral("citadel_pids %1 | xargs -r kill 2>/dev/null || true").arg(q(proc.grep));
        }
        L << QStringLiteral("rmdir %1 2>/dev/null || true").arg(cryo);
    }

    for (const auto& proc : req.processesToFreeze) {
        const QString cryo = cryoCgroup(proc.id);
        const QString what = q(QStringLiteral("freeze ") + proc.id);
        L << QStringLiteral("mkdir -p %1 || citadel_fail %2").arg(cryo, what)
          << QStringLiteral("for pid in $(citadel_pids %1); do").arg(q(proc.grep))
          << QStringLiteral("    citadel_write $pid %1/cgroup.procs || true").arg(cryo) << QStringLiteral("done")
          << QStringLiteral("echo 1 > %1/cgroup.freeze || citadel_fail %2").arg(cryo, what);
    }

    for (const QString& svc : req.servicesToStop)
        L << QStringLiteral("citadel_stop_unit ") + q(svc);
    for (const QString& svc : req.servicesToFreeze)
        L << QStringLiteral("systemctl freeze %1 || citadel_fail %2").arg(q(svc), q(QStringLiteral("freeze ") + svc));
    for (const QString& svc : req.servicesToStart)
        L << QStringLiteral("citadel_start_unit ") + q(svc);

    for (const auto& proc : req.processesToStart) {
        L << QStringLiteral("citadel_write 0 %1/cgroup.freeze || true").arg(cryoCgroup(proc.id));
        if (proc.startCmd.isEmpty())
            continue;
        if (proc.kind == u"compose") {
            L << QStringLiteral("{ %1; } || citadel_fail %2").arg(proc.startCmd, q(QStringLiteral("start ") + proc.id));
        } else {
            const QString start = !asUser.isEmpty()
                ? QStringLiteral("setsid %1 >/dev/null 2>&1 </dev/null &").arg(userCmd(proc.startCmd))
                : QStringLiteral("citadel_fail %1").arg(q(QStringLiteral("start %1: %2").arg(proc.id, noUser)));
            L << QStringLiteral("if [ -z \"$(citadel_pids %1)\" ]; then").arg(q(proc.grep))
              << QStringLiteral("    ") + start << QStringLiteral("fi");
        }
    }

    L << QStringLiteral("if [ \"$CITADEL_FAILURES\" -gt 0 ]; then")
      << QStringLiteral("    echo \"RECONCILE_FAILED: $CITADEL_FAILURES step(s) failed\"") << QStringLiteral("    exit 1")
      << QStringLiteral("fi") << QStringLiteral("echo \"RECONCILE_SUCCESS\"");
    return L.join(u'\n');
}

ApplyResult runApplyScript(const QString& script, int timeoutMs)
{
    ApplyResult res;
    // 0600 and ours: nobody else can read or swap it before it runs
    QTemporaryFile file(QDir::tempPath() + QStringLiteral("/switcher-apply-XXXXXX.sh"));
    if (!file.open()) {
        res.output = QStringLiteral("cannot create temp script: ") + file.errorString();
        return res;
    }
    file.write(script.toUtf8());
    file.flush();
    file.close();

    QString program;
    QStringList args;
    if (geteuid() == 0) {
        program = QStringLiteral("bash");
        args << file.fileName();
    } else {
        // The polkit policy requires an admin password for this wrapper
        program = QStringLiteral("pkexec");
        args << QStringLiteral("/usr/local/bin/citadel-apply") << file.fileName();
    }

    QProcess p;
    p.start(program, args);
    if (!p.waitForStarted(10000)) {
        res.output = QStringLiteral("cannot start %1: %2").arg(program, p.errorString());
        return res;
    }
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(2000);
        res.output = QStringLiteral("Apply timed out after %1s").arg(timeoutMs / 1000);
        return res;
    }
    const int rc = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    res.output = QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    if (rc != 0) {
        QString err = QString::fromUtf8(p.readAllStandardError()).trimmed();
        if (!err.isEmpty())
            res.output += u'\n' + err;
        if (rc == 126 && program == u"pkexec")
            res.output += QStringLiteral("\nAuthentication was cancelled.");
    }
    res.ok = rc == 0;
    return res;
}

}  // namespace citadel
