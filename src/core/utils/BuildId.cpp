#include "pch.h"
/// @file BuildId.cpp
/// @brief Identity of the running executable, for crash and stall reports.

#include "utils/BuildId.h"

#include <QByteArray>

#if defined(Q_OS_LINUX)
#include <elf.h>
#include <link.h>
#elif defined(Q_OS_MACOS)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif

#include <cstring>

namespace eMule {

QString executableBuildId()
{
#if defined(Q_OS_LINUX)
    QByteArray id;
    // The first object dl_iterate_phdr reports is the main program
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) -> int {
        auto* out = static_cast<QByteArray*>(data);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_NOTE)
                continue;
            const auto* p = reinterpret_cast<const char*>(info->dlpi_addr + ph.p_vaddr);
            const char* end = p + ph.p_memsz;
            while (p + sizeof(ElfW(Nhdr)) <= end) {
                const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(p);
                const char* name = p + sizeof(ElfW(Nhdr));
                const char* desc = name + ((note->n_namesz + 3) & ~3u);
                if (desc + note->n_descsz > end)
                    break;
                if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4 && std::memcmp(name, "GNU", 4) == 0) {
                    *out = QByteArray(desc, static_cast<qsizetype>(note->n_descsz));
                    return 1;
                }
                p = desc + ((note->n_descsz + 3) & ~3u);
            }
        }
        return 1;   // main program only
    }, &id);
    return QString::fromLatin1(id.toHex());
#elif defined(Q_OS_MACOS)
    const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(0));
    if (!header || header->magic != MH_MAGIC_64)
        return {};
    const auto* cmd = reinterpret_cast<const load_command*>(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (cmd->cmd == LC_UUID) {
            const auto* uuid = reinterpret_cast<const uuid_command*>(cmd);
            return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(uuid->uuid), 16).toHex());
        }
        cmd = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(cmd) + cmd->cmdsize);
    }
    return {};
#else
    return {};
#endif
}

} // namespace eMule
