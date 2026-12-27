#include "server.h"

#include "core/logger.h"
#include "core/probes.h"
#include "core/protocol.h"
#include "policy.h"
#include "reconciler.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QThreadPool>
#include <algorithm>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace citadel {

namespace {

constexpr qint64 kMaxPendingWrite = 1 << 20;  // a client this far behind on telemetry is dropped
constexpr int kMaxOutput = 4000;

}  // namespace

HubServer::HubServer(const QString& configPath, const QString& systemConfigPath, Reconciler* reconciler,
                     QObject* parent)
    : QObject(parent), m_configPath(configPath), m_systemConfigPath(systemConfigPath), m_reconciler(reconciler)
{
    // Profiles come from the desktop user's file (CITADEL_CONFIG); anything that
    // becomes a root command comes from the root-owned system config — see policy.h
    QStringList notes;
    m_config = policy::loadHubConfig(m_configPath, m_systemConfigPath, &notes);
    m_configMtime = mtimeOf(m_configPath);
    m_systemMtime = mtimeOf(m_systemConfigPath);
    for (const QString& n : notes)
        log::warn(QStringLiteral("Hub"), n);
    if (!m_config.loadError.isEmpty())
        log::error(QStringLiteral("Hub"), QStringLiteral("Config error, using built-in defaults: %1").arg(m_config.loadError));
    else if (!QFileInfo::exists(m_configPath))
        log::warn(QStringLiteral("Hub"), QStringLiteral("Using built-in default profiles (%1 not found)").arg(m_configPath));
    else
        log::info(QStringLiteral("Hub"), QStringLiteral("Loaded profiles from %1").arg(m_configPath));

    m_clock.start();
    connect(&m_server, &QLocalServer::newConnection, this, &HubServer::onNewConnection);
    connect(&m_sampleTimer, &QTimer::timeout, this, &HubServer::onSampleTick);
}

HubServer::~HubServer()
{
    // Client sockets are children of m_server and emit disconnected() while it
    // is destroyed — after m_clients is gone. Detach them first.
    m_sampleTimer.stop();
    QThreadPool::globalInstance()->waitForDone(8000);  // get_state tasks post back to us
    for (QLocalSocket* sock : m_clients.keys()) {
        sock->disconnect(this);
        sock->abort();
    }
    m_clients.clear();
    m_server.close();
}

std::optional<qint64> HubServer::mtimeOf(const QString& path)
{
    struct stat st {};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return std::nullopt;
    return qint64(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
}

void HubServer::reloadConfigIfChanged()
{
    const std::optional<qint64> mtime = mtimeOf(m_configPath);
    const std::optional<qint64> sysMtime = mtimeOf(m_systemConfigPath);
    if (mtime == m_configMtime && sysMtime == m_systemMtime)
        return;
    if (!mtime && m_configMtime)
        log::warn(QStringLiteral("Hub"),
                  QStringLiteral("Config file %1 was removed; using built-in default profiles").arg(m_configPath));
    QStringList notes;
    Config fresh = policy::loadHubConfig(m_configPath, m_systemConfigPath, &notes);
    if (!fresh.loadError.isEmpty()) {
        log::error(QStringLiteral("Hub"), QStringLiteral("Keeping previous config: %1").arg(fresh.loadError));
        return;
    }
    for (const QString& n : notes)
        log::warn(QStringLiteral("Hub"), n);
    m_config = fresh;
    m_configMtime = mtime;
    m_systemMtime = sysMtime;
    Reconciler* rec = m_reconciler;
    QMetaObject::invokeMethod(rec, [rec, fresh] { rec->adoptConfig(fresh); }, Qt::QueuedConnection);
    log::info(QStringLiteral("Hub"), QStringLiteral("Reloaded profiles from %1").arg(m_configPath));
}

std::optional<uint> HubServer::socketOwnerUid(const QString& configPath)
{
    const QByteArray user = qgetenv("CITADEL_USER");
    if (!user.isEmpty()) {
        if (struct passwd* pw = getpwnam(user.constData()))
            return pw->pw_uid;
        log::error(QStringLiteral("Hub"),
                   QStringLiteral("CITADEL_USER '%1' does not exist; hub socket is root-only").arg(QString::fromLocal8Bit(user)));
        return std::nullopt;
    }
    struct stat st {};
    const QString dir = QFileInfo(configPath).absolutePath();
    if (::stat(QFile::encodeName(dir).constData(), &st) != 0 || st.st_uid == 0)
        return std::nullopt;
    return st.st_uid;
}

bool HubServer::listen(const QString& path, std::optional<uint> ownerUid, QString* error)
{
    m_ownerUid = ownerUid;
    QDir().mkpath(QFileInfo(path).absolutePath());
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) == 0 && S_ISSOCK(st.st_mode)) {
        QLocalSocket probe;
        probe.connectToServer(path);
        if (probe.waitForConnected(200)) {
            probe.abort();
            *error = QStringLiteral("another hub is already listening on %1").arg(path);
            return false;
        }
        QFile::remove(path);  // stale socket from a previous run
    }

    const mode_t old = ::umask(0177);  // born 0600: no window where others can connect
    const bool ok = m_server.listen(path);
    ::umask(old);
    if (!ok) {
        *error = m_server.errorString();
        return false;
    }
    const QByteArray p = QFile::encodeName(path);
    if (ownerUid && geteuid() == 0 && ::chown(p.constData(), *ownerUid, static_cast<gid_t>(-1)) != 0) {
        *error = QStringLiteral("cannot chown %1").arg(path);
        m_server.close();
        return false;
    }
    if (::chmod(p.constData(), 0600) != 0) {
        *error = QStringLiteral("cannot chmod %1").arg(path);
        m_server.close();
        return false;
    }
    return true;
}

bool HubServer::peerAllowed(QLocalSocket* sock) const
{
    // Belt and braces on top of the 0600 socket: check who is on the other end
    struct ucred cred {};
    socklen_t len = sizeof(cred);
    if (getsockopt(static_cast<int>(sock->socketDescriptor()), SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
        return false;
    return cred.uid == 0 || cred.uid == geteuid() || (m_ownerUid && cred.uid == *m_ownerUid);
}

void HubServer::onNewConnection()
{
    while (QLocalSocket* sock = m_server.nextPendingConnection()) {
        if (!peerAllowed(sock)) {
            log::warn(QStringLiteral("Hub"), QStringLiteral("Refused a connection from an unauthorised user"));
            sock->abort();
            sock->deleteLater();
            continue;
        }
        m_clients.insert(sock, Client{});
        connect(sock, &QLocalSocket::readyRead, this, [this, sock] { onReadyRead(sock); });
        connect(sock, &QLocalSocket::disconnected, this, [this, sock] {
            m_clients.remove(sock);
            sock->deleteLater();
            updateSampler();
        });
    }
}

void HubServer::send(QLocalSocket* sock, const QJsonObject& msg)
{
    if (!sock || sock->state() != QLocalSocket::ConnectedState)
        return;
    if (sock->bytesToWrite() > kMaxPendingWrite) {
        sock->disconnectFromServer();  // client not reading its replies
        return;
    }
    const QByteArray line = proto::encodeLine(msg);
    if (sock->write(line) != line.size())
        sock->disconnectFromServer();
}

void HubServer::onReadyRead(QLocalSocket* sock)
{
    auto it = m_clients.find(sock);
    if (it == m_clients.end())
        return;
    it->buf += sock->readAll();
    for (;;) {
        int nl = it->buf.indexOf('\n');
        if (nl < 0)
            break;
        const QByteArray line = it->buf.left(nl);
        it->buf.remove(0, nl + 1);
        if (line.trimmed().isEmpty())
            continue;
        QJsonParseError perr;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &perr);
        if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
            send(sock, proto::errorReply(0, QStringLiteral("malformed request")));
            continue;
        }
        handle(sock, doc.object());
        it = m_clients.find(sock);  // handle() may have dropped the client
        if (it == m_clients.end())
            return;
    }
    if (it->buf.size() > proto::kMaxLineBytes) {
        send(sock, proto::errorReply(0, QStringLiteral("request too large")));
        sock->disconnectFromServer();
    }
}

void HubServer::handle(QLocalSocket* sock, const QJsonObject& req)
{
    const int id = req.value(QStringLiteral("id")).toInt();
    const QString method = req.value(QStringLiteral("method")).toString();
    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
    if (method == u"set_profile")
        handleSetProfile(sock, id, params);
    else if (method == u"get_state")
        handleGetState(sock, id, params);
    else if (method == u"stream_telemetry")
        handleStream(sock, id, params);
    else
        send(sock, proto::errorReply(id, QStringLiteral("unknown method '%1'").arg(method)));
}

namespace {

QString lastProfilePath()
{
    const QString dir = qEnvironmentVariable("CITADEL_STATE_DIR", QStringLiteral("/var/lib/obsidian-citadel"));
    return dir + QStringLiteral("/last-profile.json");
}

}  // namespace

void HubServer::handleSetProfile(QLocalSocket* sock, int id, const QJsonObject& params)
{
    QPointer<QLocalSocket> guard(sock);
    applyProfile(params, false, [guard, id](const proto::ProfileResponse& r) { send(guard, proto::okReply(id, r.toJson())); });
}

void HubServer::restoreLastProfile()
{
    QFile f(lastProfilePath());
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject params = QJsonDocument::fromJson(f.readAll()).object();
    if (params.isEmpty())
        return;
    log::info(QStringLiteral("Hub"), QStringLiteral("Restoring last profile '%1' after start")
                                         .arg(params.value(QStringLiteral("profile_name")).toString()));
    applyProfile(params, true, [](const proto::ProfileResponse& r) {
        r.success ? log::info(QStringLiteral("Hub"), r.message) : log::error(QStringLiteral("Hub"), r.message);
    });
}

void HubServer::applyProfile(const QJsonObject& params, bool retryStealth,
                             std::function<void(const proto::ProfileResponse&)> done)
{
    reloadConfigIfChanged();
    const QJsonValue nameValue = params.value(QStringLiteral("profile_name"));
    if (!nameValue.isString() && !nameValue.isUndefined()) {
        proto::ProfileResponse r;
        r.message = QStringLiteral("profile_name must be a string");
        done(r);
        return;
    }
    const QString name = nameValue.toString();
    QStringList notes;
    std::optional<proto::Overrides> overrides;
    const QJsonValue ov = params.value(QStringLiteral("overrides"));
    if (ov.isObject())
        overrides = proto::Overrides::fromJson(ov.toObject(), &notes);

    std::optional<ProfileConfig> profile = policy::resolveProfile(m_config, name, overrides, &notes);
    if (!profile) {
        proto::ProfileResponse r;
        r.message = notes.join(QStringLiteral("; "));
        r.appliedAt = QDateTime::currentSecsSinceEpoch();
        done(r);
        return;
    }

    // Remember the request, not the resolved profile: it is re-resolved against the config at restore time
    const QString statePath = lastProfilePath();
    QDir().mkpath(QFileInfo(statePath).path());
    QFile state(statePath);
    if (!state.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || state.write(QJsonDocument(params).toJson(QJsonDocument::Compact)) < 0)
        log::warn(QStringLiteral("Hub"), QStringLiteral("could not save %1; the profile won't survive a reboot").arg(statePath));

    // Runs the apply to completion on the reconciler thread, so the caller gets the real result
    const Config config = m_config;
    const ProfileConfig prof = *profile;
    Reconciler* rec = m_reconciler;
    QMetaObject::invokeMethod(rec, [this, rec, prof, config, retryStealth, notes, done] {
        const ApplyResult result = rec->setProfile(prof, config, retryStealth);
        QMetaObject::invokeMethod(this, [prof, notes, done, result] {
            proto::ProfileResponse r;
            r.success = result.ok;
            r.appliedAt = QDateTime::currentSecsSinceEpoch();
            r.message = QStringLiteral("Profile '%1' %2.")
                            .arg(prof.name, result.ok ? QStringLiteral("applied — reconciler enforcing state")
                                                      : QStringLiteral("FAILED to apply"));
            if (!notes.isEmpty())
                r.message += QStringLiteral(" (%1)").arg(notes.join(QStringLiteral("; ")));
            r.output = result.output.right(kMaxOutput);
            done(r);
        }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}

void HubServer::handleGetState(QLocalSocket* sock, int id, const QJsonObject& params)
{
    const bool includeServices = params.value(QStringLiteral("include_services")).toBool(true);
    const std::optional<ProfileConfig> desired = m_reconciler->desired();
    proto::SystemState state;
    state.apply = m_reconciler->status();
    // A client that only looks at this must not take a failed mode for an active one
    if (state.apply.state == proto::ApplyStatus::State::Ok)
        state.activeProfile = state.apply.profile;
    state.uptimeSeconds = bootUptimeSeconds();
    if (!includeServices || !desired || desired->services.isEmpty()) {
        send(sock, proto::okReply(id, state.toJson()));
        return;
    }
    // systemd may be slow mid-apply; don't stall telemetry while asking it
    QStringList names;
    for (const auto& [name, on] : desired->services.items())
        names << name;
    QPointer<QLocalSocket> guard(sock);
    QPointer<HubServer> self(this);
    QThreadPool::globalInstance()->start([self, names, state, guard, id]() mutable {
        const QHash<QString, UnitState> units = queryUnits(names);
        for (const QString& n : names)
            state.activeServices.set(n, units.value(n).installed() && units.value(n).active());
        if (self)
            QMetaObject::invokeMethod(self, [guard, id, state] { send(guard, proto::okReply(id, state.toJson())); },
                                      Qt::QueuedConnection);
    });
}

void HubServer::handleStream(QLocalSocket* sock, int id, const QJsonObject& params)
{
    int interval = params.value(QStringLiteral("interval_ms")).toInt(1000);
    if (interval <= 0)
        interval = 1000;
    interval = qBound(250, interval, 60000);
    m_subscribers.erase(std::remove_if(m_subscribers.begin(), m_subscribers.end(),
                                       [sock](const Subscriber& s) { return s.sock == sock; }),
                        m_subscribers.end());
    m_subscribers.append(Subscriber{sock, id, interval, -1});
    updateSampler();
}

void HubServer::updateSampler()
{
    m_subscribers.erase(std::remove_if(m_subscribers.begin(), m_subscribers.end(),
                                       [this](const Subscriber& s) { return !s.sock || !m_clients.contains(s.sock); }),
                        m_subscribers.end());
    if (m_subscribers.isEmpty()) {
        m_sampleTimer.stop();  // nobody watching: sample nothing
        return;
    }
    int minInterval = 60000;
    for (const auto& s : std::as_const(m_subscribers))
        minInterval = qMin(minInterval, s.intervalMs);
    if (!m_sampleTimer.isActive()) {
        m_sampler.sample();  // baseline, so the first pulse already has real deltas
        m_sampleTimer.start(minInterval);
    } else if (m_sampleTimer.interval() != minInterval) {
        m_sampleTimer.setInterval(minInterval);
    }
}

void HubServer::onSampleTick()
{
    const proto::TelemetryPulse pulse = m_sampler.sample();
    const QJsonObject json = pulse.toJson();
    const qint64 now = m_clock.elapsed();
    // abort() emits disconnected() synchronously and that handler edits
    // m_subscribers, so never abort while iterating it
    QList<QPointer<QLocalSocket>> victims;
    for (Subscriber& s : m_subscribers) {
        if (!s.sock)
            continue;
        if (s.lastSentMs >= 0 && now - s.lastSentMs < s.intervalMs - 50)
            continue;
        if (s.sock->bytesToWrite() > kMaxPendingWrite) {
            victims << s.sock;  // not reading: stop buffering for it
            continue;
        }
        send(s.sock, proto::okReply(s.id, json));
        s.lastSentMs = now;
    }
    for (const QPointer<QLocalSocket>& v : std::as_const(victims))
        if (v)
            v->abort();
    if (!victims.isEmpty())
        updateSampler();
}

}  // namespace citadel
