#include "pch.h"
/// @file BtUploadFilter.cpp
/// @brief The torrents-only IP list of the daemon.

#ifdef EMULE_HAVE_BITTORRENT

#include "BtUploadFilter.h"

#include "app/AppContext.h"
#include "prefs/Preferences.h"

#include <utility>

namespace eMule {

BtUploadFilter::BtUploadFilter(const QString& dir, Apply apply, QObject* parent)
    : QObject(parent)
    , m_dir(dir)
    , m_apply(std::move(apply))
    , m_updater(&m_filter, dir)
{
    m_push.setSingleShot(true);
    m_push.setInterval(0);
    connect(&m_push, &QTimer::timeout, this, &BtUploadFilter::push);
    connect(&m_filter, &IPFilter::filterChanged, &m_push, qOverload<>(&QTimer::start));
    theApp.btIpFilter = &m_filter;
    theApp.btIpFilterUpdater = &m_updater;
    m_updater.start();   // hourly check, and one now
}

BtUploadFilter::~BtUploadFilter()
{
    theApp.btIpFilter = nullptr;
    theApp.btIpFilterUpdater = nullptr;
}

void BtUploadFilter::applyPreferences()
{
    const bool on = thePrefs.btIpFilter();
    if (on != m_on) {
        m_on = on;
        if (on)
            m_filter.loadFromDefaultFileAsync(m_dir);
        else
            m_filter.removeAllFilters();
        m_push.start();
    }
    m_updater.checkSchedule();   // due, or no list yet
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void BtUploadFilter::push()
{
    std::vector<bt::BtIpRange4> v4;
    std::vector<bt::BtIpRange6> v6;
    if (m_on) {
        v4.reserve(m_filter.entries().size());
        for (const IPFilterEntry& e : m_filter.entries())
            v4.push_back({e.start, e.end});
        v6.reserve(m_filter.entries6().size());
        for (const IPFilterEntry6& e : m_filter.entries6())
            v6.push_back({e.start, e.end});
    } else if (m_filter.entryCount() > 0) {
        m_filter.removeAllFilters();   // loaded by hand while off: not kept in memory
    }
    m_apply(v4, v6);
}

} // namespace eMule

#endif // EMULE_HAVE_BITTORRENT
