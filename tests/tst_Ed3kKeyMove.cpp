/// @file tst_Ed3kKeyMove.cpp
/// @brief "Move to ... ed3k Key" of many files: one answer for the lot, and a Shared Files
///        fetch that a newer one overtook stops asking for pages (report 99: GUI ran out of RAM).

#include "TestHelpers.h"

#include "MockCore.h"

#include "app/IpcClient.h"
#include "prefs/Preferences.h"
#include "utils/Ed3kKeyMove.h"
#include "utils/SharedFilesFetch.h"

#include <QCborArray>
#include <QCborMap>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using namespace eMule::Ipc;
using testing::MockCore;

class tst_Ed3kKeyMove : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void manyMovesAnswerOnce();
    void anOvertakenFetchStopsAskingForPages();

private:
    QTemporaryDir m_dir;
    std::unique_ptr<MockCore> m_core;
    std::unique_ptr<IpcClient> m_ipc;
};

void tst_Ed3kKeyMove::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
}

void tst_Ed3kKeyMove::init()
{
    m_core = std::make_unique<MockCore>();
    QVERIFY(m_core->listen());
    m_ipc = std::make_unique<IpcClient>();
    m_ipc->connectToDaemon(QHostAddress(QHostAddress::LocalHost), m_core->port());
    QTRY_VERIFY(m_ipc->isConnected());
}

void tst_Ed3kKeyMove::cleanup()
{
    m_ipc.reset();
    m_core.reset();
}

void tst_Ed3kKeyMove::manyMovesAnswerOnce()
{
    // every 4th file refused, like a file not hashed for ed3k yet
    int asked = 0;
    m_core->onRequest = [this, &asked](const IpcMessage& m) {
        if (m.type() != IpcMsgType::MoveEd3kFileKey)
            return;
        if (asked++ % 4 == 3)
            m_core->push(IpcMessage::makeResult(m.seqId(), false,
                                                QCborMap{{QStringLiteral("error"), QStringLiteral("Not an ed3k root.")}}));
        else
            m_core->reply(m);
    };
    QStringList ids;
    for (int i = 0; i < 200; ++i)
        ids << QStringLiteral("%1").arg(i, 32, 16, QLatin1Char('0'));
    QObject context;
    int calls = 0, moved = -1, failed = -1;
    QString why;
    sendEd3kKeyMoves(m_ipc.get(), &context, ids, true, [&](int m, int f, const QString& e) {
        ++calls;
        moved = m;
        failed = f;
        why = e;
    });
    QTRY_COMPARE(calls, 1);
    QCOMPARE(m_core->count(IpcMsgType::MoveEd3kFileKey), 200);
    QCOMPARE(moved, 150);
    QCOMPARE(failed, 50);
    QCOMPARE(why, QStringLiteral("Not an ed3k root."));
    QTest::qWait(50);
    QCOMPARE(calls, 1);
}

void tst_Ed3kKeyMove::anOvertakenFetchStopsAskingForPages()
{
    // a share of many pages; each page says there is more
    m_core->onRequest = [this](const IpcMessage& m) {
        if (m.type() != IpcMsgType::GetSharedFiles)
            return;
        QCborArray page;
        page.append(QCborMap{{QStringLiteral("hash"), QStringLiteral("%1").arg(m.seqId(), 32, 10, QLatin1Char('0'))}});
        m_core->reply(m, QCborMap{{QStringLiteral("files"), page}, {QStringLiteral("more"), true}});
    };
    QObject context;
    bool wanted = true;
    int done = 0;
    fetchSharedFileRows(m_ipc.get(), &context, [&](bool, const QCborArray&) { ++done; }, [&] { return wanted; });
    QTRY_VERIFY(m_core->count(IpcMsgType::GetSharedFiles) >= 3);
    wanted = false;   // a newer fetch took over
    QTest::qWait(100);
    const int asked = m_core->count(IpcMsgType::GetSharedFiles);
    QTest::qWait(200);
    QCOMPARE(m_core->count(IpcMsgType::GetSharedFiles), asked);
    QCOMPARE(done, 0);
}

QTEST_MAIN(tst_Ed3kKeyMove)
#include "tst_Ed3kKeyMove.moc"
