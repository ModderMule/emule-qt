#include "pch.h"
/// @file PortTestDialog.cpp
/// @brief Result window of "Test Ports" — implementation.

#include "dialogs/PortTestDialog.h"

#include "app/SkinIcons.h"
#include "dialogs/PortTest.h"
#include "dialogs/VpnPromo.h"

#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QStyle>
#include <QTabWidget>
#include <QVBoxLayout>

namespace eMule {

using PortTest::Answer;
using PortTest::Network;
using PortTest::NetworkTest;
using PortTest::Verdict;

namespace {

constexpr int kIconSize = 16;
constexpr int kDetailWidth = 520;

/// The network's icon as in the lists and the Options sidebar.
QIcon networkIcon(Network network)
{
    switch (network) {
    case Network::BitTorrent: return skinIcon(QStringLiteral(":/icons/Torrent.ico"));
    case Network::Ed3k:       return skinIcon(QStringLiteral(":/icons/Ed3k.ico"));
    case Network::Ed2k:       break;
    }
    return skinIcon(QStringLiteral(":/icons/Kad.ico"));
}

QString networkTitle(Network network)
{
    switch (network) {
    case Network::BitTorrent: return QStringLiteral("BitTorrent");
    case Network::Ed3k:       return QStringLiteral("ed3k");
    case Network::Ed2k:       break;
    }
    return QStringLiteral("eD2K / Kad");
}

QStyle::StandardPixmap verdictIcon(Verdict verdict)
{
    switch (verdict) {
    case Verdict::Reachable:    return QStyle::SP_DialogApplyButton;
    case Verdict::Partly:       return QStyle::SP_MessageBoxWarning;
    case Verdict::NotReachable: return QStyle::SP_MessageBoxCritical;
    case Verdict::NotTested:    break;
    }
    return QStyle::SP_MessageBoxQuestion;
}

} // namespace

PortTestDialog::PortTestDialog(const QList<Answer>& answers, QWidget* parent)
    : FitDialog(parent)
{
    setWindowTitle(QCoreApplication::translate("PortTest", "Test Ports"));
    auto* layout = new QVBoxLayout(this);

    auto* headline = new QLabel(NetworkTest::headline(answers), this);
    headline->setObjectName(QStringLiteral("portTestHeadline"));
    headline->setWordWrap(true);
    QFont bold = headline->font();
    bold.setBold(true);
    headline->setFont(bold);
    layout->addWidget(headline);

    auto* summary = new QGridLayout;
    summary->setHorizontalSpacing(8);
    summary->setColumnStretch(4, 1);
    auto* tabs = new QTabWidget(this);
    tabs->setObjectName(QStringLiteral("portTestDetails"));
    tabs->setIconSize({kIconSize, kIconSize});

    bool tested = false;
    bool closed = false;
    int problemTab = -1;
    QStringList mapped;
    for (const Answer& answer : answers) {
        const Verdict verdict = NetworkTest::verdictOf(answer);
        const bool problem = verdict == Verdict::NotReachable || verdict == Verdict::Partly;
        tested = tested || verdict != Verdict::NotTested;
        closed = closed || problem;

        const int row = summary->rowCount();
        const QIcon icon = networkIcon(answer.network);
        auto* network = new QLabel(this);
        network->setPixmap(icon.pixmap(kIconSize, kIconSize));
        summary->addWidget(network, row, 0);
        summary->addWidget(new QLabel(networkTitle(answer.network), this), row, 1);
        summary->addWidget(new QLabel(NetworkTest::portsText(answer), this), row, 2);
        auto* mark = new QLabel(this);
        mark->setPixmap(style()->standardIcon(verdictIcon(verdict), nullptr, this).pixmap(kIconSize, kIconSize));
        summary->addWidget(mark, row, 3);
        auto* text = new QLabel(NetworkTest::summaryText(answer), this);
        text->setObjectName(QStringLiteral("portTestSummary"));
        text->setWordWrap(true);
        summary->addWidget(text, row, 4);

        if (const QString ports = NetworkTest::mappedText(answer); !ports.isEmpty())
            mapped << QStringLiteral("%1: %2").arg(networkTitle(answer.network), ports);

        auto* page = new QWidget(tabs);
        auto* pageLayout = new QVBoxLayout(page);
        auto* detail = new QLabel(NetworkTest::detailText(answer), page);
        detail->setTextFormat(Qt::PlainText);   // holds text from the server
        detail->setWordWrap(true);
        detail->setMinimumWidth(kDetailWidth);
        detail->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        pageLayout->addWidget(detail);
        pageLayout->addStretch();
        const int tab = tabs->addTab(page, icon, networkTitle(answer.network));
        if (problem && problemTab < 0)
            problemTab = tab;
    }
    layout->addLayout(summary);
    if (!mapped.isEmpty()) {
        auto* label = new QLabel(QCoreApplication::translate("PortTest", "Opened automatically on the router:")
                                     + QLatin1Char('\n') + mapped.join(QLatin1Char('\n')), this);
        label->setObjectName(QStringLiteral("portTestMapped"));
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        layout->addWidget(label);
    }
    layout->addWidget(tabs, 1);
    // the first tab is the clicked page's network; one with a problem goes before it
    if (problemTab >= 0)
        tabs->setCurrentIndex(problemTab);

    // open ports: anonymity only
    if (tested) {
        if (QLabel* promo = VpnPromo::label(closed ? VpnPromo::Pitch::HighId : VpnPromo::Pitch::Anonymity, this))
            layout->addWidget(promo);
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    layout->addWidget(buttons);
}

void PortTestDialog::present(QWidget* parent, const QList<Answer>& answers)
{
    auto* dialog = new PortTestDialog(answers, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setModal(true);   // not open(): a macOS sheet has no title
    dialog->show();
}

} // namespace eMule
