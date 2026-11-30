#pragma once

/// @file HosterPuzzleDialog.h
/// @brief A puzzle (captcha) of a hoster the resolver asks the user to solve (hoster.md §3): an
/// image, or a page to solve in the browser whose response is pasted here. Not modal: downloads go on meanwhile. Closes itself when the resolver's
/// time runs out; closing it unanswered skips the puzzle. "Skip hoster" skips this and every
/// later puzzle of the hoster until the user retries a download there.

#include "dialogs/FitDialog.h"

#include <QTimer>
#include <QUrl>

class QLabel;
class QLineEdit;

namespace eMule {

class HosterPuzzleDialog : public FitDialog {
    Q_OBJECT

public:
    /// @p image: PNG, JPEG or GIF bytes; @p explain: the hoster's hint, may be empty. @p page (https):
    /// a captcha page instead of an image. @p login: the account the hoster asks it for.
    HosterPuzzleDialog(const QByteArray& image, const QString& host, const QString& fileName, const QString& explain,
                       int timeoutS, QWidget* parent = nullptr, const QUrl& page = {}, const QString& login = {});

    [[nodiscard]] QString host() const { return m_host; }
    [[nodiscard]] quint64 puzzle() const { return m_puzzle; }
    void setPuzzle(quint64 id) { m_puzzle = id; }
    /// The puzzle needs no answer any more: closes without answered().
    void closeSilently();

signals:
    /// The user's text; empty: skipped, @p skipHoster: the hoster's later puzzles too. Emitted once.
    void answered(const QString& text, bool skipHoster);

protected:
    void done(int result) override;

private:
    void tick();

    QLabel* m_countdown = nullptr;
    QLineEdit* m_edit = nullptr;
    QTimer m_timer;
    QString m_host;
    quint64 m_puzzle = 0;
    int m_left = 0;
    bool m_sent = false;
    bool m_skipHoster = false;
};

} // namespace eMule
