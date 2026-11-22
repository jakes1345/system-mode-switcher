#include "livestate.h"

#include "core/probes.h"

#include <QDateTime>
#include <QDBusInterface>
#include <QDBusConnection>
#include <QDir>
#include <QFile>
#include <QRegularExpression>

namespace citadel {

QString selectedChoice(const QString& raw)
{
    const int a = raw.indexOf(u'['), b = raw.indexOf(u']');
    if (a >= 0 && b > a)
        return raw.mid(a + 1, b - a - 1);
    return raw.trimmed();
}

QList<int> expandCpuList(const QString& list)
{
    QList<int> out;
    for (const QString& part : list.trimmed().split(u',', Qt::SkipEmptyParts)) {
        const QStringList ab = part.split(u'-');
        bool ok1 = false, ok2 = false;
        const int a = ab.value(0).toInt(&ok1);
        const int b = ab.size() > 1 ? ab.value(1).toInt(&ok2) : a;
        if (!ok1 || (ab.size() > 1 && !ok2))
            continue;
        for (int i = a; i <= b; ++i)
            out << i;
    }
    return out;
}

QString KernelProbe::read(const QString& p) const
{
    QFile f(path(p));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll()).trimmed();
}

QList<int> KernelProbe::shieldedCpus() const
{
    const QList<int> online = expandCpuList(read(QStringLiteral("/sys/devices/system/cpu/online")));
    const QString eff = read(QStringLiteral("/sys/fs/cgroup/system.slice/cpuset.cpus.effective"));
    if (eff.isEmpty())
        return {};
    const QList<int> sys = expandCpuList(eff);
    QList<int> out;
    for (int c : online)
        if (!sys.contains(c))
            out << c;
    return out;
}

QList<int> KernelProbe::coreMhz() const
{
    QList<int> out;
    const QList<int> online = expandCpuList(read(QStringLiteral("/sys/devices/system/cpu/online")));
    for (int c : online)
        out << read(QStringLiteral("/sys/devices/system/cpu/cpu%1/cpufreq/scaling_cur_freq").arg(c)).toInt() / 1000;
    return out;
}

// Entries/s into the deepest idle state, summed over CPUs; frozen near 0 while cpu_dma_latency is held
QString KernelProbe::deepCstateRate()
{
    const QList<int> online = expandCpuList(read(QStringLiteral("/sys/devices/system/cpu/online")));
    QHash<int, quint64> now;
    for (int c : online) {
        const QString base = QStringLiteral("/sys/devices/system/cpu/cpu%1/cpuidle").arg(c);
        const QStringList states = QDir(path(base)).entryList({QStringLiteral("state*")}, QDir::Dirs, QDir::Name);
        if (states.isEmpty())
            continue;
        now[c] = read(base + u'/' + states.last() + QStringLiteral("/usage")).toULongLong();
    }
    if (now.isEmpty())
        return {};
    const qint64 ms = QDateTime::currentMSecsSinceEpoch();
    QString out;
    if (!m_lastDeepUsage.isEmpty() && ms > m_lastSampleMs) {
        quint64 delta = 0;
        for (auto it = now.cbegin(); it != now.cend(); ++it)
            delta += it.value() - qMin(it.value(), m_lastDeepUsage.value(it.key()));
        out = QStringLiteral("%1/s").arg(qRound(delta * 1000.0 / (ms - m_lastSampleMs)));
    } else {
        out = QStringLiteral("measuring…");
    }
    m_lastDeepUsage = now;
    m_lastSampleMs = ms;
    return out;
}

namespace {

QString powerProfile()
{
    QDBusInterface ppd(QStringLiteral("org.freedesktop.UPower.PowerProfiles"),
                       QStringLiteral("/org/freedesktop/UPower/PowerProfiles"),
                       QStringLiteral("org.freedesktop.UPower.PowerProfiles"), QDBusConnection::systemBus());
    return ppd.isValid() ? ppd.property("ActiveProfile").toString() : QString();
}

QString amdCard(const KernelProbe&, const QString& root)
{
    const QStringList cards = QDir(root + QStringLiteral("/sys/class/drm")).entryList({QStringLiteral("card[0-9]")}, QDir::Dirs);
    for (const QString& c : cards) {
        QFile v(root + QStringLiteral("/sys/class/drm/") + c + QStringLiteral("/device/vendor"));
        if (v.open(QIODevice::ReadOnly) && v.readAll().trimmed() == "0x1002")
            return QStringLiteral("/sys/class/drm/") + c + QStringLiteral("/device");
    }
    return {};
}

QString activePowerProfileName(const QString& text)
{
    static const QRegularExpression re(QStringLiteral("^\\s*\\d+\\s+([A-Z_0-9]+)\\s*\\*"), QRegularExpression::MultilineOption);
    return re.match(text).captured(1);
}

}  // namespace

QList<Knob> KernelProbe::sample(const TweakConfig* t)
{
    const bool gaming = t && t->gpuPerformance;
    const QString cpu0 = QStringLiteral("/sys/devices/system/cpu/cpu0/cpufreq/");
    QList<Knob> out;
    auto add = [&](const char* group, const char* label, const QString& live, const QString& target) {
        Knob k{QString::fromUtf8(group), QString::fromUtf8(label), live, target, Knob::Status::Neutral};
        if (live.isEmpty())
            k.status = Knob::Status::Absent;
        else if (!t || target.isEmpty())
            k.status = Knob::Status::Neutral;
        else
            k.status = live == target ? Knob::Status::Match : Knob::Status::Mismatch;
        out << k;
    };

    // CPU — same fallback the apply script uses when a governor is not offered
    QString govTarget, eppTarget;
    if (t && !t->cpuGovernor.isEmpty()) {
        const QStringList avail = read(cpu0 + QStringLiteral("scaling_available_governors")).split(u' ', Qt::SkipEmptyParts);
        govTarget = avail.contains(t->cpuGovernor) || t->cpuGovernor == u"performance" ? t->cpuGovernor
                                                                                       : QStringLiteral("powersave");
        const QString g = t->cpuGovernor;
        eppTarget = g == u"performance" ? QStringLiteral("performance")
                    : g == u"schedutil" || g == u"ondemand" ? QStringLiteral("balance_performance")
                    : g == u"conservative" ? QStringLiteral("balance_power")
                                           : QStringLiteral("power");
    }
    add("CPU", "Governor", read(cpu0 + QStringLiteral("scaling_governor")), govTarget);
    add("CPU", "Energy preference (EPP)", read(cpu0 + QStringLiteral("energy_performance_preference")), eppTarget);
    add("CPU", "Boost", read(QStringLiteral("/sys/devices/system/cpu/cpufreq/boost")), gaming ? QStringLiteral("1") : QString());
    const QString ppdWant = !t ? QString()
                            : gaming || t->cpuGovernor == u"performance" ? QStringLiteral("performance")
                            : t->cpuGovernor == u"powersave"              ? QStringLiteral("power-saver")
                                                                          : QStringLiteral("balanced");
    add("CPU", "Power profile (PPD)", m_root.isEmpty() ? powerProfile() : QString(), ppdWant);
    const QList<int> shielded = shieldedCpus();
    QString shieldLive = read(QStringLiteral("/sys/fs/cgroup/system.slice/cpuset.cpus.effective")).isEmpty()
                             ? QString()
                             : shielded.isEmpty() ? QStringLiteral("off") : QStringLiteral("on");
    add("CPU", "Core shielding", shieldLive, t ? (t->cpuShielding ? QStringLiteral("on") : QStringLiteral("off")) : QString());
    if (!shielded.isEmpty()) {
        QStringList ids;
        for (int c : shielded)
            ids << QString::number(c);
        out.last().live = QStringLiteral("on (CPU %1 reserved)").arg(ids.join(u','));
        if (t)
            out.last().status = t->cpuShielding ? Knob::Status::Match : Knob::Status::Mismatch;
    }

    // Latency
    const QString rate = deepCstateRate();
    Knob cs{QStringLiteral("Latency"), QStringLiteral("Deep C-state entries"), rate, gaming ? QStringLiteral("blocked") : QString(),
            Knob::Status::Neutral};
    if (rate.isEmpty())
        cs.status = Knob::Status::Absent;
    else if (gaming && rate.endsWith(QStringLiteral("/s")))
        cs.status = rate.chopped(2).toInt() < 20 ? Knob::Status::Match : Knob::Status::Mismatch;
    out << cs;
    add("Latency", "NUMA balancing", read(QStringLiteral("/proc/sys/kernel/numa_balancing")), gaming ? QStringLiteral("0") : QString());
    add("Latency", "Timer migration", read(QStringLiteral("/proc/sys/kernel/timer_migration")), gaming ? QStringLiteral("0") : QString());
    add("Latency", "PCIe ASPM", selectedChoice(read(QStringLiteral("/sys/module/pcie_aspm/parameters/policy"))),
        gaming ? QStringLiteral("performance") : QString());

    // Memory
    add("Memory", "Transparent hugepages", selectedChoice(read(QStringLiteral("/sys/kernel/mm/transparent_hugepage/enabled"))),
        t ? t->thpMode : QString());
    add("Memory", "Swappiness", read(QStringLiteral("/proc/sys/vm/swappiness")), t ? QString::number(t->swappiness) : QString());
    add("Memory", "Dirty ratio", read(QStringLiteral("/proc/sys/vm/dirty_ratio")), t ? QString::number(t->dirtyRatio) : QString());
    add("Memory", "KSM page merging", read(QStringLiteral("/sys/kernel/mm/ksm/run")), gaming ? QStringLiteral("0") : QString());

    // Storage: first NVMe namespace
    const QStringList nvme = QDir(path(QStringLiteral("/sys/block"))).entryList({QStringLiteral("nvme*n*")}, QDir::Dirs | QDir::System);
    if (!nvme.isEmpty()) {
        const QString q = QStringLiteral("/sys/block/") + nvme.first() + QStringLiteral("/queue/");
        add("Storage", "NVMe I/O scheduler", selectedChoice(read(q + QStringLiteral("scheduler"))), gaming ? QStringLiteral("none") : QString());
        add("Storage", "NVMe readahead (KB)", read(q + QStringLiteral("read_ahead_kb")), gaming ? QStringLiteral("0") : QString());
    }

    // GPU
    const QString card = amdCard(*this, m_root);
    const bool lact = m_root.isEmpty() && queryUnits({QStringLiteral("lactd.service")}).value(QStringLiteral("lactd.service")).active();
    if (!card.isEmpty() && lact) {
        add("GPU", "Managed by", QStringLiteral("LACT"), QString());
        add("GPU", "AMD DPM level", read(card + QStringLiteral("/power_dpm_force_performance_level")), QString());
        const QString hwmon = QDir(path(card + QStringLiteral("/hwmon"))).entryList({QStringLiteral("hwmon*")}, QDir::Dirs).value(0);
        const qint64 cap = read(card + QStringLiteral("/hwmon/") + hwmon + QStringLiteral("/power1_cap")).toLongLong();
        add("GPU", "Power cap (W)", cap ? QString::number(cap / 1000000) : QString(), QString());
    } else if (!card.isEmpty()) {
        add("GPU", "AMD DPM level", read(card + QStringLiteral("/power_dpm_force_performance_level")),
            gaming ? QStringLiteral("manual") : QString());
        add("GPU", "AMD power profile", activePowerProfileName(read(card + QStringLiteral("/pp_power_profile_mode"))),
            gaming ? QStringLiteral("3D_FULL_SCREEN") : QString());
    }
    return out;
}

QStringList describeProfile(const ProfileConfig& p, const Config& config)
{
    const TweakConfig& t = p.tweaks;
    QStringList out;
    const bool perf = t.gpuPerformance || t.cpuGovernor == u"performance";
    out << QStringLiteral("CPU: governor %1%2").arg(t.cpuGovernor, perf ? QStringLiteral(", boost on, power profile performance")
                                                                         : QStringLiteral(" (powersave + EPP on amd-pstate)"));
    out << QStringLiteral("Memory: THP %1, swappiness %2, dirty ratio %3/%4")
               .arg(t.thpMode)
               .arg(t.swappiness)
               .arg(t.dirtyRatio)
               .arg(t.dirtyBackgroundRatio);
    if (t.gpuPerformance) {
        out << QStringLiteral("GPU: AMD DPM manual + 3D_FULL_SCREEN profile (skipped while LACT runs; LACT owns clocks)");
        out << QStringLiteral("Latency: deep C-states blocked, NUMA balancing/timer migration/KSM off, PCIe ASPM performance");
        out << QStringLiteral("Storage: NVMe scheduler none, readahead 0, APST tolerance 0; USB autosuspend off");
    }
    if (t.cpuShielding)
        out << QStringLiteral("Core shielding: system services kept off the last core's threads");
    if (t.gamingAudio)
        out << QStringLiteral("Audio: PipeWire data threads SCHED_FIFO 80");
    if (t.stealthMode)
        out << QStringLiteral("Stealth: random MAC, transparent Tor routing, SSH refused, Bluetooth radio off");
    if (t.clearRamOnExit)
        out << QStringLiteral("On leaving: page cache dropped, swap cycled");
    if (!perf && !t.gpuPerformance)
        out << QStringLiteral("Gaming-only kernel tuning restored to what it was before");

    QStringList on, off, untouched;
    for (const ServiceConfig& s : config.services) {
        const std::optional<bool> want = p.services.get(s.name);
        (want ? (*want ? on : off) : untouched) << (s.display.isEmpty() ? s.name : s.display);
    }
    for (const ProcessConfig& pr : config.processes) {
        const std::optional<bool> want = p.processes.get(pr.id);
        (want ? (*want ? on : off) : untouched) << (pr.display.isEmpty() ? pr.id : pr.display);
    }
    if (!on.isEmpty())
        out << QStringLiteral("Starts: ") + on.join(QStringLiteral(", "));
    if (!off.isEmpty())
        out << QStringLiteral("Stops: ") + off.join(QStringLiteral(", "));
    if (!untouched.isEmpty())
        out << QStringLiteral("Leaves alone: ") + untouched.join(QStringLiteral(", "));
    return out;
}

}  // namespace citadel
