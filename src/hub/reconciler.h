// Citadel reconciliation engine.
//
// A profile is applied once, in full (kernel/hardware tweaks + services), when
// it is set. After that a pass every 10 s only corrects service/process drift,
// and gives up on an item after a few failed corrections instead of retrying
// it forever.
//
// Lives on its own thread: every method below blocks (D-Bus, /proc, the apply
// script), and the thread's event queue serialises profile applies and drift
// passes the way an asyncio.Lock did in the Python hub.
#pragma once

#include "core/applyscript.h"
#include "core/config.h"

#include <QHash>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <functional>
#include <optional>

namespace citadel {

struct DriftPlan {
    QStringList servicesToStart;
    QStringList servicesToStop;
    QList<ProcessConfig> processesToStart;
    QList<ProcessConfig> processesToKill;

    QSet<QString> keys() const;
    DriftPlan without(const QSet<QString>& skip) const;
    bool isEmpty() const { return keys().isEmpty(); }
};

class Reconciler : public QObject {
    Q_OBJECT
public:
    static constexpr int kMaxCorrections = 3;  // per item, then give up until the profile is applied again
    static constexpr int kIntervalMs = 10000;

    using Planner = std::function<DriftPlan(const ProfileConfig&, const Config&)>;
    using Runner = std::function<ApplyResult(const QString& script)>;

    explicit Reconciler(const Config& config, QObject* parent = nullptr);
    ~Reconciler() override;

    // Swappable for tests
    void setPlanner(Planner p) { m_planner = std::move(p); }
    void setRunner(Runner r) { m_runner = std::move(r); }

    // Compare desired vs actual state (blocking)
    static DriftPlan plan(const ProfileConfig& profile, const Config& config);

    // Apply in full, once, and start enforcing it (blocking). Also adopts `config`.
    ApplyResult setProfile(const ProfileConfig& profile, const Config& config);
    // One drift-correction pass (blocking)
    void reconcile();
    // Services/processes for later drift passes (after the hub reloaded its config)
    void adoptConfig(const Config& config) { m_config = config; }

    // Thread-safe
    std::optional<ProfileConfig> desired() const;
    QSet<QString> gaveUp() const;
    void setDesiredForTest(const ProfileConfig& p);

public slots:
    void startLoop();  // call on the reconciler's thread

private:
    QString buildScript(const ProfileConfig& profile, const DriftPlan& plan, bool full) const;
    void holdCstateLatency(bool hold);

    int m_latencyFd = -1;  // open /dev/cpu_dma_latency: 0us requirement blocks deep C-states while held

    Config m_config;
    std::optional<ProfileConfig> m_desired;  // idle until setProfile
    QHash<QString, int> m_corrections;
    QSet<QString> m_gaveUp;
    mutable QMutex m_mutex;  // guards m_desired / m_gaveUp for readers on other threads
    QTimer* m_timer = nullptr;
    Planner m_planner;
    Runner m_runner;
};

}  // namespace citadel
