#pragma once

/// @file BtIpFilterUpdater.h
/// @brief Downloads the torrents-only IP list (btIpFilterUrl) to <config>/BT/ipfilter.dat.
///
/// As IpFilterUpdater, but in hours (the BTN list changes through the day) and only while
/// btIpFilter is on. Switched on without a list on disk: fetched once, auto-update or not.

#include "ipfilter/IpFilterUpdater.h"

namespace eMule {

class BtIpFilterUpdater : public IpFilterUpdater {
    Q_OBJECT

public:
    using IpFilterUpdater::IpFilterUpdater;

    static constexpr auto kBtValidatorKey = "btipfilter";

protected:
    [[nodiscard]] QString listUrl() const override;
    [[nodiscard]] QString validatorKey() const override;
    [[nodiscard]] QString label() const override;
    [[nodiscard]] bool automatic() const override;
    [[nodiscard]] qint64 intervalSecs() const override;
    [[nodiscard]] qint64 lastUpdate() const override;
    void setLastUpdate(qint64 secs) override;
};

} // namespace eMule
