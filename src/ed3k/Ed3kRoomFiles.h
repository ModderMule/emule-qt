#pragma once

/// @file Ed3kRoomFiles.h
/// @brief Room list files (room.md §5.1, `.ed3kroom`): the own listed rooms' files shared and
/// published, found ones fetched. What a file holds is read and checked by the core.

#include "Ed3kBlobFiles.h"
#include "Ed3kRoomList.h"

namespace eMule::ed3k {

class Ed3kRoomFiles : public Ed3kBlobFiles {
    Q_OBJECT

public:
    /// §5.1: a room list file is at most this large
    static constexpr std::uint64_t kFileMax = kRoomFileMax;
    static inline const QString kSuffix = QString::fromLatin1(kRoomFileSuffix);

    explicit Ed3kRoomFiles(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);

    /// beginnings of title words in a file name (§5.1)
    static constexpr int kPrefixesMax = 16;
    static constexpr int kPrefixMin = 4;
    /// UTF-8 bytes a name grows to by them
    static constexpr int kNameMax = 200;

    /// "<title> <beginnings of its words>.ed3kroom" without characters a file name can't
    /// hold: a keyword is a whole word, so "emule" finds "eMuleQt" by its beginning.
    /// Room files only: no other file is published under word beginnings.
    [[nodiscard]] static QString fileNameOf(const QString& title);

protected:
    [[nodiscard]] bool isKind(QByteArrayView file) const override;
    [[nodiscard]] std::uint64_t sizeMax() const override { return kFileMax; }
    [[nodiscard]] bool shortSlots() const override { return true; }
};

} // namespace eMule::ed3k
