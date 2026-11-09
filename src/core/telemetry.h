// System telemetry sampled straight from /proc and sysfs.
//
// Each sample() diffs against the previous one, so CPU, iowait, network and
// top-process figures cover the interval between two calls. NVIDIA figures
// come from nvidia-smi, run asynchronously and cached so a slow driver never
// blocks the caller.
#pragma once

#include "core/protocol.h"

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>

class QProcess;

namespace citadel {

class TelemetrySampler : public QObject {
    Q_OBJECT
public:
    explicit TelemetrySampler(QObject* parent = nullptr);
    proto::TelemetryPulse sample();

private:
    struct CpuTimes {
        quint64 total = 0;
        quint64 idle = 0;
        quint64 iowait = 0;
    };
    void readCpu(proto::TelemetryPulse& p);
    void readMemory(proto::TelemetryPulse& p);
    void readNetwork(proto::TelemetryPulse& p, double dt);
    void readTopProcess(proto::TelemetryPulse& p, double dt);
    void readGpu(proto::TelemetryPulse& p);
    void refreshNvidia();

    QElapsedTimer m_clock;
    qint64 m_lastMs = -1;
    QList<CpuTimes> m_lastCores;
    CpuTimes m_lastTotal;
    quint64 m_lastNetBytes = 0;
    bool m_haveNet = false;
    QHash<int, quint64> m_lastProcTicks;
    long m_ticksPerSec = 100;

    // NVIDIA cache
    QPointer<QProcess> m_nvidiaProc;
    qint64 m_nvidiaAtMs = -100000;
    double m_nvTemp = 0, m_nvPower = 0, m_nvLoad = 0, m_nvFan = 0;
    qint64 m_nvVramUsed = 0, m_nvVramTotal = 0;
};

}  // namespace citadel
