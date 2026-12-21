/// @file tst_KadCallbackCrypt.cpp
/// @brief Kad callback crypt fields (amule#2922): wire layout, dial decision, target and
/// requester state. Layout as aMule's KadCallbackCrypt.h (#2952).

#include "TestHelpers.h"

#include "kademlia/KadCallbackCrypt.h"
#include "utils/Opcodes.h"

#include <QTest>

using namespace eMule;
using namespace eMule::kad::callbackcrypt;

class tst_KadCallbackCrypt : public QObject {
    Q_OBJECT

private slots:
    void sizes_matchTheAgreedLayout();
    void relayedCallbackSize_dropsPartialAndOversizeTail();
    void parseCallback_readsFieldsAfterTheLegacyPart();
    void reask_buildsAndParsesTheAgreedBytes();
    void parseReask_refusesMalformed();
    void decide_followsTheSpec();
    void pending_reaskBeforeCallback();
    void pending_callbackWaitsForReask();
    void pending_plainThenReaskDialsAgain();
    void pending_expires();
    void sentReasks_takesANotFoundOnce();
};

namespace {

Fields sampleFields()
{
    Fields f;
    f.cryptOptions = 0x07;
    for (uint8 i = 0; i < 16; ++i)
        f.userHash[i] = static_cast<uint8>(0xA0 + i);
    return f;
}

} // namespace

void tst_KadCallbackCrypt::sizes_matchTheAgreedLayout()
{
    QCOMPARE(kLegacyRequestSize, 34u);
    QCOMPARE(kExtendedRequestSize, 55u);
    QCOMPARE(kLegacyCallbackSize, 38u);
    QCOMPARE(kExtendedCallbackSize, 55u);
    QCOMPARE(kMaxTailSize, 256u);
    QCOMPARE(int(OP_KADCALLBACK_CRYPT), 0xAD);
    QCOMPARE(MODMISC_KADCALLBACK_CRYPT, 1u << 12);
}

void tst_KadCallbackCrypt::relayedCallbackSize_dropsPartialAndOversizeTail()
{
    QCOMPARE(relayedCallbackSize(34), 38u);
    QCOMPARE(relayedCallbackSize(38), 38u);      // hint slot only
    QCOMPARE(relayedCallbackSize(54), 38u);      // partial extension
    QCOMPARE(relayedCallbackSize(55), 55u);
    QCOMPARE(relayedCallbackSize(55 + 256), 55u + 256u);
    QCOMPARE(relayedCallbackSize(55 + 257), 55u);  // tail dropped, fields kept
}

void tst_KadCallbackCrypt::parseCallback_readsFieldsAfterTheLegacyPart()
{
    std::vector<uint8> body(kLegacyCallbackSize, 0x11);
    QVERIFY(!parseCallback(body.data(), static_cast<uint32>(body.size())));

    const Fields f = sampleFields();
    body.push_back(f.cryptOptions);
    body.insert(body.end(), f.userHash.begin(), f.userHash.end());
    body.insert(body.end(), {0x7F, 0x01, 0x00});   // a tail element: ignored
    const auto got = parseCallback(body.data(), static_cast<uint32>(body.size()));
    QVERIFY(got);
    QCOMPARE(got->cryptOptions, f.cryptOptions);
    QVERIFY(got->userHash == f.userHash);

    // a zero hash names nobody
    std::fill(body.begin() + kLegacyCallbackSize + 1, body.begin() + kExtendedCallbackSize, 0);
    QVERIFY(!parseCallback(body.data(), static_cast<uint32>(body.size())));
}

void tst_KadCallbackCrypt::reask_buildsAndParsesTheAgreedBytes()
{
    uint8 buddy[16];
    uint8 file[16];
    for (uint8 i = 0; i < 16; ++i) {
        buddy[i] = static_cast<uint8>(0x10 + i);
        file[i] = static_cast<uint8>(0x30 + i);
    }
    const Fields f = sampleFields();
    const auto body = buildReask(buddy, f, file, 0x1234);

    // <BuddyID 16><zero 16><0xAD><UserHash 16><CryptOptions 1><FileHash 16><zero 4><TCPPort 2 LE>
    QCOMPARE(body.size(), size_t(16 + 16 + 40));
    QVERIFY(std::equal(buddy, buddy + 16, body.begin()));
    QVERIFY(std::all_of(body.begin() + 16, body.begin() + 32, [](uint8 b) { return b == 0; }));
    QCOMPARE(body[32], uint8(0xAD));
    QVERIFY(std::equal(f.userHash.begin(), f.userHash.end(), body.begin() + 33));
    QCOMPARE(body[49], f.cryptOptions);
    QVERIFY(std::equal(file, file + 16, body.begin() + 50));
    // eMuleAI's buddy reads bytes 66-71 as IP + port, and ignores them with a zero IP
    QVERIFY(std::all_of(body.begin() + 66, body.begin() + 70, [](uint8 b) { return b == 0; }));
    QCOMPARE(body[70], uint8(0x34));
    QCOMPARE(body[71], uint8(0x12));

    // The buddy drops the BuddyID; the target reads from the zero hash on
    const auto got = parseReask(body.data() + 16, static_cast<uint32>(body.size() - 16));
    QVERIFY(got);
    QCOMPARE(got->tcpPort, uint16(0x1234));
    QCOMPARE(got->fields.cryptOptions, f.cryptOptions);
    QVERIFY(got->fields.userHash == f.userHash);
    QVERIFY(std::equal(file, file + 16, got->fileHash.begin()));
}

void tst_KadCallbackCrypt::parseReask_refusesMalformed()
{
    uint8 buddy[16] = {};
    uint8 file[16] = {1};
    auto body = buildReask(buddy, sampleFields(), file, 4662);
    const uint8* control = body.data() + 16;
    const auto size = static_cast<uint32>(body.size() - 16);

    QVERIFY(parseReask(control, size));
    QVERIFY(!parseReask(control, size - 1));                 // short
    auto rendezvous = body;
    rendezvous[32] = OP_RENDEZVOUS;
    QVERIFY(!parseReask(rendezvous.data() + 16, size));      // another control message
    auto hashed = body;
    hashed[20] = 1;
    QVERIFY(!parseReask(hashed.data() + 16, size));          // no zero file hash: a real reask
    auto noPort = body;
    noPort[70] = noPort[71] = 0;
    QVERIFY(!parseReask(noPort.data() + 16, size));
    auto noHash = buildReask(buddy, Fields{}, file, 4662);
    QVERIFY(!parseReask(noHash.data() + 16, size));
}

void tst_KadCallbackCrypt::decide_followsTheSpec()
{
    QCOMPARE(decide({.haveFields = true, .weRequire = true}), Dial::WithHash);
    QCOMPARE(decide({.haveFields = true}), Dial::WithHash);
    QCOMPARE(decide({}), Dial::Plain);                                   // nobody requires
    QCOMPARE(decide({.weRequire = true, .knownClientDials = true}), Dial::Plain);
    QCOMPARE(decide({.weRequire = true}), Dial::Wait);                   // legacy buddy
    QCOMPARE(decide({.weRequire = true, .buddyRelays = true}), Dial::None);
}

void tst_KadCallbackCrypt::pending_reaskBeforeCallback()
{
    Pending p;
    const Fields f = sampleFields();
    QCOMPARE(p.noteReask(0x01020304, 4662, f, 1000), ReaskAction::Keep);
    QVERIFY(!p.takeFields(0x01020304, 4663, 1100));    // other port
    const auto got = p.takeFields(0x01020304, 4662, 1100);
    QVERIFY(got);
    QVERIFY(got->userHash == f.userHash);
    QVERIFY(!p.takeFields(0x01020304, 4662, 1200));    // taken once
    QCOMPARE(p.size(), size_t(0));
}

void tst_KadCallbackCrypt::pending_callbackWaitsForReask()
{
    Pending p;
    p.wait(0x01020304, 4662, 1000);
    QCOMPARE(p.noteReask(0x01020304, 4662, sampleFields(), 2000), ReaskAction::DialWaiting);
    // after the 3 s wait, a late reask is only kept
    p.wait(0x05060708, 4662, 1000);
    QCOMPARE(p.noteReask(0x05060708, 4662, sampleFields(), 1000 + kWaitMs), ReaskAction::Keep);
}

void tst_KadCallbackCrypt::pending_plainThenReaskDialsAgain()
{
    Pending p;
    p.notePlain(0x01020304, 4662, 1000);
    QCOMPARE(p.noteReask(0x01020304, 4662, sampleFields(), 5000), ReaskAction::DialAgain);
    // once only
    QCOMPARE(p.noteReask(0x01020304, 4662, sampleFields(), 5100), ReaskAction::Keep);
}

void tst_KadCallbackCrypt::pending_expires()
{
    Pending p;
    p.noteReask(0x01020304, 4662, sampleFields(), 1000);
    QVERIFY(!p.takeFields(0x01020304, 4662, 1000 + kFieldsTtlMs));
    QCOMPARE(p.size(), size_t(0));
    for (uint32 i = 0; i < kMaxEntries + 10; ++i)
        p.notePlain(i + 1, 4662, 2000);
    QCOMPARE(p.size(), kMaxEntries);
}

void tst_KadCallbackCrypt::sentReasks_takesANotFoundOnce()
{
    SentReasks s;
    s.note(0, 1000);                          // no address yet: nothing kept
    QVERIFY(!s.takeNotFound(0, 1000));
    s.note(0x01020304, 1000);
    QVERIFY(!s.takeNotFound(0x01020305, 1100));
    QVERIFY(s.takeNotFound(0x01020304, 1100));
    QVERIFY(!s.takeNotFound(0x01020304, 1200));   // once
    s.note(0x01020304, 1000);
    QVERIFY(!s.takeNotFound(0x01020304, 1000 + kNotFoundWindowMs));
}

QTEST_GUILESS_MAIN(tst_KadCallbackCrypt)
#include "tst_KadCallbackCrypt.moc"
