// obsidian-citadel-cli — status, set and monitor from a terminal.
#include "core/config.h"
#include "core/hubclient.h"
#include "core/protocol.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QLocalSocket>
#include <cstdio>

using namespace citadel;

namespace {

void out(const QString& s) { std::fputs(qPrintable(s + u'\n'), stdout); }
void err(const QString& s) { std::fputs(qPrintable(s + u'\n'), stderr); }

int usage()
{
    out(QStringLiteral("usage: obsidian-citadel-cli {status|set <profile>|monitor}\n\n"
                       "  status          active profile and service state\n"
                       "  set <profile>   switch profile (e.g. Gaming, Programming)\n"
                       "  monitor         live telemetry (Ctrl+C to stop)"));
    return 2;
}

int status()
{
    QJsonObject result;
    QString error;
    if (!hubRequestSync(QStringLiteral("get_state"), {}, 15000, &result, &error)) {
        err(QStringLiteral("Error connecting to Hub: ") + error);
        return 1;
    }
    const proto::SystemState s = proto::SystemState::fromJson(result);
    out(QStringLiteral("Active Profile: %1").arg(s.activeProfile.isEmpty() ? QStringLiteral("(none)") : s.activeProfile));
    out(QStringLiteral("Uptime: %1 seconds").arg(s.uptimeSeconds, 0, 'f', 1));
    out(QStringLiteral("Active Services:"));
    for (const auto& [svc, up] : s.activeServices.items())
        out(QStringLiteral("  %1: %2").arg(svc, up ? QStringLiteral("[UP]") : QStringLiteral("[DOWN]")));
    return 0;
}

int setProfile(const QString& name)
{
    QJsonObject result;
    QString error;
    if (!hubRequestSync(QStringLiteral("set_profile"), {{QStringLiteral("profile_name"), name}}, 180000, &result,
                        &error)) {
        err(QStringLiteral("Error connecting to Hub: ") + error);
        return 1;
    }
    const proto::ProfileResponse r = proto::ProfileResponse::fromJson(result);
    out(QStringLiteral("Result: ") + r.message);
    if (!r.success && !r.output.isEmpty())
        out(r.output);
    return r.success ? 0 : 1;
}

int monitor()
{
    QLocalSocket sock;
    sock.connectToServer(hubSocketPath());
    if (!sock.waitForConnected(3000)) {
        err(QStringLiteral("Error connecting to Hub: ") + sock.errorString());
        return 1;
    }
    sock.write(proto::encodeLine(
        proto::request(1, QStringLiteral("stream_telemetry"), {{QStringLiteral("interval_ms"), 1000}})));
    out(QStringLiteral("Monitoring Telemetry Stream (Press Ctrl+C to stop)..."));
    QByteArray buf;
    for (;;) {
        if (!sock.waitForReadyRead(10000)) {
            if (sock.state() != QLocalSocket::ConnectedState) {
                err(QStringLiteral("Hub closed the stream."));
                return 1;
            }
            continue;
        }
        buf += sock.readAll();
        int nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            const QJsonObject msg = QJsonDocument::fromJson(buf.left(nl)).object();
            buf.remove(0, nl + 1);
            if (!msg.value(QStringLiteral("ok")).toBool())
                continue;
            const auto p = proto::TelemetryPulse::fromJson(msg.value(QStringLiteral("result")).toObject());
            out(QStringLiteral("[CPU] %1%  |  [GPU] %2°C, %3MB VRAM  |  [RAM] %4MB  |  [NET] %5 KB/s")
                    .arg(p.cpuTotal(), 0, 'f', 1)
                    .arg(p.gpuTemperature)
                    .arg(p.vramUsedBytes / (1024 * 1024))
                    .arg(p.ramUsedBytes / (1024 * 1024))
                    .arg(p.netBytesPerSec / 1024, 0, 'f', 1));
            std::fflush(stdout);
        }
    }
}

}  // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments().mid(1);
    if (args.isEmpty())
        return usage();
    const QString cmd = args[0];
    if (cmd == u"status")
        return status();
    if (cmd == u"set" && args.size() == 2)
        return setProfile(args[1]);
    if (cmd == u"monitor")
        return monitor();
    return usage();
}
