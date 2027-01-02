#pragma once

/// @file PortTestDialog.h
/// @brief Result window of "Test Ports": a summary line per network, the details in tabs.

#include "dialogs/FitDialog.h"

#include <QList>

namespace eMule {

namespace PortTest {
struct Answer;
}

class PortTestDialog : public FitDialog {
    Q_OBJECT

public:
    /// @p answers: at least one, the network whose button was clicked first.
    explicit PortTestDialog(const QList<PortTest::Answer>& answers, QWidget* parent = nullptr);

    /// Opens the window modal over @p parent and returns; it deletes itself when closed.
    static void present(QWidget* parent, const QList<PortTest::Answer>& answers);
};

} // namespace eMule
