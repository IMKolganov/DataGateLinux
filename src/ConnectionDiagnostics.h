#pragma once
#include <QDir>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QTimer>

/// One sender on the Qt event loop. Never receives engine logs or account credentials.
class ConnectionDiagnostics final : public QObject {
public:
    explicit ConnectionDiagnostics(QObject* parent, QNetworkAccessManager* transport = nullptr);
    void begin(bool automatic, bool xray = false);
    void selected(int server);
    void established();
    void lost();
    void end(const QString& event, const QString& reason);
    void record(const QString& event, const QString& reason = {});
    int handshakeMs() const;
    int retries() const { return policy.value("sameServerRetryCount").toInt(-1); }
    int alternatives() const { return policy.value("maxAlternativeServers").toInt(); }
    int budgetMs() const { return policy.value("maxRecoveryDurationSeconds").toInt() * 1000; }
    bool xrayActive() const { return active() && isXray; }
    bool active() const { return !session.isEmpty(); }
    bool connected() const { return uptime.isValid(); }
private:
    friend class DiagnosticsTest;
    void pump();
    void clear();
    QStringList files();
    QNetworkAccessManager* const http;
    QTimer timer;
    QDir directory;
    QJsonObject policy;
    qint64 refresh = 0, retry = 0, failuresUntil = 0;
    int backoff = 30;
    bool busy = false, autoPick = false, isXray = false;
    QString session, attempt, installation;
    int sequence = 0, serverId = 0, previousServer = 0;
    double sample = 0;
    QElapsedTimer uptime;
};
