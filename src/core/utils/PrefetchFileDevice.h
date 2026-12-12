#pragma once

/// @file PrefetchFileDevice.h
/// @brief A window of a file for QHttpServerResponder, read ahead on a thread pool.
///
/// QHttpServerResponder reads the device it writes on the main thread, a chunk per readyRead
/// or bytesWritten: a QFile there reads a sleeping NAS on the main thread. This one hands out
/// what the pool read ahead and asks for more; while nothing is buffered a read returns 0 and
/// readyRead says when to try again. Not sequential, so size() goes out as Content-Length.

#include "utils/Log.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QIODevice>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace eMule {

class PrefetchFileDevice : public QIODevice   // no Q_OBJECT: adds no signals
{
public:
    static constexpr qint64 kChunk = 256 * 1024;
    static constexpr qint64 kAhead = 1024 * 1024;

    /// @p file open and seeked, with no thread affinity (moveToThread(nullptr)); @p first
    /// read from it already; @p pool reads the rest (the drive's).
    PrefetchFileDevice(std::shared_ptr<QFile> file, qint64 length, QByteArray first, QThreadPool& pool, QObject* parent = nullptr)
        : QIODevice(parent)
        , m_file(std::move(file))
        , m_pool(&pool)
        , m_length(length)
        , m_buf(std::move(first))
        , m_fetched(m_buf.size())
    {
    }

    bool open(OpenMode mode) override { return QIODevice::open(mode | QIODevice::Unbuffered); }
    [[nodiscard]] qint64 size() const override { return m_length; }
    [[nodiscard]] bool isSequential() const override { return false; }
    [[nodiscard]] qint64 bytesAvailable() const override { return m_buf.size() - m_at; }
    [[nodiscard]] bool atEnd() const override { return m_failed || pos() >= m_length; }
    /// Forward only: nothing behind is kept
    bool seek(qint64 pos) override { return pos == this->pos() && QIODevice::seek(pos); }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        const qint64 n = std::min(maxSize, bytesAvailable());
        if (n > 0)
            std::memcpy(data, m_buf.constData() + m_at, std::size_t(n));
        m_at += n;
        if (m_at == m_buf.size()) {
            m_buf.clear();
            m_at = 0;
        }
        requestMore();
        return n;
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    void requestMore()
    {
        if (m_reading || m_failed || !m_pool || m_fetched >= m_length || bytesAvailable() >= kAhead)
            return;
        m_reading = true;
        const qint64 want = std::min(kChunk, m_length - m_fetched);
        m_pool->start([self = QPointer<QObject>(this), file = m_file, want] {
            QByteArray data = file->read(want);
            QCoreApplication* const app = QCoreApplication::instance();
            if (!app)
                return;
            QMetaObject::invokeMethod(app, [self, data = std::move(data), want] {
                if (self)
                    static_cast<PrefetchFileDevice*>(self.data())->onRead(data, want);
            }, Qt::QueuedConnection);
        });
    }

    void onRead(const QByteArray& data, qint64 want)
    {
        m_reading = false;
        if (data.size() < want) {
            logDebug([&]() -> QString { return QStringLiteral("File window: read failed at %1 of %2 bytes").arg(m_fetched).arg(m_length); });
            m_failed = true;   // shrunk or unreadable: the promised length cannot be kept
            emit readChannelFinished();
            return;
        }
        if (m_at > 0) {
            m_buf.remove(0, m_at);
            m_at = 0;
        }
        m_buf.append(data);
        m_fetched += data.size();
        emit readyRead();
        requestMore();
    }

    std::shared_ptr<QFile> m_file;   ///< read by one pool task at a time
    QPointer<QThreadPool> m_pool;
    qint64 m_length;
    QByteArray m_buf;
    qint64 m_at = 0;
    qint64 m_fetched;                ///< bytes of the window read so far
    bool m_reading = false;
    bool m_failed = false;
};

} // namespace eMule
