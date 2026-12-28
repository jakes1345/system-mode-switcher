#include "core/applyscript.h"

#include "core/shell.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRegularExpression>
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

CITADEL_WARNINGS=0
citadel_warn() { echo "WARNING: $*" >&2; CITADEL_WARNINGS=$((CITADEL_WARNINGS + 1)); }

# Values the user had before Citadel changed them, kept for this boot only
CITADEL_STATE=/run/citadel/prev-state
mkdir -p -m 0700 "$CITADEL_STATE" 2>/dev/null || true
# The same for changes that outlive a reboot: MAC settings (NetworkManager saves
# them) and the Bluetooth block (systemd-rfkill puts it back)
CITADEL_KEEP=${CITADEL_STATE_DIR:-/var/lib/obsidian-citadel}/prev-state

# Write a value to a kernel/cgroup file.
# 0 = written, 1 = the kernel rejected it, 2 = file absent (not applicable here)
# (`echo v > f 2>/dev/null` still prints the error: the redirect to f fails
# before stderr points at /dev/null, hence the braces.)
citadel_write() {
    [ -e "$2" ] || return 2
    { printf '%s\n' "$1" > "$2"; } 2>/dev/null || return 1
}
# Current value; for "a [b] c" choice files, the bracketed choice
citadel_cur() {
    local v
    v=$(cat "$1" 2>/dev/null) || return 1
    case "$v" in *\[*\]*) v=${v#*\[}; v=${v%%\]*} ;; esac
    printf '%s' "$v"
}
# Does choice file $1 ("a [b] c" or "a b c") offer $2?
citadel_offers() { case " $(tr -d '[]' < "$1" 2>/dev/null) " in *" $2 "*) return 0 ;; esac; return 1; }
# Write, then read back. 2 = absent (silent), 1 = mismatch (warned), 0 = applied
citadel_set() {
    citadel_write "$1" "$2"
    local rc=$? cur
    [ "$rc" -eq 2 ] && return 2
    cur=$(citadel_cur "$2")
    [ "$cur" = "$1" ] && return 0
    citadel_warn "${3:-$2}: wanted '$1', kernel kept '$cur'"
    return 1
}
citadel_statefile() { printf '%s/%s' "$CITADEL_STATE" "$(printf '%s' "$1" | tr '/' '_')"; }
# Remember a file's value once, before the first change
citadel_save() {
    [ -d "$CITADEL_STATE" ] || return 0
    local s; s=$(citadel_statefile "$1")
    [ -e "$s" ] || [ ! -r "$1" ] || citadel_cur "$1" > "$s"
}
# Put a saved value back; no-op when nothing was saved
citadel_restore() {
    local s; s=$(citadel_statefile "$1")
    [ -r "$s" ] || return 0
    citadel_write "$(cat "$s")" "$1" || citadel_warn "could not restore $1"
    rm -f "$s"
}
# "0-3,8" -> "0 1 2 3 8"
citadel_expand() {
    local part a b i out=""
    for part in ${1//,/ }; do
        a=${part%-*}; b=${part#*-}
        for ((i = a; i <= b; i++)); do out="$out $i"; done
    done
    echo $out
}
# Running game processes: Steam/Proton/Wine/gamescope by exact name, plus anything
# carrying a Steam app id in its environment. Never this script or its parent,
# never container processes.
citadel_game_pids() {
    {
        pgrep -x 'steam|steamwebhelper|reaper|pressure-vessel-wrap|gamescope|gamescope-wl|wineserver|wine64-preload|wine-preload'
        for p in /proc/[0-9]*; do
            { tr '\0' '\n' < "$p/environ"; } 2>/dev/null | grep -qE '^(SteamAppId|SteamGameId|STEAM_COMPAT_APP_ID)=[1-9]' && echo "${p#/proc/}"
        done
    } | sort -un | while read -r pid; do
        { [ "$pid" = "$$" ] || [ "$pid" = "$PPID" ]; } && continue
        grep -qsE 'docker|containerd|libpod' "/proc/$pid/cgroup" || echo "$pid"
    done
}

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

# Is Tor itself (not some other program) on both ports the redirects need?
citadel_tor_listening() {
    ss -ltnpH 'sport = :9040' 2>/dev/null | grep -q '"tor"' && ss -lunpH 'sport = :5353' 2>/dev/null | grep -q '"tor"'
}
# Is the original MAC setting of connection $1 already saved?
citadel_mac_saved() {
    local conn rest
    while IFS=$'\t' read -r conn rest; do [ "$conn" = "$1" ] && return 0; done 2>/dev/null < "$CITADEL_KEEP/mac"
    return 1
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

QString sh(const char* bash) { return QString::fromUtf8(bash); }

// tor.service, tor@default.service...
bool isTorUnit(const QString& unit)
{
    static const QRegularExpression re(QStringLiteral("^tor(@[^.]*)?(\\.service)?$"));
    return re.match(unit).hasMatch();
}

// A stealth profile needs Tor up before networkStep() checks its ports, so that
// step starts it instead of the service list at the end
bool startsInNetworkStep(const ApplyRequest& req, const QString& unit)
{
    return req.fullApply && req.tweaks.stealthMode && isTorUnit(unit);
}

// GPU power limit in watts, or the card's default when unset. A requested
// limit that can't be set counts as a failure.
QString gpuPowerLimitStep(GpuVendor gpu, std::optional<int> watts)
{
    if (gpu == GpuVendor::Nvidia) {
        if (watts && *watts > 0)
            return sh(R"BASH(nvidia-smi -pl %1 >/dev/null || citadel_fail 'GPU power limit %1 W'
cur=$(nvidia-smi --query-gpu=power.limit --format=csv,noheader,nounits 2>/dev/null | head -n1)
[ "${cur%.*}" = %1 ] || citadel_warn "GPU power limit: driver reports ${cur:-nothing} W, wanted %1 W")BASH")
                .arg(*watts);
        return sh(R"BASH(while IFS=', ' read -r i w; do
    nvidia-smi -i "$i" -pl "${w%.*}" >/dev/null 2>&1 || citadel_warn "GPU $i: could not restore default power limit"
done < <(nvidia-smi --query-gpu=index,power.default_limit --format=csv,noheader,nounits 2>/dev/null))BASH");
    }
    if (gpu == GpuVendor::Amd) {
        if (watts && *watts > 0)
            return sh(R"BASH(for card in /sys/class/drm/card[0-9]*; do
    systemctl is-active -q lactd.service && break
    case "${card##*/}" in *-*) continue ;; esac
    [ "$(cat "$card/device/vendor" 2>/dev/null)" = 0x1002 ] || continue
    for f in "$card"/device/hwmon/hwmon*/power1_cap; do
        [ -e "$f" ] || continue
        want=%1
        max=$(cat "${f}_max" 2>/dev/null); min=$(cat "${f}_min" 2>/dev/null)
        if [ -n "$max" ] && [ "$want" -gt "$max" ]; then citadel_warn "GPU power limit %2 W above card max $((max / 1000000)) W; clamping"; want=$max; fi
        if [ -n "$min" ] && [ "$want" -lt "$min" ]; then citadel_warn "GPU power limit %2 W below card min $((min / 1000000)) W; clamping"; want=$min; fi
        citadel_write "$want" "$f" || citadel_fail 'GPU power limit %2 W'
        [ "$(cat "$f" 2>/dev/null)" = "$want" ] || citadel_fail "GPU power limit: ${card##*/} reports $(cat "$f" 2>/dev/null) uW, wanted $want"
    done
done)BASH")
                .arg(qint64(*watts) * 1000000)
                .arg(*watts);
        return sh(R"BASH(for card in /sys/class/drm/card[0-9]*; do
    systemctl is-active -q lactd.service && break
    case "${card##*/}" in *-*) continue ;; esac
    [ "$(cat "$card/device/vendor" 2>/dev/null)" = 0x1002 ] || continue
    for f in "$card"/device/hwmon/hwmon*/power1_cap; do
        [ -r "${f}_default" ] || continue
        citadel_write "$(cat "${f}_default")" "$f" || citadel_warn "${card##*/}: could not restore default power cap"
    done
done)BASH");
    }
    return {};
}

// Kernel/hardware tuning of a full apply. Values are interpolated into a root
// script, so the hub sanitizes them first (governor/THP from fixed sets, ints).
// Every change saves what the user had so the leave branch can put it back.
void appendTuning(QStringList& L, const ApplyRequest& req)
{
    const TweakConfig& t = req.tweaks;
    // CPU frequency governor and energy/performance preference
    if (!t.cpuGovernor.isEmpty())
        L << sh(R"BASH(req=%1
gov=$req
cpu0=/sys/devices/system/cpu/cpu0/cpufreq
drv=$(cat "$cpu0/scaling_driver" 2>/dev/null)
avail=$(cat "$cpu0/scaling_available_governors" 2>/dev/null)
case "$gov" in
    performance) epp=performance ;;
    schedutil|ondemand) epp=balance_performance ;;
    conservative) epp=balance_power ;;
    *) epp=power ;;
esac
if [ -z "$avail" ]; then
    echo "CPU_GOVERNOR: no cpufreq on this host; skipped"
else
    case " $avail " in
        *" $gov "*) ;;
        *) [ "$gov" = performance ] || gov=powersave
           echo "CPU_GOVERNOR: '$req' not offered by $drv ($avail); using '$gov' with EPP '$epp'" ;;
    esac
    echo "CPU_GOVERNOR: Applying $gov to all logical CPUs..."
    for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do citadel_write "$gov" "$f" || true; done
    bad=0
    for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
        [ "$(cat "$f" 2>/dev/null)" = "$gov" ] || bad=$((bad + 1))
    done
    [ "$bad" -eq 0 ] || citadel_fail "CPU governor $gov not applied on $bad CPU(s)"
    # Under 'performance' active-mode pstate pins EPP to performance; it is only settable under powersave
    eppf=$cpu0/energy_performance_preference
    if [ -e "$eppf" ] && [ "$gov" != performance ]; then
        if citadel_offers "$cpu0/energy_performance_available_preferences" "$epp"; then
            for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/energy_performance_preference; do citadel_write "$epp" "$f" || true; done
            [ "$(cat "$eppf" 2>/dev/null)" = "$epp" ] || citadel_fail "EPP $epp not applied (current: $(cat "$eppf" 2>/dev/null))"
        else
            citadel_warn "EPP '$epp' not offered by $drv ($(cat "$cpu0/energy_performance_available_preferences" 2>/dev/null))"
        fi
    fi
    echo "CPU_GOVERNOR: Done — governor=$(cat "$cpu0/scaling_governor" 2>/dev/null), epp=$(cat "$eppf" 2>/dev/null || echo n/a)"
fi)BASH")
                 .arg(q(t.cpuGovernor));

    // power-profiles-daemon would otherwise fight the governor/platform_profile written here
    L << sh(R"BASH(if command -v powerprofilesctl >/dev/null 2>&1 && systemctl is-active -q power-profiles-daemon.service; then
    want=%1
    powerprofilesctl set "$want" 2>/dev/null || citadel_warn "power-profiles-daemon rejected '$want'"
    [ "$(powerprofilesctl get 2>/dev/null)" = "$want" ] || citadel_warn "power-profiles-daemon: wanted $want, got $(powerprofilesctl get 2>/dev/null)"
fi)BASH")
                 .arg(q(t.gpuPerformance || t.cpuGovernor == u"performance"
                            ? QStringLiteral("performance")
                            : t.cpuGovernor == u"powersave" ? QStringLiteral("power-saver")
                                                            : QStringLiteral("balanced")));

    // Turbo, ACPI platform profile and EPB follow the performance intent
    if (t.gpuPerformance || t.cpuGovernor == u"performance")
        L << sh(R"BASH(echo "CPU_BOOST: turbo on, ACPI platform_profile=performance, EPB=performance"
f=/sys/devices/system/cpu/intel_pstate/no_turbo
citadel_save "$f"; citadel_set 0 "$f" "intel_pstate no_turbo"
f=/sys/devices/system/cpu/cpufreq/boost
citadel_save "$f"; citadel_set 1 "$f" "cpufreq boost"
f=/sys/firmware/acpi/platform_profile
if citadel_offers /sys/firmware/acpi/platform_profile_choices performance; then
    citadel_save "$f"; citadel_set performance "$f" "ACPI platform_profile"
fi
for f in /sys/devices/system/cpu/cpu[0-9]*/power/energy_perf_bias; do
    [ -e "$f" ] || continue
    citadel_save "$f"; citadel_write 0 "$f" || true
done
f=/sys/devices/system/cpu/cpu0/power/energy_perf_bias
[ ! -e "$f" ] || [ "$(cat "$f")" = 0 ] || citadel_warn "EPB not applied (current: $(cat "$f"))")BASH");
    else
        L << sh(R"BASH(citadel_restore /sys/devices/system/cpu/intel_pstate/no_turbo
citadel_restore /sys/devices/system/cpu/cpufreq/boost
citadel_restore /sys/firmware/acpi/platform_profile
for f in /sys/devices/system/cpu/cpu[0-9]*/power/energy_perf_bias; do citadel_restore "$f"; done)BASH");

    // Gaming: pin the CPU clock, low-latency scheduler, no split-lock penalty
    if (t.gpuPerformance)
        L << sh(R"BASH(echo "CPU_FREQ: pinning scaling_min_freq to scaling_max_freq (Gaming)"
for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
    [ -e "$d/scaling_min_freq" ] || continue
    citadel_save "$d/scaling_min_freq"
    max=$(cat "$d/scaling_max_freq" 2>/dev/null)
    [ -n "$max" ] && { citadel_write "$max" "$d/scaling_min_freq" || true; }
done
d=/sys/devices/system/cpu/cpu0/cpufreq
[ ! -e "$d/scaling_min_freq" ] || [ "$(cat "$d/scaling_min_freq")" = "$(cat "$d/scaling_max_freq")" ] \
    || citadel_warn "CPU min-freq pin not applied (min $(cat "$d/scaling_min_freq"), max $(cat "$d/scaling_max_freq"))"
f=/sys/devices/system/cpu/intel_pstate/min_perf_pct
citadel_save "$f"; citadel_set 100 "$f" "intel_pstate min_perf_pct"

sched_any=0
for kv in latency_ns:500000 min_granularity_ns:100000 wakeup_granularity_ns:25000; do
    k=${kv%%:*}; v=${kv#*:}
    for f in /proc/sys/kernel/sched_$k /sys/kernel/debug/sched/$k; do
        [ -e "$f" ] || continue
        citadel_save "$f"; citadel_set "$v" "$f" "sched $k"; sched_any=1
    done
done
[ "$sched_any" -eq 1 ] && echo "SCHED: low-latency CFS tunables applied" \
    || echo "SCHED: CFS latency tunables not present (EEVDF kernel); skipped"
f=/proc/sys/kernel/split_lock_mitigate
citadel_save "$f"; citadel_set 0 "$f" "kernel.split_lock_mitigate")BASH");
    else
        L << sh(R"BASH(for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do citadel_restore "$d/scaling_min_freq"; done
citadel_restore /sys/devices/system/cpu/intel_pstate/min_perf_pct
for k in latency_ns min_granularity_ns wakeup_granularity_ns; do
    for f in /proc/sys/kernel/sched_$k /sys/kernel/debug/sched/$k; do citadel_restore "$f"; done
done
citadel_restore /proc/sys/kernel/split_lock_mitigate)BASH");

    // CPU shielding: keep system tasks off the cores reserved for the game, or undo it
    if (t.cpuShielding) {
        // Defence in depth: the root script only ever sees digits, commas and dashes
        QString cpus = t.shieldCpus;
        cpus.remove(QRegularExpression(QStringLiteral("[^0-9,-]")));
        L << sh(R"BASH(echo "CPU_SHIELDING: computing topology..."
online=$(citadel_expand "$(cat /sys/devices/system/cpu/online 2>/dev/null)")
override=%1
if [ -n "$override" ]; then
    reserved=$(citadel_expand "$override")
else
    pool=$online
    [ -r /sys/devices/cpu_core/cpus ] && pool=$(citadel_expand "$(cat /sys/devices/cpu_core/cpus)")  # hybrid Intel: P-cores
    last=${pool##* }
    reserved=$(citadel_expand "$(cat /sys/devices/system/cpu/cpu$last/topology/thread_siblings_list 2>/dev/null || echo "$last")")
    if [ "$(echo $reserved | wc -w)" -lt 2 ]; then
        prev=$(echo $pool | tr ' ' '\n' | grep -vx "$last" | tail -n1)
        [ -n "$prev" ] && reserved="$prev $reserved"
    fi
fi
sys=""
for c in $online; do case " $reserved " in *" $c "*) ;; *) sys="$sys $c" ;; esac; done
sys=${sys# }
cores=$(for c in $sys; do
    t=/sys/devices/system/cpu/cpu$c/topology
    cat "$t/core_cpus_list" 2>/dev/null || cat "$t/thread_siblings_list" 2>/dev/null || echo "$c"
done | sort -u | wc -l)
if [ -z "$sys" ] || [ "$cores" -lt 4 ]; then
    citadel_warn "CPU shielding skipped: only $cores core(s) would stay for the system"
else
    syslist=$(echo $sys | tr ' ' ',')
    reslist=$(echo $reserved | tr ' ' ',')
    ok=1
    for unit in system.slice init.scope; do
        systemctl set-property --runtime "$unit" AllowedCPUs="$syslist" || ok=0
    done
    grep -qw cpuset /sys/fs/cgroup/cgroup.subtree_control 2>/dev/null || ok=0
    eff=$(cat /sys/fs/cgroup/system.slice/cpuset.cpus.effective 2>/dev/null)
    [ "$(citadel_expand "$eff")" = "$sys" ] || ok=0
    if [ "$ok" -eq 1 ]; then
        touch "$CITADEL_STATE/shield"
        if systemctl is-active -q irqbalance.service; then
            systemctl stop irqbalance.service && touch "$CITADEL_STATE/irqbalance"
        fi
        if [ ! -e "$CITADEL_STATE/irq-affinity" ]; then
            for f in /proc/irq/[0-9]*/smp_affinity_list; do
                i=${f#/proc/irq/}; echo "${i%%/*} $(cat "$f" 2>/dev/null)"
            done > "$CITADEL_STATE/irq-affinity"
        fi
        moved=0; managed=0
        for f in /proc/irq/[0-9]*/smp_affinity_list; do
            if citadel_write "$syslist" "$f"; then moved=$((moved + 1)); else managed=$((managed + 1)); fi
        done
        echo "CPU_SHIELDING: system.slice/init.scope on $syslist; CPUs $reslist reserved. IRQs moved: $moved, kernel-managed (left alone): $managed"
    else
        citadel_fail "CPU shielding: cpuset not applied (system.slice cpuset.cpus.effective='$eff', wanted $syslist)"
    fi
fi)BASH")
                 .arg(q(cpus));
    } else {
        L << sh(R"BASH(eff=$(cat /sys/fs/cgroup/system.slice/cpuset.cpus.effective 2>/dev/null)
if [ -e "$CITADEL_STATE/shield" ] || { [ -n "$eff" ] && [ "$(citadel_expand "$eff")" != "$(citadel_expand "$(cat /sys/devices/system/cpu/online)")" ]; }; then
    for unit in system.slice init.scope; do
        systemctl set-property --runtime "$unit" AllowedCPUs= || citadel_warn "could not reset AllowedCPUs on $unit"
    done
    rm -f "$CITADEL_STATE/shield"
fi
if [ -r "$CITADEL_STATE/irq-affinity" ]; then
    while read -r irq aff; do
        [ -n "$aff" ] && citadel_write "$aff" "/proc/irq/$irq/smp_affinity_list" || true
    done < "$CITADEL_STATE/irq-affinity"
    rm -f "$CITADEL_STATE/irq-affinity"
fi
if [ -e "$CITADEL_STATE/irqbalance" ] || { [ "$(systemctl is-enabled irqbalance.service 2>/dev/null)" = enabled ] && ! systemctl is-active -q irqbalance.service; }; then
    systemctl start irqbalance.service || citadel_warn "could not restart irqbalance"
    rm -f "$CITADEL_STATE/irqbalance"
fi)BASH");
    }

    // NVMe I/O scheduler and readahead
    if (t.gpuPerformance)
        L << sh(R"BASH(echo "NVMe: queue/scheduler none, read_ahead_kb 0 (Gaming — zero overhead)"
for q in /sys/block/nvme*n[0-9]*/queue; do
    [ -e "$q/scheduler" ] || continue
    citadel_save "$q/scheduler"
    if citadel_offers "$q/scheduler" none; then citadel_set none "$q/scheduler" "${q%/queue} scheduler"; fi
    citadel_save "$q/read_ahead_kb"
    citadel_set 0 "$q/read_ahead_kb" "${q%/queue} read_ahead_kb"
done)BASH");
    else
        L << sh(R"BASH(for q in /sys/block/nvme*n[0-9]*/queue; do
    citadel_restore "$q/scheduler"
    citadel_restore "$q/read_ahead_kb"
done)BASH");

    // Older releases held cpu_dma_latency from a detached shell; the hub holds it now, so retire that holder
    L << sh(R"BASH(if [ -r "$CITADEL_STATE/cstate.pid" ]; then
    pid=$(cat "$CITADEL_STATE/cstate.pid")
    [ "$(cat /proc/$pid/comm 2>/dev/null)" = sleep ] && kill "$pid" 2>/dev/null
    rm -f "$CITADEL_STATE/cstate.pid"
fi)BASH");

    // Gaming latency knobs (TuneD latency-performance, CachyOS-Settings, GameMode); every one is saved and restored
    if (t.gpuPerformance)
        L << sh(R"BASH(echo "LATENCY: numa_balancing/timer_migration off, MGLRU on, KSM off, NVMe APST off"
for kv in numa_balancing=0 timer_migration=0 stat_interval=10; do
    f=/proc/sys/kernel/${kv%%=*}; [ -e "$f" ] || f=/proc/sys/vm/${kv%%=*}
    [ -e "$f" ] || continue
    citadel_save "$f"; citadel_set "${kv#*=}" "$f" "sysctl ${kv%%=*}"
done
f=/sys/kernel/mm/lru_gen/enabled
if [ -e "$f" ]; then citadel_save "$f"; citadel_write y "$f" || true; fi
f=/sys/kernel/mm/ksm/run
if [ -e "$f" ]; then citadel_save "$f"; citadel_set 0 "$f" "KSM"; fi
for d in /sys/class/nvme/nvme[0-9]*/device/power; do
    [ -e "$d/pm_qos_latency_tolerance_us" ] || continue
    citadel_save "$d/pm_qos_latency_tolerance_us"
    citadel_set 0 "$d/pm_qos_latency_tolerance_us" "${d%/device/power} APST latency tolerance"
done)BASH");
    else
        L << sh(R"BASH(for f in /proc/sys/kernel/numa_balancing /proc/sys/kernel/timer_migration /proc/sys/vm/stat_interval \
         /sys/kernel/mm/lru_gen/enabled /sys/kernel/mm/ksm/run; do citadel_restore "$f"; done
for d in /sys/class/nvme/nvme[0-9]*/device/power; do citadel_restore "$d/pm_qos_latency_tolerance_us"; done)BASH");

    // Red Team: drop the page cache and cycle swap (once, not on every retry)
    if (t.clearRamOnExit && !req.retry)
        L << sh(R"BASH(echo "SHADOW PROTOCOL: Wiping PageCache and Swap Space to eliminate forensics..."
sync && echo 3 > /proc/sys/vm/drop_caches || citadel_warn "drop_caches failed"
{ swapoff -a && swapon -a; } || citadel_warn "swap cycle failed (not enough free RAM?)")BASH");

    // Writeback and swap behaviour, read back after setting
    L << sh(R"BASH(echo "TUNING I/O: dirty_ratio=%1, dirty_background=%2, swappiness=%3"
sysctl -qw vm.dirty_ratio=%1 vm.dirty_background_ratio=%2 vm.swappiness=%3 || citadel_warn "sysctl vm tuning rejected"
for kv in vm.dirty_ratio=%1 vm.dirty_background_ratio=%2 vm.swappiness=%3; do
    k=${kv%%=*}; v=${kv#*=}
    [ "$(sysctl -n "$k" 2>/dev/null)" = "$v" ] || citadel_warn "$k: wanted $v, got $(sysctl -n "$k" 2>/dev/null)"
done)BASH")
             .arg(t.dirtyRatio)
             .arg(t.dirtyBackgroundRatio)
             .arg(t.swappiness);

    // PCIe ASPM
    if (t.gpuPerformance)
        L << sh(R"BASH(f=/sys/module/pcie_aspm/parameters/policy
if [ ! -e "$f" ]; then
    echo "PCIe ASPM: not controllable on this host; skipped"
elif citadel_offers "$f" performance; then
    citadel_save "$f"; citadel_set performance "$f" "PCIe ASPM policy"
else
    citadel_warn "PCIe ASPM policy 'performance' not offered"
fi)BASH");
    else
        L << QStringLiteral("citadel_restore /sys/module/pcie_aspm/parameters/policy");

    // Gaming: keep USB controllers awake (input lag). Other modes put back what was there.
    if (t.gpuPerformance)
        L << sh(R"BASH(echo "USB_POWER: Forcing ON — preventing controller suspend during gaming"
for f in /sys/bus/usb/devices/*/power/control; do
    [ -e "$f" ] || continue
    citadel_save "$f"; citadel_write on "$f" || true
done)BASH");
    else
        L << QStringLiteral("for f in /sys/bus/usb/devices/*/power/control; do citadel_restore \"$f\"; done");

    // Transparent hugepages: defrag follows the mode through a lookup table
    if (!t.thpMode.isEmpty()) {
        static const QHash<QString, QString> thpDefrag{{QStringLiteral("madvise"), QStringLiteral("defer+madvise")},
                                                       {QStringLiteral("never"), QStringLiteral("never")},
                                                       {QStringLiteral("always"), QStringLiteral("always")}};
        L << sh(R"BASH(citadel_set %1 /sys/kernel/mm/transparent_hugepage/enabled "THP enabled"
if citadel_offers /sys/kernel/mm/transparent_hugepage/defrag %2; then
    citadel_set %2 /sys/kernel/mm/transparent_hugepage/defrag "THP defrag"
fi)BASH")
                 .arg(q(t.thpMode), q(thpDefrag.value(t.thpMode, QStringLiteral("madvise"))));
    }

    // Stealth: scratch tmpfs for the browser cache (nothing is redirected into it yet)
    if (t.stealthMode)
        L << sh(R"BASH(echo "Storage: Ephemeral tmpfs at /tmp/ephemeral_browsing (point your browser cache here)..."
mkdir -p /tmp/ephemeral_browsing
mountpoint -q /tmp/ephemeral_browsing || mount -t tmpfs -o size=2G,mode=1777,nosuid,nodev tmpfs /tmp/ephemeral_browsing || citadel_warn "ephemeral tmpfs mount failed")BASH");
    // Raise inotify watches, never lower them
    L << QStringLiteral("[ \"$(sysctl -n fs.inotify.max_user_watches 2>/dev/null || echo 0)\" -ge 1048576 ]"
                        " || sysctl -qw fs.inotify.max_user_watches=1048576 || true");

    // GPU performance level (amdgpu) and gamescope priority
    if (t.gpuPerformance)
        L << sh(R"BASH(if systemctl is-active -q lactd.service; then
    echo "GPU_PERF: LACT (lactd) owns the GPU clocks/power profile; Citadel leaves them alone"
    amd_cards=""
else
    echo "GPU_PERF: AMD DPM manual + 3D_FULL_SCREEN power profile"
    amd_cards=""
fi
for card in /sys/class/drm/card[0-9]*; do
    systemctl is-active -q lactd.service && break
    case "${card##*/}" in *-*) continue ;; esac
    [ "$(cat "$card/device/vendor" 2>/dev/null)" = 0x1002 ] && [ -e "$card/device/power_dpm_force_performance_level" ] && amd_cards="$amd_cards $card"
done
n=$(echo $amd_cards | wc -w)
for card in $amd_cards; do
    [ "$n" -gt 1 ] && [ "$(cat "$card/device/boot_vga" 2>/dev/null)" = 1 ] && continue
    f=$card/device/power_dpm_force_performance_level
    if [ "$(cat "$f")" = manual ] && [ ! -e "$(citadel_statefile "$f")" ]; then
        echo "GPU_PERF: ${card##*/} is in manual mode (LACT/CoreCtrl); left alone"; continue
    fi
    pm=$card/device/pp_power_profile_mode
    idx=$(sed -n 's/^ *\([0-9]\+\) *3D_FULL_SCREEN.*/\1/p' "$pm" 2>/dev/null | head -n1)
    if [ -z "$idx" ]; then
        citadel_save "$f"; citadel_set high "$f" "${card##*/} DPM level" || true; continue
    fi
    citadel_save "$f"
    ps=$(citadel_statefile "$pm")
    [ -e "$ps" ] || sed -n 's/^ *\([0-9]\+\) *[A-Z_0-9]* *\*.*/\1/p' "$pm" | head -n1 > "$ps"
    citadel_set manual "$f" "${card##*/} DPM level" || continue
    citadel_write "$idx" "$pm" || true
    cur=$(sed -n 's/^ *\([0-9]\+\) *[A-Z_0-9]* *\*.*/\1/p' "$pm" | head -n1)
    [ "$cur" = "$idx" ] && echo "GPU_PERF: ${card##*/} power profile 3D_FULL_SCREEN ($idx)" \
        || citadel_warn "${card##*/} power profile: wanted $idx, got $cur"
done
echo "Gamescope: Elevating priority..."
for pid in $(pgrep -x 'gamescope|gamescope-wl'); do
    s=$CITADEL_STATE/nice-gs-$pid
    [ -e "$s" ] || printf '%s %s\n' "$(cat /proc/$pid/comm)" "$(ps -o ni= -p "$pid" | tr -d ' ')" > "$s"
    renice -n -10 -p "$pid" >/dev/null 2>&1 || citadel_warn "renice gamescope $pid"
done)BASH");
    else
        L << sh(R"BASH(for d in /sys/class/drm/card[0-9]*/device; do
    citadel_restore "$d/pp_power_profile_mode"
    citadel_restore "$d/power_dpm_force_performance_level"
done
for s in "$CITADEL_STATE"/nice-gs-*; do
    [ -e "$s" ] || continue
    pid=${s##*-}; read -r comm ni < "$s"
    [ "$(cat /proc/$pid/comm 2>/dev/null)" = "$comm" ] && renice -n "$ni" -p "$pid" >/dev/null 2>&1
    rm -f "$s"
done)BASH");

    L << networkStep(req);

    // Gaming: protect running games from the OOM killer
    if (t.gpuPerformance)
        L << sh(R"BASH(echo "OOM Killer: lowering oom_score_adj of running Steam/Proton/game processes to -500..."
for pid in $(citadel_game_pids); do
    s=$CITADEL_STATE/oom-$pid
    [ -e "$s" ] || printf '%s %s\n' "$(cat /proc/$pid/comm 2>/dev/null)" "$(cat /proc/$pid/oom_score_adj 2>/dev/null)" > "$s"
    citadel_write -500 "/proc/$pid/oom_score_adj" || true
done)BASH");
    else
        L << sh(R"BASH(for s in "$CITADEL_STATE"/oom-*; do
    [ -e "$s" ] || continue
    pid=${s##*-}; read -r comm adj < "$s"
    [ "$(cat /proc/$pid/comm 2>/dev/null)" = "$comm" ] && citadel_write "$adj" "/proc/$pid/oom_score_adj"
    rm -f "$s"
done)BASH");

    // Audio priority
    if (t.gpuPerformance || t.gamingAudio)
        L << sh(R"BASH(echo "Pipewire: Increasing gaming audio priority..."
for pid in $(pgrep -x 'pipewire|pipewire-pulse|wireplumber'); do
    s=$CITADEL_STATE/nice-au-$pid
    [ -e "$s" ] || printf '%s %s\n' "$(cat /proc/$pid/comm)" "$(ps -o ni= -p "$pid" | tr -d ' ')" > "$s"
    for t in /proc/$pid/task/[0-9]*; do
        renice -n -15 -p "${t##*/}" >/dev/null 2>&1 || true
        ionice -c 2 -n 0 -p "${t##*/}" 2>/dev/null || true
    done
done
if [ "$(cat /proc/sys/kernel/sched_rt_runtime_us 2>/dev/null || echo -1)" -gt 0 ]; then
    for pid in $(pgrep -x pipewire); do
        for t in /proc/$pid/task/[0-9]*; do
            case "$(cat "$t/comm" 2>/dev/null)" in data-loop*) ;; *) continue ;; esac
            tid=${t##*/}
            chrt -p "$tid" 2>/dev/null | grep -q SCHED_FIFO && continue   # rtkit already did it
            if chrt -f -p 80 "$tid" 2>/dev/null && chrt -p "$tid" 2>/dev/null | grep -q SCHED_FIFO; then
                echo "$tid" >> "$CITADEL_STATE/audio-rt"
            else
                citadel_warn "could not give PipeWire thread $tid SCHED_FIFO"
            fi
        done
    done
else
    echo "Pipewire: RT throttling disabled (sched_rt_runtime_us=-1); not using SCHED_FIFO"
fi)BASH");
    else
        L << sh(R"BASH(for s in "$CITADEL_STATE"/nice-au-*; do
    [ -e "$s" ] || continue
    pid=${s##*-}; read -r comm ni < "$s"
    if [ "$(cat /proc/$pid/comm 2>/dev/null)" = "$comm" ]; then
        for t in /proc/$pid/task/[0-9]*; do
            renice -n "$ni" -p "${t##*/}" >/dev/null 2>&1 || true
            ionice -c 0 -p "${t##*/}" 2>/dev/null || true
        done
    fi
    rm -f "$s"
done
if [ -r "$CITADEL_STATE/audio-rt" ]; then
    while read -r tid; do chrt -o -p 0 "$tid" 2>/dev/null || true; done < "$CITADEL_STATE/audio-rt"
    rm -f "$CITADEL_STATE/audio-rt"
fi)BASH");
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

QString networkStep(const ApplyRequest& req)
{
    QStringList L;
    // Updated while a stealth profile was on: take over what the older script saved
    L << sh(R"BASH(for f in mac bt-blocked; do
    [ -e "$CITADEL_STATE/$f" ] && [ ! -e "$CITADEL_KEEP/$f" ] || continue
    mkdir -p -m 0700 "$CITADEL_KEEP" && mv "$CITADEL_STATE/$f" "$CITADEL_KEEP/$f"
done)BASH");

    if (req.tweaks.stealthMode) {
        // Tor first: it comes up while the links reconnect
        for (const QString& unit : req.servicesToStart)
            if (startsInNetworkStep(req, unit))
                L << QStringLiteral("citadel_start_unit ") + q(unit);
        // An original is saved once, before the first change. `random` is never saved: it is
        // either Citadel's own from before a reboot, or the user's and needs no undoing.
        L << sh(R"BASH(echo "STEALTH_MODE ACTIVE: Randomizing MAC on every Wi-Fi and Ethernet link..."
mkdir -p -m 0700 "$CITADEL_KEEP" || citadel_warn "cannot create $CITADEL_KEEP; leaving this mode won't restore MAC and Bluetooth"
%1while IFS=: read -r dev type; do
    case "$type" in wifi) prop=802-11-wireless.cloned-mac-address ;; ethernet) prop=802-3-ethernet.cloned-mac-address ;; *) continue ;; esac
    conn=$(nmcli -e no -g GENERAL.CONNECTION device show "$dev" 2>/dev/null)
    [ -n "$conn" ] || continue
    cur=$(nmcli -e no -g "$prop" connection show "$conn" 2>/dev/null) || { citadel_fail "random MAC on $dev (its current setting can't be read)"; continue; }
%2    if [ "$cur" != random ] && ! citadel_mac_saved "$conn"; then
        printf '%s\t%s\t%s\n' "$conn" "$prop" "$cur" >> "$CITADEL_KEEP/mac" || citadel_warn "could not save the MAC setting of '$conn'"
    fi
    nmcli connection modify "$conn" "$prop" random || { citadel_fail "random MAC on $dev"; continue; }
    if nmcli connection up "$conn" >/dev/null 2>&1; then
        printf '%s\n' "$conn" >> "$CITADEL_STATE/mac-up"
        echo "STEALTH_MODE: $dev ($type) now $(cat /sys/class/net/$dev/address 2>/dev/null)"
    else
        citadel_fail "$dev did not reconnect with a random MAC"
    fi
done < <(nmcli -t -f DEVICE,TYPE device status 2>/dev/null)
echo "Network: Transparent Tor Routing..."
tor_uid=$(id -u debian-tor 2>/dev/null || id -u tor 2>/dev/null || id -u _tor 2>/dev/null)
# Just started, Tor may need a moment to open its ports: give it up to 10 s
for ((n = 0; n < 20; n++)); do
    { [ -z "$tor_uid" ] || citadel_tor_listening; } && break
    sleep 0.5
done
if [ -z "$tor_uid" ] || ! citadel_tor_listening; then
    citadel_fail "Tor is not listening on TransPort 9040 and DNSPort 5353 (or no tor user); traffic NOT redirected"
else
    iptables -t nat -C OUTPUT -o lo -j RETURN 2>/dev/null || iptables -t nat -I OUTPUT 1 -o lo -j RETURN
    iptables -t nat -C OUTPUT -m owner --uid-owner "$tor_uid" -j RETURN 2>/dev/null || iptables -t nat -I OUTPUT 1 -m owner --uid-owner "$tor_uid" -j RETURN
    iptables -t nat -C OUTPUT -p tcp --syn -j REDIRECT --to-ports 9040 2>/dev/null || iptables -t nat -A OUTPUT -p tcp --syn -j REDIRECT --to-ports 9040 || citadel_fail "Tor TCP redirect"
    iptables -t nat -C OUTPUT -p udp --dport 53 -j REDIRECT --to-ports 5353 2>/dev/null || iptables -t nat -A OUTPUT -p udp --dport 53 -j REDIRECT --to-ports 5353 || citadel_fail "Tor DNS redirect"
    # Tor carries nothing else, so the rest would leave with the real address: refuse it. REJECT rather than
    # DROP, so apps fall back to IPv4 and TCP at once. $1 = iptables or ip6tables, $2 = rules after the common ones.
    # The restore swaps the whole chain in one go, and it must come first: ufw's own rules accept before their end.
    citadel_only_tor() {
        "$1-restore" -w 5 --noflush <<RULES || return 1
*filter
:CITADEL_TOR - [0:0]
-A CITADEL_TOR -o lo -j RETURN
-A CITADEL_TOR -m owner --uid-owner $tor_uid -j RETURN
$2
COMMIT
RULES
        [ "$("$1" -S OUTPUT 1 2>/dev/null)" = "-A OUTPUT -j CITADEL_TOR" ] || "$1" -I OUTPUT 1 -j CITADEL_TOR
    }
    # Redirected DNS is matched by address: here it still counts as leaving by its old link. DHCP keeps the lease.
    citadel_only_tor iptables '-A CITADEL_TOR -d 127.0.0.0/8 -j RETURN
-A CITADEL_TOR -p udp --sport 68 --dport 67 -j RETURN
-A CITADEL_TOR -p udp -j REJECT' || citadel_fail "block UDP outside Tor"
    # No such file: the kernel runs without IPv6
    [ ! -e /proc/net/if_inet6 ] || citadel_only_tor ip6tables '-A CITADEL_TOR -p tcp -j REJECT --reject-with tcp-reset
-A CITADEL_TOR -j REJECT' || citadel_fail "block IPv6"
fi
iptables -C INPUT -p tcp --dport 22 -j REJECT --reject-with tcp-reset 2>/dev/null || iptables -A INPUT -p tcp --dport 22 -j REJECT --reject-with tcp-reset || citadel_warn "SSH reject rule"
if bt=$(rfkill list bluetooth 2>/dev/null); then
    case "$bt" in *'Soft blocked: yes'*) ;; *) touch "$CITADEL_KEEP/bt-blocked" ;; esac
    rfkill block bluetooth 2>/dev/null || true
fi)BASH")
                 // A retry leaves links connected that came back with their random MAC. That takes
                 // both checks: the setting says "random" before the link reconnects, and the
                 // record can be older than the last time the real MAC was restored.
                 .arg(req.retry ? QString() : QStringLiteral("rm -f \"$CITADEL_STATE/mac-up\"\n"),
                      req.retry ? QStringLiteral("    [ \"$cur\" = random ] && grep -qxF -- \"$conn\" \"$CITADEL_STATE/mac-up\" 2>/dev/null && continue\n") : QString());
        return L.join(u'\n');
    }

    // The blocks go first: a link that reconnects below needs IPv6 to get its address back.
    // MAC and Bluetooth values that could not be put back stay saved for the next apply.
    L << sh(R"BASH(for ipt in iptables ip6tables; do
    while $ipt -D OUTPUT -j CITADEL_TOR 2>/dev/null; do :; done
    $ipt -F CITADEL_TOR 2>/dev/null && $ipt -X CITADEL_TOR 2>/dev/null
done
rm -f "$CITADEL_STATE/mac-up"
if [ -r "$CITADEL_KEEP/mac" ]; then
    left=""
    while IFS=$'\t' read -r conn prop prev; do
        case "$prop" in 802-*) ;; *) prev=$prop; prop=802-11-wireless.cloned-mac-address ;; esac  # pre-Ethernet state files
        nmcli connection modify "$conn" "$prop" "$prev" 2>/dev/null
        case $? in
            0) ;;
            10) continue ;;  # the connection was deleted since
            *) citadel_warn "could not restore MAC setting of '$conn'"
               left+="$conn"$'\t'"$prop"$'\t'"$prev"$'\n'; continue ;;
        esac
        # Reconnect only links in use: bringing up another saved network would switch to it
        nmcli -e no -g NAME connection show --active 2>/dev/null | grep -qxF -- "$conn" || continue
        nmcli connection up "$conn" >/dev/null 2>&1 || citadel_warn "'$conn' did not reconnect with its real MAC"
    done < "$CITADEL_KEEP/mac"
    if [ -n "$left" ]; then printf '%s' "$left" > "$CITADEL_KEEP/mac"; else rm -f "$CITADEL_KEEP/mac"; fi
fi
echo "Network: Normal routing (No Tor)..."
while iptables -t nat -D OUTPUT -p tcp --syn -j REDIRECT --to-ports 9040 2>/dev/null; do :; done
while iptables -t nat -D OUTPUT -p udp --dport 53 -j REDIRECT --to-ports 5353 2>/dev/null; do :; done
while iptables -t nat -D OUTPUT -o lo -j RETURN 2>/dev/null; do :; done
tor_uid=$(id -u debian-tor 2>/dev/null || id -u tor 2>/dev/null || id -u _tor 2>/dev/null)
[ -n "$tor_uid" ] && while iptables -t nat -D OUTPUT -m owner --uid-owner "$tor_uid" -j RETURN 2>/dev/null; do :; done
while iptables -D INPUT -p tcp --dport 22 -j REJECT --reject-with tcp-reset 2>/dev/null; do :; done
if [ -e "$CITADEL_KEEP/bt-blocked" ]; then
    if rfkill unblock bluetooth 2>/dev/null; then rm -f "$CITADEL_KEEP/bt-blocked"; else citadel_warn "could not turn Bluetooth back on"; fi
fi)BASH");
    return L.join(u'\n');
}

QString buildApplyScript(const ApplyRequest& req)
{
    QStringList L{QStringLiteral("#!/bin/bash"), scriptPrelude()};
    // Host processes and compose stacks belong to the desktop user, who can edit what they
    // run: root only finds, signals and stops them
    const QString asUser = asUserPrefix(req);
    const QString noUser = QStringLiteral("no desktop user to run as (set CITADEL_USER)");
    auto userCmd = [&](const QString& cmd) { return asUser + QStringLiteral(" bash -c ") + q(cmd); };

    if (req.fullApply) {
        L << QStringLiteral("echo 'CITADEL ORCHESTRATION STARTING...'");
        appendTuning(L, req);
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
            const QString stop = proc.stopCmd.isEmpty() || asUser.isEmpty()
                ? byName
                : QStringLiteral("%1 || %2").arg(userCmd(proc.stopCmd), byName);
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
        if (!startsInNetworkStep(req, svc))
            L << QStringLiteral("citadel_start_unit ") + q(svc);

    for (const auto& proc : req.processesToStart) {
        L << QStringLiteral("citadel_write 0 %1/cgroup.freeze || true").arg(cryoCgroup(proc.id));
        if (proc.startCmd.isEmpty())
            continue;
        if (proc.kind == u"compose") {
            if (!asUser.isEmpty())
                L << QStringLiteral("%1 || citadel_fail %2").arg(userCmd(proc.startCmd), q(QStringLiteral("start ") + proc.id));
            else
                L << QStringLiteral("citadel_fail %1").arg(q(QStringLiteral("start %1: %2").arg(proc.id, noUser)));
        } else {
            const QString start = !asUser.isEmpty()
                ? QStringLiteral("setsid %1 >/dev/null 2>&1 </dev/null &").arg(userCmd(proc.startCmd))
                : QStringLiteral("citadel_fail %1").arg(q(QStringLiteral("start %1: %2").arg(proc.id, noUser)));
            L << QStringLiteral("if [ -z \"$(citadel_pids %1)\" ]; then").arg(q(proc.grep))
              << QStringLiteral("    ") + start << QStringLiteral("fi");
        }
    }

    L << QStringLiteral("[ \"$CITADEL_WARNINGS\" -gt 0 ] && echo \"RECONCILE_WARNINGS: $CITADEL_WARNINGS tuning step(s) not applied (see WARNING lines)\"")
      << QStringLiteral("if [ \"$CITADEL_FAILURES\" -gt 0 ]; then")
      << QStringLiteral("    echo \"RECONCILE_FAILED: $CITADEL_FAILURES step(s) failed\"") << QStringLiteral("    exit 1")
      << QStringLiteral("fi") << QStringLiteral("echo \"RECONCILE_SUCCESS\"");
    return L.join(u'\n');
}

QStringList failedSteps(const ApplyResult& r)
{
    if (r.ok)
        return {};
    QStringList steps;
    QString last;
    for (const QString& line : r.output.split(u'\n', Qt::SkipEmptyParts)) {
        if (line.startsWith(QLatin1String("FAILED: ")))
            steps << line.mid(8);
        else
            last = line.left(200);
    }
    // Timed out, not authorised, no bash...: the script never got to name a step
    if (steps.isEmpty())
        steps << (last.isEmpty() ? QStringLiteral("the apply script did not run") : last);
    return steps;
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
