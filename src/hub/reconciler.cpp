#include "reconciler.h"

#include "core/logger.h"
#include "core/probes.h"

#include <QMutexLocker>
#include <QThread>
#include <algorithm>
#include <fcntl.h>
#include <unistd.h>

namespace citadel {

QSet<QString> DriftPlan::keys() const
{
    QSet<QString> k;
    for (const QString& s : servicesToStart) k.insert(QStringLiteral("svc:") + s);
    for (const QString& s : servicesToStop) k.insert(QStringLiteral("svc:") + s);
    for (const auto& p : processesToStart) k.insert(QStringLiteral("proc:") + p.id);
    for (const auto& p : processesToKill) k.insert(QStringLiteral("proc:") + p.id);
    return k;
}

DriftPlan DriftPlan::without(const QSet<QString>& skip) const
{
    DriftPlan out;
    for (const QString& s : servicesToStart)
        if (!skip.contains(QStringLiteral("svc:") + s)) out.servicesToStart << s;
    for (const QString& s : servicesToStop)
        if (!skip.contains(QStringLiteral("svc:") + s)) out.servicesToStop << s;
    for (const auto& p : processesToStart)
        if (!skip.contains(QStringLiteral("proc:") + p.id)) out.processesToStart << p;
    for (const auto& p : processesToKill)
        if (!skip.contains(QStringLiteral("proc:") + p.id)) out.processesToKill << p;
    return out;
}

Reconciler::Reconciler(const Config& config, QObject* parent)
    : QObject(parent), m_config(config), m_planner(&Reconciler::plan), m_runner([](const QString& s) {
          return runApplyScript(s);
      })
{
    m_status.state = proto::ApplyStatus::State::Idle;
}

DriftPlan Reconciler::plan(const ProfileConfig& profile, const Config& config)
{
    QStringList services;
    for (const auto& [name, on] : profile.services.items())
        services << name;
    QList<ProcessConfig> procs;
    for (const auto& [id, on] : profile.processes.items())
        if (const ProcessConfig* p = config.findProcess(id))
            procs << *p;

    const Snapshot snap = takeSnapshot(services, procs);
    DriftPlan plan;
    for (const auto& [name, on] : profile.services.items()) {
        if (!snap.serviceInstalled(name))
            continue;  // not installed on this host
        const bool active = snap.serviceActive(name);
        if (on && !active)
            plan.servicesToStart << name;
        else if (!on && active)
            plan.servicesToStop << name;
    }
    for (const auto& p : procs) {
        const bool on = profile.processes.value(p.id);
        const bool running = snap.processRunning.value(p.id);
        if (on && (!running || snap.processFrozen.value(p.id)))
            plan.processesToStart << p;
        else if (!on && running)
            plan.processesToKill << p;
    }
    return plan;
}

QString Reconciler::buildScript(const ProfileConfig& profile, const DriftPlan& plan, Script kind) const
{
    ApplyRequest req = applyRequestForThisHost();
    req.servicesToStart = plan.servicesToStart;
    req.servicesToStop = plan.servicesToStop;
    req.processesToStart = plan.processesToStart;
    req.processesToKill = plan.processesToKill;
    req.tweaks = profile.tweaks;
    req.fullApply = kind != Script::Drift;
    req.retry = kind == Script::FullRetry;
    if (req.fullApply) {
        QSet<QString> stopped(plan.servicesToStop.begin(), plan.servicesToStop.end());
        for (const auto& [name, on] : profile.services.items())
            if (!on)
                stopped.insert(name);
        for (const auto& s : m_config.services)
            if (!stopped.contains(s.name))
                req.servicesToUnmask << s.name;
    }
    return buildApplyScript(req);
}

Reconciler::~Reconciler()
{
    holdCstateLatency(false);
}

void Reconciler::holdCstateLatency(bool hold)
{
    if (!hold) {
        if (m_latencyFd >= 0) {
            ::close(m_latencyFd);
            m_latencyFd = -1;
            log::info(QStringLiteral("Reconciler"), QStringLiteral("cpu_dma_latency released"));
        }
        return;
    }
    if (m_latencyFd >= 0)
        return;
    const int fd = ::open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
    const qint32 zero = 0;
    if (fd < 0 || ::write(fd, &zero, sizeof zero) != static_cast<ssize_t>(sizeof zero)) {
        log::warn(QStringLiteral("Reconciler"), QStringLiteral("cpu_dma_latency unavailable: deep C-states stay allowed"));
        if (fd >= 0)
            ::close(fd);
        return;
    }
    m_latencyFd = fd;
    log::info(QStringLiteral("Reconciler"), QStringLiteral("cpu_dma_latency=0 held: deep C-states blocked"));
}

int Reconciler::nextRetryDelay(int currentMs, int minMs, int maxMs)
{
    return currentMs <= 0 ? minMs : qMin(currentMs * 2, maxMs);
}

ApplyResult Reconciler::setProfile(const ProfileConfig& profile, const Config& config, bool retryStealth)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (m_retryTimer)
        m_retryTimer->stop();
    m_retryDelayMs = 0;
    {
        QMutexLocker lock(&m_mutex);
        m_config = config;
        m_desired = profile;
        m_gaveUp.clear();
        const bool stealth = profile.tweaks.stealthMode;
        // Asking for the same mode again doesn't call off the retries of its restore
        const bool pending = m_status.retrying && m_status.profile == profile.name;
        m_status = {proto::ApplyStatus::State::Applying, profile.name, stealth, stealth && (retryStealth || pending), {}};
    }
    m_corrections.clear();
    return applyDesired(Script::Full);
}

ApplyResult Reconciler::applyDesired(Script kind)
{
    const ProfileConfig profile = *desired();
    {
        QMutexLocker lock(&m_mutex);
        m_status.state = proto::ApplyStatus::State::Applying;
    }
    const DriftPlan p = m_planner(profile, m_config);
    const QString script = buildScript(profile, p, kind);
    log::info(QStringLiteral("Reconciler"), QStringLiteral("Applying profile '%1' (%2 service/process changes)")
                                                .arg(profile.name)
                                                .arg(p.keys().size()));
    ApplyResult r = m_runner(script);
    holdCstateLatency(profile.tweaks.gpuPerformance);
    if (r.ok)
        log::info(QStringLiteral("Reconciler"), QStringLiteral("Profile '%1' applied.").arg(profile.name));
    else
        log::error(QStringLiteral("Reconciler"),
                   QStringLiteral("Profile '%1' apply failed (services/processes still enforced): %2").arg(profile.name, r.output));
    const proto::ApplyStatus now = [&] {
        QMutexLocker lock(&m_mutex);
        m_status.state = r.ok ? proto::ApplyStatus::State::Ok : proto::ApplyStatus::State::Failed;
        m_status.retrying = m_status.retrying && !r.ok;
        m_status.failedSteps = failedSteps(r);
        return m_status;
    }();
    if (now.retrying) {
        if (!m_retryTimer) {
            m_retryTimer = new QTimer(this);
            m_retryTimer->setSingleShot(true);
            connect(m_retryTimer, &QTimer::timeout, this, [this] { applyDesired(Script::FullRetry); });
        }
        m_retryDelayMs = nextRetryDelay(m_retryDelayMs, m_retryMinMs, m_retryMaxMs);
        m_retryTimer->start(m_retryDelayMs);
        log::warn(QStringLiteral("Reconciler"),
                  QStringLiteral("'%1' is NOT in place; trying again in %2 s").arg(profile.name).arg(m_retryDelayMs / 1000));
    }
    if (m_timer)
        m_timer->start();  // next drift pass a full interval after the apply
    return r;
}

void Reconciler::reconcile()
{
    Q_ASSERT(QThread::currentThread() == thread());
    std::optional<ProfileConfig> profile = desired();
    if (!profile)
        return;  // no profile set yet: wait for an explicit set_profile

    DriftPlan p = m_planner(*profile, m_config);
    const QSet<QString> drifting = p.keys();

    // Items that converged get a fresh budget if they drift again later
    for (auto it = m_corrections.begin(); it != m_corrections.end();)
        it = drifting.contains(it.key()) ? std::next(it) : m_corrections.erase(it);

    QStringList sorted(drifting.begin(), drifting.end());
    std::sort(sorted.begin(), sorted.end());
    QSet<QString> gaveUpNow;
    {
        QMutexLocker lock(&m_mutex);
        m_gaveUp.intersect(drifting);  // converged items get a fresh budget
        for (const QString& key : sorted) {
            if (m_gaveUp.contains(key))
                continue;
            int n = ++m_corrections[key];
            if (n > kMaxCorrections) {
                m_gaveUp.insert(key);
                log::error(QStringLiteral("Reconciler"),
                           QStringLiteral("GIVING UP on %1: still drifting after %2 corrections. "
                                          "Re-apply the profile to retry.")
                               .arg(key)
                               .arg(kMaxCorrections));
            }
        }
        gaveUpNow = m_gaveUp;
    }

    p = p.without(gaveUpNow);
    if (p.isEmpty())
        return;
    const QSet<QString> pending = p.keys();
    QStringList keys(pending.begin(), pending.end());
    std::sort(keys.begin(), keys.end());
    for (const QString& key : keys)
        log::warn(QStringLiteral("Reconciler"),
                  QStringLiteral("DRIFT: %1 (correction %2/%3)").arg(key).arg(m_corrections.value(key)).arg(kMaxCorrections));
    ApplyResult r = m_runner(buildScript(*profile, p, Script::Drift));
    if (r.ok)
        log::info(QStringLiteral("Reconciler"), QStringLiteral("Drift corrected."));
    else
        log::error(QStringLiteral("Reconciler"), QStringLiteral("Drift correction failed: %1").arg(r.output));
}

std::optional<ProfileConfig> Reconciler::desired() const
{
    QMutexLocker lock(&m_mutex);
    return m_desired;
}

proto::ApplyStatus Reconciler::status() const
{
    QMutexLocker lock(&m_mutex);
    return m_status;
}

QSet<QString> Reconciler::gaveUp() const
{
    QMutexLocker lock(&m_mutex);
    return m_gaveUp;
}

void Reconciler::setDesiredForTest(const ProfileConfig& p)
{
    QMutexLocker lock(&m_mutex);
    m_desired = p;
}

void Reconciler::startLoop()
{
    if (m_timer)
        return;
    m_timer = new QTimer(this);
    m_timer->setInterval(kIntervalMs);
    connect(m_timer, &QTimer::timeout, this, &Reconciler::reconcile);
    m_timer->start();
    log::info(QStringLiteral("Reconciler"), QStringLiteral("State reconciliation engine started."));
}

}  // namespace citadel
