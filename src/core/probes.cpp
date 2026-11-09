#include "core/probes.h"

#include "core/shell.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QRegularExpression>
#include <unistd.h>

namespace citadel {

// ── GPU vendor ──────────────────────────────────────────────────────────────

namespace {

QList<QPair<QString, QString>> drmCards()  // (card path, PCI vendor id)
{
    QList<QPair<QString, QString>> out;
    QDir drm(QStringLiteral("/sys/class/drm"));
    const QStringList entries = drm.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    static const QRegularExpression cardRe(QStringLiteral("^card[0-9]+$"));
    for (const QString& e : entries) {
        if (!cardRe.match(e).hasMatch())
            continue;
        QString path = drm.filePath(e);
        out.append({path, readTextFile(path + QStringLiteral("/device/vendor"))});
    }
    return out;
}

const char* vendorId(GpuVendor v)
{
    switch (v) {
    case GpuVendor::Nvidia: return "0x10de";
    case GpuVendor::Amd: return "0x1002";
    case GpuVendor::Intel: return "0x8086";
    default: return "";
    }
}

GpuVendor detectGpuVendor()
{
    // The PCI vendor of the installed card decides. Having nvidia-smi on PATH
    // proves nothing: it ships with the driver package even when no NVIDIA
    // card (or a broken driver) is present.
    const auto cards = drmCards();
    for (GpuVendor v : {GpuVendor::Nvidia, GpuVendor::Amd, GpuVendor::Intel})
        for (const auto& card : cards)
            if (card.second.contains(QLatin1String(vendorId(v))))
                return v;
    if (onPath(QStringLiteral("nvidia-smi")))
        return GpuVendor::Nvidia;
    if (onPath(QStringLiteral("lact")))
        return GpuVendor::Amd;
    return GpuVendor::Unknown;
}

}  // namespace

GpuVendor gpuVendor()
{
    static const GpuVendor vendor = [] {
        QString forced = qEnvironmentVariable("CITADEL_GPU_VENDOR");
        if (forced == u"nvidia") return GpuVendor::Nvidia;
        if (forced == u"amd") return GpuVendor::Amd;
        if (forced == u"intel") return GpuVendor::Intel;
        if (forced == u"unknown") return GpuVendor::Unknown;
        return detectGpuVendor();
    }();
    return vendor;
}

QString gpuVendorName(GpuVendor v)
{
    switch (v) {
    case GpuVendor::Nvidia: return QStringLiteral("nvidia");
    case GpuVendor::Amd: return QStringLiteral("amd");
    case GpuVendor::Intel: return QStringLiteral("intel");
    default: return QStringLiteral("unknown");
    }
}

QString gpuCardPath(GpuVendor v)
{
    for (const auto& card : drmCards())
        if (card.second.contains(QLatin1String(vendorId(v))))
            return card.first;
    return {};
}

// ── systemd units ───────────────────────────────────────────────────────────

namespace {

const QString kSystemd = QStringLiteral("org.freedesktop.systemd1");

bool queryUnitsDBus(const QStringList& names, QHash<QString, UnitState>* out)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected())
        return false;
    QDBusMessage call = QDBusMessage::createMethodCall(kSystemd, QStringLiteral("/org/freedesktop/systemd1"),
                                                       QStringLiteral("org.freedesktop.systemd1.Manager"),
                                                       QStringLiteral("ListUnitsByNames"));
    call << names;
    QDBusMessage reply = bus.call(call, QDBus::Block, 5000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
        return false;

    // a(ssssssouso): name, description, load, active, sub, following, path, job id, job type, job path
    const QDBusArgument arg = reply.arguments().constFirst().value<QDBusArgument>();
    QList<QPair<QString, QDBusObjectPath>> activeUnits;
    arg.beginArray();
    while (!arg.atEnd()) {
        QString name, desc, load, active, sub, following, jobType;
        QDBusObjectPath path, jobPath;
        uint jobId = 0;
        arg.beginStructure();
        arg >> name >> desc >> load >> active >> sub >> following >> path >> jobId >> jobType >> jobPath;
        arg.endStructure();
        UnitState st;
        st.loadState = load;
        st.activeState = active;
        out->insert(name, st);
        if (active == u"active")
            activeUnits.append({name, path});
    }
    arg.endArray();

    // A frozen unit still reports "active"; only those need the extra lookup
    for (const auto& [name, path] : activeUnits) {
        QDBusMessage get = QDBusMessage::createMethodCall(kSystemd, path.path(),
                                                          QStringLiteral("org.freedesktop.DBus.Properties"),
                                                          QStringLiteral("Get"));
        get << QStringLiteral("org.freedesktop.systemd1.Unit") << QStringLiteral("FreezerState");
        QDBusMessage r = bus.call(get, QDBus::Block, 2000);
        if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty())
            (*out)[name].freezerState = r.arguments().constFirst().value<QDBusVariant>().variant().toString();
    }
    return true;
}

// Without D-Bus: one `systemctl show` for all units
bool queryUnitsSystemctl(const QStringList& names, QHash<QString, UnitState>* out)
{
    QStringList args{QStringLiteral("show"), QStringLiteral("-p"), QStringLiteral("Id"), QStringLiteral("-p"),
                     QStringLiteral("LoadState"), QStringLiteral("-p"), QStringLiteral("ActiveState"),
                     QStringLiteral("-p"), QStringLiteral("FreezerState"), QStringLiteral("--")};
    args += names;
    RunResult r = runCommand(QStringLiteral("systemctl"), args, 10000);
    if (!r.started || r.timedOut)
        return false;
    const QStringList blocks = r.out.split(QStringLiteral("\n\n"), Qt::SkipEmptyParts);
    for (int i = 0; i < blocks.size() && i < names.size(); ++i) {
        UnitState st;
        for (const QString& line : blocks[i].split(u'\n')) {
            int eq = line.indexOf(u'=');
            if (eq < 0)
                continue;
            QString k = line.left(eq), v = line.mid(eq + 1);
            if (k == u"LoadState") st.loadState = v;
            else if (k == u"ActiveState") st.activeState = v;
            else if (k == u"FreezerState") st.freezerState = v;
        }
        out->insert(names[i], st);
    }
    return true;
}

}  // namespace

QHash<QString, UnitState> queryUnits(const QStringList& names)
{
    QHash<QString, UnitState> out;
    if (names.isEmpty())
        return out;
    if (!queryUnitsDBus(names, &out)) {
        out.clear();
        queryUnitsSystemctl(names, &out);
    }
    return out;
}

// ── Host processes ──────────────────────────────────────────────────────────

bool patternMatches(const QString& pattern, const QString& text)
{
    thread_local QHash<QString, QRegularExpression> cache;
    auto it = cache.find(pattern);
    if (it == cache.end()) {
        QRegularExpression rx(pattern);
        if (!rx.isValid())
            rx = QRegularExpression(QRegularExpression::escape(pattern));
        if (cache.size() > 256)
            cache.clear();
        it = cache.insert(pattern, rx);
    }
    return it->match(text).hasMatch();
}

namespace {

bool isContainerised(int pid)
{
    QString cgroup = readTextFile(QStringLiteral("/proc/%1/cgroup").arg(pid), 64 * 1024);
    return cgroup.contains(QLatin1String("docker")) || cgroup.contains(QLatin1String("containerd"))
        || cgroup.contains(QLatin1String("libpod"));
}

}  // namespace

ProcessTable ProcessTable::scan()
{
    ProcessTable t;
    const int me = static_cast<int>(getpid());
    QDir proc(QStringLiteral("/proc"));
    const QStringList dirs = proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& d : dirs) {
        bool ok = false;
        int pid = d.toInt(&ok);
        if (!ok || pid == me)
            continue;
        QFile f(QStringLiteral("/proc/%1/cmdline").arg(pid));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        QByteArray raw = f.read(64 * 1024);
        if (raw.isEmpty())
            continue;  // kernel thread
        raw.replace('\0', ' ');
        t.m_entries.append({pid, QString::fromUtf8(raw).trimmed(), -1});
    }
    return t;
}

QList<int> ProcessTable::find(const QString& pattern) const
{
    QList<int> pids;
    for (Entry& e : m_entries) {
        if (!patternMatches(pattern, e.cmdline))
            continue;
        if (e.containerised < 0)
            e.containerised = isContainerised(e.pid) ? 1 : 0;
        if (e.containerised == 0)
            pids.append(e.pid);
    }
    return pids;
}

void ProcessTable::addForTest(int pid, const QString& cmdline, bool containerised)
{
    m_entries.append({pid, cmdline, containerised ? 1 : 0});
}

// ── Containers ──────────────────────────────────────────────────────────────

namespace {

bool containersViaSocket(QSet<QString>* out)
{
    QLocalSocket sock;
    sock.connectToServer(QStringLiteral("/var/run/docker.sock"));
    if (!sock.waitForConnected(1000))
        return false;
    sock.write("GET /containers/json HTTP/1.0\r\nHost: docker\r\n\r\n");
    if (!sock.waitForBytesWritten(2000))
        return false;
    QByteArray resp;
    QElapsedTimer timer;
    timer.start();
    // HTTP/1.0: the daemon closes the connection after the response
    while (sock.state() == QLocalSocket::ConnectedState && timer.elapsed() < 5000) {
        if (sock.waitForReadyRead(500))
            resp += sock.readAll();
        if (resp.size() > 16 * 1024 * 1024)
            return false;
    }
    resp += sock.readAll();
    int split = resp.indexOf("\r\n\r\n");
    if (split < 0 || !resp.startsWith("HTTP/1.") || resp.mid(9, 3) != "200")
        return false;
    QJsonParseError perr;
    QJsonDocument doc = QJsonDocument::fromJson(resp.mid(split + 4), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isArray())
        return false;
    for (const QJsonValue& c : doc.array())
        for (const QJsonValue& n : c.toObject().value(QStringLiteral("Names")).toArray()) {
            QString name = n.toString();
            if (name.startsWith(u'/'))
                name.remove(0, 1);
            if (!name.isEmpty())
                out->insert(name);
        }
    return true;
}

}  // namespace

QSet<QString> runningContainers(bool dockerActive)
{
    QSet<QString> names;
    if (!dockerActive)
        return names;
    if (containersViaSocket(&names))
        return names;
    names.clear();
    RunResult r = runCommand(QStringLiteral("docker"),
                             {QStringLiteral("ps"), QStringLiteral("--format"), QStringLiteral("{{.Names}}")}, 10000);
    if (!r.ok())
        return names;
    for (const QString& line : r.out.split(u'\n')) {
        QString n = line.trimmed();
        if (!n.isEmpty())
            names.insert(n);
    }
    return names;
}

QString cryoCgroup(const QString& procId)
{
    QString safe = procId;
    for (QChar& c : safe)
        if (!(c.isLetterOrNumber() && c.unicode() < 128) && c != u'_' && c != u'.' && c != u'-')
            c = u'_';
    return QStringLiteral("/sys/fs/cgroup/citadel_cryo_") + safe;
}

bool isProcessFrozen(const QString& procId)
{
    return readTextFile(cryoCgroup(procId) + QStringLiteral("/cgroup.events")).contains(QLatin1String("frozen 1"));
}

// ── Snapshot ────────────────────────────────────────────────────────────────

bool Snapshot::serviceInstalled(const QString& name) const
{
    auto it = units.constFind(name);
    return it == units.constEnd() ? true : it->installed();  // unknown: don't grey it out
}

bool Snapshot::serviceActive(const QString& name) const
{
    auto it = units.constFind(name);
    return it != units.constEnd() && it->installed() && it->active();
}

Snapshot takeSnapshot(const QStringList& services, const QList<ProcessConfig>& processes)
{
    Snapshot snap;
    bool needDocker = false;
    for (const auto& p : processes)
        needDocker = needDocker || p.kind == u"compose";

    QStringList units = services;
    const QString docker = QStringLiteral("docker.service");
    if (needDocker && !units.contains(docker))
        units.append(docker);
    QHash<QString, UnitState> states = queryUnits(units);
    for (const QString& s : services)
        if (states.contains(s))
            snap.units.insert(s, states.value(s));

    ProcessTable table;
    bool scanned = false;
    QSet<QString> containers;
    bool containersFetched = false;
    for (const auto& p : processes) {
        bool running = false;
        if (p.kind == u"compose") {
            // Container names never appear in host cmdlines
            if (!containersFetched) {
                containers = runningContainers(states.value(docker).active());
                containersFetched = true;
            }
            for (const QString& name : std::as_const(containers))
                if (patternMatches(p.grep, name)) {
                    running = true;
                    break;
                }
        } else {
            if (!scanned) {
                table = ProcessTable::scan();
                scanned = true;
            }
            running = !table.find(p.grep).isEmpty();
        }
        snap.processRunning.insert(p.id, running);
        snap.processFrozen.insert(p.id, isProcessFrozen(p.id));
    }
    return snap;
}

// ── Tweaks and hardware ─────────────────────────────────────────────────────

int readSwappiness()
{
    qint64 v = 0;
    return readIntFile(QStringLiteral("/proc/sys/vm/swappiness"), &v) ? static_cast<int>(v) : 30;
}

bool readCompositorUnredirect()
{
    RunResult r = runCommand(QStringLiteral("gsettings"),
                             {QStringLiteral("get"), QStringLiteral("org.cinnamon.muffin"),
                              QStringLiteral("unredirect-fullscreen-windows")});
    return r.out.trimmed() == u"true";
}

std::optional<bool> readGpuPerformanceMode()
{
    GpuVendor v = gpuVendor();
    if (v == GpuVendor::Nvidia) {
        RunResult r = runCommand(QStringLiteral("nvidia-settings"),
                                 {QStringLiteral("-t"), QStringLiteral("-q"), QStringLiteral("[gpu:0]/GpuPowerMizerMode")});
        bool ok = false;
        int mode = r.out.trimmed().toInt(&ok);
        if (r.ok() && ok)
            return mode == 1;
        return std::nullopt;
    }
    if (v == GpuVendor::Amd) {
        RunResult r = runCommand(QStringLiteral("lact"), {QStringLiteral("info")});
        if (r.ok())
            return r.out.toLower().contains(QLatin1String("performance"));
        return std::nullopt;
    }
    return std::nullopt;
}

std::tuple<int, int, int> gpuPowerLimits()
{
    GpuVendor v = gpuVendor();
    if (v == GpuVendor::Nvidia) {
        RunResult r = runCommand(QStringLiteral("nvidia-smi"),
                                 {QStringLiteral("--query-gpu=power.min_limit,power.max_limit,power.default_limit"),
                                  QStringLiteral("--format=csv,noheader,nounits")},
                                 3000);
        if (r.ok()) {
            const QStringList parts = r.out.trimmed().split(u'\n').value(0).split(u',');
            if (parts.size() >= 3) {
                bool a, b, c;
                int mn = static_cast<int>(parts[0].trimmed().toDouble(&a));
                int mx = static_cast<int>(parts[1].trimmed().toDouble(&b));
                int df = static_cast<int>(parts[2].trimmed().toDouble(&c));
                if (a && b && c)
                    return {mn, mx, df};
            }
        }
    } else if (v == GpuVendor::Amd) {
        // amdgpu exposes the real range in microwatts
        QString card = gpuCardPath(GpuVendor::Amd);
        QDir hw(card + QStringLiteral("/device/hwmon"));
        const QStringList mons = hw.entryList({QStringLiteral("hwmon*")}, QDir::Dirs);
        if (!mons.isEmpty()) {
            QString base = hw.filePath(mons.first()) + QStringLiteral("/power1_cap");
            qint64 mn = 0, mx = 0, df = 0;
            if (readIntFile(base + QStringLiteral("_min"), &mn) && readIntFile(base + QStringLiteral("_max"), &mx)
                && mx > 0) {
                if (!readIntFile(base + QStringLiteral("_default"), &df))
                    df = mx;
                return {static_cast<int>(mn / 1000000), static_cast<int>(mx / 1000000),
                        static_cast<int>(df / 1000000)};
            }
        }
        return {100, 300, 200};
    }
    return {100, 250, 175};
}

bool setCompositorUnredirect(bool value, QString* error)
{
    RunResult r = runCommand(QStringLiteral("gsettings"),
                             {QStringLiteral("set"), QStringLiteral("org.cinnamon.muffin"),
                              QStringLiteral("unredirect-fullscreen-windows"),
                              value ? QStringLiteral("true") : QStringLiteral("false")});
    if (error)
        *error = r.started ? r.err.trimmed() : QStringLiteral("gsettings not found");
    return r.ok();
}

bool setNvidiaGpuMode(bool performance, QString* error)
{
    RunResult r = runCommand(QStringLiteral("nvidia-settings"),
                             {QStringLiteral("-a"), QStringLiteral("[gpu:0]/GpuPowerMizerMode=%1").arg(performance ? 1 : 0)});
    if (error)
        *error = r.started ? r.err.trimmed() : QStringLiteral("nvidia-settings not found");
    return r.ok();
}

double bootUptimeSeconds()
{
    QString up = readTextFile(QStringLiteral("/proc/uptime"));
    return up.section(u' ', 0, 0).toDouble();
}

}  // namespace citadel
