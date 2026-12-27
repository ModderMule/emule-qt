/// @file tst_SingleInstance.cpp
/// @brief One GUI per install dir and profile (issue #29).

#include "app/SingleInstance.h"

#include <QDir>
#include <QFile>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <memory>

using namespace eMule;

class tst_SingleInstance : public QObject {
    Q_OBJECT

private slots:
    void init();
    void sameDirsHaveOnePrimary();
    void otherConfigDirIsItsOwnInstance();
    void otherInstallDirIsItsOwnInstance();
    void spellingOfTheDirDoesNotMatter();
    void lockIsFreedWhenThePrimaryGoes();
    void forwardReachesThePrimary();
    void forwardWithoutPrimaryFails();
    void linksGoToTheRunningWindow_data();
    void linksGoToTheRunningWindow();
    void secondWindowTakesOver();
    void linksBeforeTheReceiverAreKept();
    void linksGoToTheScriptWindow();
    void scriptWindowDoesNotBlockNormalStarts();
    void normalWindowGetsTheLinksFirst();
    void secondScriptWindowTakesOver();
    void bareShellOpenIsAPlainStart();
    void relativeFileArgsBecomeAbsolute();

private:
    std::unique_ptr<QTemporaryDir> m_app;
    std::unique_ptr<QTemporaryDir> m_config;
};

namespace {

/// The primary on its own thread: forwardToPrimary() blocks until it answers.
class PrimaryThread : public QThread {
public:
    PrimaryThread(QString appDir, QString configDir, bool script = false)
        : m_appDir(std::move(appDir)), m_configDir(std::move(configDir)), m_script(script) {}

    std::atomic_bool ready{false};
    std::atomic_bool primary{false};
    QStringList received;   // read after wait()
    QString receivedToken;

protected:
    void run() override
    {
        SingleInstance instance(m_appDir, m_configDir);
        if (m_script)
            instance.startScriptWindow();
        primary = m_script || instance.tryBecomePrimary();
        QObject::connect(&instance, &SingleInstance::activationRequested, &instance,
                         [this](const QStringList& args, const QString& token) {
            received = args;
            receivedToken = token;
            quit();
        });
        ready = true;
        if (primary)
            exec();
    }

private:
    QString m_appDir;
    QString m_configDir;
    bool m_script;
};

const QStringList kLink{QStringLiteral("ed2k://|file|a.bin|1|00000000000000000000000000000000|/")};

bool answers(const QString& name)
{
    QLocalSocket socket;
    socket.connectToServer(name);
    return socket.waitForConnected(100);
}

} // namespace

void tst_SingleInstance::init()
{
    m_app = std::make_unique<QTemporaryDir>();
    m_config = std::make_unique<QTemporaryDir>();
    QVERIFY(m_app->isValid() && m_config->isValid());
}

void tst_SingleInstance::sameDirsHaveOnePrimary()
{
    SingleInstance first(m_app->path(), m_config->path());
    SingleInstance second(m_app->path(), m_config->path());
    QVERIFY(first.tryBecomePrimary());
    QVERIFY(!second.tryBecomePrimary());
}

void tst_SingleInstance::otherConfigDirIsItsOwnInstance()
{
    QTemporaryDir other;
    SingleInstance first(m_app->path(), m_config->path());
    SingleInstance second(m_app->path(), other.path());
    QVERIFY(first.tryBecomePrimary());
    QVERIFY(second.tryBecomePrimary());
    QVERIFY(first.serverName() != second.serverName());
}

void tst_SingleInstance::otherInstallDirIsItsOwnInstance()
{
    QTemporaryDir other;
    SingleInstance first(m_app->path(), m_config->path());
    SingleInstance second(other.path(), m_config->path());
    QVERIFY(first.tryBecomePrimary());
    QVERIFY(second.tryBecomePrimary());
}

void tst_SingleInstance::spellingOfTheDirDoesNotMatter()
{
    QVERIFY(QDir(m_config->path()).mkdir(QStringLiteral("sub")));
    const QString roundabout = m_config->path() + QStringLiteral("/sub/../");
    SingleInstance first(m_app->path(), m_config->path());
    SingleInstance second(m_app->path() + QLatin1Char('/'), roundabout);
    QCOMPARE(first.serverName(), second.serverName());
}

void tst_SingleInstance::lockIsFreedWhenThePrimaryGoes()
{
    {
        SingleInstance first(m_app->path(), m_config->path());
        QVERIFY(first.tryBecomePrimary());
    }
    SingleInstance second(m_app->path(), m_config->path());
    QVERIFY(second.tryBecomePrimary());
}

void tst_SingleInstance::forwardReachesThePrimary()
{
    PrimaryThread thread(m_app->path(), m_config->path());
    thread.start();
    QTRY_VERIFY(thread.ready);
    QVERIFY(thread.primary);

    // GNOME dock start: its token lets the running window take the focus
    qputenv("XDG_ACTIVATION_TOKEN", "dock-token-1");
    SingleInstance second(m_app->path(), m_config->path());
    QVERIFY(!second.tryBecomePrimary());
    const QStringList args{QStringLiteral("ed2k://|file|a.bin|1|00000000000000000000000000000000|/"),
                           QStringLiteral("/tmp/x.nzb")};
    QVERIFY(second.forwardToPrimary(args));
    QVERIFY(thread.wait(5000));
    qunsetenv("XDG_ACTIVATION_TOKEN");
    QCOMPARE(thread.received, args);
    QCOMPARE(thread.receivedToken, QStringLiteral("dock-token-1"));
}

void tst_SingleInstance::forwardWithoutPrimaryFails()
{
    SingleInstance lonely(m_app->path(), m_config->path());
    QVERIFY(!lonely.forwardToPrimary({}, 300));
}

void tst_SingleInstance::linksGoToTheRunningWindow_data()
{
    QTest::addColumn<bool>("ownWindow");
    QTest::newRow("own core") << false;
    QTest::newRow("remote core") << true;
}

/// The browser starts the GUI once per link: never a second window, remote core or not.
void tst_SingleInstance::linksGoToTheRunningWindow()
{
    QFETCH(bool, ownWindow);
    PrimaryThread thread(m_app->path(), m_config->path());
    thread.start();
    QTRY_VERIFY(thread.ready);

    const QStringList args{QStringLiteral("ed2k://|file|a.bin|1|00000000000000000000000000000000|/")};
    SingleInstance second(m_app->path(), m_config->path());
    QCOMPARE(second.start(args, ownWindow), SingleInstance::Start::HandedOver);
    QVERIFY(thread.wait(5000));
    QCOMPARE(thread.received, args);
}

/// Remote core: a plain start opens another window, which gets the links once the first is gone.
void tst_SingleInstance::secondWindowTakesOver()
{
    auto first = std::make_unique<SingleInstance>(m_app->path(), m_config->path());
    QCOMPARE(first->start({}, true), SingleInstance::Start::Run);
    SingleInstance second(m_app->path(), m_config->path());
    QCOMPARE(second.start({}, true), SingleInstance::Start::Run);

    first.reset();
    QTRY_VERIFY_WITH_TIMEOUT([&second] {
        QLocalSocket socket;
        socket.connectToServer(second.serverName());
        return socket.waitForConnected(100);
    }(), 5000);
}

/// A link during the splash: main() connects the signal later.
void tst_SingleInstance::linksBeforeTheReceiverAreKept()
{
    SingleInstance primary(m_app->path(), m_config->path());
    QVERIFY(primary.tryBecomePrimary());

    const QStringList args{QStringLiteral("magnet:?xt=urn:btih:0")};
    std::atomic_bool sent{false};
    std::unique_ptr<QThread> sender(QThread::create([&] {
        SingleInstance second(m_app->path(), m_config->path());
        sent = second.start(args, true) == SingleInstance::Start::HandedOver;
    }));
    sender->start();
    QTRY_VERIFY(sender->isFinished());
    QVERIFY(sent);

    QSignalSpy spy(&primary, &SingleInstance::activationRequested);
    QTRY_COMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toStringList(), args);
}

/// Only a connect script's window is open: it takes the link, own core or not.
void tst_SingleInstance::linksGoToTheScriptWindow()
{
    for (const bool ownWindow : {false, true}) {
        PrimaryThread thread(m_app->path(), m_config->path(), true);
        thread.start();
        QTRY_VERIFY(thread.ready);
        SingleInstance click(m_app->path(), m_config->path());
        QCOMPARE(click.start(kLink, ownWindow), SingleInstance::Start::HandedOver);
        QVERIFY(thread.wait(5000));
        QCOMPARE(thread.received, kLink);
        // The click left nothing behind
        SingleInstance next(m_app->path(), m_config->path());
        QVERIFY(next.tryBecomePrimary());
    }
}

void tst_SingleInstance::scriptWindowDoesNotBlockNormalStarts()
{
    SingleInstance script(m_app->path(), m_config->path());
    script.startScriptWindow();
    SingleInstance normal(m_app->path(), m_config->path());
    QCOMPARE(normal.start({}, false), SingleInstance::Start::Run);
    QVERIFY(answers(normal.serverName()));
}

void tst_SingleInstance::normalWindowGetsTheLinksFirst()
{
    SingleInstance script(m_app->path(), m_config->path());
    script.startScriptWindow();
    QSignalSpy spy(&script, &SingleInstance::activationRequested);
    PrimaryThread thread(m_app->path(), m_config->path());
    thread.start();
    QTRY_VERIFY(thread.ready);
    SingleInstance click(m_app->path(), m_config->path());
    QCOMPARE(click.start(kLink, true), SingleInstance::Start::HandedOver);
    QVERIFY(thread.wait(5000));
    QCOMPARE(thread.received, kLink);
    QCOMPARE(spy.count(), 0);
}

void tst_SingleInstance::secondScriptWindowTakesOver()
{
    auto first = std::make_unique<SingleInstance>(m_app->path(), m_config->path());
    first->startScriptWindow();
    SingleInstance second(m_app->path(), m_config->path());
    second.startScriptWindow();
    const QString name = second.serverName() + QStringLiteral("-s");
    QVERIFY(answers(name));
    first.reset();
    QVERIFY(!answers(name));
    QTRY_VERIFY_WITH_TIMEOUT(answers(name), 5000);
}

/// Linux dock icon: Exec=emuleqt --shell-open %U without a link.
void tst_SingleInstance::bareShellOpenIsAPlainStart()
{
    SingleInstance first(m_app->path(), m_config->path());
    QVERIFY(first.tryBecomePrimary());
    SingleInstance second(m_app->path(), m_config->path());
    QCOMPARE(second.start({QStringLiteral("--shell-open")}, true), SingleInstance::Start::Run);
}

void tst_SingleInstance::relativeFileArgsBecomeAbsolute()
{
    const QString oldCwd = QDir::currentPath();
    QVERIFY(QDir::setCurrent(m_config->path()));
    QFile file(QStringLiteral("x.nzb"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();

    const QString link = QStringLiteral("ed2k://|server|1.2.3.4|4661|/");
    const QStringList out = SingleInstance::absoluteArgs({QStringLiteral("x.nzb"), link});
    QDir::setCurrent(oldCwd);

    QCOMPARE(out.size(), 2);
    QCOMPARE(QFileInfo(out[0]).canonicalFilePath(),
             QFileInfo(m_config->path() + QStringLiteral("/x.nzb")).canonicalFilePath());
    QCOMPARE(out[1], link);
}

QTEST_GUILESS_MAIN(tst_SingleInstance)
#include "tst_SingleInstance.moc"
