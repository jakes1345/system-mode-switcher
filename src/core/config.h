// Profiles, services, processes and tweaks; TOML load/save.
#pragma once

#include <QList>
#include <QString>
#include <QStringList>
#include <optional>
#include <utility>

namespace citadel {

// Insertion-ordered string -> bool map (profile order and switch order matter).
class BoolMap {
public:
    void set(const QString& key, bool value);
    std::optional<bool> get(const QString& key) const;
    bool contains(const QString& key) const { return get(key).has_value(); }
    bool value(const QString& key, bool fallback = false) const { return get(key).value_or(fallback); }
    void remove(const QString& key);
    const QList<std::pair<QString, bool>>& items() const { return m_items; }
    int size() const { return m_items.size(); }
    bool isEmpty() const { return m_items.isEmpty(); }
    int countTrue() const;
    bool operator==(const BoolMap& o) const { return m_items == o.m_items; }

private:
    QList<std::pair<QString, bool>> m_items;
};

struct ServiceConfig {
    QString name;         // systemd unit name
    QString display;      // human-readable label
    QString description;
    QString category = QStringLiteral("System");
};

struct ProcessConfig {
    QString id;
    QString display;
    QString description;
    QString grep;         // regex for host cmdlines, or container names for "compose"
    QString startCmd;
    QString stopCmd;      // empty = kill matching processes/containers
    QString kind = QStringLiteral("process");  // "process" or "compose"
};

struct TweakConfig {
    int swappiness = 30;
    bool compositorUnredirect = false;
    bool gpuPerformance = false;
    QString cpuGovernor = QStringLiteral("schedutil");
    std::optional<int> gpuPowerLimit;
    QString thpMode = QStringLiteral("madvise");
    bool stealthMode = false;
    bool gamingAudio = false;
    bool cpuShielding = false;
    QString shieldCpus;   // e.g. "10-11"; empty = auto-detect from topology
    bool clearRamOnExit = false;
    int dirtyRatio = 20;
    int dirtyBackgroundRatio = 10;
};

struct ProfileConfig {
    QString name;
    QString description;
    QString color = QStringLiteral("#4fc3f7");
    QString icon = QStringLiteral("⚙️");
    QString activationMessage;
    bool builtin = false;
    BoolMap services;
    BoolMap processes;
    TweakConfig tweaks;
};

// Ordered list of profiles keyed by name
class ProfileMap {
public:
    ProfileConfig* find(const QString& name);
    const ProfileConfig* find(const QString& name) const;
    void insert(const ProfileConfig& p);   // replaces an existing profile in place
    bool remove(const QString& name);
    QStringList names() const;
    const QList<ProfileConfig>& all() const { return m_profiles; }
    int size() const { return m_profiles.size(); }
    void clear() { m_profiles.clear(); }

private:
    QList<ProfileConfig> m_profiles;
};

struct Config {
    QList<ServiceConfig> services;
    QList<ProcessConfig> processes;
    ProfileMap profiles;
    QString configPath;
    QString loadError;   // empty = loaded fine (or no file)

    const ProcessConfig* findProcess(const QString& id) const;
    bool hasService(const QString& name) const;
};

QString defaultConfigPath();   // $CITADEL_CONFIG or ~/obsidian-citadel.toml
QString hubSocketPath();       // $CITADEL_HUB_SOCKET or /run/citadel/hub.sock
QString systemConfigPath();    // $CITADEL_SYSTEM_CONFIG or /etc/obsidian-citadel/citadel.toml

QList<ServiceConfig> defaultServices();
QList<ProcessConfig> defaultProcesses();
ProfileMap defaultProfiles();

// Defaults when the file is missing; defaults + loadError when it is malformed.
Config loadConfig(const QString& path = QString());
// Writes the whole config back as TOML. Returns false and sets *error on failure.
bool saveConfig(const Config& config, QString* error = nullptr);

}  // namespace citadel
