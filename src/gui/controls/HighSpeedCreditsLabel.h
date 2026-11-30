#pragma once

/// @file HighSpeedCreditsLabel.h
/// @brief "HighSpeed Credits: N" at the bottom right of the Transfers and Hoster windows.

#include "utils/CreditsText.h"

#include <QCborMap>
#include <QCoreApplication>
#include <QLabel>

namespace eMule {

/// The ed3k credit balance (GetEd3kStatus "credit"). Hidden without an ed3k node.
class HighSpeedCreditsLabel : public QLabel {
    Q_DECLARE_TR_FUNCTIONS(eMule::HighSpeedCreditsLabel)

public:
    explicit HighSpeedCreditsLabel(QWidget* parent = nullptr) : QLabel(parent)
    {
        // as "Clients on queue" beside it
        setContentsMargins(4, 2, 4, 2);
        setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        setCredit({});
    }

    /// The "credit" map; empty: no ed3k node or no core.
    void setCredit(const QCborMap& credit)
    {
        setVisible(!credit.isEmpty());
        const qint64 micro = credit.value(QStringLiteral("balance")).toInteger(-1);
        setText(tr("HighSpeed Credits:   %1")
                    .arg(micro < 0 ? QStringLiteral("-")
                                   : creditsNumber(micro)));
        if (!credit.value(QStringLiteral("configured")).toBool())
            setToolTip(tr("Not in use: %1").arg(credit.value(QStringLiteral("problem")).toString()));
        else if (credit.value(QStringLiteral("overdrawn")).toBool())
            setToolTip(tr("The account is overdrawn: a new credit key is the way on."));
        else if (credit.value(QStringLiteral("ledgerDown")).toBool())
            setToolTip(tr("The credit ledger cannot be reached: transfers go on without high speed, proxy downloads are paused."));
        else if (micro < 0)
            setToolTip(tr("The balance is not read yet."));
        else
            setToolTip(tr("Earned by uploading over ed3k, spent on high speed and proxy downloads."));
    }
};

} // namespace eMule
