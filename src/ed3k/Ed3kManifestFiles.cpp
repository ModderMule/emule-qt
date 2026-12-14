/// @file Ed3kManifestFiles.cpp
/// @brief Set manifests fetched into memory — implementation.

#include "Ed3kManifestFiles.h"

#include "Ed3kSession.h"

namespace eMule::ed3k {

Ed3kManifestFiles::Ed3kManifestFiles(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kBlobFiles(session, configDir, QStringLiteral("manifests"), QStringLiteral("set-file"), parent)
{
    if (m_session.isRunning())
        start();
}

bool Ed3kManifestFiles::hasMagic(QByteArrayView file)
{
    return file.startsWith(QByteArrayView("ed3kset\x01", 8));
}

bool Ed3kManifestFiles::isValid(QByteArrayView file)
{
    if (!hasMagic(file) || std::uint64_t(file.size()) > kFileMax)
        return false;
    // the core's reader runs first in a website lookup; NotFound: a good manifest, no website
    const auto page = ffi::sitePage({reinterpret_cast<const std::uint8_t*>(file.data()), std::size_t(file.size())}, "/");
    return page || page.error() == ffi::Error::NotFound;
}

std::optional<ffi::Root> Ed3kManifestFiles::rootOf(QByteArrayView file)
{
    ffi::Hasher h;
    if (file.isEmpty() || !h.update({reinterpret_cast<const std::byte*>(file.data()), std::size_t(file.size())}))
        return std::nullopt;
    const auto done = h.finish();
    return done ? std::optional(done->root) : std::nullopt;
}

} // namespace eMule::ed3k
