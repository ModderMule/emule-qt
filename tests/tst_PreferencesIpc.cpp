/// @file tst_PreferencesIpc.cpp
/// @brief Integration test — SetPreferences / GetPreferences IPC round-trip.
///
/// Runs a minimal in-process IPC server (no emulecored required) that handles
/// Handshake, GetPreferences, and SetPreferences using the real Preferences
/// class backed by a temporary YAML file.

#include "IpcConnection.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "net/OwnAddress.h"
#include "prefs/PreferenceSchema.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"

#include <QCborMap>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <yaml-cpp/yaml.h>

#include <fstream>
#include <functional>

using namespace eMule::Ipc;

class tst_PreferencesIpc : public QObject {
    Q_OBJECT

private:
    // Client side
    IpcConnection* m_conn = nullptr;
    int m_nextSeqId = 1;

    // Server side
    QTcpServer* m_server = nullptr;
    IpcConnection* m_serverConn = nullptr;

    // Temp YAML persistence
    QTemporaryDir m_tmpDir;
    QString m_prefsPath;

    /// Send an IPC message and wait for the response (blocking).
    IpcMessage sendAndWait(IpcMessage msg, int timeoutMs = 5000)
    {
        QCborArray arr = msg.toArray();
        if (arr.size() >= 2)
            arr[1] = m_nextSeqId++;
        IpcMessage tagged(std::move(arr));

        const int expectedSeq = tagged.seqId();

        IpcMessage result;
        bool found = false;
        auto conn = connect(m_conn, &IpcConnection::messageReceived,
                            this, [&](const IpcMessage& resp) {
            if (resp.seqId() == expectedSeq) {
                result = resp;
                found = true;
            }
        });

        m_conn->sendMessage(tagged);

        QElapsedTimer timer;
        timer.start();
        while (!found && timer.elapsed() < timeoutMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);

        disconnect(conn);
        return result;
    }

    /// Send SetPreferences with a single key-value pair.
    IpcMessage setPreference(const QString& key, qint64 value)
    {
        IpcMessage req(IpcMsgType::SetPreferences);
        req.append(key);
        req.append(value);
        return sendAndWait(std::move(req));
    }

    /// Send GetPreferences and return the prefs map.
    QCborMap getPreferences()
    {
        IpcMessage req(IpcMsgType::GetPreferences);
        IpcMessage resp = sendAndWait(std::move(req));
        if (!resp.isValid() || !resp.fieldBool(0))
            return {};
        return resp.fieldMap(1);
    }

    /// Read a uint32 value from the YAML preferences file on disk.
    uint32_t readYamlValue(const QString& section, const QString& key)
    {
        YAML::Node root = YAML::LoadFile(m_prefsPath.toStdString());
        if (auto s = root[section.toStdString()])
            return s[key.toStdString()].as<uint32_t>(0);
        return 0;
    }

    /// Handle a message received on the server side.
    void handleServerMessage(const IpcMessage& msg)
    {
        switch (msg.type()) {
        case IpcMsgType::Handshake: {
            IpcMessage reply(IpcMsgType::HandshakeOk, msg.seqId());
            reply.append(QString::fromLatin1(ProtocolVersion));
            reply.append(QStringLiteral("Test IPC Server"));
            m_serverConn->sendMessage(reply);
            break;
        }
        case IpcMsgType::SetPreferences: {
            for (int i = 0; i + 1 < msg.fieldCount(); i += 2) {
                const QString key = msg.fieldString(i);
                const auto val = static_cast<uint32_t>(msg.fieldInt(i + 1));

                if (key == QStringLiteral("maxDownload"))
                    eMule::thePrefs.setMaxDownload(val);
                else if (key == QStringLiteral("maxGraphDownloadRate"))
                    eMule::thePrefs.setMaxGraphDownloadRate(val);
                else if (key == QStringLiteral("maxConnections"))
                    eMule::thePrefs.setMaxConnections(static_cast<uint16_t>(val));
            }
            eMule::thePrefs.save();
            m_serverConn->sendMessage(IpcMessage::makeResult(msg.seqId(), true));
            break;
        }
        case IpcMsgType::GetPreferences: {
            QCborMap prefs;
            prefs.insert(QStringLiteral("maxDownload"),
                         static_cast<qint64>(eMule::thePrefs.maxDownload()));
            prefs.insert(QStringLiteral("maxGraphDownloadRate"),
                         static_cast<qint64>(eMule::thePrefs.maxGraphDownloadRate()));
            prefs.insert(QStringLiteral("maxGraphUploadRate"),
                         static_cast<qint64>(eMule::thePrefs.maxGraphUploadRate()));
            prefs.insert(QStringLiteral("maxConnections"),
                         static_cast<qint64>(eMule::thePrefs.maxConnections()));
            m_serverConn->sendMessage(
                IpcMessage::makeResult(msg.seqId(), true, QCborValue(prefs)));
            break;
        }
        default:
            m_serverConn->sendMessage(
                IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Not implemented")));
            break;
        }
    }

private slots:
    /// "*" = every interface, both families; wildcards dialled over loopback
    void ipcListenAddress_wildcards()
    {
        using eMule::Preferences;
        QCOMPARE(Preferences::ipcBindAddressOf(QStringLiteral("*")), QHostAddress(QHostAddress::Any));
        QCOMPARE(Preferences::ipcBindAddressOf(QString()), QHostAddress(QHostAddress::LocalHost));
        QCOMPARE(Preferences::ipcBindAddressOf(QStringLiteral("0.0.0.0")), QHostAddress(QHostAddress::AnyIPv4));
        QCOMPARE(Preferences::ipcBindAddressOf(QStringLiteral("::")), QHostAddress(QHostAddress::AnyIPv6));
        // a name that does not resolve: loopback (no real DNS)
        eMule::OwnAddress::setLookup([](const QString&, int) {
            return std::optional{QList<QHostAddress>{}};
        });
        QCOMPARE(Preferences::ipcBindAddressOf(QStringLiteral("no.such")), QHostAddress(QHostAddress::LocalHost));
        QCOMPARE(Preferences::ipcDialHostOf(QStringLiteral("no.such")), QStringLiteral("127.0.0.1"));
        eMule::OwnAddress::setLookup({});
        QCOMPARE(Preferences::ipcDialHostOf(QStringLiteral("*")), QStringLiteral("127.0.0.1"));
        QCOMPARE(Preferences::ipcDialHostOf(QString()), QStringLiteral("127.0.0.1"));
        QCOMPARE(Preferences::ipcDialHostOf(QStringLiteral("::")), QStringLiteral("::1"));
        QCOMPARE(Preferences::ipcDialHostOf(QStringLiteral("192.0.2.7")), QStringLiteral("192.0.2.7"));
    }

    void initTestCase()
    {
        QVERIFY(m_tmpDir.isValid());
        m_prefsPath = m_tmpDir.filePath(QStringLiteral("preferences.yml"));
        eMule::thePrefs.load(m_prefsPath);

        // Start minimal IPC server on ephemeral port
        m_server = new QTcpServer(this);
        QVERIFY(m_server->listen(QHostAddress::LocalHost, 0));
        const quint16 port = m_server->serverPort();

        // Accept incoming connection and set up server-side handler
        connect(m_server, &QTcpServer::newConnection, this, [this] {
            auto* socket = m_server->nextPendingConnection();
            m_serverConn = new IpcConnection(socket, this);
            connect(m_serverConn, &IpcConnection::messageReceived,
                    this, &tst_PreferencesIpc::handleServerMessage);
        });

        // Connect client to server
        auto* clientSocket = new QTcpSocket;
        clientSocket->connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(clientSocket->waitForConnected(3000));
        QVERIFY(m_server->waitForNewConnection(3000));

        m_conn = new IpcConnection(clientSocket, this);

        // Handshake
        IpcMessage handshake(IpcMsgType::Handshake);
        handshake.append(QString::fromLatin1(ProtocolVersion));

        IpcMessage hsResp = sendAndWait(std::move(handshake));
        QVERIFY2(hsResp.isValid(), "Handshake response not received");
        QCOMPARE(hsResp.type(), IpcMsgType::HandshakeOk);
    }

    void cleanupTestCase()
    {
        delete m_conn;
        m_conn = nullptr;
        delete m_serverConn;
        m_serverConn = nullptr;
        delete m_server;
        m_server = nullptr;
    }

    // ----- Test cases --------------------------------------------------------

    void setAndGet_maxDownload()
    {
        IpcMessage resp = setPreference(QStringLiteral("maxDownload"), 100000);
        QVERIFY2(resp.isValid(), "SetPreferences response not received");

        QCborMap prefs = getPreferences();
        QVERIFY(!prefs.isEmpty());

        auto actual = static_cast<uint32_t>(prefs.value(QStringLiteral("maxDownload")).toInteger());
        QCOMPARE(actual, uint32_t(100000));
    }

    void setAndGet_multipleValues()
    {
        const uint32_t values[] = {100000, 50000, 1, 0, 999999};

        for (uint32_t expected : values) {
            setPreference(QStringLiteral("maxDownload"), static_cast<qint64>(expected));

            QCborMap prefs = getPreferences();
            QVERIFY(!prefs.isEmpty());
            auto actual = static_cast<uint32_t>(prefs.value(QStringLiteral("maxDownload")).toInteger());
            QCOMPARE(actual, expected);
        }
    }

    void setAndGet_yamlPersistence()
    {
        setPreference(QStringLiteral("maxDownload"), 100000);
        setPreference(QStringLiteral("maxGraphDownloadRate"), 125000);

        // Give save a moment to flush to disk
        QTest::qWait(200);

        uint32_t diskMaxDown = readYamlValue(QStringLiteral("bandwidth"), QStringLiteral("maxDownload"));
        QCOMPARE(diskMaxDown, uint32_t(100000));

        uint32_t diskCapacity = readYamlValue(QStringLiteral("bandwidth"), QStringLiteral("maxGraphDownloadRate"));
        QCOMPARE(diskCapacity, uint32_t(125000));
    }

    void setAndGet_maxGraphDownloadRate()
    {
        setPreference(QStringLiteral("maxGraphDownloadRate"), 200000);

        QCborMap prefs = getPreferences();
        QVERIFY(!prefs.isEmpty());
        auto actual = static_cast<uint32_t>(prefs.value(QStringLiteral("maxGraphDownloadRate")).toInteger());
        QCOMPARE(actual, uint32_t(200000));
    }

    void setAndGet_maxConnections()
    {
        setPreference(QStringLiteral("maxConnections"), 1000);

        QCborMap prefs = getPreferences();
        QVERIFY(!prefs.isEmpty());
        auto actual = static_cast<uint16_t>(prefs.value(QStringLiteral("maxConnections")).toInteger());
        QCOMPARE(actual, uint16_t(1000));
    }

    // a hand-edited preferences.yml is held to the ranges of IPC and REST
    void load_outOfRangeYamlIsHeld_data()
    {
        QTest::addColumn<QString>("bad");
        for (const char* bad : {"2147483647", "-2147483647", "-1", "0", "65535", "65537", "4000000000"})
            QTest::newRow(bad) << QString::fromLatin1(bad);
    }

    void load_outOfRangeYamlIsHeld()
    {
        QFETCH(QString, bad);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("preferences.yml"));
        {
            eMule::Preferences prefs;
            prefs.load(path);
            QVERIFY(prefs.save());
        }
        YAML::Node root = YAML::LoadFile(path.toStdString());
        int edited = 0;
        const std::function<void(YAML::Node)> spoil = [&](YAML::Node map) {
            for (auto it : map) {
                YAML::Node value = it.second;
                const auto key = it.first.as<std::string>();
                double number = 0;
                if (value.IsMap()) {
                    spoil(value);
                } else if (value.IsScalar() && key != "startVersion"
                           && YAML::convert<double>::decode(value, number)) {
                    map[key] = bad.toStdString();
                    ++edited;
                }
            }
        };
        spoil(root);
        QVERIFY(edited > 200);
        {
            std::ofstream out(path.toStdString(), std::ios::trunc);
            out << root;
        }

        eMule::Preferences prefs;
        QVERIFY(prefs.load(path));
        const QCborMap map = prefs.toIpcMap();
        // 0 has a meaning of its own there: never disable, any free port
        const QStringList zeroAllowed{QStringLiteral("deadServerRetries"), QStringLiteral("webServerPort")};
        QStringList problems;
        for (auto it = map.begin(); it != map.end(); ++it) {
            const QString key = it.key().toString();
            const eMule::PrefSpec* spec = eMule::findPreferenceSpec(key);
            if (!spec || spec->kind != eMule::PrefSpec::Kind::Int)
                continue;
            const double v = it.value().toDouble();
            if (v == 0 && zeroAllowed.contains(key))
                continue;
            if (v < spec->min.value_or(v) || v > spec->max.value_or(v))
                problems << QStringLiteral("%1=%2").arg(key).arg(v);
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral(", "))));

        // not in the schema, held to the Options pages
        QVERIFY(prefs.fileBufferSize() >= 16u * 1024 && prefs.fileBufferSize() <= 64u * 1024 * 1024);
        QVERIFY(prefs.usenetRetryIntervalSeconds() >= 0 && prefs.usenetRetryIntervalSeconds() <= 3600);
        QVERIFY(prefs.dynUpNumberOfPings() >= 1 && prefs.dynUpNumberOfPings() <= 100);
        QVERIFY(prefs.portMapLeaseSecs() <= 86400);
        QVERIFY(prefs.commitFiles() >= 0 && prefs.commitFiles() <= 2);
        eMule::BackgroundFileWriter::instance().flush();
    }

    void load_newsServersAreSanitized()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("preferences.yml"));
        {
            std::ofstream out(path.toStdString());
            out << "network:\n  port: 70000\n  udpPort: 70000\n"
                   "usenet:\n  servers:\n"
                   "    - {host: a.example, port: 70000, tls: 256, certVerification: 256, quotaKind: 9,"
                   " maxConnections: 100000, retention: -5, quotaBytes: -1}\n";
        }
        eMule::Preferences prefs;
        QVERIFY(prefs.load(path));
        QVERIFY(prefs.port() != 4464);      // not wrapped
        QVERIFY(prefs.udpPort() != 4464);
        QVERIFY(prefs.udpPort() != 0);      // nor taken for "UDP off"
        QCOMPARE(prefs.usenetServers().size(), 1);
        const eMule::NewsServer s = prefs.usenetServers().first();
        QCOMPARE(s.port, eMule::kDefaultNntpTlsPort);
        QCOMPARE(s.tlsMode, eMule::NntpTlsMode::Implicit);
        QCOMPARE(s.certVerification, eMule::NntpCertVerification::Strict);
        QCOMPARE(s.quotaKind, eMule::NntpQuotaKind::None);
        QCOMPARE(s.maxConnections, eMule::Preferences::kMaxUsenetConnections);
        QCOMPARE(s.retention, 0);
        QCOMPARE(s.quotaBytes, 0);
        QVERIFY(!s.accountId.isEmpty());
        eMule::BackgroundFileWriter::instance().flush();
    }
};

QTEST_MAIN(tst_PreferencesIpc)
#include "tst_PreferencesIpc.moc"
