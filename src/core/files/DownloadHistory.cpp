#include "pch.h"
/// @file DownloadHistory.cpp
/// @brief Downloads that left the list, by id (cancelled.met's layout).

#include "files/DownloadHistory.h"
#include "prefs/Preferences.h"
#include "utils/Opcodes.h"
#include "protocol/Tag.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QRandomGenerator>

#include <algorithm>
#include <cstring>
#include <vector>

namespace eMule {

namespace {

constexpr uint8 kHeader = MET_HEADER_I64TAGS;
constexpr uint8 kVersion = 0x01;
// record tags, ids local to this file
constexpr uint8 kTagState = 0xF0;
constexpr uint8 kTagWhen = 0xF1;

[[nodiscard]] uint32 mintSeed()
{
    // non-zero: 0 is "not seeded yet" (MFC KnownFileList.cpp:383-386)
    return (QRandomGenerator::global()->generate() % 0xFFFFFFFEu) + 1;
}

[[nodiscard]] uint32 nowSecs()
{
    return static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
}

} // namespace

DownloadHistory::DownloadHistory(int maxEntries)
    : m_maxEntries(std::max(0, maxEntries))
{
}

bool DownloadHistory::load(const QString& path)
{
    return adopt(path, read(path, remembered()));
}

DownloadHistory::Contents DownloadHistory::read(const QString& path, bool remembered)
{
    Contents c;
    // off: nothing counts, so nothing is read
    if (!remembered)
        return c;

    const auto readOne = [&c](const QString& p) {
        c = {};
        const auto raw = BackgroundFileWriter::readFile(p);   // a queued save is newer
        if (!raw || raw->isEmpty())
            return Read::Missing;
        return parse(p, *raw, c);
    };
    const Read primary = readOne(path);
    if (primary == Read::Ok)
        return c;
    const QString bak = path + QStringLiteral(".bak");
    if (QFileInfo(bak).size() > 0) {
        logWarning(QStringLiteral("%1 unusable, reading %2").arg(argStr(path), argStr(bak)));
        if (readOne(bak) == Read::Ok)
            return c;
    }
    c = {};
    c.ok = primary == Read::Missing;
    return c;
}

bool DownloadHistory::adopt(const QString& path, Contents contents)
{
    m_path = path;
    m_entries = std::move(contents.entries);
    m_seed = contents.seed;
    if (contents.unsupported)
        BackgroundFileWriter::instance().removeWithBak(m_path);
    return contents.ok;
}

void DownloadHistory::save()
{
    if (m_path.isEmpty())
        return;
    auto& writer = BackgroundFileWriter::instance();
    if ((m_entries.empty() || !remembered()) && !keepsEmptyFile()) {
        // none: no file (create nothing, #105); one written before goes
        if (QFileInfo::exists(m_path) || writer.pending(m_path))
            writer.removeWithBak(m_path);
        return;
    }
    writer.write(m_path, serialize(), &BackgroundFileWriter::saveFileKeepBak);
}

void DownloadHistory::flush() const
{
    BackgroundFileWriter::instance().flush();
}

void DownloadHistory::unload()
{
    m_entries.clear();
    m_seed = 0;
}

std::size_t DownloadHistory::memoryBytes() const
{
    constexpr std::size_t kNode = sizeof(Key) + sizeof(Entry) + 2 * sizeof(void*);
    return m_entries.size() * kNode + m_entries.bucket_count() * sizeof(void*);
}

bool DownloadHistory::record(QByteArrayView id, State state)
{
    if (id.isEmpty() || !remembered())
        return false;
    if (m_seed == 0)
        m_seed = mintSeed();   // here, never at save: every key is derived from it
    const Key key = keyOf(id);
    Entry& e = m_entries[key];
    if (e.state == State::Downloaded)
        state = State::Downloaded;   // finished, then cleared, is not "gave up on it"
    e.state = state;
    e.when = nowSecs();
    evict(key);
    return true;
}

std::optional<DownloadHistory::State> DownloadHistory::stateOf(QByteArrayView id) const
{
    if (id.isEmpty() || m_seed == 0)
        return std::nullopt;
    const auto it = m_entries.find(keyOf(id));
    if (it == m_entries.end() || !remembered())
        return std::nullopt;
    return it->second.state;
}

bool DownloadHistory::forget(QByteArrayView id)
{
    return !id.isEmpty() && m_seed != 0 && m_entries.erase(keyOf(id)) > 0;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

std::size_t DownloadHistory::KeyHash::operator()(const Key& k) const noexcept
{
    std::size_t h = 0;
    std::memcpy(&h, k.b.data(), sizeof(h));   // MD5 bytes: uniform already
    return h;
}

bool DownloadHistory::remembered()
{
    return thePrefs.rememberCancelledFiles();
}

DownloadHistory::Key DownloadHistory::keyOf(QByteArrayView id) const
{
    // MD5(seed LE || id): for an MD4 this is MFC's cancelled.met key
    const uint8 seedLe[4] = {static_cast<uint8>(m_seed), static_cast<uint8>(m_seed >> 8),
                             static_cast<uint8>(m_seed >> 16), static_cast<uint8>(m_seed >> 24)};
    QCryptographicHash md5(QCryptographicHash::Md5);
    md5.addData(QByteArrayView(reinterpret_cast<const char*>(seedLe), 4));
    md5.addData(id);
    const QByteArray digest = md5.result();
    Key k;
    std::memcpy(k.b.data(), digest.constData(), k.b.size());
    return k;
}

DownloadHistory::Read DownloadHistory::parse(const QString& path, const QByteArray& data, Contents& out)
{
    try {
        SafeMemFile file(data);
        if (const uint8 header = file.readUInt8(); header != kHeader) {
            // MFC's pre-0x0F layout or this port's old 0xE1 one: nothing worth converting
            logWarning(QStringLiteral("%1: unsupported header 0x%2, starting a new list")
                           .arg(argStr(QFileInfo(path).fileName()), argFmt(header, 2, 16, QChar(u'0'))));
            out.unsupported = true;
            return Read::Ok;
        }
        if (file.readUInt8() > kVersion)
            return Read::Damaged;
        out.seed = file.readUInt32();
        if (out.seed == 0)
            out.seed = mintSeed();   // written empty before anything was recorded
        const uint32 count = file.readUInt32();
        for (uint32 i = 0; i < count; ++i) {
            Key key;
            if (file.read(key.b.data(), 16) != 16)
                return Read::Damaged;
            Entry e;
            for (uint8 n = file.readUInt8(); n > 0; --n) {
                const Tag tag(file, false);
                if (tag.hasName() || !tag.isInt())
                    continue;   // a later version's field
                if (tag.nameId() == kTagState)
                    e.state = tag.intValue() == uint32(State::Downloaded) ? State::Downloaded : State::Cancelled;
                else if (tag.nameId() == kTagWhen)
                    e.when = tag.intValue();
            }
            out.entries.insert_or_assign(key, e);   // read only while remembered (load)
        }
        return Read::Ok;
    } catch (const std::exception& ex) {
        logWarning(QStringLiteral("%1 load error: %2").arg(argStr(path), argStr(QString::fromUtf8(ex.what()))));
        return Read::Damaged;
    }
}

QByteArray DownloadHistory::serialize() const
{
    SafeMemFile file;
    file.writeUInt8(kHeader);
    file.writeUInt8(kVersion);
    // kept while empty: a list written empty stays consistent if the pref comes back on
    file.writeUInt32(m_seed);
    // the pref went off: writing them back would keep them
    const bool keep = remembered();
    file.writeUInt32(keep ? static_cast<uint32>(m_entries.size()) : 0);
    for (const auto& [key, e] : keep ? m_entries : decltype(m_entries){}) {
        file.write(key.b.data(), 16);
        const bool downloaded = e.state == State::Downloaded;
        const bool timed = m_maxEntries > 0;
        file.writeUInt8(static_cast<uint8>((downloaded ? 1 : 0) + (timed ? 1 : 0)));
        if (downloaded)
            Tag(kTagState, uint32(State::Downloaded)).writeTagToFile(file);
        if (timed)
            Tag(kTagWhen, e.when).writeTagToFile(file);
    }
    return file.takeBuffer();
}

void DownloadHistory::evict(const Key& keep)
{
    if (m_maxEntries <= 0 || m_entries.size() <= std::size_t(m_maxEntries))
        return;
    std::vector<std::pair<uint32, Key>> byAge;
    byAge.reserve(m_entries.size());
    for (const auto& [key, e] : m_entries)
        if (!(key == keep))
            byAge.emplace_back(e.when, key);
    const std::size_t excess = m_entries.size() - std::size_t(m_maxEntries);
    std::ranges::nth_element(byAge, byAge.begin() + std::ptrdiff_t(excess),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
    for (std::size_t i = 0; i < excess; ++i)
        m_entries.erase(byAge[i].second);
}

} // namespace eMule
