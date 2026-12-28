#include "core/protocol.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <cmath>
#include <utility>

namespace citadel::proto {

namespace {

QJsonObject boolMapJson(const BoolMap& m)
{
    QJsonObject o;
    for (const auto& [k, v] : m.items())
        o.insert(k, v);
    return o;
}

BoolMap boolMapFrom(const QJsonValue& v, const QString& what, QStringList* notes)
{
    BoolMap m;
    if (v.isUndefined() || v.isNull())
        return m;
    if (!v.isObject()) {
        if (notes)
            notes->append(QStringLiteral("ignored %1: not an object").arg(what));
        return m;
    }
    const QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (it->isBool())
            m.set(it.key(), it->toBool());
        else if (notes)
            notes->append(QStringLiteral("ignored %1 '%2': not a boolean").arg(what, it.key()));
    }
    return m;
}

std::optional<int> intFrom(const QJsonObject& o, const char* key, QStringList* notes)
{
    QJsonValue v = o.value(QLatin1String(key));
    if (v.isUndefined() || v.isNull())
        return std::nullopt;
    double d = v.toDouble(std::nan(""));
    if (!v.isDouble() || !std::isfinite(d) || d != std::floor(d) || std::fabs(d) > 1e9) {
        if (notes)
            notes->append(QStringLiteral("ignored %1: not an integer").arg(QLatin1String(key)));
        return std::nullopt;
    }
    return static_cast<int>(d);
}

std::optional<bool> boolFrom(const QJsonObject& o, const char* key, QStringList* notes)
{
    QJsonValue v = o.value(QLatin1String(key));
    if (v.isUndefined() || v.isNull())
        return std::nullopt;
    if (!v.isBool()) {
        if (notes)
            notes->append(QStringLiteral("ignored %1: not a boolean").arg(QLatin1String(key)));
        return std::nullopt;
    }
    return v.toBool();
}

std::optional<QString> stringFrom(const QJsonObject& o, const char* key, QStringList* notes)
{
    QJsonValue v = o.value(QLatin1String(key));
    if (v.isUndefined() || v.isNull())
        return std::nullopt;
    if (!v.isString()) {
        if (notes)
            notes->append(QStringLiteral("ignored %1: not a string").arg(QLatin1String(key)));
        return std::nullopt;
    }
    return v.toString();
}

}  // namespace

QJsonObject Overrides::toJson() const
{
    QJsonObject o;
    o.insert(QStringLiteral("services"), boolMapJson(services));
    o.insert(QStringLiteral("processes"), boolMapJson(processes));
    if (swappiness) o.insert(QStringLiteral("swappiness"), *swappiness);
    if (compositorUnredirect) o.insert(QStringLiteral("compositor_unredirect"), *compositorUnredirect);
    if (gpuPerformance) o.insert(QStringLiteral("gpu_performance"), *gpuPerformance);
    if (cpuGovernor) o.insert(QStringLiteral("cpu_governor"), *cpuGovernor);
    if (gpuPowerLimit) o.insert(QStringLiteral("gpu_power_limit"), *gpuPowerLimit);
    if (thpMode) o.insert(QStringLiteral("thp_mode"), *thpMode);
    return o;
}

Overrides Overrides::fromJson(const QJsonObject& o, QStringList* notes)
{
    Overrides ov;
    ov.services = boolMapFrom(o.value(QStringLiteral("services")), QStringLiteral("service"), notes);
    ov.processes = boolMapFrom(o.value(QStringLiteral("processes")), QStringLiteral("process"), notes);
    ov.swappiness = intFrom(o, "swappiness", notes);
    ov.compositorUnredirect = boolFrom(o, "compositor_unredirect", notes);
    ov.gpuPerformance = boolFrom(o, "gpu_performance", notes);
    ov.cpuGovernor = stringFrom(o, "cpu_governor", notes);
    ov.gpuPowerLimit = intFrom(o, "gpu_power_limit", notes);
    ov.thpMode = stringFrom(o, "thp_mode", notes);
    return ov;
}

QJsonObject ProfileResponse::toJson() const
{
    return {{QStringLiteral("success"), success},
            {QStringLiteral("message"), message},
            {QStringLiteral("applied_at"), appliedAt},
            {QStringLiteral("output"), output}};
}

ProfileResponse ProfileResponse::fromJson(const QJsonObject& o)
{
    ProfileResponse r;
    r.success = o.value(QStringLiteral("success")).toBool();
    r.message = o.value(QStringLiteral("message")).toString();
    r.appliedAt = static_cast<qint64>(o.value(QStringLiteral("applied_at")).toDouble());
    r.output = o.value(QStringLiteral("output")).toString();
    return r;
}

namespace {

// Unknown has no name: it is what a missing or unrecognised state reads as
constexpr std::pair<ApplyStatus::State, const char*> kStateNames[] = {
    {ApplyStatus::State::Idle, "idle"},
    {ApplyStatus::State::Applying, "applying"},
    {ApplyStatus::State::Ok, "ok"},
    {ApplyStatus::State::Failed, "failed"},
};

}  // namespace

QJsonObject ApplyStatus::toJson() const
{
    QJsonObject o{{QStringLiteral("profile"), profile},
                  {QStringLiteral("stealth"), stealth},
                  {QStringLiteral("retrying"), retrying},
                  {QStringLiteral("failed_steps"), QJsonArray::fromStringList(failedSteps)}};
    for (const auto& [value, name] : kStateNames)
        if (value == state)
            o.insert(QStringLiteral("state"), QLatin1String(name));
    return o;
}

ApplyStatus ApplyStatus::fromJson(const QJsonValue& v)
{
    const QJsonObject o = v.toObject();
    ApplyStatus a;
    const QString state = o.value(QStringLiteral("state")).toString();
    for (const auto& [value, name] : kStateNames)
        if (state == QLatin1String(name))
            a.state = value;
    a.profile = o.value(QStringLiteral("profile")).toString();
    a.stealth = o.value(QStringLiteral("stealth")).toBool();
    a.retrying = o.value(QStringLiteral("retrying")).toBool();
    for (const QJsonValue& step : o.value(QStringLiteral("failed_steps")).toArray())
        a.failedSteps << step.toString();
    return a;
}

QJsonObject SystemState::toJson() const
{
    return {{QStringLiteral("active_profile"), activeProfile},
            {QStringLiteral("apply"), apply.toJson()},
            {QStringLiteral("active_services"), boolMapJson(activeServices)},
            {QStringLiteral("uptime_seconds"), uptimeSeconds}};
}

SystemState SystemState::fromJson(const QJsonObject& o)
{
    SystemState s;
    s.activeProfile = o.value(QStringLiteral("active_profile")).toString();
    s.apply = ApplyStatus::fromJson(o.value(QStringLiteral("apply")));
    s.activeServices = boolMapFrom(o.value(QStringLiteral("active_services")), QString(), nullptr);
    s.uptimeSeconds = o.value(QStringLiteral("uptime_seconds")).toDouble();
    return s;
}

double TelemetryPulse::cpuTotal() const
{
    if (coreUsage.isEmpty())
        return 0;
    double sum = 0;
    for (double c : coreUsage)
        sum += c;
    return sum / coreUsage.size();
}

QJsonObject TelemetryPulse::toJson() const
{
    QJsonArray cores;
    for (double c : coreUsage)
        cores.append(std::round(c * 10) / 10);
    return {
        {QStringLiteral("timestamp"), timestamp},
        {QStringLiteral("cpu"), QJsonObject{{QStringLiteral("core_usage"), cores}}},
        {QStringLiteral("gpu"), QJsonObject{{QStringLiteral("temperature"), gpuTemperature},
                                            {QStringLiteral("power_draw_watts"), gpuPowerWatts},
                                            {QStringLiteral("vram_used_bytes"), vramUsedBytes},
                                            {QStringLiteral("vram_total_bytes"), vramTotalBytes},
                                            {QStringLiteral("utilization_percent"), gpuUtilization},
                                            {QStringLiteral("fan_speed_percent"), gpuFanPercent}}},
        {QStringLiteral("ram"), QJsonObject{{QStringLiteral("used_bytes"), ramUsedBytes},
                                            {QStringLiteral("total_bytes"), ramTotalBytes}}},
        {QStringLiteral("disk_pressure"), diskPressure},
        {QStringLiteral("net_speed_bytes_sec"), netBytesPerSec},
        {QStringLiteral("top_process"), topProcess},
    };
}

TelemetryPulse TelemetryPulse::fromJson(const QJsonObject& o)
{
    TelemetryPulse p;
    p.timestamp = static_cast<qint64>(o.value(QStringLiteral("timestamp")).toDouble());
    for (const QJsonValue& c : o.value(QStringLiteral("cpu")).toObject().value(QStringLiteral("core_usage")).toArray())
        p.coreUsage.append(c.toDouble());
    const QJsonObject gpu = o.value(QStringLiteral("gpu")).toObject();
    p.gpuTemperature = gpu.value(QStringLiteral("temperature")).toDouble();
    p.gpuPowerWatts = gpu.value(QStringLiteral("power_draw_watts")).toDouble();
    p.vramUsedBytes = static_cast<qint64>(gpu.value(QStringLiteral("vram_used_bytes")).toDouble());
    p.vramTotalBytes = static_cast<qint64>(gpu.value(QStringLiteral("vram_total_bytes")).toDouble());
    p.gpuUtilization = gpu.value(QStringLiteral("utilization_percent")).toDouble();
    p.gpuFanPercent = gpu.value(QStringLiteral("fan_speed_percent")).toDouble();
    const QJsonObject ram = o.value(QStringLiteral("ram")).toObject();
    p.ramUsedBytes = static_cast<qint64>(ram.value(QStringLiteral("used_bytes")).toDouble());
    p.ramTotalBytes = static_cast<qint64>(ram.value(QStringLiteral("total_bytes")).toDouble());
    p.diskPressure = o.value(QStringLiteral("disk_pressure")).toDouble();
    p.netBytesPerSec = o.value(QStringLiteral("net_speed_bytes_sec")).toDouble();
    p.topProcess = o.value(QStringLiteral("top_process")).toString();
    return p;
}

QByteArray encodeLine(const QJsonObject& msg)
{
    return QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n';
}

QJsonObject request(int id, const QString& method, const QJsonObject& params)
{
    return {{QStringLiteral("id"), id}, {QStringLiteral("method"), method}, {QStringLiteral("params"), params}};
}

QJsonObject okReply(int id, const QJsonObject& result)
{
    return {{QStringLiteral("id"), id}, {QStringLiteral("ok"), true}, {QStringLiteral("result"), result}};
}

QJsonObject errorReply(int id, const QString& error)
{
    return {{QStringLiteral("id"), id}, {QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
}

}  // namespace citadel::proto
