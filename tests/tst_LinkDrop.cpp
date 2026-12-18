/// @file tst_LinkDrop.cpp
/// @brief Links and .emulecollection files the main window takes from a drop.

#include "utils/LinkDrop.h"

#include <QFile>
#include <QMimeData>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <utility>

using namespace eMule::gui;

namespace {
const QString kEd2k = QStringLiteral("ed2k://|file|My File.avi|1000|0123456789ABCDEF0123456789ABCDEF|/");
const QString kEd2k2 = QStringLiteral("ed2k://|file|b.avi|2000|1123456789ABCDEF0123456789ABCDEF|/");
const QString kEd3k = QStringLiteral("ed3k:file?b3=abc&sz=5&dn=a%20b.avi");
const QString kMagnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=x");

/// A platform drop: raw bytes on demand. setData() would make QUrls of the list and lose eD2K links
class RawUriListMime : public QMimeData {
public:
    explicit RawUriListMime(QByteArray list) : m_list(std::move(list)) {}
    QStringList formats() const override { return {QStringLiteral("text/uri-list")}; }
    bool hasFormat(const QString& type) const override { return formats().contains(type); }

protected:
    QVariant retrieveData(const QString& type, QMetaType) const override
    {
        return hasFormat(type) ? QVariant(m_list) : QVariant();
    }

private:
    QByteArray m_list;
};
} // namespace

class tst_LinkDrop : public QObject {
    Q_OBJECT

private slots:
    void collections();
    void plainText();
    void proseAroundLinks();
    void htmlAnchors();
    void htmlWithoutOurAnchorsFallsBackToText();
    void uriListThatQUrlRefuses();
    void webShareLink();
    void urlFile();
    void othersAreLeftAlone();

private:
    QString makeFile(const QString& name, const QByteArray& data = "x");
    QTemporaryDir m_dir;
};

QString tst_LinkDrop::makeFile(const QString& name, const QByteArray& data)
{
    QFile f(m_dir.filePath(name));
    if (!f.open(QIODevice::WriteOnly))
        return {};
    f.write(data);
    return f.fileName();
}

void tst_LinkDrop::collections()
{
    const QString a = makeFile(QStringLiteral("a.emulecollection"));
    const QString b = makeFile(QStringLiteral("B.eMuleCollection"));
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(a), QUrl::fromLocalFile(makeFile(QStringLiteral("c.txt"))), QUrl::fromLocalFile(b),
                  QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("missing.emulecollection"))),
                  QUrl(QStringLiteral("https://example.org/d.emulecollection"))});
    QCOMPARE(collectionDropFiles(&mime), QStringList({a, b}));
    QVERIFY(linkDropLinks(&mime).isEmpty());
    QVERIFY(collectionDropFiles(nullptr).isEmpty());
}

void tst_LinkDrop::plainText()
{
    QMimeData mime;
    mime.setText(kEd2k + u"\r\n" + kEd3k + u'\n' + kMagnet + u'\n' + kEd3k);
    QCOMPARE(linkDropLinks(&mime), QStringList({kEd2k, kEd3k, kMagnet}));
}

void tst_LinkDrop::proseAroundLinks()
{
    QMimeData mime;
    mime.setText(QStringLiteral("get ") + kEd3k + QStringLiteral(" or ") + kEd2k + kEd2k2);
    QCOMPARE(linkDropLinks(&mime), QStringList({kEd3k, kEd2k + kEd2k2}));
}

void tst_LinkDrop::htmlAnchors()
{
    QString escaped = kEd3k;
    escaped.replace(u'&', QStringLiteral("&amp;"));
    QString encoded = kEd2k2;
    encoded.replace(u'|', QStringLiteral("%7C"));
    QMimeData mime;
    mime.setHtml(QStringLiteral("<a class=x href=\"%1\">one</a> <A HREF='%2'>two</A> <a href=\"https://example.org\">no</a>")
                     .arg(escaped, encoded));
    mime.setText(QStringLiteral("one two no"));
    QCOMPARE(linkDropLinks(&mime), QStringList({kEd3k, kEd2k2}));
}

void tst_LinkDrop::htmlWithoutOurAnchorsFallsBackToText()
{
    QMimeData mime;
    mime.setHtml(QStringLiteral("<p>some text</p>"));
    mime.setText(kEd2k);
    QCOMPARE(linkDropLinks(&mime), QStringList{kEd2k});
}

void tst_LinkDrop::uriListThatQUrlRefuses()
{
    const RawUriListMime mime(kEd2k2.toUtf8() + "\r\n");
    QCOMPARE(linkDropLinks(&mime), QStringList{kEd2k2});
}

void tst_LinkDrop::webShareLink()
{
    QMimeData mime;
    mime.setText(QStringLiteral("https://emule-qt.org/open/#")
                 + QString::fromLatin1(QUrl::toPercentEncoding(kEd2k, ":/")));
    QCOMPARE(linkDropLinks(&mime), QStringList{kEd2k});
}

void tst_LinkDrop::urlFile()
{
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(makeFile(QStringLiteral("l.url"),
                                               "[InternetShortcut]\r\nURL=" + kEd2k2.toUtf8() + "\r\nIconIndex=0\r\n"))});
    QCOMPARE(linkDropLinks(&mime), QStringList{kEd2k2});

    QMimeData web;
    web.setUrls({QUrl::fromLocalFile(makeFile(QStringLiteral("w.url"), "[InternetShortcut]\nURL=https://example.org/\n"))});
    QVERIFY(linkDropLinks(&web).isEmpty());
}

void tst_LinkDrop::othersAreLeftAlone()
{
    QVERIFY(linkDropLinks(nullptr).isEmpty());
    QMimeData mime;
    mime.setUrls({QUrl(QStringLiteral("https://example.org/a.nzb")), QUrl::fromLocalFile(makeFile(QStringLiteral("a.torrent")))});
    QVERIFY(linkDropLinks(&mime).isEmpty());
    mime.clear();
    mime.setText(QStringLiteral("about ed2k and ed3k: two networks"));
    QVERIFY(linkDropLinks(&mime).isEmpty());
}

QTEST_MAIN(tst_LinkDrop)
#include "tst_LinkDrop.moc"
