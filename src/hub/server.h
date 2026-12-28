// The hub's unix-socket server: set_profile, get_state, stream_telemetry.
#pragma once

#include "core/config.h"
#include "core/telemetry.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QLocalServer>
#include <QPointer>
#include <QTimer>
#include <optional>

class QLocalSocket;
class QThread;

namespace citadel {

class Reconciler;

class HubServer : public QObject {
    Q_OBJECT
public:
    // `reconciler` must live on its own thread (see Reconciler)
    HubServer(const QString& configPath, const QString& systemConfigPath, Reconciler* reconciler,
              QObject* parent = nullptr);
    ~HubServer() override;

    // Listen on a unix socket only `ownerUid` (and root) can connect to.
    // Filesystem permissions are the authentication: no TCP port at all.
    bool listen(const QString& path, std::optional<uint> ownerUid, QString* error);

    const Config& config() const { return m_config; }
    void reloadConfigIfChanged();
    // Re-apply the last profile a client asked for (kept across reboots); a
    // stealth profile that fails is retried until it works (see Reconciler)
    void restoreLastProfile();

    // Who may talk to the hub: $CITADEL_USER, else the owner of the directory
    // holding the config. nullopt = root only.
    static std::optional<uint> socketOwnerUid(const QString& configPath);

private:
    struct Client {
        QByteArray buf;
    };
    struct Subscriber {
        QPointer<QLocalSocket> sock;
        int id = 0;
        int intervalMs = 1000;
        qint64 lastSentMs = -1;
    };

    void onNewConnection();
    void onReadyRead(QLocalSocket* sock);
    void handle(QLocalSocket* sock, const QJsonObject& req);
    void handleSetProfile(QLocalSocket* sock, int id, const QJsonObject& params);
    // Resolve and apply a set_profile request; `done` runs on this thread
    void applyProfile(const QJsonObject& params, bool retryStealth, std::function<void(const proto::ProfileResponse&)> done);
    void handleGetState(QLocalSocket* sock, int id, const QJsonObject& params);
    void handleStream(QLocalSocket* sock, int id, const QJsonObject& params);
    void onSampleTick();
    void updateSampler();
    static void send(QLocalSocket* sock, const QJsonObject& msg);
    bool peerAllowed(QLocalSocket* sock) const;
    static std::optional<qint64> mtimeOf(const QString& path);

    QString m_configPath;
    QString m_systemConfigPath;
    Config m_config;
    std::optional<qint64> m_configMtime;
    std::optional<qint64> m_systemMtime;
    Reconciler* m_reconciler;
    QLocalServer m_server;
    std::optional<uint> m_ownerUid;
    QHash<QLocalSocket*, Client> m_clients;

    QList<Subscriber> m_subscribers;
    TelemetrySampler m_sampler;
    QTimer m_sampleTimer;
    QElapsedTimer m_clock;
};

}  // namespace citadel
