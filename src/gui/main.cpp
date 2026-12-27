// obsidian-citadel — the dashboard, with a tray icon.
//
//   obsidian-citadel          open the dashboard (closing it quits)
//   obsidian-citadel --tray   tray icon only; the dashboard opens from the tray
//                             and closing it goes back to the tray
//
// One instance per user: starting it again shows the running dashboard.
#include "core/config.h"
#include "mainwindow.h"
#include "tray.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QPointer>
#include <unistd.h>

using namespace citadel;
using namespace citadel::gui;

namespace {

QString instanceSocket()
{
    QString dir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (dir.isEmpty())
        dir = QDir::tempPath();
    return QStringLiteral("%1/obsidian-citadel-%2.sock").arg(dir).arg(getuid());
}

// True if another instance took the message
bool forwardToRunningInstance(const QByteArray& msg)
{
    QLocalSocket s;
    s.connectToServer(instanceSocket());
    if (!s.waitForConnected(500))
        return false;
    s.write(msg);
    s.waitForBytesWritten(500);
    return true;
}

}  // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("obsidian-citadel"));
    QApplication::setApplicationDisplayName(QStringLiteral("Obsidian Citadel"));
    QApplication::setApplicationVersion(QStringLiteral(CITADEL_VERSION));
    QApplication::setDesktopFileName(QStringLiteral("obsidian-citadel"));
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/icon.png")));

    const bool trayMode = app.arguments().contains(QStringLiteral("--tray"));
    if (forwardToRunningInstance(trayMode ? "tray\n" : "show\n"))
        return 0;

    QFile qss(QStringLiteral(":/style.qss"));
    if (qss.open(QIODevice::ReadOnly))
        app.setStyleSheet(QString::fromUtf8(qss.readAll()));

    const Config config = loadConfig();
    if (!config.loadError.isEmpty())
        QMessageBox::critical(nullptr, QStringLiteral("Configuration Error"), config.loadError);

    MainWindow window(config);
    Tray tray(config);
    const bool haveTray = tray.isAvailable();
    if (haveTray)
        tray.show();
    // In tray mode the app lives on after the window closes
    const bool persistent = trayMode && haveTray;
    window.setHideOnClose(persistent);
    app.setQuitOnLastWindowClosed(!persistent);

    auto showWindow = [&window] {
        window.show();
        window.setWindowState((window.windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
        window.raise();
        window.activateWindow();
    };
    QObject::connect(&tray, &Tray::showDashboardRequested, &window, showWindow);
    QObject::connect(&tray, &Tray::quitRequested, &app, &QApplication::quit);
    // Whoever asks the hub first tells the other
    QObject::connect(&window, &MainWindow::hubStateFetched, &tray, &Tray::showHubState);
    QObject::connect(&tray, &Tray::hubStateFetched, &window, &MainWindow::showHubState);

    // Later launches hand over to this instance
    QLocalServer instance;
    QLocalServer::removeServer(instanceSocket());
    instance.listen(instanceSocket());
    QObject::connect(&instance, &QLocalServer::newConnection, &instance, [&instance, showWindow] {
        while (QLocalSocket* s = instance.nextPendingConnection()) {
            QPointer<QLocalSocket> guard(s);
            QObject::connect(s, &QLocalSocket::readyRead, s, [guard, showWindow] {
                if (guard && guard->readAll().startsWith("show"))
                    showWindow();
            });
            QObject::connect(s, &QLocalSocket::disconnected, s, &QObject::deleteLater);
        }
    });

    if (!persistent)
        showWindow();
    return app.exec();
}
