// Hub wire protocol: newline-delimited JSON over the unix socket.
//
//   request:  {"id": 1, "method": "set_profile", "params": {...}}
//   reply:    {"id": 1, "ok": true, "result": {...}}  |  {"id": 1, "ok": false, "error": "..."}
//
// Methods:
//   set_profile       {profile_name, force?, overrides?}  -> ProfileResponse (after the apply finished)
//   get_state         {include_services?=true}           -> SystemState (with the last apply's result)
//   stream_telemetry  {interval_ms?=1000}                -> one TelemetryPulse reply per interval
#pragma once

#include "core/config.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace citadel::proto {

constexpr int kMaxLineBytes = 1 << 20;  // a request bigger than this is dropped

// The dashboard's switch state, layered over the named profile by the hub.
struct Overrides {
    BoolMap services;
    BoolMap processes;
    std::optional<int> swappiness;
    std::optional<bool> compositorUnredirect;
    std::optional<bool> gpuPerformance;
    std::optional<QString> cpuGovernor;
    std::optional<int> gpuPowerLimit;
    std::optional<QString> thpMode;

    QJsonObject toJson() const;
    // Fields of the wrong type are dropped and described in *notes
    static Overrides fromJson(const QJsonObject& o, QStringList* notes);
};

struct ProfileResponse {
    bool success = false;
    QString message;
    qint64 appliedAt = 0;  // unix seconds
    QString output;        // tail of the apply script output

    QJsonObject toJson() const;
    static ProfileResponse fromJson(const QJsonObject& o);
};

// How the last full apply went.
struct ApplyStatus {
    enum class State {
        Unknown,   // the hub didn't say (older hub): never treat it as success
        Idle,      // no profile applied since the hub started
        Applying,
        Ok,
        Failed,    // at least one step that matters failed
    };
    State state = State::Unknown;
    QString profile;          // the profile this is about, whatever the state
    bool stealth = false;     // it promises Tor routing
    bool retrying = false;    // not in place yet, and the hub keeps trying by itself
    QStringList failedSteps;  // of the last attempt that failed

    QJsonObject toJson() const;
    static ApplyStatus fromJson(const QJsonValue& v);
};

struct SystemState {
    QString activeProfile;  // set only once its apply succeeded; see `apply` for one that didn't
    ApplyStatus apply;
    BoolMap activeServices;
    double uptimeSeconds = 0;

    // The profile the hub is working on, in place or not
    QString profileName() const { return apply.profile.isEmpty() ? activeProfile : apply.profile; }
    QJsonObject toJson() const;
    static SystemState fromJson(const QJsonObject& o);
};

struct TelemetryPulse {
    qint64 timestamp = 0;
    QList<double> coreUsage;
    double gpuTemperature = 0;
    double gpuPowerWatts = 0;
    qint64 vramUsedBytes = 0;
    qint64 vramTotalBytes = 0;
    double gpuUtilization = 0;
    double gpuFanPercent = 0;
    qint64 ramUsedBytes = 0;
    qint64 ramTotalBytes = 0;
    double diskPressure = 0;   // iowait %
    double netBytesPerSec = 0;
    QString topProcess;

    double cpuTotal() const;
    QJsonObject toJson() const;
    static TelemetryPulse fromJson(const QJsonObject& o);
};

QByteArray encodeLine(const QJsonObject& msg);
QJsonObject request(int id, const QString& method, const QJsonObject& params = {});
QJsonObject okReply(int id, const QJsonObject& result);
QJsonObject errorReply(int id, const QString& error);

}  // namespace citadel::proto
