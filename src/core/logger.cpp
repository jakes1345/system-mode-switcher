#include "core/logger.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QMutex>
#include <cstdio>

namespace citadel::log {

namespace {

constexpr qint64 kMaxBytes = 5 * 1024 * 1024;
constexpr int kBackups = 3;

QMutex g_mutex;
QString g_path;

void rotate()
{
    QFile::remove(g_path + QStringLiteral(".%1").arg(kBackups));
    for (int i = kBackups - 1; i >= 1; --i)
        QFile::rename(g_path + QStringLiteral(".%1").arg(i), g_path + QStringLiteral(".%1").arg(i + 1));
    QFile::rename(g_path, g_path + QStringLiteral(".1"));
}

void write(const char* level, const QString& module, const QString& message)
{
    const QString line = QStringLiteral("[%1] [%2] [%3] %4\n")
                             .arg(QDateTime::currentDateTime().toString(Qt::ISODate), QLatin1String(level), module,
                                  message);
    const QByteArray bytes = line.toUtf8();
    QMutexLocker lock(&g_mutex);
    std::fwrite(bytes.constData(), 1, bytes.size(), stderr);
    std::fflush(stderr);
    if (g_path.isEmpty())
        return;
    QFile f(g_path);
    if (f.exists() && f.size() > kMaxBytes)
        rotate();
    if (f.open(QIODevice::Append))
        f.write(bytes);
}

}  // namespace

void init()
{
    QString dir = qEnvironmentVariable("CITADEL_LOG_DIR");
    if (dir.isEmpty())
        return;
    QDir().mkpath(dir);
    QMutexLocker lock(&g_mutex);
    g_path = dir + QStringLiteral("/citadel.log");
}

void info(const QString& module, const QString& message) { write("INFO", module, message); }
void warn(const QString& module, const QString& message) { write("WARNING", module, message); }
void error(const QString& module, const QString& message) { write("ERROR", module, message); }

}  // namespace citadel::log
