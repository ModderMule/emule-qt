#pragma once

/// @file HashProgressBar.h
/// @brief Green bar with percentage and time left beside it, for hashing the shared files.

#include <QWidget>

class QLabel;
class QProgressBar;
class QTimer;

namespace eMule {

class HashProgressBar : public QWidget {
    Q_OBJECT

public:
    static constexpr int kDoneShownMs = 4000;

    explicit HashProgressBar(QWidget* parent = nullptr);

    /// @p files 0: shows 100% for a few seconds if it was running, then hides.
    /// @p secondsLeft -1: not known yet.
    void setProgress(int files, int percent, qint64 secondsLeft);
    /// Hidden at once (disconnected).
    void reset();

    [[nodiscard]] int percent() const;
    [[nodiscard]] QString text() const;

private:
    QProgressBar* m_bar = nullptr;
    QLabel* m_label = nullptr;
    QTimer* m_hideTimer = nullptr;
    bool m_running = false;
};

} // namespace eMule
