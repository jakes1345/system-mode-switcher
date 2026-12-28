// Config, TOML, apply-script and process-detection tests.
#include "core/applyscript.h"
#include "core/config.h"
#include "core/livestate.h"
#include "core/modestatus.h"
#include "core/probes.h"
#include "core/protocol.h"
#include "core/shell.h"
#include "core/toml.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <unistd.h>

using namespace citadel;

namespace {

QList<ProcessConfig> defaults() { return defaultProcesses(); }

ProcessConfig defaultProcess(const QString& id)
{
    for (const auto& p : defaultProcesses())
        if (p.id == id)
            return p;
    return {};
}

ProcessConfig proc(const QString& id, const QString& grep, const QString& start, const QString& stop = {},
                   const QString& kind = QStringLiteral("process"))
{
    return ProcessConfig{id, id, QString(), grep, start, stop, kind};
}

// A request like the Python tests' _script(): nothing to do unless told
ApplyRequest request()
{
    ApplyRequest r;
    r.gpu = GpuVendor::Unknown;
    r.account = std::nullopt;
    return r;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(data);
    return true;
}

struct BashRun {
    int code;
    QString out;
    QString err;
};

// Run `script` with fake commands (name -> bash body) first on PATH
BashRun runWithFakes(const QString& script, const QHash<QString, QString>& fakes,
                     const QHash<QString, QString>& env = {})
{
    QTemporaryDir tmp;
    tmp.setAutoRemove(true);
    for (auto it = fakes.cbegin(); it != fakes.cend(); ++it) {
        const QString path = tmp.filePath(it.key());
        writeFile(path, (QStringLiteral("#!/bin/bash\n") + it.value() + u'\n').toUtf8());
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    const QString scriptPath = tmp.filePath(QStringLiteral("apply.sh"));
    writeFile(scriptPath, script.toUtf8());
    QProcess p;
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    e.insert(QStringLiteral("PATH"), tmp.path() + u':' + e.value(QStringLiteral("PATH")));
    for (auto it = env.cbegin(); it != env.cend(); ++it)
        e.insert(it.key(), it.value());
    p.setProcessEnvironment(e);
    p.start(QStringLiteral("bash"), {scriptPath});
    p.waitForFinished(30000);
    return {p.exitCode(), QString::fromUtf8(p.readAllStandardOutput()), QString::fromUtf8(p.readAllStandardError())};
}

// Only root can really switch user: runs the command with AS=uid:gid instead
const QString kFakeSetpriv = QStringLiteral(R"BASH(
while [ "${1#--}" != "$1" ]; do
    case "$1" in --reuid=*) uid=${1#*=} ;; --regid=*) gid=${1#*=} ;; esac
    shift
done
AS=$uid:$gid exec "$@")BASH");

// A process whose command line reads `cmdline` (bash exec -a)
QProcess* spawnNamed(const QString& cmdline)
{
    auto* p = new QProcess;
    p->start(QStringLiteral("bash"), {QStringLiteral("-c"), QStringLiteral("exec -a \"%1\" sleep 30").arg(cmdline)});
    p->waitForStarted();
    QThread::msleep(200);
    return p;
}

void reap(QProcess* p)
{
    p->kill();
    p->waitForFinished();
    delete p;
}

// Real command lines of the default host processes, and ones that only mention them
const QHash<QString, QStringList> kHostPrograms{
    {QStringLiteral("local-llm"),
     {QStringLiteral("./llama-server -m /media/jack/Liunux/personal ai/models/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf -ngl 99 --port 8081")}},
    {QStringLiteral("ollama"),
     {QStringLiteral("/home/jack/.local/share/ollama/bin/ollama serve"), QStringLiteral("ollama serve")}},
    {QStringLiteral("friday-hands"),
     {QStringLiteral("/media/jack/New Volume/FRIDAY_AI/friday-hands/.venv/bin/python -m uvicorn"
                     " hands_server:app --host 127.0.0.1 --port 8102")}},
};
const QStringList kBystanders{
    QStringLiteral("/opt/google/chrome/chrome --type=renderer --renderer-client-id=8102 --field-trial-handle=3,i,81020"),
    QStringLiteral("nvim qdrant-notes.md"),
    QStringLiteral("python3 -m shadowcypher.core.hub_tests"),
    QStringLiteral("bash -c pgrep -af 'friday_hands|8102'"),
    QStringLiteral("bash -c python3 -m shadowcypher.core.hub"),
    QStringLiteral("/home/jack/.local/bin/ollama run llama3"),
    QStringLiteral("nvim ollama serve notes.md"),
    QStringLiteral("tail -f /var/log/llama-server.log"),
};

// A pretend machine for networkStep(): every command it runs is a fake that keeps
// its state in a temp directory, so nothing here reaches the real network.
struct FakeNet {
    QTemporaryDir dir;

    FakeNet()
    {
        for (const char* d : {"run", "var", "nm"})
            QDir(dir.path()).mkpath(QLatin1String(d));
        put("devices", "wlan0:wifi:Cafe: guest\neth0:ethernet:Wired\nlo:loopback:lo\n");
        put("active", "Cafe: guest\nWired\nlo\n");
        put("bt", "no");
        setMac("Cafe: guest", "AA:BB:CC:00:11:22");
        setMac("Wired", "");
    }

    void put(const char* name, const QByteArray& v) const { writeFile(dir.filePath(QLatin1String(name)), v); }
    QString get(const char* name) const { return readTextFile(dir.filePath(QLatin1String(name))); }
    bool has(const char* name) const { return QFile::exists(dir.filePath(QLatin1String(name))); }
    void setMac(const char* conn, const QByteArray& v) const { put(qPrintable(QStringLiteral("nm/") + QLatin1String(conn)), v); }
    QString mac(const char* conn) const { return get(qPrintable(QStringLiteral("nm/") + QLatin1String(conn))).trimmed(); }
    QStringList log() const { return get("log").split(u'\n', Qt::SkipEmptyParts); }
    void clearLog() const { QFile::remove(dir.filePath(QStringLiteral("log"))); }

    // /run is emptied; settings NetworkManager saved and the rfkill block come back
    void reboot() const
    {
        QDir(dir.filePath(QStringLiteral("run"))).removeRecursively();
        QDir(dir.path()).mkpath(QStringLiteral("run"));
        for (const char* f : {"rules-iptables", "rules-ip6tables", "CITADEL_TOR-iptables", "CITADEL_TOR-ip6tables", "tor", "ss-calls"})
            QFile::remove(dir.filePath(QLatin1String(f)));
        clearLog();
    }

    BashRun apply(bool stealth, bool retry = false, const QHash<QString, QString>& env = {}) const
    {
        ApplyRequest r;
        r.gpu = GpuVendor::Unknown;
        r.tweaks.stealthMode = stealth;
        r.retry = retry;
        if (stealth && !has("tor"))
            r.servicesToStart << QStringLiteral("snort.service") << QStringLiteral("tor@default.service");
        QString prelude = scriptPrelude();
        const QString real = QStringLiteral("CITADEL_STATE=/run/citadel/prev-state");
        if (prelude.count(real) != 1)
            return {-1, QString(), QStringLiteral("the prelude moved its state directory; refusing to run")};
        prelude.replace(real, QStringLiteral("CITADEL_STATE=\"$W/run\""));
        QHash<QString, QString> e = env;
        e.insert(QStringLiteral("W"), dir.path());
        e.insert(QStringLiteral("CITADEL_STATE_DIR"), dir.filePath(QStringLiteral("var")));
        return runWithFakes(prelude + u'\n' + networkStep(r) + QStringLiteral("\nexit \"$CITADEL_FAILURES\"\n"), fakes(), e);
    }

    static QHash<QString, QString> fakes()
    {
        // Rules are kept per command, whatever the table; a chain of its own is a file
        const QString iptables = QStringLiteral(R"BASH(
me=${0##*/}; rules=$W/rules-$me; touch "$rules"; args=" $* "
rule=$(printf '%s' "$args" | sed -E 's/ -[ACDI] ([A-Z]+)( 1 )?/ \1 /; s/  +/ /g')
case "$args" in
    *" -C "*) grep -qxF -- "$rule" "$rules" ;;
    *" -S OUTPUT 1 "*) ! grep -qxF ' OUTPUT -j CITADEL_TOR ' "$rules" || echo '-A OUTPUT -j CITADEL_TOR' ;;
    *" -D "*) grep -qxF -- "$rule" "$rules" || exit 1
              grep -vxF -- "$rule" "$rules" > "$rules.new"; mv "$rules.new" "$rules"; echo "$me$args" >> "$W/log" ;;
    *" -F "*) [ -e "$W/$2-$me" ] || exit 1; : > "$W/$2-$me" ;;
    *" -X "*) rm "$W/$2-$me" ;;
    *) printf '%s\n' "$rule" >> "$rules"; echo "$me$args" >> "$W/log" ;;
esac)BASH");
        const QString restore = QStringLiteral(R"BASH(
[ -z "$RESTORE_FAILS" ] || exit 1
me=${0##*/}; cat > "$W/CITADEL_TOR-${me%-restore}")BASH");
        return {
            // -g escapes ':' unless told `-e no`, like the real one
            {QStringLiteral("nmcli"), QStringLiteral(R"BASH(
esc() { if [ -n "$raw" ]; then cat; else sed 's/:/\\:/g'; fi; }
[ "$1 $2" = "-e no" ] && { raw=1; shift 2; }
case "$*" in
    "-t -f DEVICE,TYPE device status") cut -d: -f1,2 "$W/devices" ;;
    "-g GENERAL.CONNECTION device show "*) sed -n "s/^$5:[a-z]*://p" "$W/devices" | esc ;;
    "-g NAME connection show --active") esc < "$W/active" ;;
    "-g 802-"*" connection show "*) [ -e "$W/nm/$5" ] || exit 10; esc < "$W/nm/$5" ;;
    "connection modify "*)
        [ "$NM_DOWN" ] && exit 8
        [ -e "$W/nm/$3" ] || exit 10
        case "$5" in *\\*) exit 2 ;; esac
        echo "modify $3 $4 $5" >> "$W/log"; printf '%s' "$5" > "$W/nm/$3" ;;
    "connection up "*) echo "up $3" >> "$W/log"; [ -z "$UP_FAILS" ] ;;
    *) echo "unexpected: nmcli $*" >> "$W/log"; exit 2 ;;
esac)BASH")},
            {QStringLiteral("rfkill"), QStringLiteral(R"BASH(
case "$1" in
    list) printf '0: hci0: Bluetooth\n\tSoft blocked: %s\n\tHard blocked: no\n' "$(cat "$W/bt")" ;;
    block) printf yes > "$W/bt" ;;
    unblock) [ -z "$BT_STUCK" ] || exit 1; printf no > "$W/bt" ;;
esac)BASH")},
            {QStringLiteral("systemctl"), QStringLiteral(R"BASH(
case "$1" in start|stop|unmask|mask) echo "systemctl $*" >> "$W/log" ;; esac
[ "$*" = "start tor@default.service" ] && [ -z "$TOR_BROKEN" ] && touch "$W/tor"
exit 0)BASH")},
            // Tor opens its ports TOR_SLOW calls after it started; DNSPort can be left out
            {QStringLiteral("ss"), QStringLiteral(R"BASH(
[ -e "$W/tor" ] || exit 0
echo x >> "$W/ss-calls"
[ "$(wc -l < "$W/ss-calls")" -gt "${TOR_SLOW:-0}" ] || exit 0
case "$*" in
    *:9040*) echo 'LISTEN 0 4096 127.0.0.1:9040 0.0.0.0:* users:(("tor",pid=1,fd=6))' ;;
    *:5353*) [ -n "$NO_DNSPORT" ] || echo 'UNCONN 0 0 127.0.0.1:5353 0.0.0.0:* users:(("tor",pid=1,fd=7))' ;;
esac)BASH")},
            {QStringLiteral("iptables"), iptables},
            {QStringLiteral("ip6tables"), iptables},
            {QStringLiteral("iptables-restore"), restore},
            {QStringLiteral("ip6tables-restore"), restore},
            {QStringLiteral("id"), QStringLiteral("echo 999")},
            {QStringLiteral("sleep"), QStringLiteral("echo \"sleep $*\" >> \"$W/log\"")},
        };
    }
};

QByteArray readRaw(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString torSetupScript() { return QStringLiteral(CITADEL_SOURCE_DIR "/internal/deploy/setup_tor.sh"); }

// The installers' Tor step on a config of our own, never the one in /etc
BashRun torSetup(const QString& torrc, const QHash<QString, QString>& fakes, const QHash<QString, QString>& env = {})
{
    return runWithFakes(QStringLiteral("bash %1 %2 /dev/null").arg(shellQuote(torSetupScript()), shellQuote(torrc)), fakes, env);
}

int indexOfLine(const QStringList& lines, const char* part)
{
    for (int i = 0; i < lines.size(); ++i)
        if (lines.at(i).contains(QLatin1String(part)))
            return i;
    return -1;
}

}  // namespace

class TestCore : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        qunsetenv("CITADEL_USER");
        qunsetenv("SHADOW_ROOT");
    }

    // ── TOML ────────────────────────────────────────────────────────────────

    void tomlParsesTheConfigSubset()
    {
        QString err;
        // Plain string pieces: moc misreads '#' lines inside raw string literals
        auto doc = toml::parse("# comment\n"
                               "title = \"a \\\"q\\\" \\u00e9\"   # trailing\n"
                               "lit = 'C:\\path'\n"
                               "multi = \"\"\"\nline1\nline2 \\\n   joined\"\"\"\n"
                               "n = 1_000\n"
                               "neg = -17\n"
                               "hex = 0xff\n"
                               "f = 6.5e-1\n"
                               "yes = true\n"
                               "when = 1979-05-27 07:32:00\n"
                               "arr = [1, 2,\n  3, ]  # trailing comma ok\n"
                               "inline = { a = 1, b.c = \"x\" }\n"
                               "[profile.\"AI + Dev\".tweaks]\n"
                               "swappiness = 30\n"
                               "[[service]]\nname = \"a\"\n"
                               "[[service]]\nname = \"b\"\n",
                               &err);
        QVERIFY2(doc, qPrintable(err));
        QCOMPARE(doc->get(QStringLiteral("title"))->str, QStringLiteral("a \"q\" é"));
        QCOMPARE(doc->get(QStringLiteral("lit"))->str, QStringLiteral("C:\\path"));
        QCOMPARE(doc->get(QStringLiteral("multi"))->str, QStringLiteral("line1\nline2 joined"));
        QCOMPARE(doc->get(QStringLiteral("n"))->integer, 1000);
        QCOMPARE(doc->get(QStringLiteral("neg"))->integer, -17);
        QCOMPARE(doc->get(QStringLiteral("hex"))->integer, 255);
        QCOMPARE(doc->get(QStringLiteral("f"))->real, 0.65);
        QVERIFY(doc->get(QStringLiteral("yes"))->boolean);
        QCOMPARE(doc->get(QStringLiteral("when"))->str, QStringLiteral("1979-05-27 07:32:00"));
        QCOMPARE(doc->get(QStringLiteral("arr"))->array.size(), 3);
        QCOMPARE(doc->get(QStringLiteral("inline"))->get(QStringLiteral("b"))->get(QStringLiteral("c"))->str,
                 QStringLiteral("x"));
        const toml::Value* tw = doc->get(QStringLiteral("profile"))->get(QStringLiteral("AI + Dev"))->get(QStringLiteral("tweaks"));
        QCOMPARE(tw->get(QStringLiteral("swappiness"))->integer, 30);
        QCOMPARE(doc->get(QStringLiteral("service"))->array.size(), 2);
        // Key order is kept
        QCOMPARE(doc->keys.first(), QStringLiteral("title"));
    }

    void tomlRejectsMalformedInput_data()
    {
        QTest::addColumn<QByteArray>("doc");
        QTest::newRow("duplicate key") << QByteArray("a = 1\na = 2\n");
        QTest::newRow("table twice") << QByteArray("[a]\n[a]\n");
        QTest::newRow("bad escape") << QByteArray("a = \"\\q\"\n");
        QTest::newRow("unterminated") << QByteArray("a = \"abc\n");
        QTest::newRow("no value") << QByteArray("a =\n");
        QTest::newRow("garbage after value") << QByteArray("a = 1 2\n");
        QTest::newRow("leading zero") << QByteArray("a = 012\n");
        QTest::newRow("overflow") << QByteArray("a = 99999999999999999999\n");
        QTest::newRow("extend inline") << QByteArray("a = {b = 1}\n[a.c]\n");
        QTest::newRow("deep nesting") << QByteArray("a = ") + QByteArray(200, '[') + QByteArray(200, ']') + "\n";
        QTest::newRow("invalid utf8") << QByteArray("a = \"\xff\"\n");
        QTest::newRow("control char") << QByteArray("a = \"x\x01y\"\n");
    }

    void tomlRejectsMalformedInput()
    {
        QFETCH(QByteArray, doc);
        QString err;
        QVERIFY(!toml::parse(doc, &err));
        QVERIFY(!err.isEmpty());
    }

    // ── Config ──────────────────────────────────────────────────────────────

    void loadDefaultConfig()
    {
        Config c = loadConfig(QStringLiteral("/nonexistent/path.toml"));
        QVERIFY(c.profiles.find(QStringLiteral("Gaming")));
        QVERIFY(c.profiles.find(QStringLiteral("Programming")));
        QVERIFY(!c.services.isEmpty());
        QVERIFY(c.loadError.isEmpty());
        QCOMPARE(c.profiles.names().first(), QStringLiteral("Balanced"));
    }

    void malformedConfigFallsBackToDefaults()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("bad.toml"));
        writeFile(path, "[[profile\n");
        Config c = loadConfig(path);
        QVERIFY(!c.loadError.isEmpty());
        QVERIFY(c.profiles.find(QStringLiteral("Gaming")));
    }

    void saveLoadRoundtrip()
    {
        QTemporaryDir dir;
        Config original = loadConfig(QStringLiteral("/nonexistent/path.toml"));
        ProfileConfig p;
        p.name = QStringLiteral("Test \"Profile\"");
        p.description = QStringLiteral("multi\nline ✓");
        p.color = QStringLiteral("#ff0000");
        p.services.set(QStringLiteral("docker.service"), true);
        p.tweaks.swappiness = 50;
        p.tweaks.gpuPowerLimit = 150;
        original.profiles.insert(p);
        original.configPath = dir.filePath(QStringLiteral("test.toml"));
        QString err;
        QVERIFY2(saveConfig(original, &err), qPrintable(err));

        Config loaded = loadConfig(original.configPath);
        QVERIFY2(loaded.loadError.isEmpty(), qPrintable(loaded.loadError));
        const ProfileConfig* got = loaded.profiles.find(p.name);
        QVERIFY(got);
        QCOMPARE(got->color, QStringLiteral("#ff0000"));
        QCOMPARE(got->description, p.description);
        QCOMPARE(got->tweaks.swappiness, 50);
        QCOMPARE(got->tweaks.gpuPowerLimit, std::optional<int>(150));
        QCOMPARE(got->services.value(QStringLiteral("docker.service")), true);
        QCOMPARE(loaded.profiles.names(), original.profiles.names());
        QCOMPARE(loaded.services.size(), original.services.size());
        QCOMPARE(loaded.processes.size(), original.processes.size());
        const ProfileConfig* gaming = loaded.profiles.find(QStringLiteral("Gaming"));
        QCOMPARE(gaming->activationMessage, original.profiles.find(QStringLiteral("Gaming"))->activationMessage);
        QCOMPARE(gaming->services, original.profiles.find(QStringLiteral("Gaming"))->services);
        QVERIFY(gaming->builtin);
    }

    void composeKindInferredFromId()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("c.toml"));
        writeFile(path, "[[process]]\nid = \"compose-x\"\ngrep = \"x-web\"\nstart_cmd = \"true\"\n"
                        "[[process]]\nid = \"plain\"\ngrep = \"plain\"\nstart_cmd = \"true\"\n");
        Config c = loadConfig(path);
        QCOMPARE(c.processes.size(), 2);
        QCOMPARE(c.findProcess(QStringLiteral("compose-x"))->kind, QStringLiteral("compose"));
        QCOMPARE(c.findProcess(QStringLiteral("plain"))->kind, QStringLiteral("process"));
    }

    // ── Shell / protocol ────────────────────────────────────────────────────

    void shellQuoteMatchesShlex()
    {
        QCOMPARE(shellQuote(QString()), QStringLiteral("''"));
        QCOMPARE(shellQuote(QStringLiteral("avahi-daemon.service")), QStringLiteral("avahi-daemon.service"));
        QCOMPARE(shellQuote(QStringLiteral("postfix@-.service")), QStringLiteral("postfix@-.service"));
        QCOMPARE(shellQuote(QStringLiteral("test\\.py")), QStringLiteral("'test\\.py'"));
        QCOMPARE(shellQuote(QStringLiteral("it's")), QStringLiteral("'it'\"'\"'s'"));
    }

    void overridesDropWrongTypes()
    {
        QStringList notes;
        QJsonObject o{{QStringLiteral("services"), QJsonObject{{QStringLiteral("a"), true}, {QStringLiteral("b"), 1}}},
                      {QStringLiteral("swappiness"), QStringLiteral("10; reboot")},
                      {QStringLiteral("cpu_governor"), QStringLiteral("performance")}};
        proto::Overrides ov = proto::Overrides::fromJson(o, &notes);
        QCOMPARE(ov.services.size(), 1);
        QVERIFY(!ov.swappiness);
        QCOMPARE(*ov.cpuGovernor, QStringLiteral("performance"));
        QCOMPARE(notes.size(), 2);
    }

    // ── Apply script ────────────────────────────────────────────────────────

    void scriptStartsServices()
    {
        ApplyRequest r = request();
        r.servicesToStart << QStringLiteral("docker.service");
        const QString s = buildApplyScript(r);
        QVERIFY(s.contains(QStringLiteral("citadel_start_unit docker.service")));
        QVERIFY(s.contains(QStringLiteral("systemctl start")));
    }

    void scriptStopsServices()
    {
        ApplyRequest r = request();
        r.servicesToStop << QStringLiteral("docker.service");
        const QString s = buildApplyScript(r);
        QVERIFY(s.contains(QStringLiteral("citadel_stop_unit docker.service")));
        QVERIFY(s.contains(QStringLiteral("systemctl stop")));
    }

    void scriptWithTweaks()
    {
        ApplyRequest r = request();
        r.account = DesktopAccount{1000, 1000, QStringLiteral("u"), QStringLiteral("/home/u")};
        r.processesToStart << proc(QStringLiteral("test_proc"), QStringLiteral("test\\.py"), QStringLiteral("python3 test.py"));
        r.tweaks.swappiness = 10;
        r.tweaks.thpMode = QStringLiteral("always");
        const QString s = buildApplyScript(r);
        QVERIFY(s.contains(QStringLiteral("vm.swappiness=10")));
        QVERIFY(s.contains(QStringLiteral("transparent_hugepage")));
        QVERIFY(s.contains(QStringLiteral("bash -c 'python3 test.py'")));
        // The "already running?" check uses the configured pattern, not the id
        QVERIFY(s.contains(QStringLiteral("citadel_pids 'test\\.py'")));
    }

    void correctiveScriptSkipsTuning()
    {
        ApplyRequest r = request();
        r.servicesToStop << QStringLiteral("avahi-daemon.service");
        r.tweaks.swappiness = 10;
        r.fullApply = false;
        const QString s = buildApplyScript(r);
        QVERIFY(!s.contains(QStringLiteral("CITADEL ORCHESTRATION STARTING")));
        QVERIFY(!s.contains(QStringLiteral("sysctl")));
        QVERIFY(s.contains(QStringLiteral("citadel_stop_unit avahi-daemon.service")));
    }

    void stopHandlesSocketActivation()
    {
        ApplyRequest r = request();
        r.servicesToStop << QStringLiteral("docker.service");
        const QString s = buildApplyScript(r);
        QVERIFY(s.contains(QStringLiteral("TriggeredBy")));
        QVERIFY(s.contains(QStringLiteral("systemctl mask --runtime")));
        QVERIFY(s.contains(QStringLiteral("systemctl unmask --runtime")));  // the start path lifts it
    }

    void fullApplyHasNoDestructiveCommands()
    {
        for (bool stealth : {false, true}) {
            ApplyRequest r = request();
            r.tweaks.gpuPerformance = true;
            r.tweaks.stealthMode = stealth;
            r.tweaks.swappiness = 10;
            const QString s = buildApplyScript(r);
            for (const char* bad : {"drop_caches", "fstrim", "aa-enforce", "image prune", "apt-get clean",
                                    "daemon-reload", "modprobe", "zfs snapshot", "zpool scrub", "remount,size",
                                    "systemctl start tlp",
                                    "/tmp/", "mount -t"})  // root stays out of folders anyone can write to
                QVERIFY2(!s.contains(QLatin1String(bad)), bad);
            QVERIFY(!s.split(u'\n').contains(QStringLiteral("set -e")));
        }
    }

    void fullApplyKeepsEveryTuningStep()
    {
        ApplyRequest r = request();
        r.tweaks.gpuPerformance = true;
        r.tweaks.cpuShielding = true;
        r.tweaks.stealthMode = true;
        r.tweaks.clearRamOnExit = true;
        r.tweaks.cpuGovernor = QStringLiteral("performance");
        const QString s = buildApplyScript(r);
        for (const char* step : {"scaling_governor", "energy_performance_preference", "cpuset.cpus", "smp_affinity_list",
                                 "queue/scheduler", "drop_caches", "vm.dirty_ratio", "pcie_aspm", "power/control",
                                 "vm.swappiness", "transparent_hugepage/defrag",
                                 "max_user_watches", "power_dpm_force_performance_level", "802-3-ethernet.cloned-mac-address",
                                 "--to-ports 9040", "--dport 22", "rfkill block bluetooth", "oom_score_adj",
                                 "ionice -c 2"})
            QVERIFY2(s.contains(QLatin1String(step)), step);
    }

    void usbAutosuspendNotForcedOutsideGaming()
    {
        ApplyRequest r = request();
        r.tweaks.gpuPerformance = false;
        for (const QString& line : buildApplyScript(r).split(u'\n'))
            QVERIFY2(!(line.contains(QLatin1String("usb")) && line.contains(QLatin1String("echo auto"))), qPrintable(line));
    }

    void iptablesRulesDoNotStack()
    {
        ApplyRequest r = request();
        r.tweaks.stealthMode = true;
        for (const QString& line : buildApplyScript(r).split(u'\n'))
            if (line.contains(QLatin1String("iptables")) && line.contains(QLatin1String(" -A ")))
                QVERIFY2(line.contains(QLatin1String(" -C ")), qPrintable(line));
        r.tweaks.stealthMode = false;
        QVERIFY(buildApplyScript(r).contains(QStringLiteral("while iptables -t nat -D OUTPUT")));
    }

    // The firewall part for real, in a network of its own (see the script)
    void redTeamLetsNothingAroundTor()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto save = [&](const char* name, bool stealth, const char* from, const char* to) {
            ApplyRequest r = request();
            r.tweaks.stealthMode = stealth;
            const QString s = buildApplyScript(r);
            const int a = s.indexOf(QLatin1String(from)), b = s.indexOf(QLatin1String(to), qMax(a, 0));
            QFile f(dir.filePath(QLatin1String(name)));
            return a >= 0 && b > a && f.open(QIODevice::WriteOnly) && f.write(s.mid(a, b - a).toUtf8()) > 0;
        };
        QVERIFY(save("apply.sh", true, "echo \"Network: Transparent Tor", "if bt=$(rfkill list"));
        QVERIFY(save("remove.sh", false, "for ipt in iptables", "if [ -e \"$CITADEL_KEEP/bt-blocked\""));
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(QStringLiteral("unshare"),
                {QStringLiteral("--user"), QStringLiteral("--map-root-user"), QStringLiteral("--net"), QStringLiteral("python3"),
                 QStringLiteral(CITADEL_SOURCE_DIR "/tests/redteam_net.py"), dir.filePath(QStringLiteral("apply.sh")),
                 dir.filePath(QStringLiteral("remove.sh"))});
        const bool ended = p.waitForFinished(60000);
        const QByteArray out = p.readAll();
        // The script prints "ok" or "FAIL" for each check once its network is up
        if (!out.contains("ok  ") && !out.contains("FAIL"))
            QSKIP(qPrintable(QStringLiteral("no private network here: ") + QString::fromUtf8(out).trimmed()));
        QVERIFY2(ended && p.exitCode() == 0, out.constData());
    }

    // ── Tor's ports, set up by the installers ───────────────────────────────

    void torSetupAddsOnlyMissingPorts_data()
    {
        QTest::addColumn<QByteArray>("before");
        QTest::addColumn<QStringList>("added");  // no entries: the file must not change
        QTest::addColumn<bool>("ok");
        const QString trans = QStringLiteral("TransPort 127.0.0.1:9040"), dns = QStringLiteral("DNSPort 127.0.0.1:5353");
        QTest::newRow("neither") << QByteArray("SocksPort 0\n") << QStringList{trans, dns} << true;
        QTest::newRow("no newline at the end") << QByteArray("SocksPort 0") << QStringList{trans, dns} << true;
        QTest::newRow("both") << QByteArray("SocksPort 0\nTransPort 127.0.0.1:9040\nDNSPort 127.0.0.1:5353\n") << QStringList{} << true;
        QTest::newRow("both, written differently") << QByteArray("SocksPort 0\ntransport 9040 IsolateClientAddr # mine\nDNSPort localhost:5353\n")
                                                   << QStringList{} << true;
        QTest::newRow("one of them") << QByteArray("SocksPort 0\nTransPort 9040\n") << QStringList{dns} << true;
        QTest::newRow("commented out") << QByteArray("SocksPort 0\n#TransPort 9040\n#DNSPort 5353\n") << QStringList{trans, dns} << true;
        QTest::newRow("another port") << QByteArray("SocksPort 0\nTransPort 19040\nDNSPort 5353\n") << QStringList{trans} << true;
        QTest::newRow("switched off on purpose") << QByteArray("SocksPort 0\nTransPort 0\n") << QStringList{} << false;
        QTest::newRow("broken already") << QByteArray("NoSuchOption 1\n") << QStringList{} << false;
    }

    void torSetupAddsOnlyMissingPorts()
    {
        QFETCH(QByteArray, before);
        QFETCH(QStringList, added);
        QFETCH(bool, ok);
        QTemporaryDir dir;
        const QString torrc = dir.filePath(QStringLiteral("torrc"));
        // Tor's answers for these files; then the same with the real one, where it is installed
        const QString fakeTor = QStringLiteral(R"BASH(
while [ $# -gt 0 ]; do case "$1" in -f) f=$2; shift ;; --dump-config) dump=1; shift ;; esac; shift; done
! grep -q '^NoSuch' "$f" || exit 1
! { grep -qx 'TransPort 0' "$f" && [ "$(grep -c '^TransPort' "$f")" -gt 1 ]; } || exit 1
[ -z "$dump" ] || sed -E 's/ *#.*//; s/^transport/TransPort/' "$f")BASH");
        for (bool real : {false, true}) {
            if (real && QStandardPaths::findExecutable(QStringLiteral("tor")).isEmpty())
                break;
            QHash<QString, QString> fakes{{QStringLiteral("systemctl"), QStringLiteral("exit 3")}};
            if (!real)
                fakes.insert(QStringLiteral("tor"), fakeTor);
            QVERIFY(writeFile(torrc, before));
            BashRun run = torSetup(torrc, fakes);
            QVERIFY2((run.code == 0) == ok, qPrintable(run.out + run.err));
            const QByteArray after = readRaw(torrc);
            if (added.isEmpty()) {
                QCOMPARE(after, before);
                QCOMPARE(run.err.isEmpty(), ok);  // says why when it could not
                continue;
            }
            QVERIFY(after.startsWith(before));
            QStringList lines = QString::fromUtf8(after.mid(before.size())).split(u'\n', Qt::SkipEmptyParts);
            QVERIFY(lines.takeFirst().startsWith(u'#'));
            QCOMPARE(lines, added);
            // Installing again adds nothing
            QCOMPARE(torSetup(torrc, fakes).code, 0);
            QCOMPARE(readRaw(torrc), after);
        }
    }

    void torSetupReloadsOnlyARunningTorThatChanged()
    {
        QTemporaryDir dir;
        const QString torrc = dir.filePath(QStringLiteral("torrc"));
        const QString log = dir.filePath(QStringLiteral("log"));
        const QHash<QString, QString> fakes{
            {QStringLiteral("tor"), QStringLiteral("case \"$*\" in *--dump-config*) cat \"$4\" ;; esac")},
            {QStringLiteral("systemctl"), QStringLiteral("[ \"$1\" != is-active ] || exit \"$INACTIVE\"\necho \"$*\" >> \"$LOG\"")}};
        auto reloads = [&](const char* inactive) {
            torSetup(torrc, fakes, {{QStringLiteral("INACTIVE"), QLatin1String(inactive)}, {QStringLiteral("LOG"), log}});
            return readTextFile(log).trimmed();
        };
        QVERIFY(writeFile(torrc, "SocksPort 0\n"));
        QCOMPARE(reloads("3"), QString());  // stopped: it reads the file when it starts
        QVERIFY(writeFile(torrc, "SocksPort 0\n"));
        QCOMPARE(reloads("0"), QStringLiteral("reload tor@default.service"));
        QFile::remove(log);
        QCOMPARE(reloads("0"), QString());  // ports already there
    }

    void torSetupWithoutTorIsNotAnError()
    {
        QTemporaryDir empty;
        QProcess p;
        QProcessEnvironment e;
        e.insert(QStringLiteral("PATH"), empty.path());
        p.setProcessEnvironment(e);
        p.start(QStandardPaths::findExecutable(QStringLiteral("bash")), {torSetupScript(), empty.filePath(QStringLiteral("torrc"))});
        QVERIFY(p.waitForFinished(10000));
        QCOMPARE(p.exitCode(), 0);
        QVERIFY(p.readAllStandardOutput().contains("Tor is not installed"));
        QVERIFY(QDir(empty.path()).isEmpty());
    }

    void composeStacksStopBeforeDocker()
    {
        ApplyRequest r = request();
        r.account = DesktopAccount{1234, 1234, QStringLiteral("ann"), QStringLiteral("/home/ann")};
        r.servicesToStop << QStringLiteral("docker.service");
        r.processesToKill << proc(QStringLiteral("compose-x"), QStringLiteral("x-db"), QStringLiteral("docker compose -f /x.yml up -d"),
                                  QStringLiteral("docker compose -f /x.yml stop"), QStringLiteral("compose"));
        const QString s = buildApplyScript(r);
        QVERIFY(s.indexOf(QStringLiteral("/x.yml stop")) >= 0);
        QVERIFY(s.indexOf(QStringLiteral("/x.yml stop")) < s.indexOf(QStringLiteral("citadel_stop_unit docker.service")));
    }

    // A compose file is the user's: ${HOME} in it means their home, and root must not act on it
    void composeStacksRunAsDesktopUser()
    {
        ApplyRequest r = request();
        r.account = DesktopAccount{1234, 1235, QStringLiteral("ann"), QStringLiteral("/home/ann")};
        const ProcessConfig stack = proc(QStringLiteral("compose-x"), QStringLiteral("x-db"),
                                         QStringLiteral("docker compose -f '/my x.yml' up -d"),
                                         QStringLiteral("docker compose -f '/my x.yml' stop"), QStringLiteral("compose"));
        r.processesToKill << stack;
        r.processesToStart << stack;
        r.fullApply = false;
        QTemporaryDir dir;
        const QString log = dir.filePath(QStringLiteral("log"));
        const QString docker = QStringLiteral("echo \"${AS:-root} $*\" >> \"$LOG\"; [ \"$1\" != compose ] || exit \"${RC:-0}\"");
        const QHash<QString, QString> fakes{{QStringLiteral("docker"), docker}, {QStringLiteral("setpriv"), kFakeSetpriv}};
        const BashRun ok = runWithFakes(buildApplyScript(r), fakes, {{QStringLiteral("LOG"), log}});
        QVERIFY2(ok.code == 0, qPrintable(ok.out + ok.err));
        QCOMPARE(readTextFile(log).trimmed(), QStringLiteral("1234:1235 compose -f /my x.yml stop\n1234:1235 compose -f /my x.yml up -d"));

        r.processesToKill.clear();
        const BashRun bad = runWithFakes(buildApplyScript(r), fakes, {{QStringLiteral("LOG"), log}, {QStringLiteral("RC"), QStringLiteral("1")}});
        QCOMPARE(bad.code, 1);
        QVERIFY2(bad.err.contains(QStringLiteral("FAILED: start compose-x")), qPrintable(bad.err));
    }

    void composeStacksNeverRunAsRootByDefault()
    {
        ApplyRequest r = request();  // no desktop account
        const ProcessConfig stack = proc(QStringLiteral("compose-x"), QStringLiteral("x-db"), QStringLiteral("docker compose -f /x.yml up -d"),
                                         QStringLiteral("docker compose -f /x.yml stop"), QStringLiteral("compose"));
        r.processesToKill << stack;
        r.processesToStart << stack;
        r.fullApply = false;
        const QString s = buildApplyScript(r);
        QVERIFY(!s.contains(QStringLiteral("/x.yml")));
        QVERIFY(s.contains(QStringLiteral("grep -E x-db | xargs -r docker stop")));  // still stopped, by name
        QVERIFY(s.contains(QStringLiteral("citadel_fail 'start compose-x: no desktop user")));
    }

    void hostProcessesRunAsDesktopUser()
    {
        QTemporaryDir shadow;
        qputenv("CITADEL_USER", qgetenv("USER").isEmpty() ? QByteArray("root") : qgetenv("USER"));
        qputenv("SHADOW_ROOT", shadow.path().toUtf8());
        ApplyRequest r = applyRequestForThisHost();
        qunsetenv("CITADEL_USER");
        qunsetenv("SHADOW_ROOT");
        QVERIFY(r.account);
        r.processesToStart << proc(QStringLiteral("bot"), QStringLiteral("^bot$"), QStringLiteral("python3 -m bot"));
        r.processesToKill << defaultProcess(QStringLiteral("friday-hands"));
        r.fullApply = false;
        const QString s = buildApplyScript(r);
        const QString prefix = QStringLiteral("setpriv --reuid=%1 --regid=%2 --init-groups --reset-env env")
                                   .arg(r.account->uid)
                                   .arg(r.account->gid);
        QVERIFY(s.contains(QStringLiteral("setsid ") + prefix + u' '));
        QVERIFY(s.contains(QStringLiteral("XDG_RUNTIME_DIR=/run/user/%1 ").arg(r.account->uid)));
        QVERIFY(s.contains(QStringLiteral("bash -c 'python3 -m bot'")));
        QVERIFY(s.contains(QStringLiteral("bash -c 'systemctl --user stop friday-hands.service' || citadel_fail")));
        // User-owned code is only ever on the user's PYTHONPATH, never root's
        for (const QString& line : s.split(u'\n'))
            if (line.contains(shadow.path()))
                QVERIFY(line.contains(prefix));
        QVERIFY(!s.contains(QStringLiteral("export PYTHONPATH")));
    }

    void hostProcessesNeverRunAsRootByDefault()
    {
        ApplyRequest r = request();  // no desktop account
        const ProcessConfig bot = proc(QStringLiteral("bot"), QStringLiteral("^bot$"), QStringLiteral("python3 -m bot"),
                                       QStringLiteral("pkill bot"));
        r.processesToStart << bot;
        r.processesToKill << bot;
        r.fullApply = false;
        const QString s = buildApplyScript(r);
        QVERIFY(!s.contains(QStringLiteral("python3 -m bot")));
        QVERIFY(!s.contains(QStringLiteral("pkill bot")));
        QVERIFY(s.contains(QStringLiteral("citadel_fail 'start bot: no desktop user")));
        QVERIFY(s.contains(QStringLiteral("citadel_fail 'stop bot: no desktop user")));
    }

    void composeStopSurvivesMissingComposeFile()
    {
        ApplyRequest r = request();
        r.account = DesktopAccount{1234, 1234, QStringLiteral("ann"), QStringLiteral("/home/ann")};
        r.processesToKill << proc(QStringLiteral("compose-x"), QStringLiteral("x-db"),
                                  QStringLiteral("docker compose -f /gone/x.yml up -d"),
                                  QStringLiteral("docker compose -f /gone/x.yml stop"), QStringLiteral("compose"));
        r.fullApply = false;
        const QString script = buildApplyScript(r);
        QTemporaryDir dir;
        const QString log = dir.filePath(QStringLiteral("stopped"));
        const QString docker = QStringLiteral(
            "case \"$1\" in\n"
            "  compose) echo \"open /gone/x.yml: no such file or directory\" >&2; exit 1;;\n"
            "  ps) echo x-db-1; echo unrelated;;\n"
            "  stop) shift; echo \"$@\" >> \"$LOG\"; exit \"${STOP_RC:-0}\";;\n"
            "esac");
        const QHash<QString, QString> fakes{{QStringLiteral("docker"), docker}, {QStringLiteral("setpriv"), kFakeSetpriv}};
        BashRun ok = runWithFakes(script, fakes, {{QStringLiteral("LOG"), log}});
        QVERIFY2(ok.code == 0, qPrintable(ok.out + ok.err));
        QCOMPARE(readTextFile(log).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts),
                 QStringList{QStringLiteral("x-db-1")});  // by name, nothing else
        BashRun bad = runWithFakes(script, fakes, {{QStringLiteral("LOG"), log}, {QStringLiteral("STOP_RC"), QStringLiteral("1")}});
        QCOMPARE(bad.code, 1);
        QVERIFY(bad.err.contains(QStringLiteral("stop compose-x")));
    }

    void missingKernelFilesAreWrittenQuietly()
    {
        static const QRegularExpression leaky(QStringLiteral("echo [^|;]*> *\\S+ 2>/dev/null"));
        for (bool perf : {false, true}) {
            ApplyRequest r = request();
            r.tweaks.gpuPerformance = perf;
            r.tweaks.cpuShielding = perf;
            for (const QString& line : buildApplyScript(r).split(u'\n'))
                if (!line.startsWith(u'#'))
                    QVERIFY2(!leaky.match(line).hasMatch(), qPrintable(line));
        }
        ApplyRequest r = request();
        const ProcessConfig p = proc(QStringLiteral("p"), QStringLiteral("^nothing-matches-this$"), QString());
        r.processesToKill << p;
        r.processesToStart << p;
        r.fullApply = false;
        BashRun run = runWithFakes(buildApplyScript(r), {});
        QVERIFY2(run.code == 0, qPrintable(run.err));
        QVERIFY(!run.err.contains(QStringLiteral("No such file")));
    }

    void gpuPowerLimitAppliedOrReset()
    {
        ApplyRequest r = request();
        r.gpu = GpuVendor::Nvidia;
        r.tweaks.gpuPowerLimit = 150;
        QVERIFY(buildApplyScript(r).contains(QStringLiteral("nvidia-smi -pl 150 ")));
        r.fullApply = false;
        QVERIFY(!buildApplyScript(r).contains(QStringLiteral("nvidia-smi")));
        r.fullApply = true;
        r.tweaks.gpuPowerLimit.reset();
        QVERIFY(buildApplyScript(r).contains(QStringLiteral("power.default_limit")));

        r.gpu = GpuVendor::Amd;
        r.tweaks.gpuPowerLimit = 150;
        const QString s = buildApplyScript(r);
        QVERIFY(s.contains(QStringLiteral("want=150000000")));
        QVERIFY(!s.contains(QStringLiteral("$((watts")));
        r.tweaks.gpuPowerLimit.reset();
        QVERIFY(buildApplyScript(r).contains(QStringLiteral("\"${f}_default\"")));
    }

    void scriptExitCodeReflectsFailures()
    {
        ApplyRequest r = request();
        r.servicesToStart << QStringLiteral("fake.service");
        r.fullApply = false;
        const QString script = buildApplyScript(r);
        auto fake = [](const char* failOn) {
            return QStringLiteral("[ \"$1\" = \"%1\" ] && exit 1\nexit 0").arg(QLatin1String(failOn));
        };
        BashRun ok = runWithFakes(script, {{QStringLiteral("systemctl"), fake("never")}});
        QVERIFY2(ok.code == 0, qPrintable(ok.err));
        QVERIFY(ok.out.contains(QStringLiteral("RECONCILE_SUCCESS")));
        BashRun bad = runWithFakes(script, {{QStringLiteral("systemctl"), fake("start")}});
        QCOMPARE(bad.code, 1);
        QVERIFY(bad.out.contains(QStringLiteral("RECONCILE_FAILED")));
        QVERIFY(bad.err.contains(QStringLiteral("start fake.service")));
    }

    // ── Process detection ───────────────────────────────────────────────────

    void composeStackMatchedAgainstContainerNames()
    {
        const QStringList containers{QStringLiteral("poi-api-1"), QStringLiteral("friday-webui")};
        auto anyMatch = [&](const QString& pattern) {
            for (const QString& c : containers)
                if (patternMatches(pattern, c))
                    return true;
            return false;
        };
        QVERIFY(anyMatch(QStringLiteral("poi-api|poi-worker")));
        QVERIFY(!anyMatch(QStringLiteral("app-plandex")));
    }

    void findsHostProcessButNotSelf()
    {
        const QString marker = QStringLiteral("citadel_test_marker_%1").arg(getpid());
        QProcess* p = spawnNamed(marker);
        QVERIFY(ProcessTable::scan().find(marker).contains(static_cast<int>(p->processId())));
        reap(p);
        QVERIFY(!ProcessTable::scan().find(QStringLiteral("test_core")).contains(static_cast<int>(getpid())));
    }

    void containerisedProcessesIgnored()
    {
        ProcessTable t;
        t.addForTest(4242, QStringLiteral("python3 app.py"), true);
        t.addForTest(4243, QStringLiteral("python3 other.py"), false);
        QCOMPARE(t.find(QStringLiteral("python")), QList<int>{4243});
    }

    void hostPatternsMatchOnlyTheirProgram()
    {
        QSet<QString> hostIds;
        for (const auto& p : defaults())
            if (p.kind == u"process")
                hostIds.insert(p.id);
        QCOMPARE(hostIds, QSet<QString>(kHostPrograms.keyBegin(), kHostPrograms.keyEnd()));
        for (const auto& p : defaults()) {
            if (p.kind != u"process")
                continue;
            QVERIFY2(p.grep.startsWith(u'^'), qPrintable(p.id));
            for (const QString& cmd : kHostPrograms.value(p.id))
                QVERIFY2(patternMatches(p.grep, cmd), qPrintable(p.id + QStringLiteral(" should match ") + cmd));
            QStringList others = kBystanders;
            others << QStringLiteral("grep -E %1 log").arg(p.grep) << QStringLiteral("bash -c pgrep -f '%1'").arg(p.grep);
            for (const QString& cmd : others)
                QVERIFY2(!patternMatches(p.grep, cmd), qPrintable(p.id + QStringLiteral(" must not match ") + cmd));
        }
    }

    void killHelperUsesTheSamePatternSemantics()
    {
        // The root script's pgrep (POSIX ERE) agrees with ProcessTable (PCRE)
        const QString pattern = defaultProcess(QStringLiteral("friday-hands")).grep;
        QProcess* target = spawnNamed(kHostPrograms.value(QStringLiteral("friday-hands")).first());
        QProcess* bystander = spawnNamed(kBystanders.first());
        QProcess sh;
        sh.start(QStringLiteral("bash"), {QStringLiteral("-c"), scriptPrelude() + QStringLiteral("\ncitadel_pids ") + shellQuote(pattern)});
        sh.waitForFinished(10000);
        const QStringList pids = QString::fromUtf8(sh.readAllStandardOutput()).split(u'\n', Qt::SkipEmptyParts);
        const QList<int> ours = ProcessTable::scan().find(pattern);
        // A real friday-hands may be running on a dev machine and rightly match too
        QVERIFY(pids.contains(QString::number(target->processId())));
        QVERIFY(!pids.contains(QString::number(bystander->processId())));
        QVERIFY(ours.contains(static_cast<int>(target->processId())));
        QVERIFY(!ours.contains(static_cast<int>(bystander->processId())));
        reap(target);
        reap(bystander);
    }

    void liveStateHelpers()
    {
        QCOMPARE(selectedChoice(QStringLiteral("always [madvise] never")), QStringLiteral("madvise"));
        QCOMPARE(selectedChoice(QStringLiteral(" performance\n")), QStringLiteral("performance"));
        QCOMPARE(expandCpuList(QStringLiteral("0-3,8,10-11")), (QList<int>{0, 1, 2, 3, 8, 10, 11}));
        QVERIFY(expandCpuList(QString()).isEmpty());
    }

    void kernelProbeComparesAgainstProfile()
    {
        QTemporaryDir root;
        auto put = [&](const QString& rel, const QByteArray& v) {
            QDir().mkpath(QFileInfo(root.path() + rel).path());
            QFile f(root.path() + rel);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(v);
        };
        put(QStringLiteral("/sys/devices/system/cpu/online"), "0-3\n");
        put(QStringLiteral("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"), "performance\n");
        put(QStringLiteral("/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors"), "performance powersave\n");
        put(QStringLiteral("/sys/kernel/mm/transparent_hugepage/enabled"), "always madvise [never]\n");
        put(QStringLiteral("/proc/sys/vm/swappiness"), "60\n");
        put(QStringLiteral("/sys/fs/cgroup/system.slice/cpuset.cpus.effective"), "0-2\n");

        const Config c = loadConfig(QStringLiteral("/nonexistent/path.toml"));
        const ProfileConfig* gaming = c.profiles.find(QStringLiteral("Gaming"));
        QVERIFY(gaming);
        KernelProbe probe(root.path());
        QHash<QString, Knob> by;
        for (const Knob& k : probe.sample(&gaming->tweaks))
            by.insert(k.label, k);
        QCOMPARE(by.value(QStringLiteral("Governor")).status, Knob::Status::Match);
        QCOMPARE(by.value(QStringLiteral("Transparent hugepages")).status, Knob::Status::Match);
        QCOMPARE(by.value(QStringLiteral("Swappiness")).status, Knob::Status::Mismatch);  // Gaming wants 10
        QCOMPARE(by.value(QStringLiteral("Core shielding")).status, Knob::Status::Match);
        QCOMPARE(probe.shieldedCpus(), QList<int>{3});
        QCOMPARE(by.value(QStringLiteral("NUMA balancing")).status, Knob::Status::Absent);

        // No profile: nothing is judged
        for (const Knob& k : probe.sample(nullptr))
            QVERIFY(k.status == Knob::Status::Neutral || k.status == Knob::Status::Absent);
    }

    void describeProfileListsWhatItTouches()
    {
        const Config c = loadConfig(QStringLiteral("/nonexistent/path.toml"));
        const QString gaming = describeProfile(*c.profiles.find(QStringLiteral("Gaming")), c).join(u'\n');
        QVERIFY(gaming.contains(QStringLiteral("governor performance")));
        QVERIFY(gaming.contains(QStringLiteral("Stops: ")));
        QVERIFY(!gaming.contains(QStringLiteral("schedutil")));
        const QString balanced = describeProfile(*c.profiles.find(QStringLiteral("Balanced")), c).join(u'\n');
        QVERIFY(balanced.contains(QStringLiteral("Leaves alone: ")));
        QVERIFY(!balanced.contains(QStringLiteral("Starts: ")));
        QVERIFY(!balanced.contains(QStringLiteral("Stops: ")));
    }

    // ── Apply status ────────────────────────────────────────────────────────

    void failedApplySurvivesTheWire()
    {
        proto::SystemState s;
        s.apply.state = proto::ApplyStatus::State::Failed;
        s.apply.profile = QStringLiteral("Red Team");
        s.apply.stealth = true;
        s.apply.retrying = true;
        s.apply.failedSteps << QStringLiteral("Tor TCP redirect") << QStringLiteral("start snort.service");
        const QJsonObject json = QJsonDocument::fromJson(QJsonDocument(s.toJson()).toJson()).object();
        // A dashboard from before this field reads only active_profile: it must not see a failed mode there
        QVERIFY(json.value(QStringLiteral("active_profile")).toString().isEmpty());
        const proto::SystemState r = proto::SystemState::fromJson(json);
        QVERIFY(r.apply.state == proto::ApplyStatus::State::Failed);
        QCOMPARE(r.apply.profile, QStringLiteral("Red Team"));
        QVERIFY(r.apply.stealth);
        QVERIFY(r.apply.retrying);
        QCOMPARE(r.apply.failedSteps, s.apply.failedSteps);
    }

    void hubWithoutApplyStatusIsNotSuccess_data()
    {
        QTest::addColumn<QByteArray>("reply");
        QTest::newRow("older hub") << QByteArray(R"({"active_profile":"Red Team","uptime_seconds":5})");
        QTest::newRow("null") << QByteArray(R"({"active_profile":"Red Team","apply":null})");
        QTest::newRow("no state") << QByteArray(R"({"active_profile":"Red Team","apply":{"profile":"Red Team"}})");
        QTest::newRow("state of a newer hub") << QByteArray(R"({"active_profile":"Red Team","apply":{"state":"partial"}})");
        QTest::newRow("wrong type") << QByteArray(R"({"active_profile":"Red Team","apply":{"state":true}})");
    }

    void hubWithoutApplyStatusIsNotSuccess()
    {
        QFETCH(QByteArray, reply);
        const proto::SystemState s = proto::SystemState::fromJson(QJsonDocument::fromJson(reply).object());
        QVERIFY(s.apply.state == proto::ApplyStatus::State::Unknown);
        const ModeStatus m = describeMode(s, true);
        QVERIFY(m.level == ModeStatus::Level::Unknown);
        QCOMPARE(m.headline, QStringLiteral("RED TEAM UNCONFIRMED · ASSUME NO TOR"));
        QVERIFY(m.detail.contains(QLatin1String("does not report")));
    }

    void onlyASuccessfulApplyReadsAsTheMode()
    {
        using State = proto::ApplyStatus::State;
        proto::SystemState s;
        s.apply.state = State::Ok;
        s.apply.profile = s.activeProfile = QStringLiteral("Red Team");
        s.apply.stealth = true;
        QCOMPARE(describeMode(s).headline, QStringLiteral("RED TEAM MODE"));
        QVERIFY(describeMode(s).level == ModeStatus::Level::Ok);
        QVERIFY(describeMode(s).detail.isEmpty());

        s.activeProfile.clear();
        s.apply.state = State::Applying;
        QCOMPARE(describeMode(s).headline, QStringLiteral("APPLYING RED TEAM · ASSUME NO TOR"));
        QVERIFY(describeMode(s).level == ModeStatus::Level::Busy);

        s.apply.state = State::Failed;
        s.apply.failedSteps << QStringLiteral("Tor DNS redirect");
        QCOMPARE(describeMode(s).headline, QStringLiteral("RED TEAM FAILED · ASSUME NO TOR"));
        QVERIFY(describeMode(s).level == ModeStatus::Level::Failed);
        QVERIFY(describeMode(s).detail.contains(QLatin1String("Tor DNS redirect")));
        QVERIFY(describeMode(s).detail.contains(QLatin1String("not through Tor")));
        QVERIFY(!describeMode(s).detail.contains(QLatin1String("retrying")));
        s.apply.retrying = true;
        QVERIFY(describeMode(s).detail.contains(QLatin1String("retrying")));

        // Other modes say so too, without the Tor warning
        s.apply.profile = QStringLiteral("Gaming");
        s.apply.stealth = false;
        QCOMPARE(describeMode(s).headline, QStringLiteral("GAMING FAILED"));
        QVERIFY(!describeMode(s).detail.contains(QLatin1String("through Tor")));

        // No name to show: only the hub saying so means that nothing is applied
        s.apply = {};
        QCOMPARE(describeMode(s).headline, QStringLiteral("MODE UNKNOWN"));
        QVERIFY(describeMode(s).level == ModeStatus::Level::Unknown);
        s.apply.state = State::Idle;
        QCOMPARE(describeMode(s).headline, QStringLiteral("NO MODE APPLIED"));
        QVERIFY(describeMode(s).level == ModeStatus::Level::None);
    }

    void exposedMeansStealthThatIsNotKnownToBeInPlace()
    {
        using State = proto::ApplyStatus::State;
        for (State st : {State::Unknown, State::Applying, State::Failed, State::Ok}) {
            proto::SystemState s;
            s.apply.state = st;
            s.apply.profile = QStringLiteral("Red Team");
            QVERIFY(!describeMode(s).exposed);
            QCOMPARE(describeMode(s, true).exposed, st != State::Ok);  // known from the client's config
            s.apply.stealth = true;
            QCOMPARE(describeMode(s).exposed, st != State::Ok);        // reported by the hub
        }
        QVERIFY(!describeMode({}, true).exposed);
    }

    void failedResponseIsDescribedLikeAFailedMode()
    {
        const Config c = loadConfig(QStringLiteral("/nonexistent/path.toml"));
        proto::ProfileResponse r;
        r.message = QStringLiteral("Profile 'Red Team' FAILED to apply.");
        r.output = QStringLiteral("log\nFAILED: Tor DNS redirect");
        const ModeStatus m = describeFailure(*c.profiles.find(QStringLiteral("Red Team")), r);
        QVERIFY(m.level == ModeStatus::Level::Failed);
        QVERIFY(m.exposed);
        QCOMPARE(m.headline, QStringLiteral("RED TEAM FAILED · ASSUME NO TOR"));
        QVERIFY(m.detail.contains(QLatin1String("Tor DNS redirect")));
        // Refused before any script ran: the hub's message is the reason
        r.output.clear();
        r.message = QStringLiteral("Unknown profile 'Gaming'");
        const ModeStatus g = describeFailure(*c.profiles.find(QStringLiteral("Gaming")), r);
        QVERIFY(!g.exposed);
        QVERIFY(g.detail.contains(QLatin1String("Unknown profile 'Gaming'")));
    }

    void failedStepsComeFromTheScriptOutput()
    {
        QCOMPARE(failedSteps({false, QStringLiteral("x\nRECONCILE_FAILED: 2 step(s) failed\nFAILED: stop a.service\n"
                                                    "WARNING: b\nFAILED: Tor TCP redirect")}),
                 (QStringList{QStringLiteral("stop a.service"), QStringLiteral("Tor TCP redirect")}));
        // Died before it could name a step: the reason is still not empty
        QCOMPARE(failedSteps({false, QStringLiteral("some log\nApply timed out after 120s\n")}),
                 QStringList{QStringLiteral("Apply timed out after 120s")});
        QCOMPARE(failedSteps({false, QString()}), QStringList{QStringLiteral("the apply script did not run")});
        QVERIFY(failedSteps({true, QStringLiteral("FAILED: not really")}).isEmpty());
    }

    void retryDoesNotRepeatDisruptiveSteps()
    {
        ApplyRequest r = request();
        r.tweaks.stealthMode = true;
        r.tweaks.clearRamOnExit = true;
        QVERIFY(buildApplyScript(r).contains(QLatin1String("swapoff")));
        r.retry = true;
        const QString s = buildApplyScript(r);
        QVERIFY(!s.contains(QLatin1String("swapoff")));
        QVERIFY(!s.contains(QLatin1String("drop_caches")));
        QVERIFY(s.contains(QLatin1String("--to-ports 9040")));  // the Tor redirect is still attempted
        QProcess bash;
        bash.start(QStringLiteral("bash"), {QStringLiteral("-n")});  // parse only, runs nothing
        bash.write(s.toUtf8());
        bash.closeWriteChannel();
        QVERIFY(bash.waitForFinished(10000));
        QCOMPARE(bash.exitCode(), 0);
    }

    // ── Stealth: Tor start and undo across reboots ──────────────────────────

    void torStartsBeforeThePortsAreChecked()
    {
        FakeNet net;
        BashRun run = net.apply(true);
        QVERIFY2(run.code == 0, qPrintable(run.err));
        QVERIFY2(net.get("rules-iptables").contains(QLatin1String("--to-ports 9040")), qPrintable(net.get("rules-iptables")));
        QVERIFY(net.get("rules-iptables").contains(QLatin1String("--to-ports 5353")));
        const QStringList log = net.log();
        const int unmask = indexOfLine(log, "systemctl unmask --runtime tor@default.service");
        const int start = indexOfLine(log, "systemctl start tor@default.service");
        QVERIFY(unmask >= 0 && unmask < start);
        QVERIFY(start < indexOfLine(log, "REDIRECT"));
        QCOMPARE(indexOfLine(log, "snort"), -1);  // only Tor is brought forward
        QCOMPARE(indexOfLine(log, "sleep"), -1);  // ports open already: no waiting
    }

    void applyScriptStartsTorOnce()
    {
        ApplyRequest r = request();
        r.servicesToStart << QStringLiteral("snort.service") << QStringLiteral("tor@default.service");
        r.servicesToUnmask = r.servicesToStart;
        r.tweaks.stealthMode = true;
        const QString start = QStringLiteral("citadel_start_unit tor@default.service");
        QString s = buildApplyScript(r);
        QCOMPARE(s.count(start), 1);
        QVERIFY(s.indexOf(start) < s.indexOf(QLatin1String("Tor is not listening")));
        QCOMPARE(s.count(QLatin1String("citadel_start_unit snort.service")), 1);
        // Without the network step in the script, Tor starts with the other services
        r.fullApply = false;
        s = buildApplyScript(r);
        QCOMPARE(s.count(start), 1);
        r.fullApply = true;
        r.tweaks.stealthMode = false;
        QCOMPARE(buildApplyScript(r).count(start), 1);
    }

    void waitsForTorToOpenItsPorts()
    {
        FakeNet net;
        BashRun run = net.apply(true, false, {{QStringLiteral("TOR_SLOW"), QStringLiteral("5")}});
        QVERIFY2(run.code == 0, qPrintable(run.err));
        QVERIFY(indexOfLine(net.log(), "sleep") >= 0);
        QVERIFY(net.get("rules-iptables").contains(QLatin1String("--to-ports 9040")));
    }

    void torNotListeningStillFails_data()
    {
        QTest::addColumn<QString>("fault");
        QTest::newRow("never comes up") << QStringLiteral("TOR_BROKEN");
        QTest::newRow("no DNSPort") << QStringLiteral("NO_DNSPORT");
    }

    void torNotListeningStillFails()
    {
        QFETCH(QString, fault);
        FakeNet net;
        BashRun run = net.apply(true, false, {{fault, QStringLiteral("1")}});
        QCOMPARE(run.code, 1);
        QVERIFY2(run.err.contains(QLatin1String("FAILED: Tor is not listening")), qPrintable(run.err));
        QVERIFY(!net.get("rules-iptables").contains(QLatin1String("REDIRECT")));
        // Gives up after 10 s
        double waited = 0;
        for (const QString& l : net.log())
            if (l.startsWith(QLatin1String("sleep ")))
                waited += l.mid(6).toDouble();
        QVERIFY2(waited > 0 && waited <= 10, qPrintable(QString::number(waited)));
    }

    void whatTorCannotCarryIsBlockedOnlyWhileTorListens()
    {
        FakeNet net;
        net.apply(true, false, {{QStringLiteral("TOR_BROKEN"), QStringLiteral("1")}});
        QVERIFY(!net.has("CITADEL_TOR-iptables"));  // it refuses DNS that isn't redirected
        QVERIFY(!net.has("CITADEL_TOR-ip6tables"));
        QCOMPARE(net.apply(true).code, 0);
        QVERIFY(net.get("CITADEL_TOR-iptables").contains(QLatin1String("--uid-owner 999 -j RETURN")));
        if (QFile::exists(QStringLiteral("/proc/net/if_inet6")))
            QVERIFY(net.get("rules-ip6tables").contains(QLatin1String("CITADEL_TOR")));

        // Leaving: gone before a link reconnects, which needs IPv6 to get its address
        net.clearLog();
        BashRun run = net.apply(false);
        QVERIFY2(run.err.isEmpty(), qPrintable(run.err));
        const int gone = indexOfLine(net.log(), "iptables -D OUTPUT -j CITADEL_TOR");
        QVERIFY(gone >= 0 && gone < net.log().indexOf(QStringLiteral("up Wired")));
        for (const char* left : {"CITADEL_TOR-iptables", "CITADEL_TOR-ip6tables"})
            QVERIFY2(!net.has(left), left);
        QCOMPARE(net.get("rules-iptables") + net.get("rules-ip6tables"), QString());
    }

    void blockThatDoesNotGoInFailsTheApply()
    {
        FakeNet net;
        const BashRun run = net.apply(true, false, {{QStringLiteral("RESTORE_FAILS"), QStringLiteral("1")}});
        QVERIFY(run.code > 0);
        QVERIFY2(run.err.contains(QLatin1String("FAILED: block UDP outside Tor")), qPrintable(run.err));
    }

    void leavingStealthAfterRebootRestoresMacs()
    {
        FakeNet net;
        net.apply(true);
        QCOMPARE(net.mac("Cafe: guest"), QStringLiteral("random"));
        QCOMPARE(net.mac("Wired"), QStringLiteral("random"));
        // Two reboots, each restoring Red Team with the links already on `random`
        for (int i = 0; i < 2; ++i) {
            net.reboot();
            QCOMPARE(net.apply(true).code, 0);
        }
        net.reboot();
        net.clearLog();
        BashRun run = net.apply(false);
        QVERIFY2(run.err.isEmpty(), qPrintable(run.err));
        QCOMPARE(net.mac("Cafe: guest"), QStringLiteral("AA:BB:CC:00:11:22"));
        QCOMPARE(net.mac("Wired"), QString());
        QVERIFY(net.log().contains(QStringLiteral("up Cafe: guest")));
        // Forgotten once restored: a later change of the user's own is left alone
        net.setMac("Wired", "stable");
        net.clearLog();
        net.apply(false);
        QCOMPARE(net.mac("Wired"), QStringLiteral("stable"));
        QCOMPARE(indexOfLine(net.log(), "up "), -1);
    }

    void leavingStealthAfterRebootUnblocksBluetooth()
    {
        FakeNet net;
        net.apply(true);
        QCOMPARE(net.get("bt"), QStringLiteral("yes"));
        net.reboot();
        net.apply(true);
        net.reboot();
        net.apply(false);
        QCOMPARE(net.get("bt"), QStringLiteral("no"));
        // Forgotten once restored: a block of the user's own stays
        net.put("bt", "yes");
        net.apply(false);
        QCOMPARE(net.get("bt"), QStringLiteral("yes"));
        net.apply(true);
        net.reboot();
        net.apply(false);
        QCOMPARE(net.get("bt"), QStringLiteral("yes"));
    }

    void failedUndoIsTriedAgain()
    {
        FakeNet net;
        net.apply(true);
        BashRun run = net.apply(false, false, {{QStringLiteral("NM_DOWN"), QStringLiteral("1")}, {QStringLiteral("BT_STUCK"), QStringLiteral("1")}});
        QVERIFY(run.err.contains(QLatin1String("could not restore MAC setting of 'Wired'")));
        QVERIFY(run.err.contains(QLatin1String("Bluetooth")));
        run = net.apply(false);
        QVERIFY2(run.err.isEmpty(), qPrintable(run.err));
        QCOMPARE(net.mac("Cafe: guest"), QStringLiteral("AA:BB:CC:00:11:22"));
        QCOMPARE(net.mac("Wired"), QString());
        QCOMPARE(net.get("bt"), QStringLiteral("no"));
    }

    void undoSkipsDeletedAndUnusedConnections()
    {
        FakeNet net;
        net.apply(true);
        QFile::remove(net.dir.filePath(QStringLiteral("nm/Wired")));  // deleted in the meantime
        net.put("active", "lo\n");                                     // and out of range of the Wi-Fi
        net.clearLog();
        BashRun run = net.apply(false);
        QVERIFY2(run.err.isEmpty(), qPrintable(run.err));
        QCOMPARE(net.mac("Cafe: guest"), QStringLiteral("AA:BB:CC:00:11:22"));
        QCOMPARE(indexOfLine(net.log(), "up "), -1);  // would switch the user to that network
    }

    void eachLinkKeepsItsOwnOriginalMac()
    {
        // One name ends in the other: finding one must not count as having saved the other
        FakeNet net;
        net.put("devices", "wlan0:wifi:my home\nwlan1:wifi:home\n");
        net.put("active", "my home\nhome\n");
        net.setMac("my home", "stable");
        net.setMac("home", "permanent");
        net.apply(true);
        net.apply(false);
        QCOMPARE(net.mac("my home"), QStringLiteral("stable"));
        QCOMPARE(net.mac("home"), QStringLiteral("permanent"));
    }

    void retryAfterRebootLeavesRandomLinksUp()
    {
        FakeNet net;
        net.apply(true);
        net.reboot();
        // Restored at boot before Tor was ready, with the cable not plugged in yet
        net.put("devices", "wlan0:wifi:Cafe: guest\n");
        QCOMPARE(net.apply(true, false, {{QStringLiteral("TOR_BROKEN"), QStringLiteral("1")}}).code, 1);
        net.put("devices", "wlan0:wifi:Cafe: guest\neth0:ethernet:New\n");
        net.put("active", "Cafe: guest\nNew\n");
        net.setMac("New", "permanent");
        net.clearLog();
        BashRun run = net.apply(true, true);
        QVERIFY2(run.code == 0, qPrintable(run.err));
        QVERIFY(!net.log().contains(QStringLiteral("up Cafe: guest")));
        QVERIFY(net.log().contains(QStringLiteral("up New")));
        net.reboot();
        net.apply(false);
        QCOMPARE(net.mac("Cafe: guest"), QStringLiteral("AA:BB:CC:00:11:22"));
        QCOMPARE(net.mac("New"), QStringLiteral("permanent"));
        QCOMPARE(net.mac("Wired"), QString());
    }

    void valuesSavedByAnOlderHubAreStillRestored()
    {
        // Updated while Red Team was on: the originals are where the old script put them
        FakeNet net;
        net.put("run/mac", "Wired\t802-3-ethernet.cloned-mac-address\tstable\n");
        net.put("run/bt-blocked", "");
        net.setMac("Wired", "random");
        net.put("bt", "yes");
        net.apply(true);
        net.reboot();
        net.apply(false);
        QCOMPARE(net.mac("Wired"), QStringLiteral("stable"));
        QCOMPARE(net.get("bt"), QStringLiteral("no"));
    }

    void retryOnlySkipsLinksThatDidReconnect()
    {
        FakeNet net;
        net.put("devices", "eth0:ethernet:Wired\n");
        // "times brought up, steps failed"
        auto macStep = [&](bool retry, bool upWorks) {
            net.clearLog();
            const BashRun run = net.apply(true, retry, {{QStringLiteral("UP_FAILS"), upWorks ? QString() : QStringLiteral("1")}});
            return QStringLiteral("ups=%1 failures=%2").arg(net.log().count(QStringLiteral("up Wired"))).arg(run.code);
        };
        // The setting says "random" from here on, but the link never came back with it
        QCOMPARE(macStep(false, false), QStringLiteral("ups=1 failures=1"));
        QCOMPARE(net.mac("Wired"), QStringLiteral("random"));
        QCOMPARE(macStep(true, false), QStringLiteral("ups=1 failures=1"));
        QCOMPARE(macStep(true, true), QStringLiteral("ups=1 failures=0"));
        // Now it has: later retries leave it connected
        QCOMPARE(macStep(true, true), QStringLiteral("ups=0 failures=0"));
        // Choosing the mode again is not a retry, and a failure there counts again
        QCOMPARE(macStep(false, false), QStringLiteral("ups=1 failures=1"));
        QCOMPARE(macStep(true, true), QStringLiteral("ups=1 failures=0"));

        // Leaving Red Team brings the real MAC back (no attempt replaced the saved one),
        // so the record of random ones goes too
        QVERIFY(net.has("run/mac-up"));
        net.clearLog();
        QCOMPARE(net.apply(false).code, 0);
        QCOMPARE(net.log().count(QStringLiteral("up Wired")), 1);
        QCOMPARE(net.mac("Wired"), QString());
        QVERIFY(!net.has("run/mac-up"));

        // A record that outlived its random MAC must not make a retry skip the link
        net.put("run/mac-up", "Wired\n");
        QCOMPARE(macStep(true, true), QStringLiteral("ups=1 failures=0"));
    }

    void linkThatCannotBeRandomisedFailsTheApply()
    {
        FakeNet net;
        BashRun run = net.apply(true, false, {{QStringLiteral("NM_DOWN"), QStringLiteral("1")}});
        QCOMPARE(run.code, 2);
        QVERIFY2(run.err.contains(QLatin1String("FAILED: random MAC on wlan0")), qPrintable(run.err));
        // Its current setting can't be read either
        QFile::remove(net.dir.filePath(QStringLiteral("nm/Wired")));
        run = net.apply(true);
        QCOMPARE(run.code, 1);
        QVERIFY2(run.err.contains(QLatin1String("FAILED: random MAC on eth0")), qPrintable(run.err));
    }
};

QTEST_GUILESS_MAIN(TestCore)
#include "test_core.moc"
