#include "ConnectionDiagnostics.h"
#include "DatagateUtils.h"
#include "ClientIdentity.h"
#include <QtTest>
#include <QNetworkReply>

// No process-wide logging or user settings in this test executable.
Q_LOGGING_CATEGORY(lcAuth, "test.auth")
int DatagateUtils::loadLastSelectedServerId() { return 0; }
void DatagateUtils::saveLastSelectedServerId(int) {}

class StubReply final : public QNetworkReply {
    QByteArray data;
public:
    StubReply(QObject* parent, int code, const QJsonObject& body, int delay)
        : QNetworkReply(parent), data(QJsonDocument(body).toJson()) {
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, code);
        if (delay > 0) setRawHeader("Retry-After", QByteArray::number(delay));
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this] { setFinished(true); emit finished(); });
    }
    void abort() override {}
    qint64 readData(char* dest, qint64 max) override {
        const auto count = qMin(max, data.size());
        if (!count) return -1;
        memcpy(dest, data.constData(), count);
        data.remove(0, count);
        return count;
    }
};

class StubApi final : public QNetworkAccessManager {
public:
    int code = 200, delay = 0, calls = 0;
    QJsonObject body;
    QByteArray sent;
    QNetworkRequest last;
    QNetworkReply* createRequest(Operation, const QNetworkRequest& req, QIODevice* payload) override {
        ++calls;
        last = req;
        sent = payload ? payload->readAll() : QByteArray();
        return new StubReply(this, code, body, delay);
    }
};

class DiagnosticsTest : public QObject {
    Q_OBJECT
    QTemporaryDir root;
    StubApi api;
    ConnectionDiagnostics trace{nullptr, &api};
    void send(int code, QJsonObject body, int delay = 0) {
        api.code = code;
        api.body = body;
        api.delay = delay;
        trace.retry = 0;
        const int before = api.calls;
        trace.pump();
        trace.pump();
        QCOMPARE(api.calls, before + 1);
        QTRY_VERIFY(!trace.busy);
    }
private slots:
    void init() {
        QVERIFY(root.isValid());
        trace.directory = QDir(root.path());
        trace.clear();
        trace.installation = QUuid::createUuid().toString(QUuid::WithoutBraces);
        trace.refresh = QDateTime::currentSecsSinceEpoch() + 60;
        trace.policy = {{"diagnosticsEnabled", true}, {"connectionReportsEnabled", true},
            {"failureReportsEnabled", true}, {"successfulSessionSampleRate", 1.0},
            {"automaticFailoverEnabled", true}, {"vpnHandshakeTimeoutMs", 15000},
            {"sameServerRetryCount", 1}, {"maxAlternativeServers", 2}, {"maxRecoveryDurationSeconds", 60}};
    }
    void restartAndOfflineConsent() {
        const auto oldRoot = qgetenv("XDG_DATA_HOME");
        const auto oldBase = ClientIdentity::backendBaseUrl();
        const auto restore = qScopeGuard([&] {
            ClientIdentity::setBackendBaseUrl(oldBase);
            if (oldRoot.isNull()) qunsetenv("XDG_DATA_HOME");
            else qputenv("XDG_DATA_HOME", oldRoot);
        });
        qputenv("XDG_DATA_HOME", root.path().toUtf8());
        ClientIdentity::setBackendBaseUrl(QUrl("https://test.invalid:8443"));
        QString installation;
        api.body = trace.policy;
        api.body["schemaVersion"] = 1;
        api.code = 200;
        api.delay = 0;
        {
            ConnectionDiagnostics first(nullptr, &api);
            QVERIFY(first.directory.absolutePath().startsWith(root.path()));
            QTRY_VERIFY(!first.policy.isEmpty());
            installation = first.installation;
            QVERIFY(!QUuid(installation).isNull());
            QCOMPARE(api.last.url().host(), "test.invalid");
            QVERIFY(api.last.hasRawHeader("X-Client-Version"));
        }
        api.code = 503;
        ConnectionDiagnostics offline(nullptr, &api);
        QTRY_VERIFY(offline.refresh > 0 && !offline.busy);
        QCOMPARE(offline.installation, installation);
        offline.begin(true);
        QCOMPARE(offline.handshakeMs(), 0);
        offline.end("ConnectionFailed", "NetworkUnavailable");
        QCOMPARE(offline.files().size(), 1);
        ClientIdentity::setBackendBaseUrl(QUrl("https://test.invalid:443"));
        ConnectionDiagnostics other(nullptr, &api);
        QVERIFY(other.files().isEmpty());
        QVERIFY(other.installation != installation);
        QCOMPARE(other.failuresUntil, 0);
    }
    void discardInvalidQueueRows() {
        trace.retry = 0;
        for (const int size : {1, 33000, 1048577}) {
            QFile file(trace.directory.filePath("invalid.json"));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(QByteArray(size, 'x')), size);
            file.close();
            const auto before = api.calls;
            trace.pump();
            QCOMPARE(api.calls, before);
            QVERIFY(trace.files().isEmpty());
        }
    }
    void receipt_data() {
        QTest::addColumn<int>("code");
        QTest::addColumn<QString>("status");
        QTest::addColumn<bool>("matches");
        QTest::addColumn<int>("remaining");
        QTest::newRow("accepted") << 200 << QString("Accepted") << true << 0;
        QTest::newRow("duplicate") << 200 << QString("Duplicate") << true << 0;
        QTest::newRow("wrong ID") << 200 << QString("Accepted") << false << 1;
        QTest::newRow("wrong rejection") << 400 << QString("Rejected") << false << 1;
        QTest::newRow("rejected") << 400 << QString("Rejected") << true << 0;
        QTest::newRow("oversize") << 413 << QString() << false << 0;
        QTest::newRow("unknown") << 200 << QString("NewStatus") << true << 1;
        QTest::newRow("rate limit") << 429 << QString("RetryLater") << true << 1;
        QTest::newRow("storage down") << 503 << QString("RetryLater") << true << 1;
    }
    void receipt() {
        QFETCH(int, code);
        QFETCH(QString, status);
        QFETCH(bool, matches);
        QFETCH(int, remaining);
        trace.begin(true);
        const auto id = trace.files().first().chopped(5);
        const auto now = QDateTime::currentSecsSinceEpoch();
        send(code, {{"reportId", matches ? id : QString("other")}, {"status", status}}, 90);
        QCOMPARE(api.last.url().path(), "/api/v1/client-diagnostics/ingest");
        QVERIFY(!api.last.hasRawHeader("Authorization"));
        QCOMPARE(QJsonDocument::fromJson(api.sent).object()["reportId"].toString(), id);
        QCOMPARE(trace.files().size(), remaining);
        if (remaining) {
            QVERIFY(trace.retry >= now + 90);
            const auto sent = api.sent;
            const auto before = api.calls;
            trace.pump();
            QCOMPARE(api.calls, before);
            send(200, {{"reportId", id}, {"status", "Accepted"}});
            QCOMPARE(api.sent, sent);
            QVERIFY(trace.files().isEmpty());
        }
    }
    void disabledAndLegacy() {
        const auto policy = trace.policy;
        for (int code : {200, 401, 403, 404}) {
            trace.policy = policy;
            trace.begin(true);
            trace.selected(42);
            QCOMPARE(trace.files().size(), 2);
            send(code, {{"status", "Disabled"}});
            QVERIFY(trace.files().isEmpty());
            QCOMPARE(trace.handshakeMs(), 0);
            QVERIFY(trace.refresh > QDateTime::currentSecsSinceEpoch());
        }
    }
    void policyRefresh() {
        auto body = trace.policy;
        body["schemaVersion"] = 1;
        trace.begin(true);
        trace.refresh = 0;
        send(503, {}, 900);
        QCOMPARE(trace.handshakeMs(), 0);
        QCOMPARE(trace.files().size(), 1);
        trace.refresh = 0;
        send(200, body);
        QCOMPARE(api.last.url().path(), "/api/v1/client-diagnostics/policy");
        QCOMPARE(trace.handshakeMs(), 15000);
        QVERIFY(trace.failuresUntil > trace.refresh);
        trace.refresh = 0;
        body.remove("sameServerRetryCount");
        send(200, body);
        QCOMPARE(trace.handshakeMs(), 0);
        trace.refresh = 0;
        body["diagnosticsEnabled"] = false;
        send(200, body);
        QVERIFY(trace.files().isEmpty());
    }
    void selection() {
        QByteArray rows;
        for (int id = 1; id <= 8; ++id) {
            if (!rows.isEmpty()) rows += ',';
            rows += QByteArray(R"({"countConnectedClients":)") + QByteArray::number(id)
                + R"(,"openVpnServerResponses":{"openVpnServer":{"apiUrl":"https://example.invalid","id":)"
                + QByteArray::number(id);
            if (id != 2) rows += id == 3 ? R"(,"isAccessibleForUserQuotaPlan":false)" : R"(,"isAccessibleForUserQuotaPlan":true)";
            if (id != 4) rows += R"(,"isOnline":true)";
            if (id != 5) rows += R"(,"isEnableWss":true)";
            if (id == 6) rows += R"(,"serverType":"Xray")";
            rows += "}}}";
        }
        const auto body = QByteArray(R"({"success":true,"data":{"openVpnServerWithStatuses":[)") + rows + "]}}";
        auto next = DatagateUtils::nextRecoveryServer(body, {1});
        QVERIFY(next);
        QCOMPARE(next->serverId, 7);
        auto v3 = body;
        v3.replace("openVpnServer", "vpnServer");
        next = DatagateUtils::nextRecoveryServer(v3, {1});
        QVERIFY(next);
        QCOMPARE(next->serverId, 7);
        QVERIFY(!DatagateUtils::nextRecoveryServer(body, {1,7,8}));
        QVERIFY(!DatagateUtils::nextRecoveryServer("{}", {}));
    }
    void guards() {
        trace.begin(false);
        QCOMPARE(trace.handshakeMs(), 0);
        trace.begin(true, true);
        QCOMPARE(trace.handshakeMs(), 0);
        trace.begin(true);
        QCOMPARE(trace.handshakeMs(), 15000);
        trace.policy["vpnHandshakeTimeoutMs"] = -1;
        QCOMPARE(trace.handshakeMs(), 0);
        trace.policy["vpnHandshakeTimeoutMs"] = 15000;
        trace.refresh = 0;
        QCOMPARE(trace.handshakeMs(), 0);
    }
    void offlineConsent() {
        trace.refresh = 0;
        trace.failuresUntil = QDateTime::currentSecsSinceEpoch() + 60;
        trace.begin(true);
        trace.selected(42);
        QCOMPARE(trace.handshakeMs(), 0);
        QVERIFY(trace.files().isEmpty());
        trace.end("ConnectionFailed", "NetworkUnavailable");
        QCOMPARE(trace.files().size(), 1);
        trace.clear();
        trace.begin(true);
        trace.end("ConnectionFailed", "NetworkUnavailable");
        QVERIFY(trace.files().isEmpty());
    }
    void sampling() {
        trace.policy["successfulSessionSampleRate"] = 0;
        trace.begin(true);
        trace.selected(3);
        QVERIFY(trace.files().isEmpty());
        trace.end("ConnectionFailed", "Unknown");
        QCOMPARE(trace.files().size(), 1);
        trace.clear();
        QVERIFY(trace.files().isEmpty());
    }
    void events() {
        trace.begin(true);
        trace.selected(11);
        trace.record("ConnectionAttemptFailed", "VpnHandshakeTimeout");
        trace.record("FailoverStarted");
        trace.selected(12);
        trace.record("FailoverSucceeded");
        trace.established();
        trace.established();
        trace.lost();
        trace.lost();
        trace.end("AllServersFailed", "AllServersFailed");
        QVERIFY(!trace.active());
        QJsonArray reports;
        for (auto name : trace.files()) {
            QFile f(trace.directory.filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            auto item = QJsonDocument::fromJson(f.readAll()).object();
            QCOMPARE(item["reportId"].toString(), name.chopped(5));
            reports.append(item);
        }
        QCOMPARE(reports.size(), 9);
        if (qEnvironmentVariableIsSet("DIAGNOSTICS_FIXTURE")) {
            QFile out(qEnvironmentVariable("DIAGNOSTICS_FIXTURE"));
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write(QJsonDocument(QJsonObject{{"reports", reports}}).toJson());
        }
    }
};
QTEST_GUILESS_MAIN(DiagnosticsTest)
#include "DiagnosticsTest.moc"
