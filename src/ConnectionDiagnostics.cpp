#include "ConnectionDiagnostics.h"
#include "ClientIdentity.h"
#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

namespace {
QString uuid() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
qint64 now() { return QDateTime::currentSecsSinceEpoch(); }
}

ConnectionDiagnostics::ConnectionDiagnostics(QObject* parent, QNetworkAccessManager* transport)
    : QObject(parent), http(transport ? transport : new QNetworkAccessManager(this))
{
    const QUrl base = ClientIdentity::backendBaseUrl();
    const auto root = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.scheme() != "https" || base.host().isEmpty() || root.isEmpty()) return;
    directory = QDir(root + "/diagnostics/" + base.host() + "-" + QString::number(base.port(443)));
    if (!directory.mkpath(".")) return;
    QFile consent(directory.filePath("failure-consent"));
    if (consent.open(QIODevice::ReadOnly) && consent.read(128) == ClientIdentity::clientVersion().toUtf8()) {
        const auto saved = consent.fileTime(QFile::FileModificationTime).toSecsSinceEpoch();
        if (saved <= now()) failuresUntil = saved + 604800;
    }
    QFile file(directory.filePath("installation"));
    if (file.open(QIODevice::ReadOnly)) {
        installation = QString::fromUtf8(file.read(36));
        file.close();
    }
    if (QUuid(installation).isNull()) {
        installation = uuid();
        if (file.open(QIODevice::WriteOnly)) file.write(installation.toUtf8());
    }
    connect(&timer, &QTimer::timeout, this, &ConnectionDiagnostics::pump);
    timer.start(5000);
    QTimer::singleShot(0, this, &ConnectionDiagnostics::pump);
}

QStringList ConnectionDiagnostics::files()
{
    auto entries = directory.entryInfoList({"*.json"}, QDir::Files | QDir::NoSymLinks, QDir::Time);
    QStringList result;
    qint64 bytes = 0;
    for (const auto& entry : entries) {
        bytes += entry.size();
        if (result.size() >= 500 || bytes > 1048576 || entry.lastModified().toSecsSinceEpoch() < now() - 2592000)
            directory.remove(entry.fileName());
        else result.prepend(entry.fileName());
    }
    return result;
}

void ConnectionDiagnostics::clear()
{
    failuresUntil = 0;
    directory.remove("failure-consent");
    policy = {};
    for (const auto& name : files()) directory.remove(name);
}

void ConnectionDiagnostics::pump()
{
    if (busy) return;
    const bool fetch = now() >= refresh;
    QByteArray payload;
    QString name;
    if (!fetch) {
        if (!policy.value("diagnosticsEnabled").toBool() || now() < retry) return;
        const auto queue = files();
        if (queue.isEmpty()) return;
        name = queue.first();
        QFile file(directory.filePath(name));
        if (!file.open(QIODevice::ReadOnly)) return;
        payload = file.read(32769);
        if (payload.size() > 32768 || !QJsonDocument::fromJson(payload).isObject()) {
            directory.remove(name);
            return;
        }
    }
    const auto path = fetch ? "/api/v1/client-diagnostics/policy" : "/api/v1/client-diagnostics/ingest";
    QNetworkRequest req(ClientIdentity::backendBaseUrl().resolved(QUrl(path)));
    ClientIdentity::apply(req);
    req.setTransferTimeout(8000);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    busy = true;
    auto* reply = fetch ? http->get(req) : http->post(req, payload);
    connect(reply, &QNetworkReply::finished, this, [this, reply, fetch, name] {
        reply->deleteLater();
        busy = false;
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto body = QJsonDocument::fromJson(reply->read(65536)).object();
        const auto status = body.value("status").toString();
        const int delay = reply->rawHeader("Retry-After").toInt();
        const auto id = QUuid(body.value("reportId").toString());
        const bool matches = !id.isNull() && id == QUuid(name.chopped(5));
        if (code == 401 || code == 403 || code == 404 || (code == 200 && status == "Disabled")) {
            refresh = now() + (code == 200 ? policy.value("policyCacheSeconds").toInt(3600) : 86400);
            clear();
        } else if (fetch) {
            policy = {};
            refresh = now() + (delay > 0 ? qMin(delay, 86400) : 900);
            if (code != 200) return;
            failuresUntil = 0;
            directory.remove("failure-consent");
            if (body.value("schemaVersion").toInt() != 1) return;
            refresh = now() + qBound(60, body.value("policyCacheSeconds").toInt(3600), 86400);
            if (!body.value("diagnosticsEnabled").toBool()) clear();
            else {
                policy = body;
                if (body.value("failureReportsEnabled").toBool()) {
                    failuresUntil = now() + 604800;
                    QSaveFile consent(directory.filePath("failure-consent"));
                    if (consent.open(QIODevice::WriteOnly)) {
                        consent.write(ClientIdentity::clientVersion().toUtf8());
                        consent.commit();
                    }
                }
            }
        } else if ((code == 200 && (status == "Accepted" || status == "Duplicate")
                       && matches)
                   || (code == 400 && matches && status == "Rejected") || code == 413) {
            directory.remove(name);
            backoff = 30;
            QTimer::singleShot(250, this, &ConnectionDiagnostics::pump);
        } else {
            retry = now() + (delay > 0 ? qMin(delay, 86400) : backoff);
            backoff = qMin(900, backoff * 2);
        }
    });
}

void ConnectionDiagnostics::begin(bool automatic, bool xray)
{
    session = uuid();
    attempt.clear();
    autoPick = automatic;
    isXray = xray;
    sample = QRandomGenerator::global()->generateDouble();
    sequence = previousServer = serverId = 0;
    uptime.invalidate();
    record("ConnectionRequested");
}

void ConnectionDiagnostics::selected(int server)
{
    previousServer = serverId;
    serverId = server;
    attempt = uuid();
    record("ConnectionAttemptStarted");
}

void ConnectionDiagnostics::established()
{
    if (!active() || connected()) return;
    record("ConnectionEstablished");
    uptime.start();
}

void ConnectionDiagnostics::lost()
{
    if (!connected()) return;
    record("ConnectionLost", "Unknown");
    uptime.invalidate();
}

void ConnectionDiagnostics::end(const QString& event, const QString& reason)
{
    record(event, reason);
    session.clear();
    uptime.invalidate();
}

int ConnectionDiagnostics::handshakeMs() const
{
    const int ms = policy.value("vpnHandshakeTimeoutMs").toInt();
    if (retries() < 0 || retries() > 10) return 0;
    if (!active() || !autoPick || isXray || now() >= refresh || !policy.value("automaticFailoverEnabled").toBool()
        || ms < 1000 || ms > 120000 || alternatives() < 1 || alternatives() > 10
        || policy.value("maxRecoveryDurationSeconds").toInt() < 5 || policy.value("maxRecoveryDurationSeconds").toInt() > 600)
        return 0;
    return ms;
}

void ConnectionDiagnostics::record(const QString& event, const QString& reason)
{
    if (!active()) return;
    const bool user = reason == "UserCancelled";
    const bool failure = !reason.isEmpty() && !user;
    if (now() >= refresh || !policy.value("diagnosticsEnabled").toBool()) {
        if (!failure || now() >= failuresUntil) return;
    } else if (failure ? !policy.value("failureReportsEnabled").toBool()
        : !policy.value("connectionReportsEnabled").toBool() || sample >= policy.value("successfulSessionSampleRate").toDouble()) return;
    const QString id = uuid();
    QJsonObject connection{{"selectionMode", autoPick ? "Automatic" : "Manual"}, {"protocol", isXray ? "Xray" : "OpenVPN"}};
    if (serverId > 0) connection.insert("serverId", serverId);
    if (connected()) connection.insert("connectedDurationMs", uptime.elapsed());
    QJsonObject report{{"schemaVersion", 1}, {"reportId", id}, {"connectionSessionId", session},
        {"sequenceNumber", ++sequence}, {"installationId", installation}, {"eventType", event},
        {"occurredAtUtc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {"client", QJsonObject{{"platform", "Linux"}, {"version", ClientIdentity::clientVersion()}}},
        {"connection", connection}};
    if (previousServer > 0 && previousServer != serverId)
        report.insert("recovery", QJsonObject{{"originalServerId", previousServer}, {"newServerId", serverId},
            {"recovered", event == "FailoverSucceeded" || connected()}});
    if (!attempt.isEmpty()) report.insert("attemptId", attempt);
    if (!reason.isEmpty()) report.insert("failure", QJsonObject{{"reason", reason}, {"userInitiated", user}});
    QSaveFile file(directory.filePath(id + ".json"));
    const auto data = QJsonDocument(report).toJson(QJsonDocument::Compact);
    if (file.open(QIODevice::WriteOnly) && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
        && file.write(data) == data.size()) file.commit();
    files();
}
