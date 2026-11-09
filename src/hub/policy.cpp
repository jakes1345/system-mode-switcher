#include "policy.h"

#include <QFileInfo>
#include <sys/stat.h>

namespace citadel::policy {

const QSet<QString> kValidGovernors{QStringLiteral("performance"), QStringLiteral("powersave"),
                                    QStringLiteral("schedutil"), QStringLiteral("ondemand"),
                                    QStringLiteral("conservative")};
const QSet<QString> kValidThp{QStringLiteral("always"), QStringLiteral("madvise"), QStringLiteral("never")};

QString untrustedReason(const QString& path, const QList<uint>& trustedUids)
{
    QFileInfo fi(path);
    const QString resolved = fi.canonicalFilePath();
    if (resolved.isEmpty())
        return QStringLiteral("cannot resolve %1").arg(path);

    QString p = resolved;
    bool first = true;
    for (;;) {
        struct stat st {};
        if (::stat(QFile::encodeName(p).constData(), &st) != 0)
            return QStringLiteral("cannot stat %1").arg(p);
        if (!trustedUids.contains(st.st_uid))
            return QStringLiteral("%1 is not owned by root").arg(p);
        // A root-owned sticky dir (/tmp) is fine: others can't rename or replace entries in it
        const bool stickyRootDir = !first && st.st_uid == 0 && (st.st_mode & S_ISVTX);
        if ((st.st_mode & 022) && !stickyRootDir)
            return QStringLiteral("%1 is group/world-writable").arg(p);
        if (p == u"/")
            break;
        int slash = p.lastIndexOf(u'/');
        p = slash <= 0 ? QStringLiteral("/") : p.left(slash);
        first = false;
    }
    return {};
}

namespace {

int intIn(int value, int low, int high, int fallback) { return value >= low && value <= high ? value : fallback; }

}  // namespace

TweakConfig sanitizeTweaks(const TweakConfig& t)
{
    const TweakConfig d;
    TweakConfig c = t;
    c.swappiness = intIn(t.swappiness, 0, 200, d.swappiness);
    c.cpuGovernor = kValidGovernors.contains(t.cpuGovernor) ? t.cpuGovernor : d.cpuGovernor;
    if (t.gpuPowerLimit) {
        int w = intIn(*t.gpuPowerLimit, 1, 1000, 0);
        c.gpuPowerLimit = w ? std::optional<int>(w) : std::nullopt;
    }
    c.thpMode = kValidThp.contains(t.thpMode) ? t.thpMode : d.thpMode;
    c.dirtyRatio = intIn(t.dirtyRatio, 0, 100, d.dirtyRatio);
    c.dirtyBackgroundRatio = intIn(t.dirtyBackgroundRatio, 0, 100, d.dirtyBackgroundRatio);
    return c;
}

ProfileConfig sanitizeProfile(const ProfileConfig& profile, const Config& config, QStringList* notes)
{
    ProfileConfig clean = profile;
    clean.services = BoolMap();
    for (const auto& [svc, on] : profile.services.items()) {
        if (config.hasService(svc))
            clean.services.set(svc, on);
        else if (notes)
            notes->append(QStringLiteral("ignored unknown service '%1'").arg(svc));
    }
    clean.processes = BoolMap();
    for (const auto& [proc, on] : profile.processes.items()) {
        if (config.findProcess(proc))
            clean.processes.set(proc, on);
        else if (notes)
            notes->append(QStringLiteral("ignored unknown process '%1'").arg(proc));
    }
    clean.tweaks = sanitizeTweaks(profile.tweaks);
    if (notes) {
        if (clean.tweaks.cpuGovernor != profile.tweaks.cpuGovernor)
            notes->append(QStringLiteral("ignored invalid cpu_governor '%1'").arg(profile.tweaks.cpuGovernor));
        if (clean.tweaks.thpMode != profile.tweaks.thpMode)
            notes->append(QStringLiteral("ignored invalid thp_mode '%1'").arg(profile.tweaks.thpMode));
    }
    return clean;
}

Config loadHubConfig(const QString& userPath, const QString& systemPath, QStringList* notes,
                     const QList<uint>& trustedUids)
{
    // A path that can't exist makes loadConfig return the built-in defaults
    QString systemSrc = QStringLiteral("/nonexistent/obsidian-citadel.toml");
    if (QFileInfo::exists(systemPath)) {
        QString reason = untrustedReason(systemPath, trustedUids);
        if (!reason.isEmpty())
            notes->append(QStringLiteral("refusing system config %1: %2; using built-in services/processes")
                              .arg(systemPath, reason));
        else
            systemSrc = systemPath;
    }
    Config system = loadConfig(systemSrc);
    if (!system.loadError.isEmpty())
        notes->append(system.loadError);

    Config user = loadConfig(userPath);
    Config config;
    config.services = system.services;
    config.processes = system.processes;
    config.configPath = userPath;
    config.loadError = user.loadError;
    for (const auto& prof : user.profiles.all()) {
        QStringList profNotes;
        config.profiles.insert(sanitizeProfile(prof, config, &profNotes));
        for (const QString& n : profNotes)
            notes->append(QStringLiteral("profile '%1': %2").arg(prof.name, n));
    }
    return config;
}

std::optional<ProfileConfig> resolveProfile(const Config& config, const QString& name,
                                            const std::optional<proto::Overrides>& overrides, QStringList* notes)
{
    const ProfileConfig* base = config.profiles.find(name);
    if (!base && !overrides) {
        notes->append(QStringLiteral("Unknown profile '%1' (config: %2)").arg(name, config.configPath));
        return std::nullopt;
    }
    ProfileConfig profile;
    if (base) {
        profile = *base;  // a copy: overrides never touch the loaded profile
    } else {
        profile.name = name.isEmpty() ? QStringLiteral("Custom") : name;
    }
    if (overrides) {
        const proto::Overrides& ov = *overrides;
        for (const auto& [k, v] : ov.services.items())
            profile.services.set(k, v);
        for (const auto& [k, v] : ov.processes.items())
            profile.processes.set(k, v);
        TweakConfig& t = profile.tweaks;
        if (ov.swappiness) t.swappiness = *ov.swappiness;
        if (ov.compositorUnredirect) t.compositorUnredirect = *ov.compositorUnredirect;
        if (ov.gpuPerformance) t.gpuPerformance = *ov.gpuPerformance;
        if (ov.gpuPowerLimit) t.gpuPowerLimit = *ov.gpuPowerLimit;
        // An invalid choice keeps the profile's own value rather than the default
        if (ov.cpuGovernor) {
            if (kValidGovernors.contains(*ov.cpuGovernor))
                t.cpuGovernor = *ov.cpuGovernor;
            else
                notes->append(QStringLiteral("ignored invalid cpu_governor '%1'").arg(*ov.cpuGovernor));
        }
        if (ov.thpMode) {
            if (kValidThp.contains(*ov.thpMode))
                t.thpMode = *ov.thpMode;
            else
                notes->append(QStringLiteral("ignored invalid thp_mode '%1'").arg(*ov.thpMode));
        }
    }
    return sanitizeProfile(profile, config, notes);
}

}  // namespace citadel::policy
