#pragma once

/// @file HighSpeedCreditsLabel.h
/// @brief "HighSpeed Credits: N (+P pending)" at the bottom right of the Transfers and Hoster windows.
///
/// N: the balance read from the ledger; P: what is not on it yet, earned (receipts taken) less
/// spent (receipts signed), both not settled. A change counts up over 0.8 s and flashes green
/// (up) or red (down). The tooltip says why and when it settles next.

#include "utils/CreditsText.h"

#include <QCborMap>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QEasingCurve>
#include <QLabel>
#include <QLocale>
#include <QPalette>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include <optional>

namespace eMule {

/// The ed3k credit balance (GetEd3kStatus "credit", PushEd3kCredits). Hidden without an ed3k node.
class HighSpeedCreditsLabel : public QLabel {
    Q_DECLARE_TR_FUNCTIONS(eMule::HighSpeedCreditsLabel)

public:
    explicit HighSpeedCreditsLabel(QWidget* parent = nullptr) : QLabel(parent)
    {
        // as "Clients on queue" beside it
        setContentsMargins(4, 2, 4, 2);
        setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_anim.setDuration(800);
        m_anim.setEasingCurve(QEasingCurve::OutCubic);
        m_anim.setStartValue(0.0);
        m_anim.setEndValue(1.0);
        QObject::connect(&m_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) { paintValues(v.toDouble()); });
        m_flash.setSingleShot(true);
        m_flash.setInterval(1500);
        QObject::connect(&m_flash, &QTimer::timeout, this, [this] { setPalette(QPalette()); });
        // "next settlement in ..." counts down
        m_tipClock.setInterval(60'000);
        QObject::connect(&m_tipClock, &QTimer::timeout, this, [this] { updateTip(); });
        setCredit({});
    }

    /// The "credit" map of the status; empty: no ed3k node or no core.
    void setCredit(const QCborMap& credit)
    {
        m_credit = credit;
        render();
    }

    /// PushEd3kCredits: the counters alone, merged into the status' map.
    void setCounters(const QCborMap& counters)
    {
        if (m_credit.isEmpty())
            return;   // no node: the status comes first
        for (auto it = counters.cbegin(); it != counters.cend(); ++it)
            m_credit.insert(it.key(), it.value());
        render();
    }

    /// On screen: visible and its window not minimized.
    [[nodiscard]] bool isShown() const
    {
        const QWidget* w = window();
        return isVisible() && w && !w->isMinimized();
    }

    /// "+56.0" / "−3.5" of µ; empty for 0.
    [[nodiscard]] static QString signedCredits(qint64 micro)
    {
        if (micro == 0)
            return {};
        return (micro > 0 ? QStringLiteral("+") : QStringLiteral("−")) + creditsNumber(micro > 0 ? micro : -micro);
    }

    /// The counter's text of a balance (µ, -1 unknown) and what is pending (µ, earned less spent).
    [[nodiscard]] static QString counterText(qint64 balance, qint64 pending)
    {
        const QString b = balance < 0 ? QStringLiteral("-") : creditsNumber(balance);
        const QString p = signedCredits(pending);
        // the same rounding as the number shown: no "(+0.0 pending)"
        if (p.isEmpty() || creditsNumber(pending > 0 ? pending : -pending) == creditsNumber(0))
            return tr("HighSpeed Credits:   %1").arg(b);
        return tr("HighSpeed Credits:   %1 (%2 pending)").arg(b, p);
    }

    /// "about 14 h" / "about 25 min" / "a moment" of seconds.
    [[nodiscard]] static QString aboutText(qint64 secs)
    {
        if (secs >= 2 * 3600)
            return tr("about %1 h").arg((secs + 1800) / 3600);
        if (secs >= 60)
            return tr("about %1 min").arg((secs + 30) / 60);
        return tr("a moment");
    }

private:
    void render()
    {
        setVisible(!m_credit.isEmpty());
        const qint64 balance = m_credit.value(QStringLiteral("balance")).toInteger(-1);
        const qint64 pending = m_credit.value(QStringLiteral("pending")).toInteger() - m_credit.value(QStringLiteral("spent")).toInteger();
        const bool had = m_shownBalance.has_value();
        const qint64 oldTotal = (had && *m_shownBalance >= 0 ? *m_shownBalance : 0) + m_shownPending;
        const qint64 newTotal = (balance >= 0 ? balance : 0) + pending;
        // count up from what is shown (mid-animation too)
        m_fromBalance = m_curBalance;
        m_fromPending = m_curPending;
        m_shownBalance = balance;
        m_shownPending = pending;
        if (had && isShown() && balance >= 0 && m_fromBalance >= 0 && (balance != m_fromBalance || pending != m_fromPending)) {
            m_anim.stop();
            m_anim.start();
        } else {
            m_anim.stop();
            paintValues(1.0);
        }
        if (had && isShown() && balance >= 0 && newTotal != oldTotal) {
            QPalette pal;
            pal.setColor(QPalette::WindowText, newTotal > oldTotal ? QColor(0x2e, 0x9e, 0x44) : QColor(0xd0, 0x40, 0x40));
            setPalette(pal);
            m_flash.start();
        }
        updateTip();
    }

    /// Text at animation progress @p t (0..1).
    void paintValues(double t)
    {
        const auto lerp = [t](qint64 a, qint64 b) { return t >= 1.0 ? b : a + qint64(double(b - a) * t); };
        m_curBalance = m_fromBalance < 0 ? m_shownBalance.value_or(-1) : lerp(m_fromBalance, m_shownBalance.value_or(-1));
        m_curPending = lerp(m_fromPending, m_shownPending);
        setText(counterText(m_curBalance, m_curPending));
    }

    void updateTip()
    {
        const QCborMap& credit = m_credit;
        if (!credit.value(QStringLiteral("configured")).toBool()) {
            m_tipClock.stop();
            setToolTip(credit.isEmpty() ? QString() : tr("Not in use: %1").arg(credit.value(QStringLiteral("problem")).toString()));
            return;
        }
        const qint64 micro = credit.value(QStringLiteral("balance")).toInteger(-1);
        QString tip;
        if (credit.value(QStringLiteral("overdrawn")).toBool())
            tip = tr("The account is overdrawn: a new credit key is the way on.");
        else if (credit.value(QStringLiteral("ledgerDown")).toBool())
            tip = tr("The credit ledger cannot be reached: transfers go on without high speed, proxy downloads are paused.");
        else if (micro < 0)
            tip = tr("The balance is not read yet.");
        else
            tip = tr("Earned by uploading over ed3k, spent on high speed and proxy downloads.");
        // what is not on the ledger yet
        const qint64 earned = credit.value(QStringLiteral("pending")).toInteger();
        const qint64 spent = credit.value(QStringLiteral("spent")).toInteger();
        tip += QLatin1Char('\n') + tr("Pending: %1 earned, %2 spent").arg(creditsNumber(earned), creditsNumber(spent));
        if (const qint64 rate = credit.value(QStringLiteral("earnRate")).toInteger(); rate > 0)
            tip += QLatin1Char('\n') + tr("Earning: %1 credits/h").arg(creditsNumber(rate));
        // credit.md §6.3: one downloader earns us 10 GiB of credits a week, the rest is lost
        if (const qint64 capped = credit.value(QStringLiteral("cappedPeers")).toInteger(); capped > 0) {
            const QDateTime until = QDateTime::fromSecsSinceEpoch(credit.value(QStringLiteral("weekEnd")).toInteger());
            tip += QLatin1Char('\n') + tr("Clients at the weekly limit of 10 GiB: %1. Uploads to them earn no credits until %2.")
                                            .arg(QString::number(capped), QLocale().toString(until, QLocale::ShortFormat));
        }
        // when they settle
        const bool noGas = credit.value(QStringLiteral("coin")).toInteger() == 1 || credit.value(QStringLiteral("viaRelay")).toBool();
        const qint64 next = credit.value(QStringLiteral("nextSettle")).toInteger();
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        if (credit.value(QStringLiteral("settling")).toBool())
            tip += QLatin1Char('\n') + tr("Settling now...");
        else if (credit.value(QStringLiteral("pendingReceipts")).toInteger() > 0 && noGas)
            tip += QLatin1Char('\n') + tr("No gas: a peer is asked to settle them");
        else if (next > 0)
            tip += QLatin1Char('\n') + tr("Next settlement in %1").arg(aboutText(std::max<qint64>(next - now, 0)));
        if (next > 0)
            m_tipClock.start();
        else
            m_tipClock.stop();
        setToolTip(tip);
    }

    QCborMap m_credit;
    QVariantAnimation m_anim;
    QTimer m_flash;
    QTimer m_tipClock;
    std::optional<qint64> m_shownBalance;   ///< target; nullopt: nothing shown yet
    qint64 m_shownPending = 0;
    qint64 m_fromBalance = -1;
    qint64 m_fromPending = 0;
    qint64 m_curBalance = -1;
    qint64 m_curPending = 0;
};

} // namespace eMule
