// Read-only system probes: systemd units, host processes, containers, tweaks.
//
// Everything a status pass needs is fetched in bulk: one D-Bus call for all
// units, one /proc scan for all process patterns, one Docker query for all
// compose stacks. Safe to use from any thread; a Snapshot belongs to one.
#pragma once

#include "core/config.h"

#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <optional>
#include <tuple>

namespace citadel {

enum class GpuVendor { Unknown, Nvidia, Amd, Intel };
GpuVendor gpuVendor();                 // detected once per process
QString gpuVendorName(GpuVendor v);    // "nvidia", "amd", "intel", "unknown"
QString gpuCardPath(GpuVendor v);      // /sys/class/drm/cardN of that vendor, or empty

struct UnitState {
    QString loadState;     // loaded, not-found, masked, error...
    QString activeState;   // active, inactive, failed...
    QString freezerState;  // running, frozen ("" when unknown)
    bool installed() const { return loadState != QLatin1String("not-found"); }
    bool active() const { return activeState == QLatin1String("active") && freezerState != QLatin1String("frozen"); }
    bool frozen() const { return freezerState == QLatin1String("frozen"); }
};

// Bulk state of the named units. Units the query could not answer are absent.
QHash<QString, UnitState> queryUnits(const QStringList& names);

// One /proc scan, matched against any number of patterns
class ProcessTable {
public:
    static ProcessTable scan();
    // Host PIDs whose cmdline matches `pattern` (like pgrep -f), skipping this
    // process and anything inside a container (Docker restarts those).
    QList<int> find(const QString& pattern) const;
    void addForTest(int pid, const QString& cmdline, bool containerised);

private:
    struct Entry {
        int pid;
        QString cmdline;
        int containerised;  // -1 unknown, 0 no, 1 yes
    };
    mutable QList<Entry> m_entries;
};

// Pattern semantics shared by process and container matching: a regex, or the
// literal text when it isn't a valid regex.
bool patternMatches(const QString& pattern, const QString& text);

// Names of running Docker containers. Pass dockerActive=false to skip the
// query entirely: talking to docker.sock would socket-activate a Docker the
// active profile wants stopped.
QSet<QString> runningContainers(bool dockerActive);

bool isProcessFrozen(const QString& procId);
QString cryoCgroup(const QString& procId);

// Live state of everything a config manages, gathered in one pass
struct Snapshot {
    QHash<QString, UnitState> units;
    QHash<QString, bool> processRunning;  // by process id
    QHash<QString, bool> processFrozen;   // by process id

    bool serviceInstalled(const QString& name) const;
    bool serviceActive(const QString& name) const;
};
Snapshot takeSnapshot(const QStringList& services, const QList<ProcessConfig>& processes);

// Tweaks and hardware
int readSwappiness();                          // 30 when unreadable
bool readCompositorUnredirect();               // Cinnamon/Muffin setting
std::optional<bool> readGpuPerformanceMode();  // nullopt = unsupported
std::tuple<int, int, int> gpuPowerLimits();    // (min, max, default) watts
bool setCompositorUnredirect(bool value, QString* error);
bool setNvidiaGpuMode(bool performance, QString* error);
double bootUptimeSeconds();

}  // namespace citadel
