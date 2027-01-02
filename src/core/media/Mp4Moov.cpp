#include "pch.h"
/// @file Mp4Moov.cpp
/// @brief Top-level box walk of an mp4.

#include "media/Mp4Moov.h"

#include <QtEndian>

#include <limits>

namespace eMule {

Mp4MoovSpot findMp4Moov(const std::function<QByteArray(qint64, qint64)>& read, qint64 fileSize)
{
    qint64 pos = 0;
    for (int boxes = 0; boxes < 64 && (fileSize <= 0 || pos + 8 <= fileSize); ++boxes) {
        const QByteArray h = read(pos, 16);
        if (h.size() < 8)
            return {Mp4MoovSpot::State::NeedBytes, pos, 0};
        quint64 size = qFromBigEndian<quint32>(h.constData());
        const QByteArray type = h.mid(4, 4);
        if (pos == 0 && type != "ftyp")
            return {};
        quint64 header = 8;
        if (size == 1) {
            if (h.size() < 16)
                return {Mp4MoovSpot::State::NeedBytes, pos, 0};
            size = qFromBigEndian<quint64>(h.constData() + 8);
            header = 16;
        } else if (size == 0) {
            size = fileSize > pos ? static_cast<quint64>(fileSize - pos) : 0;
        }
        if (size < header || size > static_cast<quint64>(std::numeric_limits<qint64>::max()))
            return {};
        if (fileSize > 0 && size > static_cast<quint64>(fileSize - pos))
            return {};
        const auto boxSize = static_cast<qint64>(size);
        if (type == "moof")
            return {};
        if (type == "moov")
            return {Mp4MoovSpot::State::Found, pos, boxSize};
        if (boxSize > std::numeric_limits<qint64>::max() - pos)
            return {};
        pos += boxSize;
    }
    return {};
}

} // namespace eMule
