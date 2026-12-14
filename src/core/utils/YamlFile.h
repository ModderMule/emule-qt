#pragma once

/// @file YamlFile.h
/// @brief YAML::LoadFile through QFile: that one opens the ANSI code page path on Windows.

#include <QFile>
#include <QString>

#include <yaml-cpp/yaml.h>

namespace eMule {

/// Throws YAML::BadFile when @p path cannot be read, as YAML::LoadFile does.
[[nodiscard]] inline YAML::Node loadYamlFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw YAML::BadFile(path.toStdString());
    return YAML::Load(file.readAll().toStdString());
}

} // namespace eMule
