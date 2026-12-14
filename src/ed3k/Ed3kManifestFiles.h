#pragma once

/// @file Ed3kManifestFiles.h
/// @brief Set manifests (`.ed3kset`, file-set.md §1) fetched into memory by root and size: a
/// search row, an `ed3k:file` link of a manifest (§5.4), inner sets of an unsigned one
/// (Ed3kSets). Only fetches: own sets share theirs themselves (Ed3kOwnSets).

#include "Ed3kBlobFiles.h"

namespace eMule::ed3k {

class Ed3kManifestFiles : public Ed3kBlobFiles {
    Q_OBJECT

public:
    /// §1: a manifest is at most this large
    static constexpr std::uint64_t kFileMax = 4 * 1024 * 1024;
    /// a Kad search and the fetch of a manifest nobody near holds
    static constexpr int kFetchMs = 3 * 60 * 1000;
    static inline const QString kSuffix = QStringLiteral(".ed3kset");

    Ed3kManifestFiles(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);

    /// The magic `ed3kset` 0x01.
    [[nodiscard]] static bool hasMagic(QByteArrayView file);
    /// The core reads it: framing, rules (§2.1, §2.2) and signatures (§2.4) hold.
    [[nodiscard]] static bool isValid(QByteArrayView file);
    [[nodiscard]] static std::optional<::ed3k::Root> rootOf(QByteArrayView file);

protected:
    [[nodiscard]] bool isKind(QByteArrayView file) const override { return hasMagic(file); }
    [[nodiscard]] std::uint64_t sizeMax() const override { return kFileMax; }
};

} // namespace eMule::ed3k
