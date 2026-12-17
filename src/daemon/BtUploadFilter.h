#pragma once

/// @file BtUploadFilter.h
/// @brief The torrents-only IP list (btIpFilter): loads it, keeps it fresh, hands it on.
///
/// A list of its own next to the app's IP filter: <config>/BT/ipfilter.dat, uploads of
/// torrents only (BtSession::setUploadBlockList). Every range counts, whatever its level.

#ifdef EMULE_HAVE_BITTORRENT

#include "BtTypes.h"
#include "ipfilter/BtIpFilterUpdater.h"
#include "ipfilter/IPFilter.h"

#include <QObject>
#include <QTimer>

#include <functional>
#include <vector>

namespace eMule {

class BtUploadFilter : public QObject {
    Q_OBJECT

public:
    using Apply = std::function<void(const std::vector<bt::BtIpRange4>&, const std::vector<bt::BtIpRange6>&)>;

    /// @p dir: the folder of its ipfilter.dat. theApp.btIpFilter(Updater) while it lives.
    BtUploadFilter(const QString& dir, Apply apply, QObject* parent = nullptr);
    ~BtUploadFilter() override;

    /// btIpFilter* changed, or the start: loads, fetches or drops the list. Cheap otherwise.
    void applyPreferences();

private:
    void push();

    QString m_dir;
    Apply m_apply;
    IPFilter m_filter;
    BtIpFilterUpdater m_updater;
    QTimer m_push;         ///< a reload clears first: one push for both
    bool m_on = false;
};

} // namespace eMule

#endif // EMULE_HAVE_BITTORRENT
