#include "core/config.h"

#include "core/toml.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <climits>
#include <cstdio>

namespace citadel {

// ── BoolMap / ProfileMap ────────────────────────────────────────────────────

void BoolMap::set(const QString& key, bool value)
{
    for (auto& item : m_items)
        if (item.first == key) {
            item.second = value;
            return;
        }
    m_items.append({key, value});
}

std::optional<bool> BoolMap::get(const QString& key) const
{
    for (const auto& item : m_items)
        if (item.first == key)
            return item.second;
    return std::nullopt;
}

void BoolMap::remove(const QString& key)
{
    for (int i = 0; i < m_items.size(); ++i)
        if (m_items[i].first == key) {
            m_items.removeAt(i);
            return;
        }
}

int BoolMap::countTrue() const
{
    int n = 0;
    for (const auto& item : m_items)
        n += item.second ? 1 : 0;
    return n;
}

ProfileConfig* ProfileMap::find(const QString& name)
{
    for (auto& p : m_profiles)
        if (p.name == name)
            return &p;
    return nullptr;
}

const ProfileConfig* ProfileMap::find(const QString& name) const
{
    for (const auto& p : m_profiles)
        if (p.name == name)
            return &p;
    return nullptr;
}

void ProfileMap::insert(const ProfileConfig& p)
{
    if (ProfileConfig* existing = find(p.name)) {
        *existing = p;
        return;
    }
    m_profiles.append(p);
}

bool ProfileMap::remove(const QString& name)
{
    for (int i = 0; i < m_profiles.size(); ++i)
        if (m_profiles[i].name == name) {
            m_profiles.removeAt(i);
            return true;
        }
    return false;
}

QStringList ProfileMap::names() const
{
    QStringList out;
    for (const auto& p : m_profiles)
        out << p.name;
    return out;
}

const ProcessConfig* Config::findProcess(const QString& id) const
{
    for (const auto& p : processes)
        if (p.id == id)
            return &p;
    return nullptr;
}

bool Config::hasService(const QString& name) const
{
    for (const auto& s : services)
        if (s.name == name)
            return true;
    return false;
}

// ── Paths ───────────────────────────────────────────────────────────────────

QString defaultConfigPath()
{
    // The root hub has no useful $HOME, so citadel-hub.service points it at the
    // desktop user's file via CITADEL_CONFIG.
    QString env = qEnvironmentVariable("CITADEL_CONFIG");
    if (!env.isEmpty())
        return env;
    return QDir::homePath() + QStringLiteral("/obsidian-citadel.toml");
}

QString hubSocketPath()
{
    QString env = qEnvironmentVariable("CITADEL_HUB_SOCKET");
    return env.isEmpty() ? QStringLiteral("/run/citadel/hub.sock") : env;
}

QString systemConfigPath()
{
    QString env = qEnvironmentVariable("CITADEL_SYSTEM_CONFIG");
    return env.isEmpty() ? QStringLiteral("/etc/obsidian-citadel/citadel.toml") : env;
}

// ── Built-in defaults ───────────────────────────────────────────────────────

QList<ServiceConfig> defaultServices()
{
    auto S = [](const char* n, const char* d, const char* desc, const char* cat) {
        return ServiceConfig{QString::fromUtf8(n), QString::fromUtf8(d), QString::fromUtf8(desc), QString::fromUtf8(cat)};
    };
    return {
        S("fail2ban.service", "Fail2Ban", "Intrusion prevention daemon", "Security"),
        S("snort.service", "Snort", "Network IDS/IPS engine", "Security"),
        S("openvpn.service", "OpenVPN", "VPN tunnel daemon", "Network"),
        S("mysql.service", "MySQL", "Relational database server", "Data & AI"),
        S("postgresql@16-main.service", "PostgreSQL", "Database server", "Data & AI"),
        S("docker.service", "Docker", "Container engine daemon", "Virtualization"),
        S("containerd.service", "Containerd", "Container runtime engine", "Virtualization"),
        S("nginx.service", "Nginx", "HTTP/HTTPS web server & dev proxy", "Network"),
        S("cloudflared.service", "Cloudflare Tunnel", "Exposes local web services securely", "Network"),
        S("avahi-daemon.service", "Avahi mDNS", "Zero-configuration network discovery", "Network"),
        S("php8.3-fpm.service", "PHP-FPM", "PHP FastCGI process manager", "System"),
        S("postfix@-.service", "Postfix", "Mail transfer agent", "Network"),
        S("smbd.service", "Samba (SMB)", "SMB network file sharing", "Network"),
        S("nmbd.service", "Samba (NMB)", "NetBIOS name server", "Network"),
        S("tor@default.service", "Tor", "Anonymizing overlay network", "Security"),
        S("shadow-cypher.service", "ShadowCypher", "Tactical router panel", "Security"),
        S("cups.service", "CUPS", "Print spooler service", "System"),
        S("cups-browsed.service", "CUPS Browsed", "Printer discovery daemon", "System"),
        S("tailscaled.service", "Tailscale", "Mesh VPN daemon", "Network"),
        S("bluetooth.service", "Bluetooth", "Bluetooth service daemon", "System"),
        S("ModemManager.service", "ModemManager", "Cellular modem daemon", "Network"),
        S("lactd.service", "LACT", "GPU control & power daemon", "System"),
        S("ollama.service", "Ollama", "Local LLM runner daemon", "Data & AI"),
    };
}

// Host-process patterns are matched against full command lines and whatever
// matches gets killed by root, so they are anchored at ^ to the program being
// run: an unanchored "8102" or "qdrant" also hits browsers, editors and shells
// that merely mention it. Start/stop commands of host processes run as the
// desktop user (see buildApplyScript).
QList<ProcessConfig> defaultProcesses()
{
    auto P = [](const char* id, const char* display, const char* desc, const char* grep, const char* start,
                const char* stop = "", const char* kind = "process") {
        return ProcessConfig{QString::fromUtf8(id), QString::fromUtf8(display), QString::fromUtf8(desc),
                             QString::fromUtf8(grep), QString::fromUtf8(start), QString::fromUtf8(stop),
                             QString::fromUtf8(kind)};
    };
    return {
        P("qdrant", "Qdrant Vector DB", "Standalone vector database", "^([^ ]*/)?qdrant( |$)",
          "qdrant --config-path /etc/qdrant/config.yaml"),
        P("shadow-sentinel", "Sentinel AI", "Headless Recon Bot",
          R"(^[^ ]*python[0-9.]* -m shadowcypher\.core\.irc_bot( |$))", "python3 -m shadowcypher.core.irc_bot"),
        P("shadow-hub", "ShadowHub", "Core Tactical Backend",
          R"(^[^ ]*python[0-9.]* -m shadowcypher\.core\.hub( |$))", "python3 -m shadowcypher.core.hub"),
        // A systemd user unit: started/stopped through the user's own manager
        P("friday-hands", "Friday Hands", "AI agent execution server",
          R"(^/media/jack/New Volume/FRIDAY_AI/friday-hands/\.venv/bin/python -m uvicorn hands_server:app( |$))",
          "systemctl --user start friday-hands.service", "systemctl --user stop friday-hands.service"),
        P("compose-friday-ai", "Friday AI Stack", "Open WebUI + Brain + Qdrant (Docker)",
          "friday-webui|friday-brain|friday-qdrant",
          "docker compose -f '/media/jack/New Volume/FRIDAY_AI/docker-compose.yml' up -d",
          "docker compose -f '/media/jack/New Volume/FRIDAY_AI/docker-compose.yml' stop", "compose"),
        P("compose-poi", "POI OSINT Stack", "Search & OSINT stack (Docker)", "poi-api|poi-worker|poi-beat",
          "docker compose -f '/media/jack/New Volume/POI/docker-compose.yml' up -d 2>/dev/null || docker compose -f "
          "'/home/jack/POI/docker-compose.yml' up -d",
          "docker compose -f '/media/jack/New Volume/POI/docker-compose.yml' stop 2>/dev/null || docker compose -f "
          "'/home/jack/POI/docker-compose.yml' stop",
          "compose"),
        P("compose-battleground", "Battleground Lab", "OWASP Juice Shop lab (Docker)", "battleground-juice-shop",
          "docker compose -f '/home/jack/ShadowCypher/shadowcypher/battleground/docker-compose.yml' up -d",
          "docker compose -f '/home/jack/ShadowCypher/shadowcypher/battleground/docker-compose.yml' stop", "compose"),
        P("compose-plandex", "Plandex AI Stack", "Plandex AI Postgres DB (Docker)", "plandex-postgres",
          "docker compose -f '/home/jack/plandex-cli-v2.2.1/app/docker-compose.yml' up -d",
          "docker compose -f '/home/jack/plandex-cli-v2.2.1/app/docker-compose.yml' stop", "compose"),
    };
}

namespace {

BoolMap boolMap(std::initializer_list<std::pair<const char*, bool>> items)
{
    BoolMap m;
    for (const auto& [k, v] : items)
        m.set(QString::fromUtf8(k), v);
    return m;
}

BoolMap overlay(BoolMap base, const BoolMap& top)
{
    for (const auto& [k, v] : top.items())
        base.set(k, v);
    return base;
}

BoolMap processes(bool qdrant, bool sentinel, bool hub, bool hands, bool friday, bool poi, bool battleground,
                  bool plandex)
{
    return boolMap({{"qdrant", qdrant},
                    {"shadow-sentinel", sentinel},
                    {"shadow-hub", hub},
                    {"friday-hands", hands},
                    {"compose-friday-ai", friday},
                    {"compose-poi", poi},
                    {"compose-battleground", battleground},
                    {"compose-plandex", plandex}});
}

ProfileConfig profile(const char* name, const char* desc, const char* color, const char* icon, const char* message)
{
    ProfileConfig p;
    p.name = QString::fromUtf8(name);
    p.description = QString::fromUtf8(desc);
    p.color = QString::fromUtf8(color);
    p.icon = QString::fromUtf8(icon);
    p.activationMessage = QString::fromUtf8(message);
    p.builtin = true;
    return p;
}

}  // namespace

ProfileMap defaultProfiles()
{
    BoolMap allOff;
    for (const auto& s : defaultServices())
        allOff.set(s.name, false);
    const BoolMap keepOn = boolMap({{"bluetooth.service", true},
                                    {"lactd.service", true},
                                    {"cloudflared.service", true},
                                    {"tailscaled.service", true}});
    const BoolMap svcProgramming = boolMap({
        {"fail2ban.service", false}, {"snort.service", false}, {"openvpn.service", false},
        {"mysql.service", true}, {"postgresql@16-main.service", true},
        {"docker.service", true}, {"containerd.service", true},
        {"nginx.service", true}, {"cloudflared.service", true}, {"avahi-daemon.service", false},
        {"php8.3-fpm.service", true}, {"postfix@-.service", false},
        {"smbd.service", true}, {"nmbd.service", true},
        {"tor@default.service", false}, {"shadow-cypher.service", true},
        {"cups.service", true}, {"cups-browsed.service", true},
        {"tailscaled.service", true}, {"bluetooth.service", true},
        {"ModemManager.service", false}, {"lactd.service", true}, {"ollama.service", false},
    });

    ProfileMap out;

    ProfileConfig gaming = profile(
        "Gaming", "Maximum FPS. Kills everything non-essential (Docker, DBs, web servers).", "#e74c3c", "🎮",
        "GAMING MODE ACTIVE\n\n"
        "• CPU Governor → PERFORMANCE (all 12 threads locked to 4.2 GHz)\n"
        "• Docker + Containerd + ALL Docker Stacks → TERMINATED (~2 GB RAM freed)\n"
        "• MySQL + PostgreSQL + Ollama → KILLED\n"
        "• Nginx + PHP-FPM + Postfix + Tor + Fail2Ban → KILLED\n"
        "• THP → DISABLED (zero compaction latency spikes)\n"
        "• Swappiness → 10 (minimal swap pressure)\n"
        "• Pipewire low-latency audio boosted\n"
        "• LACT GPU control + Bluetooth + Cloudflare Tunnel → KEPT");
    gaming.services = overlay(allOff, keepOn);
    gaming.processes = processes(false, false, false, false, false, false, false, false);
    gaming.tweaks.swappiness = 10;
    gaming.tweaks.compositorUnredirect = true;
    gaming.tweaks.gpuPerformance = true;
    gaming.tweaks.cpuGovernor = QStringLiteral("performance");
    gaming.tweaks.thpMode = QStringLiteral("never");
    gaming.tweaks.dirtyRatio = 5;
    gaming.tweaks.dirtyBackgroundRatio = 2;
    gaming.tweaks.gamingAudio = true;
    gaming.tweaks.cpuShielding = true;
    out.insert(gaming);

    ProfileConfig programming = profile(
        "Programming", "Full dev stack. Docker, DBs, Nginx, Samba, Cloudflare. AI model off.", "#2ecc71", "💻",
        "DEV MODE ACTIVE\n\n"
        "• Docker + Containerd → ON\n"
        "• Plandex DB stack → ONLINE\n"
        "• PostgreSQL 16 + MySQL → ON\n"
        "• Nginx (phaze.world/xat.dev) + PHP-FPM → ON\n"
        "• Cloudflare Tunnel + Samba → ON\n"
        "• ShadowCypher Panel → ON\n"
        "• Heavy AI stacks (Ollama/Friday AI) → OFF (saving RAM for builds)\n"
        "• CPU Governor → schedutil (balanced)\n"
        "• Swappiness → 30");
    programming.services = svcProgramming;
    programming.processes = processes(false, false, false, false, false, false, false, true);
    out.insert(programming);

    ProfileConfig aiDev = profile(
        "AI + Dev", "LLM + Friday AI stack + Vector DB + full dev stack online.", "#9b59b6", "🧠",
        "AI + DEV MODE ACTIVE\n\n"
        "• Ollama LLM Runner → ON\n"
        "• Friday AI stack (Open WebUI + Brain + Qdrant) → ONLINE\n"
        "• Friday Hands AI Agent Server → ONLINE\n"
        "• Docker + Plandex DB + PostgreSQL + MySQL → ON\n"
        "• Nginx + Cloudflare Tunnel → ON\n"
        "• THP → madvise (optimized for large model allocations)\n"
        "• CPU Governor → schedutil (balanced)\n"
        "• Swappiness → 30");
    aiDev.services = overlay(svcProgramming, boolMap({{"ollama.service", true}}));
    aiDev.processes = processes(true, false, false, true, true, false, false, true);
    out.insert(aiDev);

    ProfileConfig redTeam = profile(
        "Red Team", "Offensive security lab. Stealth + IDS + Tor + Battleground lab.", "#ff1744", "🔴",
        "RED TEAM MODE ACTIVE\n\n"
        "• Tor Anonymizing Network → ON\n"
        "• Fail2Ban Intrusion Prevention → ARMED\n"
        "• Snort Network IDS/IPS → ARMED\n"
        "• Shadow Sentinel + ShadowHub → DEPLOYED\n"
        "• Battleground Lab (Juice Shop) → ONLINE\n"
        "• MAC Address → RANDOMIZED\n"
        "• Bluetooth + Avahi → KILLED (stealth)\n"
        "• Cloudflare Tunnel → DISABLED (OPSEC protection)\n"
        "• Docker + Containerd → ON (lab infra)\n"
        "• Stealth Mode → ENABLED\n"
        "• RAM Wipe on Exit → ARMED");
    redTeam.services = boolMap({
        {"fail2ban.service", true}, {"snort.service", true}, {"openvpn.service", false},
        {"mysql.service", false}, {"postgresql@16-main.service", false},
        {"docker.service", true}, {"containerd.service", true},
        {"nginx.service", false}, {"cloudflared.service", false}, {"avahi-daemon.service", false},
        {"php8.3-fpm.service", false}, {"postfix@-.service", false},
        {"smbd.service", false}, {"nmbd.service", false},
        {"tor@default.service", true}, {"shadow-cypher.service", false},
        {"cups.service", false}, {"cups-browsed.service", false},
        {"tailscaled.service", true}, {"bluetooth.service", false},
        {"ModemManager.service", false}, {"lactd.service", true}, {"ollama.service", false},
    });
    redTeam.processes = processes(false, true, true, false, false, false, true, false);
    redTeam.tweaks.stealthMode = true;
    redTeam.tweaks.clearRamOnExit = true;
    out.insert(redTeam);

    ProfileConfig gameDev = profile(
        "Game Dev", "MySQL + Nginx + Samba file sharing. Lean background.", "#e67e22", "🎨",
        "GAME DEV MODE ACTIVE\n\n"
        "• MySQL → ON (game assets/user db)\n"
        "• Nginx → ON (preview builds)\n"
        "• Samba File Sharing → ON (asset sharing)\n"
        "• Docker / Containers → OFF (free resources)\n"
        "• PostgreSQL + Heavy AI → OFF\n"
        "• CPU Governor → schedutil (balanced)\n"
        "• Swappiness → 30");
    gameDev.services = boolMap({
        {"fail2ban.service", false}, {"snort.service", false}, {"openvpn.service", false},
        {"mysql.service", true}, {"postgresql@16-main.service", false},
        {"docker.service", false}, {"containerd.service", false},
        {"nginx.service", true}, {"cloudflared.service", false}, {"avahi-daemon.service", false},
        {"php8.3-fpm.service", false}, {"postfix@-.service", false},
        {"smbd.service", true}, {"nmbd.service", true},
        {"tor@default.service", false}, {"shadow-cypher.service", false},
        {"cups.service", false}, {"cups-browsed.service", false},
        {"tailscaled.service", true}, {"bluetooth.service", true},
        {"ModemManager.service", false}, {"lactd.service", true}, {"ollama.service", false},
    });
    gameDev.processes = processes(false, false, false, false, false, false, false, false);
    out.insert(gameDev);

    return out;
}

// ── Loading ─────────────────────────────────────────────────────────────────

namespace {

QString textField(const toml::Value* t, const char* key, const QString& fallback)
{
    const toml::Value* v = t ? t->get(QString::fromUtf8(key)) : nullptr;
    return v ? v->toText() : fallback;
}

bool boolField(const toml::Value* t, const char* key, bool fallback)
{
    const toml::Value* v = t ? t->get(QString::fromUtf8(key)) : nullptr;
    return v ? v->truthy() : fallback;
}

// Non-integer values fall back to the default, which is what the hub's
// sanitizer does with them anyway (int("10; reboot") fails there too).
int intField(const toml::Value* t, const char* key, int fallback)
{
    const toml::Value* v = t ? t->get(QString::fromUtf8(key)) : nullptr;
    qint64 n = 0;
    if (!v || !v->toInt(&n) || n < INT_MIN || n > INT_MAX)
        return fallback;
    return static_cast<int>(n);
}

BoolMap boolTable(const toml::Value* t)
{
    BoolMap m;
    if (t && t->isTable())
        for (const QString& k : t->keys)
            m.set(k, t->table.value(k)->truthy());
    return m;
}

Config withDefaults(const QString& path)
{
    Config c;
    c.services = defaultServices();
    c.processes = defaultProcesses();
    c.profiles = defaultProfiles();
    c.configPath = path;
    return c;
}

}  // namespace

Config loadConfig(const QString& pathIn)
{
    const QString path = pathIn.isEmpty() ? defaultConfigPath() : pathIn;
    Config config = withDefaults(path);

    QFile f(path);
    if (!f.exists())
        return config;
    if (!f.open(QIODevice::ReadOnly)) {
        config.loadError = QStringLiteral("Failed to parse %1: %2").arg(path, f.errorString());
        std::fprintf(stderr, "WARNING: %s. Using defaults.\n", qPrintable(config.loadError));
        return config;
    }
    // A config file is a few KB; refuse anything absurd rather than parse it
    if (f.size() > 4 * 1024 * 1024) {
        config.loadError = QStringLiteral("Failed to parse %1: file too large").arg(path);
        return config;
    }
    QString err;
    toml::ValuePtr raw = toml::parse(f.readAll(), &err);
    if (!raw) {
        config.loadError = QStringLiteral("Failed to parse %1: %2").arg(path, err);
        std::fprintf(stderr, "WARNING: %s. Using defaults.\n", qPrintable(config.loadError));
        return config;
    }

    const toml::Value* services = raw->get(QStringLiteral("service"));
    if (services && services->isArray() && !services->array.isEmpty()) {
        config.services.clear();
        for (const auto& item : services->array) {
            const toml::Value* s = item.get();
            if (!s->isTable())
                continue;
            ServiceConfig svc;
            svc.name = textField(s, "name", QStringLiteral("unknown.service"));
            svc.display = textField(s, "display", textField(s, "name", QStringLiteral("Unknown")));
            svc.description = textField(s, "description", QString());
            svc.category = textField(s, "category", QStringLiteral("System"));
            config.services.append(svc);
        }
    }

    const toml::Value* procs = raw->get(QStringLiteral("process"));
    if (procs && procs->isArray() && !procs->array.isEmpty()) {
        config.processes.clear();
        for (const auto& item : procs->array) {
            const toml::Value* p = item.get();
            if (!p->isTable())
                continue;
            ProcessConfig proc;
            proc.id = textField(p, "id", QStringLiteral("unknown"));
            proc.display = textField(p, "display", textField(p, "id", QStringLiteral("Unknown")));
            proc.description = textField(p, "description", QString());
            proc.grep = textField(p, "grep", textField(p, "id", QString()));
            proc.startCmd = textField(p, "start_cmd", QString());
            proc.stopCmd = textField(p, "stop_cmd", QString());
            proc.kind = textField(p, "kind",
                                  proc.id.startsWith(QStringLiteral("compose-")) ? QStringLiteral("compose")
                                                                                 : QStringLiteral("process"));
            config.processes.append(proc);
        }
    }

    const toml::Value* profiles = raw->get(QStringLiteral("profile"));
    if (profiles && profiles->isTable() && !profiles->keys.isEmpty()) {
        config.profiles.clear();
        for (const QString& name : profiles->keys) {
            const toml::Value* p = profiles->table.value(name).get();
            if (!p->isTable())
                continue;
            ProfileConfig prof;
            prof.name = name;
            prof.description = textField(p, "description", QString());
            prof.color = textField(p, "color", QStringLiteral("#4fc3f7"));
            prof.icon = textField(p, "icon", QStringLiteral("⚙️"));
            prof.activationMessage = textField(p, "activation_message", QString());
            prof.builtin = boolField(p, "builtin", false);
            prof.services = boolTable(p->get(QStringLiteral("services")));
            prof.processes = boolTable(p->get(QStringLiteral("processes")));

            const toml::Value* t = p->get(QStringLiteral("tweaks"));
            if (t && !t->isTable())
                t = nullptr;
            TweakConfig& tw = prof.tweaks;
            tw.swappiness = intField(t, "swappiness", 30);
            tw.compositorUnredirect = boolField(t, "compositor_unredirect", false);
            tw.gpuPerformance = boolField(t, "gpu_performance", false);
            tw.cpuGovernor = textField(t, "cpu_governor", QStringLiteral("schedutil"));
            if (t && t->get(QStringLiteral("gpu_power_limit"))) {
                qint64 w = 0;
                // Unparseable or out-of-range limits are dropped, as the hub's sanitizer did
                if (t->get(QStringLiteral("gpu_power_limit"))->toInt(&w) && w >= 1 && w <= 1000)
                    tw.gpuPowerLimit = static_cast<int>(w);
            }
            tw.thpMode = textField(t, "thp_mode", QStringLiteral("madvise"));
            tw.stealthMode = boolField(t, "stealth_mode", false);
            tw.gamingAudio = boolField(t, "gaming_audio", false);
            tw.cpuShielding = boolField(t, "cpu_shielding", false);
            tw.shieldCpus = textField(t, "shield_cpus", QString());
            tw.clearRamOnExit = boolField(t, "clear_ram_on_exit", false);
            tw.dirtyRatio = intField(t, "dirty_ratio", 20);
            tw.dirtyBackgroundRatio = intField(t, "dirty_background_ratio", 10);
            config.profiles.insert(prof);
        }
    }

    return config;
}

// ── Saving ──────────────────────────────────────────────────────────────────

namespace {

// TOML basic string; same escapes as the JSON encoding the Python version used
QString q(const QString& value)
{
    QString out;
    out.reserve(value.size() + 2);
    out += u'"';
    for (QChar c : value) {
        switch (c.unicode()) {
        case '"': out += QStringLiteral("\\\""); break;
        case '\\': out += QStringLiteral("\\\\"); break;
        case '\n': out += QStringLiteral("\\n"); break;
        case '\r': out += QStringLiteral("\\r"); break;
        case '\t': out += QStringLiteral("\\t"); break;
        case '\b': out += QStringLiteral("\\b"); break;
        case '\f': out += QStringLiteral("\\f"); break;
        default:
            if (c.unicode() < 0x20 || c.unicode() == 0x7f)
                out += QStringLiteral("\\u%1").arg(c.unicode(), 4, 16, QLatin1Char('0'));
            else
                out += c;
        }
    }
    out += u'"';
    return out;
}

QString b(bool v) { return v ? QStringLiteral("true") : QStringLiteral("false"); }

}  // namespace

bool saveConfig(const Config& config, QString* error)
{
    QStringList lines{QStringLiteral("# Obsidian Citadel — Configuration"),
                      QStringLiteral("# Auto-generated. Edit with care."), QString()};

    for (const auto& svc : config.services) {
        lines << QStringLiteral("[[service]]") << QStringLiteral("name = ") + q(svc.name)
              << QStringLiteral("display = ") + q(svc.display)
              << QStringLiteral("description = ") + q(svc.description)
              << QStringLiteral("category = ") + q(svc.category) << QString();
    }

    for (const auto& proc : config.processes) {
        lines << QStringLiteral("[[process]]") << QStringLiteral("id = ") + q(proc.id)
              << QStringLiteral("display = ") + q(proc.display)
              << QStringLiteral("description = ") + q(proc.description)
              << QStringLiteral("grep = ") + q(proc.grep) << QStringLiteral("start_cmd = ") + q(proc.startCmd);
        if (!proc.stopCmd.isEmpty())
            lines << QStringLiteral("stop_cmd = ") + q(proc.stopCmd);
        lines << QStringLiteral("kind = ") + q(proc.kind) << QString();
    }

    for (const auto& prof : config.profiles.all()) {
        const QString qn = q(prof.name);
        lines << QStringLiteral("[profile.%1]").arg(qn) << QStringLiteral("description = ") + q(prof.description)
              << QStringLiteral("color = ") + q(prof.color) << QStringLiteral("icon = ") + q(prof.icon);
        if (!prof.activationMessage.isEmpty())
            lines << QStringLiteral("activation_message = ") + q(prof.activationMessage);
        if (prof.builtin)
            lines << QStringLiteral("builtin = true");
        lines << QString();

        lines << QStringLiteral("[profile.%1.services]").arg(qn);
        for (const auto& [k, v] : prof.services.items())
            lines << q(k) + QStringLiteral(" = ") + b(v);
        lines << QString();

        lines << QStringLiteral("[profile.%1.processes]").arg(qn);
        for (const auto& [k, v] : prof.processes.items())
            lines << q(k) + QStringLiteral(" = ") + b(v);
        lines << QString();

        const TweakConfig& t = prof.tweaks;
        lines << QStringLiteral("[profile.%1.tweaks]").arg(qn)
              << QStringLiteral("swappiness = %1").arg(t.swappiness)
              << QStringLiteral("compositor_unredirect = ") + b(t.compositorUnredirect)
              << QStringLiteral("gpu_performance = ") + b(t.gpuPerformance)
              << QStringLiteral("cpu_governor = ") + q(t.cpuGovernor);
        if (t.gpuPowerLimit)
            lines << QStringLiteral("gpu_power_limit = %1").arg(*t.gpuPowerLimit);
        lines << QStringLiteral("thp_mode = ") + q(t.thpMode)
              << QStringLiteral("stealth_mode = ") + b(t.stealthMode)
              << QStringLiteral("gaming_audio = ") + b(t.gamingAudio)
              << QStringLiteral("cpu_shielding = ") + b(t.cpuShielding);
        if (!t.shieldCpus.isEmpty())
            lines << QStringLiteral("shield_cpus = ") + q(t.shieldCpus);
        lines << QStringLiteral("clear_ram_on_exit = ") + b(t.clearRamOnExit)
              << QStringLiteral("dirty_ratio = %1").arg(t.dirtyRatio)
              << QStringLiteral("dirty_background_ratio = %1").arg(t.dirtyBackgroundRatio) << QString();
    }

    // Written atomically: the hub may read the file while the dashboard saves it
    QSaveFile out(config.configPath);
    if (!out.open(QIODevice::WriteOnly)) {
        if (error)
            *error = out.errorString();
        return false;
    }
    out.write(lines.join(u'\n').toUtf8());
    if (!out.commit()) {
        if (error)
            *error = out.errorString();
        return false;
    }
    return true;
}

}  // namespace citadel
