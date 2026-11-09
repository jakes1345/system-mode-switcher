#include "core/telemetry.h"

#include "core/probes.h"
#include "core/shell.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTimer>
#include <unistd.h>

namespace citadel {

namespace {

QByteArray readSmall(const QString& path, qint64 max = 256 * 1024)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.read(max);
}

}  // namespace

TelemetrySampler::TelemetrySampler(QObject* parent) : QObject(parent)
{
    m_clock.start();
    long t = sysconf(_SC_CLK_TCK);
    if (t > 0)
        m_ticksPerSec = t;
}

proto::TelemetryPulse TelemetrySampler::sample()
{
    proto::TelemetryPulse p;
    p.timestamp = QDateTime::currentSecsSinceEpoch();
    const qint64 now = m_clock.elapsed();
    double dt = m_lastMs < 0 ? 0 : (now - m_lastMs) / 1000.0;
    m_lastMs = now;

    readCpu(p);
    readMemory(p);
    readNetwork(p, dt);
    readTopProcess(p, dt);
    readGpu(p);
    return p;
}

void TelemetrySampler::readCpu(proto::TelemetryPulse& p)
{
    const QList<QByteArray> lines = readSmall(QStringLiteral("/proc/stat")).split('\n');
    QList<CpuTimes> cores;
    CpuTimes total;
    for (const QByteArray& line : lines) {
        if (!line.startsWith("cpu"))
            break;
        const QList<QByteArray> f = line.simplified().split(' ');
        if (f.size() < 6)
            continue;
        CpuTimes t;
        // user nice system idle iowait irq softirq steal (guest is already in user)
        for (int i = 1; i < f.size() && i <= 8; ++i)
            t.total += f[i].toULongLong();
        t.idle = f[4].toULongLong() + f[5].toULongLong();
        t.iowait = f[5].toULongLong();
        if (f[0] == "cpu")
            total = t;
        else
            cores.append(t);
    }

    auto pct = [](quint64 busy, quint64 span) { return span ? 100.0 * busy / span : 0.0; };
    for (int i = 0; i < cores.size(); ++i) {
        double usage = 0;
        if (i < m_lastCores.size()) {
            quint64 span = cores[i].total - m_lastCores[i].total;
            quint64 idle = cores[i].idle - m_lastCores[i].idle;
            usage = pct(span > idle ? span - idle : 0, span);
        }
        p.coreUsage.append(qBound(0.0, usage, 100.0));
    }
    if (!m_lastCores.isEmpty())
        p.diskPressure = qBound(0.0, pct(total.iowait - m_lastTotal.iowait, total.total - m_lastTotal.total), 100.0);
    m_lastCores = cores;
    m_lastTotal = total;
}

void TelemetrySampler::readMemory(proto::TelemetryPulse& p)
{
    qint64 totalKb = 0, availKb = -1;
    for (const QByteArray& line : readSmall(QStringLiteral("/proc/meminfo")).split('\n')) {
        if (line.startsWith("MemTotal:"))
            totalKb = line.simplified().split(' ').value(1).toLongLong();
        else if (line.startsWith("MemAvailable:"))
            availKb = line.simplified().split(' ').value(1).toLongLong();
    }
    if (availKb < 0)
        availKb = totalKb;
    p.ramTotalBytes = totalKb * 1024;
    p.ramUsedBytes = (totalKb - availKb) * 1024;
}

void TelemetrySampler::readNetwork(proto::TelemetryPulse& p, double dt)
{
    quint64 bytes = 0;
    const QList<QByteArray> lines = readSmall(QStringLiteral("/proc/net/dev")).split('\n');
    for (int i = 2; i < lines.size(); ++i) {
        int colon = lines[i].indexOf(':');
        if (colon < 0)
            continue;
        const QByteArray iface = lines[i].left(colon).trimmed();
        if (iface == "lo" || iface.startsWith("docker") || iface.startsWith("br-"))
            continue;
        const QList<QByteArray> f = lines[i].mid(colon + 1).simplified().split(' ');
        if (f.size() >= 9)
            bytes += f[0].toULongLong() + f[8].toULongLong();  // rx + tx
    }
    if (m_haveNet && dt > 0 && bytes >= m_lastNetBytes)
        p.netBytesPerSec = (bytes - m_lastNetBytes) / dt;
    m_lastNetBytes = bytes;
    m_haveNet = true;
}

// The process that used the most CPU since the last sample, as "comm (N%)"
// with N relative to one core, like ps/top.
void TelemetrySampler::readTopProcess(proto::TelemetryPulse& p, double dt)
{
    QHash<int, quint64> ticks;
    ticks.reserve(m_lastProcTicks.size() + 16);
    int bestPid = -1;
    quint64 bestDelta = 0;
    QString bestComm;
    const QStringList dirs = QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& d : dirs) {
        bool ok = false;
        int pid = d.toInt(&ok);
        if (!ok)
            continue;
        QByteArray stat = readSmall(QStringLiteral("/proc/%1/stat").arg(pid), 4096);
        // comm is in parentheses and may itself contain spaces or ')'
        int open = stat.indexOf('('), close = stat.lastIndexOf(')');
        if (open < 0 || close < open)
            continue;
        const QList<QByteArray> f = stat.mid(close + 2).split(' ');
        if (f.size() < 13)
            continue;
        quint64 t = f[11].toULongLong() + f[12].toULongLong();  // utime + stime
        ticks.insert(pid, t);
        auto prev = m_lastProcTicks.constFind(pid);
        if (prev == m_lastProcTicks.constEnd() || t < *prev)
            continue;
        quint64 delta = t - *prev;
        if (delta > bestDelta) {
            bestDelta = delta;
            bestPid = pid;
            bestComm = QString::fromUtf8(stat.mid(open + 1, close - open - 1));
        }
    }
    m_lastProcTicks.swap(ticks);
    if (bestPid > 0 && dt > 0) {
        double pct = 100.0 * bestDelta / m_ticksPerSec / dt;
        p.topProcess = QStringLiteral("%1 (%2%)").arg(bestComm).arg(pct, 0, 'f', 1);
    }
}

void TelemetrySampler::readGpu(proto::TelemetryPulse& p)
{
    switch (gpuVendor()) {
    case GpuVendor::Nvidia:
        refreshNvidia();
        p.gpuTemperature = m_nvTemp;
        p.gpuPowerWatts = m_nvPower;
        p.gpuUtilization = m_nvLoad;
        p.gpuFanPercent = m_nvFan;
        p.vramUsedBytes = m_nvVramUsed;
        p.vramTotalBytes = m_nvVramTotal;
        break;
    case GpuVendor::Amd: {
        static const QString card = gpuCardPath(GpuVendor::Amd);
        if (card.isEmpty())
            break;
        const QString dev = card + QStringLiteral("/device");
        qint64 v = 0;
        const QStringList mons = QDir(dev + QStringLiteral("/hwmon")).entryList({QStringLiteral("hwmon*")}, QDir::Dirs);
        if (!mons.isEmpty()) {
            const QString hw = dev + QStringLiteral("/hwmon/") + mons.first();
            if (readIntFile(hw + QStringLiteral("/temp1_input"), &v))
                p.gpuTemperature = v / 1000.0;
            // Older kernels report power1_average, newer ones power1_input (microwatts)
            if (readIntFile(hw + QStringLiteral("/power1_average"), &v) || readIntFile(hw + QStringLiteral("/power1_input"), &v))
                p.gpuPowerWatts = v / 1e6;
            qint64 pwm = 0;
            if (readIntFile(hw + QStringLiteral("/pwm1"), &pwm))
                p.gpuFanPercent = qBound(0.0, pwm * 100.0 / 255.0, 100.0);
        }
        if (readIntFile(dev + QStringLiteral("/gpu_busy_percent"), &v))
            p.gpuUtilization = v;
        if (readIntFile(dev + QStringLiteral("/mem_info_vram_used"), &v))
            p.vramUsedBytes = v;
        if (readIntFile(dev + QStringLiteral("/mem_info_vram_total"), &v))
            p.vramTotalBytes = v;
        break;
    }
    case GpuVendor::Intel: {
        static const QString card = gpuCardPath(GpuVendor::Intel);
        qint64 cur = 0, mx = 0;
        if (!card.isEmpty() && readIntFile(card + QStringLiteral("/gt_cur_freq_mhz"), &cur)
            && readIntFile(card + QStringLiteral("/gt_max_freq_mhz"), &mx) && mx > 0)
            p.gpuUtilization = static_cast<int>(100.0 * cur / mx);
        const QStringList mons = QDir(QStringLiteral("/sys/class/hwmon")).entryList({QStringLiteral("hwmon*")}, QDir::Dirs);
        for (const QString& m : mons) {
            const QString base = QStringLiteral("/sys/class/hwmon/") + m;
            QString name = readTextFile(base + QStringLiteral("/name"));
            qint64 t = 0;
            if ((name.contains(QLatin1String("coretemp")) || name.contains(QLatin1String("intel")))
                && readIntFile(base + QStringLiteral("/temp1_input"), &t)) {
                p.gpuTemperature = t / 1000.0;
                break;
            }
        }
        break;
    }
    case GpuVendor::Unknown:
        break;
    }
}

void TelemetrySampler::refreshNvidia()
{
    const qint64 now = m_clock.elapsed();
    if (m_nvidiaProc || now - m_nvidiaAtMs < 500)
        return;
    m_nvidiaAtMs = now;
    auto* proc = new QProcess(this);
    m_nvidiaProc = proc;
    connect(proc, &QProcess::finished, this, [this, proc](int code, QProcess::ExitStatus status) {
        proc->deleteLater();
        if (status != QProcess::NormalExit || code != 0)
            return;
        const QStringList parts = QString::fromUtf8(proc->readAllStandardOutput()).split(u'\n').value(0).split(u',');
        if (parts.size() < 6)
            return;
        auto num = [&](int i) { return parts[i].trimmed().toDouble(); };  // "[N/A]" reads as 0
        m_nvTemp = num(0);
        m_nvPower = num(1);
        m_nvVramUsed = static_cast<qint64>(num(2) * 1024 * 1024);  // MiB
        m_nvVramTotal = static_cast<qint64>(num(3) * 1024 * 1024);
        m_nvLoad = num(4);
        m_nvFan = num(5);
    });
    connect(proc, &QProcess::errorOccurred, proc, [proc](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            proc->deleteLater();
    });
    proc->start(QStringLiteral("nvidia-smi"),
                {QStringLiteral("--query-gpu=temperature.gpu,power.draw,memory.used,memory.total,utilization.gpu,fan.speed"),
                 QStringLiteral("--format=csv,noheader,nounits")});
    // Kill a hung driver query instead of piling up processes
    QTimer::singleShot(3000, proc, [proc] {
        if (proc->state() != QProcess::NotRunning)
            proc->kill();
    });
}

}  // namespace citadel
