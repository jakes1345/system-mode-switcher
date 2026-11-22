// Live kernel state, read straight from sysfs/procfs as an unprivileged user,
// compared against what a profile's tweaks should have set. This is the
// independent check that a mode actually did something.
#pragma once

#include "core/config.h"

#include <QHash>
#include <QList>
#include <QString>

namespace citadel {

struct Knob {
    enum class Status { Match, Mismatch, Neutral, Absent };
    QString group;   // CPU, Memory, Storage, Latency...
    QString label;
    QString live;    // what the kernel reports right now
    QString target;  // what the profile wants ("" = profile leaves it alone)
    Status status = Status::Neutral;
};

class KernelProbe {
public:
    // root lets tests point at a fake tree; "" means the real /sys and /proc
    explicit KernelProbe(QString root = {}) : m_root(std::move(root)) {}

    // `tweaks` null = no profile active: everything is reported as Neutral
    QList<Knob> sample(const TweakConfig* tweaks);

    // CPUs that system.slice may not use (the shielded set), empty when not shielding
    QList<int> shieldedCpus() const;
    // scaling_cur_freq per logical CPU, in MHz (0 when unknown)
    QList<int> coreMhz() const;

private:
    QString read(const QString& path) const;
    QString path(const QString& p) const { return m_root + p; }
    QString deepCstateRate();

    QString m_root;
    QHash<int, quint64> m_lastDeepUsage;
    qint64 m_lastSampleMs = 0;
};

// Bracketed choice ("a [b] c" -> "b"); plain values pass through trimmed
QString selectedChoice(const QString& raw);
// "0-3,8" -> {0,1,2,3,8}
QList<int> expandCpuList(const QString& list);

// What a profile really does, generated from its settings so it cannot drift
QStringList describeProfile(const ProfileConfig& p, const QList<ServiceConfig>& services);

}  // namespace citadel
