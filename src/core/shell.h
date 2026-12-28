// Small process/file helpers shared by the hub, dashboard and CLI.
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

namespace citadel {

// POSIX shell quoting, identical to Python's shlex.quote
QString shellQuote(const QString& s);

struct RunResult {
    bool started = false;
    bool timedOut = false;
    int exitCode = -1;
    QString out;
    QString err;
    bool ok() const { return started && !timedOut && exitCode == 0; }
};

// Run a program (no shell) and wait for it, killing it after timeoutMs.
RunResult runCommand(const QString& program, const QStringList& args, int timeoutMs = 5000,
                     const QByteArray& stdinData = QByteArray());

// Whole small file as trimmed text; empty on any error
QString readTextFile(const QString& path, qint64 maxBytes = 1 << 20);
// Integer content of a sysfs/procfs file
bool readIntFile(const QString& path, qint64* out);

// Program found on $PATH
bool onPath(const QString& program);

}  // namespace citadel
