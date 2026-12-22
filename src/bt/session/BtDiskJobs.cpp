#include "session/BtDiskJobs.h"

#include <QStringList>

#include <algorithm>
#include <map>

namespace eMule::bt {

namespace {

constexpr std::size_t kKinds = std::size_t(BtDiskJobs::Kind::Count);

/// For the log (English): one, many
constexpr std::array<std::array<const char*, 2>, kKinds> kNames{{
    {"read", "reads"},
    {"hash check", "hash checks"},
    {"resume check", "resume checks"},
    {"file close", "file closes"},
    {"write", "writes"},
    {"move", "moves"},
    {"delete", "deletes"},
    {"part file save", "part file saves"},
}};

} // namespace

BtDiskJobs::Kind BtDiskJobs::Place::closeKind() const
{
    return m_partFile && m_writes != m_indexed ? Kind::PartFile : Kind::Close;
}

BtDiskJobs::PlacePtr BtDiskJobs::addPlace(std::string path)
{
    auto place = std::make_shared<Place>(std::move(path));
    std::scoped_lock lock(m_mutex);
    std::erase_if(m_places, [](const auto& p) { return p.expired(); });
    m_places.push_back(place);
    return place;
}

BtDiskJobs::Token BtDiskJobs::begin(const PlacePtr& place, Kind kind)
{
    if (!place)
        return {};
    ++place->m_jobs[std::size_t(kind)];
    // a write after this one is not in the index it saves
    const std::uint64_t writes = place->m_writes;
    return Token(nullptr, [place, kind, writes](void*) {
        if (kind == Kind::PartFile)
            place->m_indexed = writes;
        --place->m_jobs[std::size_t(kind)];
    });
}

bool BtDiskJobs::allStopped() const
{
    // first: no write starts after it
    return m_ending && std::ranges::all_of(places(), [](const PlacePtr& p) { return p->m_stopped.load(); });
}

int BtDiskJobs::mustFinish() const
{
    int n = 0;
    for (const PlacePtr& p : places()) {
        for (std::size_t k = 0; k < kKinds; ++k) {
            if (isMust(Kind(k)))
                n += p->m_jobs[k];
        }
    }
    return n;
}

QString BtDiskJobs::summary() const
{
    std::map<std::string, std::array<int, kKinds>> byPath;
    for (const PlacePtr& p : places()) {
        auto& sum = byPath[p->m_path];
        for (std::size_t k = 0; k < kKinds; ++k)
            sum[k] += p->m_jobs[k];
    }
    QStringList out;
    for (const auto& [path, sum] : byPath) {
        QStringList jobs;
        // the ones that hold the stop first
        for (const bool must : {true, false}) {
            for (std::size_t k = 0; k < kKinds; ++k) {
                if (sum[k] > 0 && isMust(Kind(k)) == must)
                    jobs += QString::number(sum[k]) + u' ' + QLatin1StringView(kNames[k][sum[k] == 1 ? 0 : 1]);
            }
        }
        if (!jobs.isEmpty())
            out += jobs.join(QStringLiteral(", ")) + QStringLiteral(" (") + QString::fromStdString(path) + u')';
    }
    return out.join(QStringLiteral("; "));
}

std::vector<BtDiskJobs::PlacePtr> BtDiskJobs::places() const
{
    std::vector<PlacePtr> out;
    std::scoped_lock lock(m_mutex);
    out.reserve(m_places.size());
    for (const auto& weak : m_places) {
        if (auto p = weak.lock())
            out.push_back(std::move(p));
    }
    return out;
}

} // namespace eMule::bt
