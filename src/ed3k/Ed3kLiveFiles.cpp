/// @file Ed3kLiveFiles.cpp
/// @brief Channel files of live streams — implementation.

#include "Ed3kLiveFiles.h"

#include "Ed3kProto.h"
#include "Ed3kSession.h"

#include <algorithm>

namespace eMule::ed3k {

namespace {

/// §1.2: "ed3klive" ‖ 0x01
constexpr char kMagic[] = "ed3klive\x01";
constexpr qsizetype kMagicLen = 9;

QString textOf(QByteArrayView v)
{
    return QString::fromUtf8(v.data(), v.size());
}

/// The `Channel` message (§1.2) into @p out; false: not framed.
bool readChannel(QByteArrayView body, Ed3kLiveChannelInfo& out)
{
    Ed3kProtoReader r(body);
    while (!r.atEnd()) {
        std::uint32_t field = 0, wire = 0;
        if (!r.tag(field, wire))
            return false;
        if (wire == 2 && field >= 1 && field <= 6) {
            QByteArrayView v;
            if (!r.bytes(v))
                return false;
            switch (field) {
            case 1: out.id = v.toByteArray(); break;
            case 2: out.title = textOf(v); break;
            case 3: out.comment = textOf(v); break;
            case 4: out.lang = textOf(v); break;
            case 5: out.media = textOf(v); break;
            default: out.codecs = textOf(v); break;
            }
        } else if (wire == 0 && (field == 7 || field == 8 || field == 10)) {
            std::uint64_t v = 0;
            if (!r.varint(v))
                return false;
            if (field == 7)
                out.kbps = std::uint32_t(std::min<std::uint64_t>(v, UINT32_MAX));
            else if (field == 8)
                out.segmentMs = std::uint32_t(std::min<std::uint64_t>(v, UINT32_MAX));
            else
                out.created = v;
        } else if (!r.skip(wire)) {
            return false;
        }
    }
    return true;
}

} // namespace

Ed3kLiveFiles::Ed3kLiveFiles(Ed3kSession& session, const QString& configDir, const QString& tag, QObject* parent)
    : Ed3kBlobFiles(session, configDir, tag, QStringLiteral("live-file"), parent)
{
    if (m_session.isRunning())
        start();
}

bool Ed3kLiveFiles::hasMagic(QByteArrayView file)
{
    return file.size() >= kMagicLen && file.first(kMagicLen) == QByteArrayView(kMagic, kMagicLen);
}

std::optional<Ed3kLiveChannelInfo> Ed3kLiveFiles::parse(QByteArrayView file)
{
    if (!hasMagic(file) || std::uint64_t(file.size()) > kFileMax)
        return std::nullopt;
    // LiveFile {body = 1, key = 2, sigs = 3}
    Ed3kProtoReader r(file.sliced(kMagicLen));
    QByteArrayView body;
    QByteArray key;
    bool hasBody = false;
    while (!r.atEnd()) {
        std::uint32_t field = 0, wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        if (wire == 2 && (field == 1 || field == 2)) {
            QByteArrayView v;
            if (!r.bytes(v))
                return std::nullopt;
            if (field == 1) {
                body = v;
                hasBody = true;
            } else {
                key = v.toByteArray();
            }
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    Ed3kLiveChannelInfo out;
    if (!hasBody || key.size() != 32 || !readChannel(body, out))
        return std::nullopt;
    out.key = key;
    return out;
}

QString Ed3kLiveFiles::fileNameOf(const QString& title)
{
    return safeName(title, QStringLiteral("channel")) + kSuffix;
}

std::uint32_t Ed3kLiveFiles::bitrateOf(const QByteArray& file) const
{
    const auto info = parse(file);
    return info ? info->kbps : 0;
}

} // namespace eMule::ed3k
