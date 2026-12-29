#pragma once

/// @file MemoryLog.h
/// @brief What the core's RAM is used for, in the verbose log (Options > Extended, "Log memory
/// usage", default off): for reports of high memory use. One block of lines every 10 minutes.

#include <QObject>
#include <QStringList>
#include <QTimer>

#include <optional>

namespace eMule {

struct HeapMemory;

class MemoryLog : public QObject {
    Q_OBJECT

public:
    explicit MemoryLog(QObject* parent = nullptr);

    /// Starts or stops it as the setting says; off: no timer, nothing is counted.
    void applyPreferences();

    /// Everything known now, one line per consumer. English, for reports. Main thread.
    [[nodiscard]] static QStringList lines(const std::optional<HeapMemory>& heap);

private:
    /// The heap is summed on the thread pool: seconds on Windows (#200)
    void write();

    static constexpr int kEveryMs = 10 * 60 * 1000;
    QTimer m_timer;
    bool m_writing = false;
};

} // namespace eMule
