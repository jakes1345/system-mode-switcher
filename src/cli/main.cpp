// obsidian-citadel-cli — status, set and monitor from a terminal.
#include "core/config.h"
#include "core/hubclient.h"
#include "core/livestate.h"
#include "core/modestatus.h"
#include "core/protocol.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QThread>
#include <cstdio>
#include <unistd.h>

using namespace citadel;

namespace {

void out(const QString& s) { std::fputs(qPrintable(s + u'\n'), stdout); }
void err(const QString& s) { std::fputs(qPrintable(s + u'\n'), stderr); }

int usage()
{
    out(QStringLiteral("usage: obsidian-citadel-cli {status|set <profile>|verify|describe <profile>|monitor}\n\n"
                       "  status          active profile, whether it applied, and service state\n"
                       "  set <profile>   switch profile (e.g. Gaming, Programming)\n"
                       "  verify          read the kernel directly and check it against the active profile\n"
                       "  describe <p>    what a profile turns on, turns off and leaves alone\n"
                       "  monitor         live telemetry (Ctrl+C to stop)"));
    return 2;
}

// The hub's mode in words; the local config knows about stealth when an older hub doesn't say
ModeStatus modeOf(const proto::SystemState& s, const Config& config)
{
    const ProfileConfig* p = config.profiles.find(s.profileName());
    return describeMode(s, p && p->tweaks.stealthMode);
}

// "Gaming", or that no mode is in place and why. Red on a terminal when it matters.
QString modeLine(const proto::SystemState& s, const ModeStatus& m)
{
    if (m.level == ModeStatus::Level::Ok)
        return s.profileName();
    if (m.level == ModeStatus::Level::None)
        return QStringLiteral("(none)");
    const bool red = (m.exposed || m.level == ModeStatus::Level::Failed) && isatty(STDOUT_FILENO);
    return QStringLiteral("%1 — %2%3%4\n  %5")
        .arg(m.level == ModeStatus::Level::Unknown ? QStringLiteral("unknown") : QStringLiteral("none"),
             red ? QStringLiteral("\033[1;31m") : QString(), m.headline, red ? QStringLiteral("\033[0m") : QString(), m.detail);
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
    out(QStringLiteral("Active Profile: ") + modeLine(s, modeOf(s, loadConfig())));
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

int verify()
{
    QJsonObject result;
    QString error;
    const bool asked = hubRequestSync(QStringLiteral("get_state"), {}, 15000, &result, &error);
    if (!asked)
        err(QStringLiteral("Error connecting to Hub: ") + error);
    const proto::SystemState state = proto::SystemState::fromJson(result);
    const Config config = loadConfig();
    const ProfileConfig* prof = config.profiles.find(state.profileName());
    const ModeStatus mode = modeOf(state, config);
    out(QStringLiteral("Profile: %1   (values read from /sys and /proc, not from Citadel)\n")
            .arg(prof ? prof->name : QStringLiteral("(none — showing live values only)")));
    KernelProbe probe;
    probe.sample(prof ? &prof->tweaks : nullptr);  // first pass primes the C-state counters
    QThread::msleep(1000);
    int bad = 0;
    QString group;
    for (const Knob& k : probe.sample(prof ? &prof->tweaks : nullptr)) {
        if (k.group != group)
            out(QStringLiteral("%1%2").arg(group.isEmpty() ? QString() : QStringLiteral("\n"), (group = k.group).toUpper()));
        const char* mark = k.status == Knob::Status::Match      ? "  OK  "
                           : k.status == Knob::Status::Mismatch ? " FAIL "
                           : k.status == Knob::Status::Absent   ? "  --  "
                                                                : "      ";
        bad += k.status == Knob::Status::Mismatch;
        out(QStringLiteral("[%1] %2 %3%4")
                .arg(QString::fromLatin1(mark), k.label.leftJustified(26), k.live.isEmpty() ? QStringLiteral("n/a") : k.live,
                     k.target.isEmpty() || k.status == Knob::Status::Match ? QString() : QStringLiteral("   (want %1)").arg(k.target)));
    }
    out(!prof ? QStringLiteral("\nNothing was checked: no known profile to compare with.")
        : bad ? QStringLiteral("\n%1 setting(s) not as the profile wants.").arg(bad)
              : QStringLiteral("\nAll checked settings match."));
    if (!asked)
        return 1;
    // Matching knobs don't make up for a failed step: these checks don't cover Tor routing
    const bool notInPlace = mode.level != ModeStatus::Level::Ok && mode.level != ModeStatus::Level::None;
    if (notInPlace)
        out(QStringLiteral("\nActive Profile: ") + modeLine(state, mode));
    const bool unchecked = !prof && mode.level != ModeStatus::Level::None;  // not in this user's config
    return bad || notInPlace || unchecked ? 1 : 0;
}

int describe(const QString& name)
{
    const Config config = loadConfig();
    const ProfileConfig* p = config.profiles.find(name);
    if (!p) {
        err(QStringLiteral("Unknown profile '%1'. Profiles: %2").arg(name, config.profiles.names().join(QStringLiteral(", "))));
        return 1;
    }
    out(p->icon + u' ' + p->name);
    for (const QString& line : describeProfile(*p, config))
        out(QStringLiteral("  • ") + line);
    return 0;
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
    if (cmd == u"verify")
        return verify();
    if (cmd == u"describe" && args.size() == 2)
        return describe(args[1]);
    if (cmd == u"monitor")
        return monitor();
    return usage();
}
