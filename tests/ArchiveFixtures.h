#pragma once

/// @file ArchiveFixtures.h
/// @brief tar, gzip and 7z bytes for the archive tests.

#include <QByteArray>
#include <QList>

#include <zlib.h>

namespace eMule::testing {

struct TarMember {
    QByteArray name;
    QByteArray data;
    char type = '0';
};

inline QByteArray tarHeader(const QByteArray& name, qsizetype size, char type)
{
    QByteArray head(512, '\0');
    const auto put = [&head](qsizetype at, const QByteArray& text) { head.replace(at, text.size(), text); };
    put(0, name.left(100));
    put(100, "0000644");
    put(108, "0000000");
    put(116, "0000000");
    put(124, QByteArray::number(qint64(size), 8).rightJustified(11, '0'));
    put(136, QByteArray::number(qint64(1'760'000'000), 8).rightJustified(11, '0'));
    put(148, "        ");
    head[156] = type;
    put(257, QByteArray("ustar\0" "00", 8));
    int sum = 0;
    for (const char c : std::as_const(head))
        sum += uchar(c);
    put(148, QByteArray::number(sum, 8).rightJustified(6, '0') + QByteArray("\0 ", 2));
    return head;
}

inline QByteArray makeTar(const QList<TarMember>& members, bool ended = true)
{
    QByteArray tar;
    for (const TarMember& m : members) {
        tar += tarHeader(m.name, m.data.size(), m.type) + m.data;
        tar.append((512 - m.data.size() % 512) % 512, '\0');
    }
    return ended ? tar + QByteArray(1024, '\0') : tar;
}

inline QByteArray gzipped(const QByteArray& plain)
{
    z_stream z{};
    if (deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return {};
    QByteArray out(qsizetype(deflateBound(&z, uLong(plain.size()))) + 64, '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(plain.constData()));
    z.avail_in = uInt(plain.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = uInt(out.size());
    deflate(&z, Z_FINISH);
    out.truncate(qsizetype(z.total_out));
    deflateEnd(&z);
    return out;
}

/// By 7-Zip, a block per file, LZMA packed header: folders d, d/sub; d/empty; d/a.txt (3000 bytes),
/// d/c.bin (200, bytes 70 to 270 of the archive), d/sub/b.txt (5000)
inline QByteArray sevenZipOfThree()
{
    return QByteArray::fromBase64(
        "N3q8ryccAATp1sp4wAEAAAAAAAAjAAAAAAAAABpgJQjgC7cAHF0AMJsKZySOX94HhVoYh8117/C0RRw2qS6zesWnAAABAMcOZn/z"
        "ihKhRJViFaFleaM/r55kUOFHoItZoa1JSaf6JsV46Kz+77qDfLA6glil3t8c6wXv5rntBJJLuF63gL4JKhJiIPIDgOgR5rJujwuk"
        "skhJ9oDLw8smDzkirxfYY9cpgSFgM/UvyvHBNe8TKCuNfRLRvyAT0YWFMGeMlKb74X4rKAjAM/CMALi/9CTaHNP6G+FlfvYmzo+x"
        "RhxLO2SeBpYVyE7SYSvaoGkqrA5X/mekGR1IHY+hLm1IYWM+66KZIKzP1lo2oQDgE4cAJF0AMRlK7pPQdipWa18sla3sjWKFovQs"
        "Q6MJJNUbcUpY8lbeBOAAAAAAgTMHrk+groGNAMaoBw0f7gPfop4ENp/Z9S/wr93g67bURvXjun86uinxjH5ZpKHKND4ge7xsDYuu"
        "C0t28jeEhneERj03FSiBm50LlXp4ZfVANmgygiUL4XcPsCET1xencKNdjNEavuveXhrjlhPkyxHwmqsZK/lF58BDThgw86lVAUfG"
        "fA092ZrGoh4Wp12VEwALJDvW0g/KtrYtv2wU8AAAFwaBHAEJgKQABwsBAAEjAwEBBV0AEAAADID+CgHtNKfSAAA=");
}

/// The same with an encrypted header
inline QByteArray sevenZipHiddenNamesBytes()
{
    return QByteArray::fromBase64(
        "N3q8ryccAARndcYxIAIAAAAAAAA/AAAAAAAAAI0Ay0Ekta88uFVVR8arkDBC/KpTV9CUcRAK8cRLAcmDHT4Nf88gBnPLutl1Lmuw"
        "/6f32lasG0hOVf2pf806imqUypo6uqEWJeD8TTjRDZpY78Grr0hJcH0tih5KTGZrFtpFaUL8pFdYHPCa48VgkXhbuIL1LALJi48s"
        "h3cvAvrYtiIItC8G+G2ww+jW3O4CoVKykqiQDdOgAXhzbV5BOimUroSqcUgrRv9mqrH30l5eH2dgNn7b03Z2ZjlX48WNufXf0kk7"
        "6ZgWT1ZkGHA4fkzPbYt1cxeAbeBv+TQoA5O7C2wBBo/1Wm/nXb2/3PUfUj+Hn/m3bEztf2wdwR0dghnlYjJmSsEUWlK4al6/5pvi"
        "jvYFRes7VLTKnjLVKPMCitMeBlNIP6al7fL5V8x4ZdZjyura9wZsMHkFQavy20Szm37EY0GLhFnq3lxyJwdY9FCHcySr+1VZPICe"
        "0dwRacf7zSgJtpGZfDqQy/5+FFLlk0D700a3V3eKywsZGAfs0zhlEZKuAmDHVTSrpUFC6RIYArFfIzN6BMGNZM8nm2b2P4am6dfu"
        "A2S8iQFg30Y/LTLfZ1p0HZ4hIik1bem2a8AXsag+AN0tNjRF64hqXpyLhDCj1h1OnC9mx/wfqhKoveYtsPJAXFIXyrjDDfhP9jOe"
        "V+lTTroHjgHavf5wdmSdkgUKcsvZnZeazxj66xR1roMzOUsFQxDpoFQPz0qa53BjPmPsFwaBMAEJgPAABwsBAAIkBvEHARJTD44Z"
        "xEFnXO8vttv6o9pEdSAjAwEBBV0AEAAAAQAMgOWBTgoBLz5pOQAA");
}

} // namespace eMule::testing
