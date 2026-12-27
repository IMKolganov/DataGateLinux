#include "VpnSession.h"
#include <QNetworkInterface>
#include "ClientIdentity.h"

#include "AppConfig.h"
#include "DatagateTr.h"
#include "DatagateUtils.h"
#include "UdpWssBridge.h"
#include "WssTcpBridge.h"

#if defined(DATAGATE_EMBEDDED_OPENVPN3) && !defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
#include "DatagateOvpn3Client.h"
#include <thread>
#endif

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QStringList>
#include <QTemporaryFile>
#include <QUrl>

Q_LOGGING_CATEGORY(lcVpn, "datagate.vpn")

namespace {

QString joinUrl(QString base, const QString& path)
{
    while (base.endsWith(QLatin1Char('/'))) {
        base.chop(1);
    }
    QString p = path;
    if (p.startsWith(QLatin1Char('/'))) {
        p = p.mid(1);
    }
    return base + QLatin1Char('/') + p;
}

// Do not ioctl(TUNSETIFF) in the DataGate process: only the openvpn child gets file capabilities
// (setcap). The GUI would always fail EPERM here even when /usr/sbin/openvpn is correctly capped.

bool logLooksLikeTunPermissionDenied(const QString& log)
{
    return log.contains(QStringLiteral("TUNSETIFF"), Qt::CaseInsensitive)
        && log.contains(QStringLiteral("Operation not permitted"), Qt::CaseInsensitive);
}

} // namespace

VpnSession::VpnSession(QObject* parent)
    : QObject(parent)
    , m_nam(new DatagateNetworkAccessManager(this))
    , m_tcpBridge(new WssTcpBridge(this))
    , m_udpBridge(new UdpWssBridge(this))
    , m_ovpn(new QProcess(this))
{
    handshake.setSingleShot(true);
    connect(&handshake, &QTimer::timeout, this, [this] {
        if (!diagnostics.handshakeMs() || diagnostics.connected() || !isOpenVpnEngineBusy() || m_disconnecting) return;
        const auto interfaces = QNetworkInterface::allInterfaces();
        const bool online = std::any_of(interfaces.begin(), interfaces.end(), [](const auto& nic) {
            const auto flags = nic.flags();
            return flags.testFlag(QNetworkInterface::IsRunning) && !flags.testFlag(QNetworkInterface::IsLoopBack)
                && nic.type() != QNetworkInterface::Virtual && !nic.addressEntries().isEmpty();
        });
        if (!online) {
            diagnostics.record("NetworkLost", "NetworkUnavailable");
            armHandshake();
            return;
        }
        diagnostics.record("ConnectionAttemptFailed", "VpnHandshakeTimeout");
        if (!recoveryBudget.isValid()) recoveryBudget.start();
        const int previous = m_server.serverId;
        recovering = true;
        disconnectVpnInternal(false, "catalog handshake timeout");
        if (!diagnostics.active() || isOpenVpnEngineBusy()) return;
        if (recoveryBudget.elapsed() >= diagnostics.budgetMs()) {
            diagnostics.end("RecoveryBudgetExhausted", "RecoveryBudgetExhausted");
            return;
        }
        if (tried.isEmpty() && retries < diagnostics.retries()) {
            ++retries;
            m_manualServerId = previous;
            diagnostics.record("ReconnectStarted");
        } else {
            tried.insert(previous);
            if (tried.size() > diagnostics.alternatives()) {
                diagnostics.end("RecoveryBudgetExhausted", "RecoveryBudgetExhausted");
                return;
            }
            switching = true;
            diagnostics.record("FailoverStarted");
        }
        recovering = true;
        m_connecting = true;
        m_userStopVpn = false;
        stepFetchServers();
    });
    connect(this, &VpnSession::errorMessage, this, [this] {
        handshake.stop();
        if (!m_disconnecting && diagnostics.active())
            diagnostics.end(diagnostics.connected() ? "ConnectionLost" : "ConnectionFailed", "Unknown");
    });
    connect(this, &VpnSession::vpnDown, this, [this] {
        if (recovering || m_userStopVpn || m_disconnecting) return;
        handshake.stop();
        if (diagnostics.active())
            diagnostics.end(diagnostics.connected() ? "ConnectionLost" : "ConnectionFailed", "EngineExited");
    });
    connect(m_ovpn, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
        &VpnSession::onOpenVpnFinished);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    connect(m_ovpn, &QProcess::errorOccurred, this, &VpnSession::onOpenVpnError);
#else
    connect(m_ovpn, QOverload<QProcess::ProcessError>::of(&QProcess::error), this, &VpnSession::onOpenVpnError);
#endif
    connect(m_ovpn, &QProcess::readyReadStandardOutput, this, [this]() {
        if (!m_ovpn) {
            return;
        }
        const QByteArray chunk = m_ovpn->readAllStandardOutput();
        if (chunk.isEmpty()) {
            return;
        }
        m_ovpnLogBuffer.append(chunk);
        // Stream complete lines into the UI journal (MergedChannels = stdout+stderr).
        while (true) {
            const int nl = m_ovpnLogBuffer.indexOf('\n');
            if (nl < 0) {
                break;
            }
            QByteArray raw = m_ovpnLogBuffer.left(nl);
            m_ovpnLogBuffer.remove(0, nl + 1);
            if (!raw.isEmpty() && raw.endsWith('\r')) {
                raw.chop(1);
            }
            const QString line = QString::fromUtf8(raw).trimmed();
            if (line.isEmpty()) {
                continue;
            }
            qCDebug(lcVpn).nospace() << "openvpn: " << line;
            if (line.endsWith("Initialization Sequence Completed")) tunnelEstablished();
            if (line.contains("AUTH_FAILED")) {
                handshake.stop();
                diagnostics.end("AuthenticationFailed", "AuthenticationFailed");
            }
            if (line.contains("SIGUSR1[soft") && diagnostics.connected()) {
                diagnostics.lost();
                armHandshake();
            }
            emit engineLog(line);
        }
    });

#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    m_ovpn3Helper = new QProcess(this);
    QObject::connect(m_ovpn3Helper, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
        [this](int exitCode, QProcess::ExitStatus st) {
            Q_UNUSED(st);
            m_ovpn3HelperOutBuf.append(m_ovpn3Helper->readAllStandardOutput());
            ovpn3HelperFlushProtocolLines();
            m_ovpn3HelperErrBuf.append(m_ovpn3Helper->readAllStandardError());

            stopBridges();
            if (m_ovpn3HelperProfile) {
                m_ovpn3HelperProfile->close();
                m_ovpn3HelperProfile->deleteLater();
                m_ovpn3HelperProfile = nullptr;
            }
            m_connecting = false;

            const QString errTail = QString::fromUtf8(m_ovpn3HelperErrBuf).trimmed();
            m_ovpn3HelperErrBuf.clear();

            if (!errTail.isEmpty() && !m_userStopVpn) {
                qCWarning(lcVpn).nospace() << "DataGateOvpn3Helper stderr:\n"
                                           << errTail;
            }

            if (exitCode != 0 && !m_userStopVpn) {
                const QString msg = errTail.isEmpty()
                    ? Datagate::tr("OpenVPN 3 helper exited with code %1.").arg(exitCode)
                    : Datagate::tr("OpenVPN 3 helper exited with code %1:\n%2").arg(exitCode).arg(errTail);
                if (!(m_ovpn3TunCapHintEmitted && msg.contains(QLatin1String("tun"), Qt::CaseInsensitive))) {
                    emit errorMessage(msg);
                }
            }

            const bool stoppedByUser = m_userStopVpn;
            m_userStopVpn = false;
            if (!stoppedByUser) {
                m_localProfileId.clear();
                emit vpnDown();
            }
        });
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QObject::connect(m_ovpn3Helper, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (m_userStopVpn) {
            return;
        }
        emit errorMessage(Datagate::tr("OpenVPN 3 helper process error: %1").arg(static_cast<int>(e)));
    });
#else
    QObject::connect(m_ovpn3Helper, QOverload<QProcess::ProcessError>::of(&QProcess::error), this,
        [this](QProcess::ProcessError e) {
            if (m_userStopVpn) {
                return;
            }
            emit errorMessage(Datagate::tr("OpenVPN 3 helper process error: %1").arg(static_cast<int>(e)));
        });
#endif
    QObject::connect(m_ovpn3Helper, &QProcess::readyReadStandardOutput, this, [this]() {
        if (!m_ovpn3Helper) {
            return;
        }
        m_ovpn3HelperOutBuf.append(m_ovpn3Helper->readAllStandardOutput());
        ovpn3HelperFlushProtocolLines();
    });
    QObject::connect(m_ovpn3Helper, &QProcess::readyReadStandardError, this, [this]() {
        if (!m_ovpn3Helper) {
            return;
        }
        m_ovpn3HelperErrBuf.append(m_ovpn3Helper->readAllStandardError());
    });
#endif
}

VpnSession::~VpnSession()
{
    disconnectVpnInternal(true, "~VpnSession (app exit, window closed, or MainWindow destroyed e.g. logout)");
}

void VpnSession::abortPendingReplies()
{
    if (m_activeReply) {
        m_activeReply->abort();
        m_activeReply.clear();
    }
}

bool VpnSession::isOpenVpnEngineBusy() const
{
#if defined(DATAGATE_EMBEDDED_OPENVPN3)
#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    if (m_ovpn3Helper && m_ovpn3Helper->state() != QProcess::NotRunning) {
        return true;
    }
#else
    if (m_ovpn3Thread && m_ovpn3Thread->joinable()) {
        return true;
    }
#endif
#endif
    return m_ovpn && m_ovpn->state() != QProcess::NotRunning;
}

bool VpnSession::beginConnectAttempt(const QString& openVpnExecutable)
{
    if (isOpenVpnEngineBusy()) {
        emit errorMessage(Datagate::tr("Disconnect the current OpenVPN session first."));
        return false;
    }
    if (m_connecting) {
        emit errorMessage(Datagate::tr("Connection already in progress."));
        return false;
    }
    // Drop orphans from previous GUI kill -9 / crashed sessions before starting a new client.
    DatagateUtils::releaseStaleDatagateVpnClients();
    abortPendingReplies();
    m_connecting = true;
    m_userStopVpn = false;
    m_localProfileId.clear();
    m_openVpnExe = DatagateUtils::resolvedOpenVpnExecutable(openVpnExecutable);
    return true;
}

void VpnSession::armHandshake()
{
    const int ms = diagnostics.handshakeMs();
    if (ms > 0) handshake.start(ms);
}

void VpnSession::tunnelEstablished()
{
    handshake.stop();
    if (switching) diagnostics.record("FailoverSucceeded");
    else if (retries > 0) diagnostics.record("ReconnectSucceeded");
    diagnostics.established();
    switching = recovering = false;
    recoveryBudget.invalidate();
    retries = 0;
    tried.clear();
}

void VpnSession::connectVpn(const QString& backendBaseUrl, const QString& bearerAccessToken,
    const QString& openVpnExecutable, bool autoPickServer, int manualServerId)
{
    if (!beginConnectAttempt(openVpnExecutable)) {
        return;
    }
    switching = recovering = false;
    retries = 0;
    recoveryBudget.invalidate();
    tried.clear();
    diagnostics.begin(autoPickServer);
    m_autoPickServer = autoPickServer;
    m_manualServerId = manualServerId;
    m_baseUrl = backendBaseUrl.trimmed();
    m_token = bearerAccessToken.trimmed();
    m_server = BestServer{};

    DatagateUtils::ensureInstallationId();
    const QString ext = DatagateUtils::externalIdFromJwt(m_token);
    if (ext.isEmpty()) {
        m_connecting = false;
        emit errorMessage(Datagate::tr("Could not read externalId from JWT (need sub, externalId, or nameid)."));
        return;
    }

    emit statusMessage(Datagate::tr("Requesting server list…"));
    stepFetchServers();
}

void VpnSession::connectLocalOvpn(const QString& ovpnText, const QString& displayName,
    const QString& openVpnExecutable, const QString& localProfileId)
{
    if (!beginConnectAttempt(openVpnExecutable)) {
        return;
    }
    handshake.stop();
    diagnostics.end("UserCancelled", "UserCancelled");
    recovering = switching = false;
    recoveryBudget.invalidate();
    m_baseUrl.clear();
    m_token.clear();
    m_commonName.clear();
    m_localProfileId = localProfileId.trimmed();
    m_server = BestServer{};
    m_server.name = displayName.trimmed().isEmpty() ? Datagate::tr("Local profile") : displayName.trimmed();

    const QString text = ovpnText;
    if (text.trimmed().isEmpty()) {
        m_connecting = false;
        emit errorMessage(Datagate::tr("OpenVPN profile is empty."));
        return;
    }
    const ParsedRemote remote = DatagateUtils::parseFirstRemoteFromOvpn(text);
    if (remote.host.isEmpty()) {
        m_connecting = false;
        emit errorMessage(Datagate::tr("No valid remote line found in the .ovpn file."));
        return;
    }

    emit statusMessage(Datagate::tr("Connecting to local profile: %1").arg(m_server.name));
    startOpenVpnEngine(text, /*useWssBridge=*/false);
}

void VpnSession::stepFetchServers()
{
    QUrl url(joinUrl(m_baseUrl, QStringLiteral("api/v3/open-vpn-servers/get-all-with-status")));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("Authorization", (QStringLiteral("Bearer ") + m_token).toUtf8());

    QNetworkReply* reply = m_nam->get(req);
    m_activeReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (m_activeReply != reply) return;
        m_activeReply.clear();
        if (!m_connecting) {
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            m_connecting = false;
            const int httpCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            QString detail = reply->errorString();
            if (httpCode > 0) {
                detail = QStringLiteral("HTTP %1 — %2").arg(httpCode).arg(detail);
            }
            qCWarning(lcVpn, "get-all-with-status failed: %s", qPrintable(detail));
            diagnostics.end("ServerSelectionFailed", "ServerListUnavailable");
            emit errorMessage(Datagate::tr("Servers: %1").arg(detail));
            return;
        }
        const QByteArray body = reply->readAll();
        std::optional<BestServer> best;
        if (recovering) {
            if (!diagnostics.handshakeMs() || recoveryBudget.elapsed() >= diagnostics.budgetMs()) {
                m_connecting = false;
                diagnostics.end("RecoveryBudgetExhausted", "RecoveryBudgetExhausted");
                emit vpnDown();
                return;
            }
            if (switching) best = DatagateUtils::nextRecoveryServer(body, tried);
            else best = DatagateUtils::pickServerByIdFromStatusJson(body, m_manualServerId);
            if (!best || !best->quotaExplicitlyGranted || best->isXray() || !best->isOnline) {
                m_connecting = false;
                const QString outcome = tried.size() > 1 ? "AllServersFailed" : "NoEligibleServers";
                diagnostics.end(outcome, outcome);
                emit vpnDown();
                return;
            }
            recovering = false;
        } else if (m_autoPickServer) {
            best = DatagateUtils::pickBestServerWinStyle(body);
        } else {
            best = DatagateUtils::pickServerByIdFromStatusJson(body, m_manualServerId);
            if (!best.has_value()) {
                m_connecting = false;
                emit errorMessage(
                    Datagate::tr("Server id %1 not found or is not connectable (refresh the list on Access).")
                        .arg(m_manualServerId));
                return;
            }
            if (best->isXray()) {
                m_connecting = false;
                emit errorMessage(Datagate::tr(
                    "This is an Xray (VLESS) server. Use Home → Choose server (Xray) or Access → Connect VLESS."));
                return;
            }
            if (!best->isAccessibleForUserQuotaPlan) {
                m_connecting = false;
                diagnostics.end("QuotaExceeded", "QuotaExceeded");
                emit errorMessage(Datagate::tr("This VPN server is not included in your quota plan."));
                return;
            }
        }
        if (!best.has_value()) {
            m_connecting = false;
            diagnostics.end("NoEligibleServers", "NoEligibleServers");
            emit errorMessage(Datagate::tr("No WSS-enabled servers available."));
            return;
        }
        m_server = *best;
        diagnostics.selected(m_server.serverId);
        emit statusMessage(Datagate::tr("Selected server: %1").arg(m_server.name));

        const QString installId = DatagateUtils::installationIdFromSettings();
        const QString ext = DatagateUtils::externalIdFromJwt(m_token);
        m_commonName = QStringLiteral("ldg-%1-%2-%3")
            .arg(m_server.serverId)
            .arg(ext)
            .arg(installId);

        stepTryDownload(/*afterCreate=*/false);
    });
}

void VpnSession::stepTryDownload(bool afterCreate)
{
    emit statusMessage(Datagate::tr("Downloading OpenVPN profile…"));

    QUrl url(joinUrl(m_baseUrl, QStringLiteral("api/open-vpn-files/download-file-by-cn")));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("Authorization", QByteArrayLiteral("Bearer ") + m_token.toUtf8());

    QJsonObject body;
    body.insert(QStringLiteral("vpnServerId"), m_server.serverId);
    body.insert(QStringLiteral("commonName"), m_commonName);
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    QNetworkReply* reply = m_nam->post(req, payload);
    m_activeReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, afterCreate]() {
        reply->deleteLater();
        if (m_activeReply != reply) return;
        m_activeReply.clear();
        if (!m_connecting) {
            return;
        }
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();

        if (reply->error() != QNetworkReply::NoError && code == 0) {
            m_connecting = false;
            emit errorMessage(Datagate::tr("Download .ovpn: %1").arg(reply->errorString()));
            return;
        }

        if (code == 200) {
            QJsonParseError jerr{};
            const QJsonDocument doc = QJsonDocument::fromJson(raw, &jerr);
            if (jerr.error != QJsonParseError::NoError || !doc.isObject()) {
                m_connecting = false;
                emit errorMessage(Datagate::tr("Invalid JSON while loading profile."));
                return;
            }
            const QJsonObject root = doc.object();
            const QJsonObject data = root.value(QStringLiteral("data")).toObject();
            const QString b64 = data.value(QStringLiteral("content")).toString();
            if (b64.isEmpty()) {
                m_connecting = false;
                emit errorMessage(Datagate::tr("Response has no content (base64)."));
                return;
            }
            const QByteArray ovpnBytes = QByteArray::fromBase64(b64.toUtf8());
            const QString configText = QString::fromUtf8(ovpnBytes);
            stepStartBridgeAndOpenVpn(configText);
            return;
        }

        if ((code == 404 || code == 400) && !afterCreate) {
            const QString txt = QString::fromUtf8(raw);
            const bool notFound = code == 404
                || (txt.contains(QStringLiteral("not found"), Qt::CaseInsensitive)
                    && txt.contains(QStringLiteral("success"), Qt::CaseInsensitive));
            if (notFound) {
                stepCreateOnServer();
                return;
            }
        }

        m_connecting = false;
        emit errorMessage(Datagate::tr("Profile download failed (HTTP %1). %2").arg(code).arg(QString::fromUtf8(raw)));
    });
}

void VpnSession::stepCreateOnServer()
{
    emit statusMessage(Datagate::tr("Creating profile on server…"));

    QUrl url(joinUrl(m_baseUrl, QStringLiteral("api/open-vpn-files/add-with-token")));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setRawHeader("Authorization", QByteArrayLiteral("Bearer ") + m_token.toUtf8());

    const QString ext = DatagateUtils::externalIdFromJwt(m_token);
    const QString installId = DatagateUtils::installationIdFromSettings();

    QJsonObject body;
    body.insert(QStringLiteral("vpnServerId"), m_server.serverId);
    body.insert(QStringLiteral("commonName"), m_commonName);
    body.insert(QStringLiteral("externalId"), ext);
    const QString appVer = QCoreApplication::applicationVersion().trimmed();
    body.insert(QStringLiteral("issuedTo"),
        QStringLiteral("datagate linux app %1 user %2 device %3")
            .arg(appVer.isEmpty() ? QStringLiteral("unknown") : appVer, ext, installId));
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    QNetworkReply* reply = m_nam->post(req, payload);
    m_activeReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (m_activeReply != reply) return;
        m_activeReply.clear();
        if (!m_connecting) {
            return;
        }
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
            m_connecting = false;
            emit errorMessage(
                Datagate::tr("Create profile: HTTP %1 %2").arg(code).arg(QString::fromUtf8(reply->readAll())));
            return;
        }
        stepTryDownload(/*afterCreate=*/true);
    });
}

void VpnSession::stopBridges()
{
    m_tcpBridge->stop();
    m_udpBridge->stop();
}

void VpnSession::stepStartBridgeAndOpenVpn(const QString& configText)
{
    startOpenVpnEngine(configText, /*useWssBridge=*/true);
}

void VpnSession::startOpenVpnEngine(const QString& configText, bool useWssBridge)
{
    if (recoveryBudget.isValid() && (!diagnostics.handshakeMs() || recoveryBudget.elapsed() >= diagnostics.budgetMs())) {
        m_connecting = false;
        diagnostics.end("RecoveryBudgetExhausted", "RecoveryBudgetExhausted");
        emit vpnDown();
        return;
    }
    const QString proto = DatagateUtils::tryGetProtoFromOvpn(configText).toLower();
    const bool useUdp = proto.startsWith(QStringLiteral("udp"));
    const ParsedRemote pr = DatagateUtils::parseFirstRemoteFromOvpn(configText);

    const bool ignoreRg = AppConfig::openVpnIgnoreRedirectGateway();
    if (ignoreRg) {
        qCInfo(lcVpn,
            "OpenVPN: IgnoreRedirectGateway enabled — server push redirect-gateway will be ignored "
            "(see appsettings OpenVpn.IgnoreRedirectGateway)");
    }

    QString engineConfig = configText;
    quint16 bridgePort = 0;

    if (useWssBridge) {
        const QUrl wss = DatagateUtils::wssProxyUrl(m_server.apiUrl, useUdp);
        if (wss.isEmpty() || !wss.isValid()) {
            m_connecting = false;
            emit errorMessage(Datagate::tr("Invalid server apiUrl."));
            return;
        }

        DatagateUtils::releaseStaleBridgePort(DatagateUtils::kDefaultBridgePort);
        stopBridges();

        bridgePort = DatagateUtils::kDefaultBridgePort;
        bool bridgeOk = false;
        if (useUdp) {
            bridgeOk = m_udpBridge->start(bridgePort, wss, pr.host, pr.port, AppConfig::udpBridgeFramed());
        } else {
            bridgeOk = m_tcpBridge->start(bridgePort, wss);
        }

        if (!bridgeOk) {
            m_connecting = false;
            emit errorMessage(
                Datagate::tr("Could not bind local port %1 for the WSS bridge. Another process may still hold it "
                   "(e.g. orphan openvpn after killing DataGate). On Linux try: fuser -k %1/udp ; fuser -k %1/tcp")
                    .arg(bridgePort));
            return;
        }

        // redirect-gateway sends all traffic via tun; WSS to the proxy and HTTPS to Api:BaseUrl must stay on LAN.
        QStringList bypassHosts;
        bypassHosts << wss.host();
        const QUrl apiBase(AppConfig::apiBaseUrl().trimmed());
        if (apiBase.isValid() && !apiBase.host().isEmpty() && apiBase.host() != wss.host()) {
            bypassHosts << apiBase.host();
        }
        const QString routeBypass = DatagateUtils::openVpnRouteBypassNetGatewayLines(bypassHosts);
        if (!routeBypass.isEmpty()) {
            qCInfo(lcVpn, "OpenVPN: route bypass for WSS/API (net_gateway):\n%s", qPrintable(routeBypass.trimmed()));
        }

        engineConfig = DatagateUtils::patchOvpnRemoteToLocal(
            configText, QStringLiteral("127.0.0.1"), bridgePort, ignoreRg, routeBypass);
    } else {
        stopBridges();
        // Direct TCP to the public OpenVPN port (unlike WSS→127.0.0.1). Keep full-tunnel push,
        // but bind the transport to the LAN source IP and clamp MSS so redirect-gateway does not
        // tear down the TCP session (WSS never hits this because remote is loopback).
        if (!engineConfig.contains(QLatin1String("pull-filter ignore \"block-outside-dns\""), Qt::CaseInsensitive)) {
            engineConfig += QStringLiteral("\npull-filter ignore \"block-outside-dns\"\n");
        }
        // OpenVPN itself adds remote/32 for redirect-gateway — only bypass dashboard/API here
        // (avoids duplicate route EEXIST noise for the VPN endpoint).
        QStringList bypassHosts;
        const QUrl apiBase(AppConfig::apiBaseUrl().trimmed());
        if (apiBase.isValid() && !apiBase.host().isEmpty() && apiBase.host() != pr.host) {
            bypassHosts << apiBase.host();
        }
        const QString routeBypass = DatagateUtils::openVpnRouteBypassNetGatewayLines(bypassHosts);
        if (!routeBypass.isEmpty()) {
            engineConfig += QLatin1Char('\n');
            engineConfig += routeBypass;
            qCInfo(lcVpn, "OpenVPN: direct API bypass (net_gateway):\n%s", qPrintable(routeBypass.trimmed()));
        }
        if (!useUdp) {
            // Profiles often ship `nobind`; that prevents `--local` and leaves the TCP socket
            // unbound so redirect-gateway can blackhole it after CONNECTED.
            engineConfig.replace(QRegularExpression(QStringLiteral("^\\s*nobind\\s*$\\n?"),
                                       QRegularExpression::MultilineOption),
                QString());
            const QString lanSrc = DatagateUtils::ipv4SourceAddressForDestination(pr.host);
            if (!lanSrc.isEmpty()
                && !engineConfig.contains(QRegularExpression(QStringLiteral("^\\s*local\\s+"),
                       QRegularExpression::MultilineOption))) {
                // lport 0 = ephemeral local TCP port (default 1194 can clash / confuse after RST).
                engineConfig += QStringLiteral("\nlocal %1\nlport 0\n").arg(lanSrc);
                qCInfo(lcVpn, "OpenVPN: direct TCP bind local=%s lport=0 (LAN src toward %s; nobind cleared)",
                    qPrintable(lanSrc), qPrintable(pr.host));
            }
            if (!engineConfig.contains(QRegularExpression(QStringLiteral("^\\s*mssfix\\s+"),
                    QRegularExpression::MultilineOption))) {
                engineConfig += QStringLiteral("\nmssfix 1300\n");
            }
        }
        qCInfo(lcVpn, "OpenVPN: direct connect (no WSS) remote=%s port=%u (full-tunnel + local bind)",
            qPrintable(pr.host), static_cast<unsigned>(pr.port));
    }

#if defined(DATAGATE_EMBEDDED_OPENVPN3)
    if (!AppConfig::openVpnUseSystemBinary()) {
        QString embeddedBody = engineConfig;
        {
#if defined(OPENVPN_VERSION)
            const QString peerLabel = QStringLiteral(OPENVPN_VERSION);
#else
            const QString appVer = QCoreApplication::applicationVersion().trimmed();
            const QString peerLabel = appVer.isEmpty() ? QStringLiteral("datagate_linux_embedded_unknown")
                                                       : QStringLiteral("datagate_linux_%1").arg(appVer);
#endif
            if (!embeddedBody.contains(QLatin1String("push-peer-info"), Qt::CaseInsensitive)) {
                embeddedBody += QStringLiteral("\npush-peer-info\n");
            }
            embeddedBody += QStringLiteral("\n# DataGate client version (sent as peer-info UV_DATAGATE_APP)\nsetenv "
                                          "UV_DATAGATE_APP ");
            embeddedBody += peerLabel;
            embeddedBody += QLatin1Char('\n');
            qCInfo(lcVpn, "OpenVPN 3 embedded: UV_DATAGATE_APP=%s", qPrintable(peerLabel));
        }
        startEmbeddedOpenVpn3(embeddedBody, useUdp, bridgePort, useWssBridge);
        return;
    }
#endif

    QString ovpnFileBody = engineConfig;
    {
        const QString peerLabel = DatagateUtils::datagateLinuxPeerVersionLabel(m_openVpnExe);
        if (!ovpnFileBody.contains(QLatin1String("push-peer-info"), Qt::CaseInsensitive)) {
            ovpnFileBody += QStringLiteral("\npush-peer-info\n");
        }
        ovpnFileBody += QStringLiteral("\n# DataGate client version (sent as peer-info UV_DATAGATE_APP)\nsetenv "
                                         "UV_DATAGATE_APP ");
        ovpnFileBody += peerLabel;
        ovpnFileBody += QLatin1Char('\n');
        qCInfo(lcVpn, "OpenVPN peer-info: UV_DATAGATE_APP=%s", qPrintable(peerLabel));
    }

    delete m_configFile;
    m_configFile = new QTemporaryFile(this);
    m_configFile->setFileTemplate(QStringLiteral("datagate-XXXXXX.ovpn"));
    if (!m_configFile->open()) {
        stopBridges();
        m_connecting = false;
        emit errorMessage(Datagate::tr("Could not create temporary config file."));
        return;
    }
    m_configFile->write(ovpnFileBody.toUtf8());
    m_configFile->flush();

    if (useWssBridge) {
        emit statusMessage(useUdp ? Datagate::tr("UDP↔WSS bridge on port %1…").arg(bridgePort)
                                  : Datagate::tr("TCP↔WSS bridge on port %1…").arg(bridgePort));
    } else {
        emit statusMessage(Datagate::tr("Direct OpenVPN (no WSS bridge)…"));
    }
    emit statusMessage(Datagate::tr("Starting OpenVPN…"));

    QStringList args;
    args << QStringLiteral("--config") << m_configFile->fileName();

    m_ovpnLogBuffer.clear();
    m_ovpn->setProgram(m_openVpnExe);
    m_ovpn->setArguments(args);
    m_ovpn->setProcessChannelMode(QProcess::MergedChannels);
    qCInfo(lcVpn, "OpenVPN: launching exe=%s config=%s", qPrintable(m_openVpnExe),
        m_configFile ? qPrintable(m_configFile->fileName()) : "(no file)");
    armHandshake();
    m_ovpn->start();
    if (!m_ovpn->waitForStarted(8000)) {
        qCWarning(lcVpn, "OpenVPN: waitForStarted failed: %s", qPrintable(m_ovpn->errorString()));
        stopBridges();
        m_connecting = false;
        emit openVpnCapabilitySetupRecommended(
            Datagate::tr("OpenVPN did not start within 8s (%1). Grant CAP_NET_ADMIN to the openvpn binary if TUN is blocked.")
                .arg(m_ovpn->errorString()));
        return;
    }

    m_connecting = false;
    qCInfo(lcVpn, "OpenVPN: process started, pid=%lld", static_cast<long long>(m_ovpn->processId()));
    emit statusMessage(Datagate::tr("OpenVPN started."));
    // Only when AppConfig explicitly opts into split-tunnel (must NOT fire for normal WSS full-tunnel).
    if (ignoreRg && useWssBridge) {
        emit statusMessage(
            Datagate::tr("IgnoreRedirectGateway is on: the server default-route push is ignored, so your public IP "
               "usually stays the same and only VPN-specific routes use the tunnel. Set "
               "OpenVpn.IgnoreRedirectGateway to false in appsettings.json if you need a full tunnel (all "
               "traffic and public IP via VPN)."));
    }
    emit vpnUp();
}

void VpnSession::disconnectVpn(const char* reason)
{
    handshake.stop();
    recovering = switching = false;
    diagnostics.end(diagnostics.connected() ? "UserDisconnected" : "UserCancelled", "UserCancelled");
    disconnectVpnInternal(false, reason);
}

void VpnSession::disconnectVpnInternal(bool force, const char* reason)
{
    if (m_disconnecting && !force) {
        return;
    }
    if (m_disconnecting && force) {
        QElapsedTimer t;
        t.start();
        while (m_disconnecting && t.elapsed() < 10000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        }
    }

    m_disconnecting = true;
    qCInfo(lcVpn, "disconnectVpn: %s", reason ? reason : "Disconnect button or unspecified");
    m_connecting = false;
    m_userStopVpn = true;

    abortPendingReplies();

#if defined(DATAGATE_EMBEDDED_OPENVPN3)
#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    if (m_ovpn3Helper && m_ovpn3Helper->state() != QProcess::NotRunning) {
        m_ovpn3Helper->terminate();
        if (!m_ovpn3Helper->waitForFinished(4000)) {
            m_ovpn3Helper->kill();
            m_ovpn3Helper->waitForFinished(2000);
        }
    }
    if (m_ovpn3HelperProfile) {
        m_ovpn3HelperProfile->close();
        m_ovpn3HelperProfile->deleteLater();
        m_ovpn3HelperProfile = nullptr;
    }
    m_ovpn3HelperOutBuf.clear();
    m_ovpn3HelperErrBuf.clear();
#else
    if (Datagate::DatagateOvpn3Client* p = m_ovpn3Active.load()) {
        p->requestStop();
    }
    if (m_ovpn3Thread && m_ovpn3Thread->joinable()) {
        m_ovpn3Thread->join();
    }
    m_ovpn3Thread.reset();
#endif
#endif

    if (m_ovpn->state() != QProcess::NotRunning) {
        m_ovpn->terminate();
        if (!m_ovpn->waitForFinished(4000)) {
            m_ovpn->kill();
            m_ovpn->waitForFinished(2000);
        }
    }

    stopBridges();

    if (m_configFile) {
        m_configFile->close();
        m_configFile->deleteLater();
        m_configFile = nullptr;
    }

    m_server = BestServer{};
    m_localProfileId.clear();
    m_disconnecting = false;
    emit vpnDown();
}

void VpnSession::onOpenVpnFinished(int exitCode, QProcess::ExitStatus st)
{
    Q_UNUSED(st);
    stopBridges();

    QString log;
    if (m_ovpn) {
        // Buffer from readyRead + anything left in the pipe
        m_ovpnLogBuffer.append(m_ovpn->readAllStandardOutput());
        log = QString::fromUtf8(m_ovpnLogBuffer).trimmed();
        m_ovpnLogBuffer.clear();
    }
    if (!log.isEmpty()) {
        qCWarning(lcVpn).nospace() << "OpenVPN exit " << exitCode << " log:\n"
                                   << log;
    } else {
        qCInfo(lcVpn, "OpenVPN: process exited with code %d (no captured output)", exitCode);
    }

    emit statusMessage(Datagate::tr("OpenVPN exited (code %1).").arg(exitCode));

    const bool stoppedByUser = m_userStopVpn;
    m_userStopVpn = false;

    if (exitCode != 0 && !stoppedByUser) {
        QString detail = log;
        if (detail.size() > 3500) {
            detail = QStringLiteral("…\n") + detail.right(3500);
        }
        if (detail.isEmpty()) {
            emit openVpnCapabilitySetupRecommended(
                Datagate::tr("OpenVPN failed (exit %1) with no captured output. On Linux, TUN usually needs "
                   "CAP_NET_ADMIN on the openvpn binary (Settings → Grant TUN capability, or "
                   "sudo setcap cap_net_admin+ep /path/to/openvpn).")
                    .arg(exitCode));
        } else if (logLooksLikeTunPermissionDenied(detail)) {
            emit openVpnCapabilitySetupRecommended(
                Datagate::tr("TUN creation was denied (CAP_NET_ADMIN required on the openvpn process, not the GUI).\n\n"
                   "OpenVPN failed (exit %1):\n%2")
                    .arg(exitCode)
                    .arg(detail));
        } else {
            emit errorMessage(Datagate::tr("OpenVPN failed (exit %1):\n%2").arg(exitCode).arg(detail));
        }
    }

    // User-initiated disconnect already emitted vpnDown from disconnectVpnInternal.
    if (!stoppedByUser) {
        m_localProfileId.clear();
        emit vpnDown();
    }
}

void VpnSession::onOpenVpnError(QProcess::ProcessError e)
{
    emit errorMessage(Datagate::tr("OpenVPN process error: %1").arg(static_cast<int>(e)));
}

#if defined(DATAGATE_EMBEDDED_OPENVPN3)

#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)

void VpnSession::ovpn3HelperFlushProtocolLines()
{
    const auto decodeHex = [](const QByteArray& hexAscii) -> QString {
        return QString::fromUtf8(QByteArray::fromHex(hexAscii.trimmed()));
    };
    while (true) {
        const int nl = m_ovpn3HelperOutBuf.indexOf('\n');
        if (nl < 0) {
            break;
        }
        QByteArray line = m_ovpn3HelperOutBuf.left(nl).trimmed();
        m_ovpn3HelperOutBuf.remove(0, nl + 1);
        if (line.isEmpty()) {
            continue;
        }
        if (line.startsWith("DG3E ")) {
            const QByteArray rest = line.mid(5);
            const int sp = rest.indexOf(' ');
            if (sp <= 0) {
                continue;
            }
            deliverOvpn3Event(decodeHex(rest.left(sp)), decodeHex(rest.mid(sp + 1)));
        } else if (line.startsWith("DG3L ")) {
            const QString qline = decodeHex(line.mid(5)).trimmed();
            if (!qline.isEmpty()) {
                qCInfo(lcVpn).nospace() << "ovpn3: " << qline;
                emit statusMessage(qline);
            }
#if defined(__linux__)
            if (qline.contains(QLatin1String("tun_ioctl"), Qt::CaseInsensitive)
                || (qline.contains(QLatin1String("TUN Error"), Qt::CaseInsensitive)
                    && qline.contains(QLatin1String("Operation not permitted"), Qt::CaseInsensitive))) {
                maybeEmitEmbeddedTunCapHint(qline);
            }
#endif
        }
    }
}

#endif // DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER (flush)

void VpnSession::startEmbeddedOpenVpn3(const QString& patched, bool useUdp, quint16 bridgePort, bool viaWssBridge)
{
    m_ovpn3TunCapHintEmitted = false;
    if (viaWssBridge) {
        emit statusMessage(useUdp ? Datagate::tr("UDP↔WSS bridge on port %1…").arg(bridgePort)
                                  : Datagate::tr("TCP↔WSS bridge on port %1…").arg(bridgePort));
    } else {
        emit statusMessage(Datagate::tr("Direct OpenVPN (no WSS bridge)…"));
        Q_UNUSED(useUdp);
        Q_UNUSED(bridgePort);
    }
    emit statusMessage(Datagate::tr("Starting OpenVPN 3…"));

#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    qCInfo(lcVpn, "OpenVPN 3: DataGateOvpn3Helper child (IV_VER at build; guiVersion=datagate_linux/<app>)");

    const QString helperExe = DatagateUtils::linuxEmbeddedOvpn3HelperPath();
    if (helperExe.isEmpty()) {
        stopBridges();
        m_connecting = false;
        emit errorMessage(Datagate::tr(
            "DataGateOvpn3Helper was not found next to this program. Rebuild so the helper is installed in the same "
            "folder as DataGateLinux."));
        return;
    }

#if defined(__linux__)
    // Preflight: without CAP_NET_ADMIN, TUN + socket_protect fail and the session flaps.
    // Offer Grant immediately instead of connecting into a NETWORK_EOF loop.
    if (!DatagateUtils::linuxExecutableHasCapNetAdmin(helperExe)) {
        stopBridges();
        m_connecting = false;
        emit openVpnCapabilitySetupRecommended(Datagate::tr(
            "DataGateOvpn3Helper has no CAP_NET_ADMIN (common after rebuild/copy).\n\n"
            "Linux needs this to create TUN and to keep the VPN TCP socket off the tunnel "
            "(socket_protect / host-route).\n\n"
            "Click «Grant TUN capability…», approve the one system prompt, then Connect again "
            "(no full app restart needed for the helper).\n\n"
            "getcap:\n%1")
                                                   .arg(DatagateUtils::linuxFileGetcapLine(helperExe)));
        return;
    }
#endif

    delete m_ovpn3HelperProfile;
    m_ovpn3HelperProfile = new QTemporaryFile(this);
    m_ovpn3HelperProfile->setFileTemplate(QStringLiteral("datagate-embed-XXXXXX.ovpn"));
    if (!m_ovpn3HelperProfile->open()) {
        stopBridges();
        m_connecting = false;
        emit errorMessage(Datagate::tr("Could not create temporary OpenVPN 3 profile file."));
        return;
    }
    m_ovpn3HelperProfile->write(patched.toUtf8());
    m_ovpn3HelperProfile->flush();

    const QString appVer = QCoreApplication::applicationVersion().trimmed();
    const QString guiVer = appVer.isEmpty() ? QStringLiteral("datagate_linux 0")
                                            : QStringLiteral("datagate_linux %1").arg(appVer);

    m_ovpn3HelperOutBuf.clear();
    m_ovpn3HelperErrBuf.clear();
    m_ovpn3Helper->setProgram(helperExe);
    m_ovpn3Helper->setArguments({m_ovpn3HelperProfile->fileName(), guiVer});
    m_ovpn3Helper->setProcessChannelMode(QProcess::SeparateChannels);
    qCInfo(lcVpn, "OpenVPN 3 helper: exe=%s profile=%s", qPrintable(helperExe),
        m_ovpn3HelperProfile ? qPrintable(m_ovpn3HelperProfile->fileName()) : "(null)");
    armHandshake();
    m_ovpn3Helper->start();
    if (!m_ovpn3Helper->waitForStarted(8000)) {
        qCWarning(lcVpn, "OpenVPN 3 helper: waitForStarted failed: %s", qPrintable(m_ovpn3Helper->errorString()));
        stopBridges();
        m_connecting = false;
        emit openVpnCapabilitySetupRecommended(
            Datagate::tr("OpenVPN 3 helper did not start within 8s (%1). On Linux grant CAP_NET_ADMIN to "
                         "DataGateOvpn3Helper (Settings → Grant TUN), then fully restart DataGate.")
                .arg(m_ovpn3Helper->errorString()));
        if (m_ovpn3HelperProfile) {
            m_ovpn3HelperProfile->deleteLater();
            m_ovpn3HelperProfile = nullptr;
        }
        return;
    }

    qCInfo(lcVpn, "OpenVPN 3 helper: started pid=%lld", static_cast<long long>(m_ovpn3Helper->processId()));
    emit statusMessage(Datagate::tr("OpenVPN 3 helper started."));
#else
    qCInfo(lcVpn, "OpenVPN 3: embedded core in-process (IV_VER at build; guiVersion=datagate_linux/<app>)");

    const QString appVer = QCoreApplication::applicationVersion().trimmed();
    const QString guiVer = appVer.isEmpty() ? QStringLiteral("datagate_linux 0")
                                            : QStringLiteral("datagate_linux %1").arg(appVer);

    const std::string profile = patched.toUtf8().toStdString();
    const std::string gui = guiVer.toUtf8().toStdString();

    armHandshake();
    m_ovpn3Thread = std::make_unique<std::thread>([this, profile, gui]() {
        Datagate::DatagateOvpn3Client client;
        m_ovpn3Active.store(&client);
        client.setCallbacks(
            [this](const std::string& n, const std::string& i) {
                const QString qn = QString::fromStdString(n);
                const QString qi = QString::fromStdString(i);
                QMetaObject::invokeMethod(
                    this,
                    [this, qn, qi]() { deliverOvpn3Event(qn, qi); },
                    Qt::QueuedConnection);
            },
            [this](const std::string& line) {
                const QString qline = QString::fromStdString(line);
                qCInfo(lcVpn).nospace() << "ovpn3: " << qline;
#if defined(__linux__)
                if (qline.contains(QLatin1String("tun_ioctl"), Qt::CaseInsensitive)
                    || (qline.contains(QLatin1String("TUN Error"), Qt::CaseInsensitive)
                        && qline.contains(QLatin1String("Operation not permitted"), Qt::CaseInsensitive))) {
                    QMetaObject::invokeMethod(
                        this,
                        [this, qline]() { maybeEmitEmbeddedTunCapHint(qline); },
                        Qt::QueuedConnection);
                }
#endif
            });
        const std::string err = client.connectBlocking(profile, gui);
        m_ovpn3Active.store(nullptr);
        const QString qerr = err.empty() ? QString() : QString::fromUtf8(QByteArray::fromStdString(err));
        QMetaObject::invokeMethod(
            this,
            [this, qerr]() { onOvpn3ThreadFinished(qerr); },
            Qt::QueuedConnection);
    });
#endif
}

void VpnSession::deliverOvpn3Event(const QString& name, const QString& info)
{
    if (info.isEmpty()) {
        emit statusMessage(name);
    } else {
        emit statusMessage(name + QLatin1String(": ") + info);
    }
    if (name == "AUTH_FAILED") {
        handshake.stop();
        diagnostics.end("AuthenticationFailed", "AuthenticationFailed");
    }
    if (name == "RECONNECTING" && diagnostics.connected()) {
        diagnostics.lost();
        armHandshake();
    }
    if (name.compare(QLatin1String("CONNECTED"), Qt::CaseInsensitive) == 0) {
        tunnelEstablished();
        m_connecting = false;
        emit vpnUp();
    }
}

#if !defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)

void VpnSession::onOvpn3ThreadFinished(const QString& errText)
{
    if (m_ovpn3Thread && m_ovpn3Thread->joinable()) {
        m_ovpn3Thread->join();
    }
    m_ovpn3Thread.reset();

    stopBridges();
    m_connecting = false;

    if (!errText.isEmpty() && !m_userStopVpn) {
        if (!(m_ovpn3TunCapHintEmitted
                && errText.contains(QLatin1String("tun"), Qt::CaseInsensitive))) {
            emit errorMessage(Datagate::tr("OpenVPN 3: %1").arg(errText));
        }
    }

    const bool stoppedByUser = m_userStopVpn;
    m_userStopVpn = false;

    if (!stoppedByUser) {
        m_localProfileId.clear();
        emit vpnDown();
    }
}

#endif

void VpnSession::maybeEmitEmbeddedTunCapHint(const QString& ovpn3LogLine)
{
    if (m_ovpn3TunCapHintEmitted) {
        return;
    }
    if (!ovpn3LogLine.contains(QLatin1String("tun_ioctl"), Qt::CaseInsensitive)
        && !(ovpn3LogLine.contains(QLatin1String("TUN Error"), Qt::CaseInsensitive)
            && ovpn3LogLine.contains(QLatin1String("Operation not permitted"), Qt::CaseInsensitive))) {
        return;
    }
    m_ovpn3TunCapHintEmitted = true;
    const QString exe = DatagateUtils::linuxEmbeddedTunCapabilityTargetExecutablePath();
    QString lead;
    QString diagTail;
#if defined(__linux__)
#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    diagTail = QStringLiteral("\n\ngetcap \"%1\":\n%2\n")
        .arg(exe, DatagateUtils::linuxFileGetcapLine(exe));
#else
    {
        const QString gc = DatagateUtils::linuxFileGetcapLine(exe);
        const bool fileHasNetAdmin = gc.contains(QLatin1String("cap_net_admin"), Qt::CaseInsensitive);
        constexpr quint64 kNetAdminBit = (1ULL << 12);
        const quint64 prm = DatagateUtils::linuxProcSelfCapPermittedU64();
        const bool procHasNetAdmin = (prm & kNetAdminBit) != 0;
        if (fileHasNetAdmin && !procHasNetAdmin) {
            lead = Datagate::tr(
                "On disk, this binary already has cap_net_admin, but this running process never received it "
                "(CapPrm still has no NET_ADMIN). That is a process lifetime / exec issue, not “wrong chmod”.\n\n"
                "Typical fixes: fully exit DataGate and start it again after any setcap (Connect alone does not "
                "re-exec the app). If an IDE debugger attaches, the kernel often never applies file caps — use a "
                "normal terminal, or switch to external OpenVPN (see below).\n\n");
        }
        diagTail = QStringLiteral("\n\n") + DatagateUtils::linuxEmbeddedVpnTunDiagnosis(exe);
    }
#endif
#endif
#if defined(DATAGATE_EMBEDDED_OPENVPN3_USE_EXTERNAL_HELPER)
    emit openVpnCapabilitySetupRecommended(
        lead
            + Datagate::tr(
                  "TUN could not be created (Operation not permitted).\n\n"
                  "Embedded OpenVPN 3 uses a separate process, DataGateOvpn3Helper, which opens /dev/net/tun. That "
                  "binary needs CAP_NET_ADMIN (file capability), not the GUI.\n\n"
                  "Use Settings → Grant TUN (targets the helper when present), or:\n"
                  "  sudo setcap cap_net_admin+ep \"%1\"\n"
                  "Then fully quit and restart DataGate. After each rebuild, run Grant again.\n\n"
                  "Alternative: \"OpenVpn.UseSystemBinary\": true and setcap on /usr/sbin/openvpn.%2")
                  .arg(exe, diagTail));
#else
    emit openVpnCapabilitySetupRecommended(
        lead
            + Datagate::tr(
                  "TUN could not be created (kernel returned Operation not permitted).\n\n"
                  "With embedded OpenVPN 3, the tunnel is opened inside this same process. On Linux the ioctl to "
                  "/dev/net/tun requires CAP_NET_ADMIN in that process — it is a kernel rule, not a DataGate bug.\n\n"
                  "Practical options:\n"
                  "• Prefer external OpenVPN for desktop: in appsettings.json set \"OpenVpn\": { \"UseSystemBinary\": "
                  "true }, install openvpn, grant cap on that binary only, restart DataGate — TUN runs in the child "
                  "process.\n"
                  "• Or keep embedded: run DataGate from a fresh process after setcap on this binary (see Settings → "
                  "Grant TUN), without IDE ptrace.\n\n"
                  "Technical (embedded path): sudo setcap cap_net_admin+ep \"%1\"%2")
                  .arg(exe, diagTail));
#endif
}

#endif // DATAGATE_EMBEDDED_OPENVPN3
