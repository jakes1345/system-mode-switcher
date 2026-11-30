// citadel-hub — the root control-plane daemon (run by citadel-hub.service).
#include "core/config.h"
#include "core/logger.h"
#include "reconciler.h"
#include "server.h"

#include <QCoreApplication>
#include <QSocketNotifier>
#include <QThread>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

using namespace citadel;

namespace {

int g_sigPipe[2] = {-1, -1};

void onSignal(int)
{
    char c = 1;
    [[maybe_unused]] ssize_t n = ::write(g_sigPipe[1], &c, 1);
}

}  // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("citadel-hub"));
    QCoreApplication::setApplicationVersion(QStringLiteral(CITADEL_VERSION));
    log::init();

    // SIGTERM/SIGINT -> clean shutdown through the event loop
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, g_sigPipe) == 0) {
        auto* notifier = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(notifier, &QSocketNotifier::activated, &app, [] {
            char c;
            [[maybe_unused]] ssize_t n = ::read(g_sigPipe[0], &c, 1);
            QCoreApplication::quit();
        });
        std::signal(SIGTERM, onSignal);
        std::signal(SIGINT, onSignal);
    }

    const QString configPath = defaultConfigPath();
    const QString sysConfig = systemConfigPath();

    QThread recThread;
    recThread.setObjectName(QStringLiteral("reconciler"));
    // The server loads the trusted config; the reconciler starts from the same one
    auto* reconciler = new Reconciler(Config{});
    HubServer server(configPath, sysConfig, reconciler);
    reconciler->adoptConfig(server.config());
    reconciler->moveToThread(&recThread);
    QObject::connect(&recThread, &QThread::finished, reconciler, &QObject::deleteLater);
    recThread.start();
    QMetaObject::invokeMethod(reconciler, &Reconciler::startLoop, Qt::QueuedConnection);

    const QString sock = hubSocketPath();
    QString err;
    if (!server.listen(sock, HubServer::socketOwnerUid(configPath), &err)) {
        log::error(QStringLiteral("Hub"), QStringLiteral("cannot listen on %1: %2").arg(sock, err));
        recThread.quit();
        recThread.wait();
        return 1;
    }
    log::info(QStringLiteral("Hub"), QStringLiteral("citadel-hub %1 listening on %2").arg(QStringLiteral(CITADEL_VERSION), sock));
    server.restoreLastProfile();

    const int rc = app.exec();
    recThread.quit();
    recThread.wait(130000);  // let a running apply finish
    return rc;
}
