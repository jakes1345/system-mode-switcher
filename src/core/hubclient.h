// Clients for the hub socket: async (Qt event loop) and blocking (CLI).
#pragma once

#include "core/protocol.h"

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <functional>

class QLocalSocket;

namespace citadel {

using HubReply = std::function<void(bool ok, const QJsonObject& result, const QString& error)>;

// One request on its own connection. `done` runs exactly once, on the caller's thread.
void hubRequest(QObject* context, const QString& method, const QJsonObject& params, int timeoutMs, HubReply done);

// Blocking request, for the CLI
bool hubRequestSync(const QString& method, const QJsonObject& params, int timeoutMs, QJsonObject* result,
                    QString* error);

// Live telemetry from the hub. Reconnects every 2 s while running; only holds
// a connection (and only makes the hub sample) between start() and stop().
class TelemetryStream : public QObject {
    Q_OBJECT
public:
    explicit TelemetryStream(QObject* parent = nullptr);
    ~TelemetryStream() override;

    void start(int intervalMs = 1000);
    void stop();
    bool isConnected() const { return m_connected; }

signals:
    void pulse(const citadel::proto::TelemetryPulse& p);
    void connectedChanged(bool connected);

private:
    void connectNow();
    void onReadyRead();
    void onDropped();
    void setConnected(bool c);

    QPointer<QLocalSocket> m_sock;
    QTimer m_retry;
    QByteArray m_buf;
    int m_interval = 1000;
    bool m_running = false;
    bool m_connected = false;
};

}  // namespace citadel
