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
        if (!credit.value(QStringLiteral("configured")).toBool()) {
            setToolTip(tr("Not in use: %1").arg(credit.value(QStringLiteral("problem")).toString()));
            return;
        }
        QString tip;
        if (credit.value(QStringLiteral("overdrawn")).toBool())
            tip = tr("The account is overdrawn: a new credit key is the way on.");
        else if (credit.value(QStringLiteral("ledgerDown")).toBool())
            tip = tr("The credit ledger cannot be reached: transfers go on without high speed, proxy downloads are paused.");
        else if (micro < 0)
            tip = tr("The balance is not read yet.");
        else
            tip = tr("Earned by uploading over ed3k, spent on high speed and proxy downloads.");
        // 2nd row: earned, not on the ledger yet
        const QString pending = creditsNumber(credit.value(QStringLiteral("pending")).toInteger());
        const bool noGas = credit.value(QStringLiteral("coin")).toInteger() == 1;
        tip += QLatin1Char('\n') + (noGas ? tr("Pending: %1 credits, no gas to settle them").arg(pending)
                                          : tr("Pending: %1 credits").arg(pending));
        setToolTip(tip);
    }
};

} // namespace eMule
