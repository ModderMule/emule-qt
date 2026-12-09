#include "pch.h"
/// @file HashProgressBar.cpp
/// @brief Hashing progress of the shared files — implementation.

#include "controls/HashProgressBar.h"
#include "utils/ArgStr.h"
#include "utils/StringUtils.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QProgressBar>
#include <QTimer>

namespace eMule {

HashProgressBar::HashProgressBar(QWidget* parent)
    : QWidget(parent)
{
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(6, 0, 6, 0);
    row->setSpacing(6);

    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 100);
    m_bar->setTextVisible(false);   // the native macOS bar has none: the label beside shows it
    m_bar->setFixedSize(120, 12);
    m_bar->setStyleSheet(QStringLiteral(
        "QProgressBar { border: 1px solid #808080; border-radius: 2px; background: transparent; }"
        "QProgressBar::chunk { background: #2EAD4B; }"));
    row->addWidget(m_bar, 0, Qt::AlignVCenter);

    m_label = new QLabel(this);
    row->addWidget(m_label, 0, Qt::AlignVCenter);

    m_hideTimer = new QTimer(this);
    m_hideTimer->setSingleShot(true);
    m_hideTimer->setInterval(kDoneShownMs);
    connect(m_hideTimer, &QTimer::timeout, this, &QWidget::hide);

    setToolTip(tr("Progress of hashing the shared files, and the time left at the current speed."));
    hide();
}

void HashProgressBar::setProgress(int files, int percent, qint64 secondsLeft)
{
    if (files <= 0) {
        if (!m_running)
            return;   // nothing ran: nothing to finish
        m_running = false;
        m_bar->setValue(100);
        m_label->setText(QStringLiteral("100%"));
        m_hideTimer->start();
        return;
    }

    m_running = true;
    m_hideTimer->stop();
    m_bar->setValue(percent);
    const QString done = QStringLiteral("%1%").arg(percent);
    m_label->setText(secondsLeft < 0
        ? done
        : tr("%1 (%2 left)").arg(argStr(done), argStr(formatSecondsHM(secondsLeft))));
    show();
}

void HashProgressBar::reset()
{
    m_running = false;
    m_hideTimer->stop();
    hide();
}

int HashProgressBar::percent() const
{
    return m_bar->value();
}

QString HashProgressBar::text() const
{
    return m_label->text();
}

} // namespace eMule
