#include "core/hubclient.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QLocalSocket>
#include <memory>

namespace citadel {

namespace {

// Pulls one complete line out of buf; false when none is there yet
bool takeLine(QByteArray& buf, QByteArray* line)
{
    int nl = buf.indexOf('\n');
    if (nl < 0)
        return false;
    *line = buf.left(nl);
    buf.remove(0, nl + 1);
    return true;
}

bool parseReply(const QByteArray& line, QJsonObject* result, QString* error)
{
    QJsonParseError perr;
    QJsonDocument doc = QJsonDocument::fromJson(line, &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        *error = QStringLiteral("malformed reply from hub");
        return false;
    }
    QJsonObject o = doc.object();
    if (!o.value(QStringLiteral("ok")).toBool()) {
        *error = o.value(QStringLiteral("error")).toString(QStringLiteral("hub returned an error"));
        return false;
    }
    *result = o.value(QStringLiteral("result")).toObject();
    return true;
}

QString offlineMessage(const QString& sockErr)
{
    return QStringLiteral("cannot reach the hub at %1 (%2). Is citadel-hub.service running?")
        .arg(hubSocketPath(), sockErr);
}

}  // namespace

void hubRequest(QObject* context, const QString& method, const QJsonObject& params, int timeoutMs, HubReply done)
{
    auto* sock = new QLocalSocket(context);
    auto* timer = new QTimer(sock);
    auto buf = std::make_shared<QByteArray>();
    auto finished = std::make_shared<bool>(false);
    auto finish = [sock, done, finished](bool ok, const QJsonObject& result, const QString& error) {
        if (*finished)
            return;
        *finished = true;
        sock->disconnect();
        sock->abort();
        sock->deleteLater();
        done(ok, result, error);
    };

    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, sock, [finish] {
        finish(false, {}, QStringLiteral("timed out waiting for the hub"));
    });
    QObject::connect(sock, &QLocalSocket::connected, sock, [sock, method, params] {
        sock->write(proto::encodeLine(proto::request(1, method, params)));
    });
    QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buf, finish] {
        *buf += sock->readAll();
        QByteArray line;
        if (takeLine(*buf, &line)) {
            QJsonObject result;
            QString error;
            bool ok = parseReply(line, &result, &error);
            finish(ok, result, error);
        } else if (buf->size() > proto::kMaxLineBytes) {
            finish(false, {}, QStringLiteral("reply from hub too large"));
        }
    });
    QObject::connect(sock, &QLocalSocket::errorOccurred, sock, [sock, finish](QLocalSocket::LocalSocketError) {
        finish(false, {}, offlineMessage(sock->errorString()));
    });
    QObject::connect(sock, &QLocalSocket::disconnected, sock, [finish] {
        finish(false, {}, QStringLiteral("hub closed the connection"));
    });

    timer->start(timeoutMs);
    sock->connectToServer(hubSocketPath());
}

bool hubRequestSync(const QString& method, const QJsonObject& params, int timeoutMs, QJsonObject* result,
                    QString* error)
{
    QLocalSocket sock;
    sock.connectToServer(hubSocketPath());
    if (!sock.waitForConnected(3000)) {
        *error = offlineMessage(sock.errorString());
        return false;
    }
    sock.write(proto::encodeLine(proto::request(1, method, params)));
    sock.waitForBytesWritten(3000);
    QByteArray buf, line;
    QElapsedTimer t;
    t.start();
    while (!takeLine(buf, &line)) {
        int left = timeoutMs - static_cast<int>(t.elapsed());
        if (left <= 0) {
            *error = QStringLiteral("timed out waiting for the hub");
            return false;
        }
        if (!sock.waitForReadyRead(left)) {
            if (sock.state() != QLocalSocket::ConnectedState) {
                *error = QStringLiteral("hub closed the connection");
                return false;
            }
            continue;
        }
        buf += sock.readAll();
        if (buf.size() > proto::kMaxLineBytes) {
            *error = QStringLiteral("reply from hub too large");
            return false;
        }
    }
    return parseReply(line, result, error);
}

// ── TelemetryStream ─────────────────────────────────────────────────────────

TelemetryStream::TelemetryStream(QObject* parent) : QObject(parent)
{
    m_retry.setSingleShot(true);
    m_retry.setInterval(2000);
    connect(&m_retry, &QTimer::timeout, this, &TelemetryStream::connectNow);
}

TelemetryStream::~TelemetryStream() { stop(); }

void TelemetryStream::start(int intervalMs)
{
    m_interval = intervalMs;
    if (m_running)
        return;
    m_running = true;
    connectNow();
}

void TelemetryStream::stop()
{
    m_running = false;
    m_retry.stop();
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->abort();
        m_sock->deleteLater();
    }
    m_sock = nullptr;
    m_buf.clear();
    setConnected(false);
}

void TelemetryStream::connectNow()
{
    if (!m_running)
        return;
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->deleteLater();
    }
    m_buf.clear();
    m_sock = new QLocalSocket(this);
    connect(m_sock, &QLocalSocket::connected, this, [this] {
        m_sock->write(proto::encodeLine(proto::request(
            1, QStringLiteral("stream_telemetry"), {{QStringLiteral("interval_ms"), m_interval}})));
    });
    connect(m_sock, &QLocalSocket::readyRead, this, &TelemetryStream::onReadyRead);
    connect(m_sock, &QLocalSocket::disconnected, this, &TelemetryStream::onDropped);
    connect(m_sock, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) { onDropped(); });
    m_sock->connectToServer(hubSocketPath());
}

void TelemetryStream::onReadyRead()
{
    if (!m_sock)
        return;
    m_buf += m_sock->readAll();
    QByteArray line;
    while (takeLine(m_buf, &line)) {
        QJsonObject result;
        QString error;
        if (!parseReply(line, &result, &error))
            continue;
        setConnected(true);
        emit pulse(proto::TelemetryPulse::fromJson(result));
    }
    if (m_buf.size() > proto::kMaxLineBytes)
        onDropped();
}

void TelemetryStream::onDropped()
{
    setConnected(false);
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->deleteLater();
        m_sock = nullptr;
    }
    if (m_running && !m_retry.isActive())
        m_retry.start();
}

void TelemetryStream::setConnected(bool c)
{
    if (c == m_connected)
        return;
    m_connected = c;
    emit connectedChanged(c);
}

}  // namespace citadel
