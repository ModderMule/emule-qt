/// @file tst_CompletionCommand.cpp
/// @brief The program run for a finished download: placeholders, no way for a name to add
/// arguments, which networks run it, once per download.

#include "TestHelpers.h"

#include "CompletionRunner.h"
#include "prefs/Preferences.h"
#include "utils/CompletionCommand.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using CompletionCommand::Target;

namespace {

CompletedDownload sample()
{
    CompletedDownload d;
    d.network = CompletedDownload::Torrent;
    d.id = QStringLiteral("bt:v1:AA");
    d.name = QStringLiteral("My Show");
    d.category = QStringLiteral("TV");
    d.contentPath = QStringLiteral("/dl/My Show");
    d.rootPath = d.contentPath;
    d.savePath = QStringLiteral("/dl");
    d.files = 3;
    d.size = 1234;
    d.origin = QStringLiteral("https://t.example/announce");
    d.hashV1 = QStringLiteral("aa");
    d.comment = QStringLiteral("note");
    return d;
}

} // namespace

class tst_CompletionCommand : public QObject {
    Q_OBJECT

private slots:
    void expandsPlaceholders_data();
    void expandsPlaceholders();
    void aValueIsNotExpandedAgain();
    void splitsBeforeExpanding();
    void batchFilesGetHarmlessValues();
    void nativeArgumentsQuote();
    void pathsOfOneAndSeveralFiles();
    void runsAProgram();
    void networksAndOncePerDownload();
};

void tst_CompletionCommand::expandsPlaceholders_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<QString>("expected");
    QTest::newRow("all") << QStringLiteral("%N|%P|%L|%F|%R|%D|%C|%Z|%K|%T|%I|%J|%M")
                         << QStringLiteral("My Show|bittorrent|TV|/dl/My Show|/dl/My Show|/dl|3|1234|bt:v1:AA|"
                                           "https://t.example/announce|aa|-|note");
    QTest::newRow("percent") << QStringLiteral("100%% %%N") << QStringLiteral("100% %N");
    QTest::newRow("unknown") << QStringLiteral("%x %n %") << QStringLiteral("%x %n %");
}

void tst_CompletionCommand::expandsPlaceholders()
{
    QFETCH(QString, text);
    QFETCH(QString, expected);
    QCOMPARE(CompletionCommand::expand(text, sample()), expected);
}

void tst_CompletionCommand::aValueIsNotExpandedAgain()
{
    CompletedDownload d = sample();
    d.name = QStringLiteral("50%L %F\nx");
    QCOMPARE(CompletionCommand::expand(QStringLiteral("%N"), d), QStringLiteral("50%L %F x"));
}

void tst_CompletionCommand::splitsBeforeExpanding()
{
    QStringList args = CompletionCommand::split(QStringLiteral("  /bin/x --cat=\"%L\" \"%N\" \"\"  %F "));
    QCOMPARE(args, (QStringList{QStringLiteral("/bin/x"), QStringLiteral("--cat=%L"), QStringLiteral("%N"), QString(),
                                QStringLiteral("%F")}));
    CompletedDownload d = sample();
    d.name = QStringLiteral("a\" ; rm -rf / \"b");
    QCOMPARE(CompletionCommand::expand(args.at(2), d), d.name);   // still the one argument
    QVERIFY(CompletionCommand::split(QStringLiteral("   ")).isEmpty());
}

void tst_CompletionCommand::batchFilesGetHarmlessValues()
{
    QCOMPARE(CompletionCommand::targetOf(QStringLiteral("C:\\x\\Done.BAT")), Target::CmdExe);
    QCOMPARE(CompletionCommand::targetOf(QStringLiteral("cmd")), Target::CmdExe);
    QCOMPARE(CompletionCommand::targetOf(QStringLiteral("C:/bat.cmd/x.exe")), Target::Plain);
    CompletedDownload d = sample();
    d.name = QStringLiteral("a\"&calc&%PATH%");
    QCOMPARE(CompletionCommand::expand(QStringLiteral("%N"), d, Target::CmdExe), QStringLiteral("a'&calc&_PATH_"));
}

void tst_CompletionCommand::nativeArgumentsQuote()
{
    QCOMPARE(CompletionCommand::nativeArguments({QStringLiteral("plain"), QStringLiteral("a&calc"), QString(),
                                                 QStringLiteral("C:\\my dir\\"), QStringLiteral("q\"x")}),
             QStringLiteral("plain \"a&calc\" \"\" \"C:\\my dir\\\\\" \"q\\\"x\""));
}

void tst_CompletionCommand::pathsOfOneAndSeveralFiles()
{
    const auto native = [](const char* p) { return QDir::toNativeSeparators(QFileInfo(QString::fromLatin1(p)).absoluteFilePath()); };
    CompletedDownload d;
    d.setPaths({QStringLiteral("/in/a.iso")});
    QCOMPARE(d.files, 1);
    QCOMPARE(d.contentPath, QDir::toNativeSeparators(QStringLiteral("/in/a.iso")));
    QCOMPARE(d.savePath, native("/in"));
    QVERIFY(d.rootPath.isEmpty());
    d.setPaths({QStringLiteral("/in/rel/sub/a"), QStringLiteral("/in/rel/b"), QStringLiteral("/in/rel/subway/c")});
    QCOMPARE(d.files, 3);
    QCOMPARE(d.contentPath, native("/in/rel"));
    QCOMPARE(d.rootPath, d.contentPath);
    QCOMPARE(d.savePath, native("/in"));
}

void tst_CompletionCommand::runsAProgram()
{
#ifdef Q_OS_WIN
    QSKIP("a shell script");
#else
    QTemporaryDir dir;
    const QString script = dir.filePath(QStringLiteral("my script.sh"));
    const QString out = dir.filePath(QStringLiteral("out"));
    QFile f(script);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("#!/bin/sh\nprintf '%s\\n' \"$#\" \"$2\" \"$3\" > \"$1.tmp\" && mv \"$1.tmp\" \"$1\"\n");
    f.close();
    QVERIFY(f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    CompletedDownload d = sample();
    d.name = QStringLiteral("$(id) `id`; \"x\"");
    QVERIFY(CompletionCommand::start(QStringLiteral("\"%1\" \"%2\" \"%N\" %P").arg(script, out), d));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(out), 10000);
    QFile r(out);
    QVERIFY(r.open(QIODevice::ReadOnly));
    QCOMPARE(QString::fromUtf8(r.readAll()), QStringLiteral("3\n%1\nbittorrent\n").arg(d.name));
    QVERIFY(!CompletionCommand::start(dir.filePath(QStringLiteral("missing")), d));
    QVERIFY(!CompletionCommand::start(QString(), d));
#endif
}

void tst_CompletionCommand::networksAndOncePerDownload()
{
    CompletionRunner runner;
    QStringList ran;
    runner.starter = [&ran](const QString& command, const CompletedDownload& d) { ran << command + d.id; };
    const auto done = [&runner](CompletedDownload::Network n, const char* id) {
        CompletedDownload d;
        d.network = n;
        d.id = QString::fromLatin1(id);
        runner.completed(d);
    };
    thePrefs.setCompletionCommand(QStringLiteral("x "));
    thePrefs.setCompletionCommandNetworks(CompletedDownload::Ed3k | CompletedDownload::Usenet);
    done(CompletedDownload::Ed3k, "1");
    QVERIFY(ran.isEmpty());   // off by default
    thePrefs.setCompletionCommandEnabled(true);
    done(CompletedDownload::Ed3k, "1");
    done(CompletedDownload::Ed3k, "1");
    done(CompletedDownload::Usenet, "1");
    done(CompletedDownload::Ed2k, "2");
    done(CompletedDownload::Hoster, "3");
    QCOMPARE(ran, (QStringList{QStringLiteral("x1"), QStringLiteral("x1")}));
    thePrefs.setCompletionCommand({});
    done(CompletedDownload::Ed3k, "4");
    QCOMPARE(ran.size(), 2);
    thePrefs.setCompletionCommandEnabled(false);
    thePrefs.setCompletionCommandNetworks(CompletedDownload::AllNetworks);
}

QTEST_MAIN(tst_CompletionCommand)
#include "tst_CompletionCommand.moc"
