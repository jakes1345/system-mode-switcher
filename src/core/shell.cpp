#include "core/shell.h"

#include <QFile>
#include <QProcess>
#include <QStandardPaths>

namespace citadel {

QString shellQuote(const QString& s)
{
    if (s.isEmpty())
        return QStringLiteral("''");
    bool safe = true;
    for (QChar c : s) {
        ushort u = c.unicode();
        bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_'
               || u == '@' || u == '%' || u == '+' || u == '=' || u == ':' || u == ',' || u == '.' || u == '/'
               || u == '-';
        if (!ok) {
            safe = false;
            break;
        }
    }
    if (safe)
        return s;
    QString escaped = s;
    escaped.replace(u'\'', QStringLiteral("'\"'\"'"));
    return u'\'' + escaped + u'\'';
}

RunResult runCommand(const QString& program, const QStringList& args, int timeoutMs, const QByteArray& stdinData)
{
    RunResult r;
    QProcess p;
    p.setProgram(program);
    p.setArguments(args);
    p.start();
    if (!p.waitForStarted(qMin(timeoutMs, 5000)))
        return r;
    r.started = true;
    if (!stdinData.isEmpty())
        p.write(stdinData);
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        r.timedOut = true;
        p.kill();
        p.waitForFinished(1000);
    }
    r.exitCode = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());
    return r;
}

QString readTextFile(const QString& path, qint64 maxBytes)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.read(maxBytes)).trimmed();
}

bool readIntFile(const QString& path, qint64* out)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    bool ok = false;
    qint64 v = f.read(64).trimmed().toLongLong(&ok);
    if (ok)
        *out = v;
    return ok;
}

bool onPath(const QString& program)
{
    return !QStandardPaths::findExecutable(program).isEmpty();
}

}  // namespace citadel
