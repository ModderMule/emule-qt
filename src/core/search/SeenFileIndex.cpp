#include "pch.h"
/// @file SeenFileIndex.cpp
/// @brief Seen-files index — implementation.

#include "search/SeenFileIndex.h"

#include "utils/Log.h"
#include "utils/StringUtils.h"

#include <QAtomicInt>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>
#include <QVariant>
#include <QtEndian>

namespace eMule {

namespace {

constexpr int kSchemaVersion = 1;

QString nextConnectionName(const char* role)
{
    static QAtomicInt counter;
    return QStringLiteral("seenfiles-%1-%2").arg(QLatin1String(role)).arg(counter.fetchAndAddRelaxed(1));
}

bool exec(QSqlQuery& query, const QString& sql)
{
    if (query.exec(sql))
        return true;
    logWarning(QStringLiteral("seenfiles.db: %1 — %2").arg(sql, query.lastError().text()));
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// SeenFileWriter — owns the write connection, lives on the worker thread
// ---------------------------------------------------------------------------

SeenFileWriter::SeenFileWriter(std::shared_ptr<std::atomic<quint64>> committed,
                               std::shared_ptr<SeenFileFilter> filter)
: m_connection(nextConnectionName("write"))
, m_committed(std::move(committed))
, m_filter(std::move(filter))
{
}

bool SeenFileWriter::open(const QString& path)
{
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection);
        db.setDatabaseName(path);
        if (!db.open()) {
            logWarning(QStringLiteral("seenfiles.db: cannot open %1 — %2")
                           .arg(path, db.lastError().text()));
            return false;
        }

        QSqlQuery query(db);
        // Readers do not wait for the writer, and a commit does not sync the disk
        // on its own: losing the last half minute of sightings in a crash is fine.
        exec(query, QStringLiteral("PRAGMA journal_mode=WAL"));
        exec(query, QStringLiteral("PRAGMA synchronous=NORMAL"));

        int version = 0;
        if (query.exec(QStringLiteral("PRAGMA user_version")) && query.next())
            version = query.value(0).toInt();
        if (version > kSchemaVersion) {
            logWarning(QStringLiteral("seenfiles.db was written by a newer version (%1) — "
                                      "left untouched, seen-file memory is off").arg(version));
            db.close();
            return false;
        }
        if (version == 0) {
            const bool ok =
                exec(query, QStringLiteral(
                    "CREATE TABLE IF NOT EXISTS files ("
                    "hash BLOB PRIMARY KEY, size INTEGER NOT NULL, first_seen INTEGER NOT NULL,"
                    " last_seen INTEGER NOT NULL, seen_count INTEGER NOT NULL) WITHOUT ROWID"))
                && exec(query, QStringLiteral(
                    "CREATE TABLE IF NOT EXISTS names ("
                    "hash BLOB NOT NULL, name TEXT NOT NULL, last_seen INTEGER NOT NULL,"
                    " count INTEGER NOT NULL, PRIMARY KEY (hash, name)) WITHOUT ROWID"))
                && exec(query, QStringLiteral(
                    "CREATE INDEX IF NOT EXISTS files_last_seen ON files (last_seen)"))
                && exec(query, QStringLiteral("PRAGMA user_version=%1").arg(kSchemaVersion));
            if (!ok) {
                db.close();
                return false;
            }
        }
    }
    {
        QSqlDatabase db = QSqlDatabase::database(m_connection);
        // Last batch in the file, written with it: a reader learns from one snapshot what
        // it holds. Counts from 0 each run. An older version ignores the table.
        QSqlQuery query(db);
        if (!exec(query, QStringLiteral("CREATE TABLE IF NOT EXISTS progress (id INTEGER PRIMARY KEY, seq INTEGER NOT NULL)"))
            || !exec(query, QStringLiteral("INSERT OR REPLACE INTO progress (id, seq) VALUES (0, 0)"))) {
            db.close();
            return false;
        }
    }
    m_isOpen = true;
    return true;
}

void SeenFileWriter::write(const eMule::SeenFileIndex::Batch& batch, int maxNamesPerFile, quint64 seq)
{
    // committed or given up: either way the index stops counting it in memory
    const auto done = qScopeGuard([this, seq] {
        if (m_committed)
            m_committed->store(seq, std::memory_order_release);
        emit written();
    });
    if (!m_isOpen || batch.isEmpty())
        return;
    QSqlDatabase db = QSqlDatabase::database(m_connection);
    if (!db.transaction())
        return;

    QSqlQuery file(db);
    file.prepare(QStringLiteral(
        "INSERT INTO files (hash, size, first_seen, last_seen, seen_count) VALUES (?, ?, ?, ?, ?) "
        "ON CONFLICT (hash) DO UPDATE SET last_seen = max(last_seen, excluded.last_seen), "
        "seen_count = seen_count + excluded.seen_count"));
    QSqlQuery name(db);
    name.prepare(QStringLiteral(
        "INSERT INTO names (hash, name, last_seen, count) VALUES (?, ?, ?, ?) "
        "ON CONFLICT (hash, name) DO UPDATE SET last_seen = max(last_seen, excluded.last_seen), "
        "count = count + excluded.count"));
    // Keep the names seen most often; a file with a hundred names is spam, and
    // the count on record says so without keeping them all.
    QSqlQuery trim(db);
    trim.prepare(QStringLiteral(
        "DELETE FROM names WHERE hash = ? AND name NOT IN ("
        "SELECT name FROM names WHERE hash = ? ORDER BY count DESC, last_seen DESC LIMIT ?)"));

    for (auto it = batch.constBegin(); it != batch.constEnd(); ++it) {
        const SeenFileIndex::Sighting& seen = it.value();
        file.addBindValue(it.key());
        file.addBindValue(static_cast<qlonglong>(seen.size));
        file.addBindValue(seen.firstSeen);
        file.addBindValue(seen.lastSeen);
        file.addBindValue(seen.count);
        file.exec();

        for (auto n = seen.names.constBegin(); n != seen.names.constEnd(); ++n) {
            name.addBindValue(it.key());
            name.addBindValue(n.key());
            name.addBindValue(seen.lastSeen);
            name.addBindValue(n.value());
            name.exec();
        }
        if (!seen.names.isEmpty()) {
            trim.addBindValue(it.key());
            trim.addBindValue(it.key());
            trim.addBindValue(maxNamesPerFile);
            if (!trim.exec())
                logWarning(QStringLiteral("seenfiles.db: %1").arg(trim.lastError().text()));
        }
    }
    QSqlQuery progress(db);
    progress.prepare(QStringLiteral("UPDATE progress SET seq = ? WHERE id = 0"));
    progress.addBindValue(static_cast<qlonglong>(seq));
    progress.exec();
    if (!db.commit())
        logWarning(QStringLiteral("seenfiles.db: commit failed — %1").arg(db.lastError().text()));
}

void SeenFileWriter::prune(qint64 nowSecs, qint64 maxAgeSecs, int maxFiles)
{
    if (!m_isOpen)
        return;
    QSqlDatabase db = QSqlDatabase::database(m_connection);
    if (!db.transaction())
        return;

    QSqlQuery query(db);
    query.prepare(QStringLiteral("DELETE FROM files WHERE last_seen < ?"));
    query.addBindValue(nowSecs - maxAgeSecs);
    query.exec();

    // Over the cap: the ones not seen for longest go first.
    query.prepare(QStringLiteral(
        "DELETE FROM files WHERE hash IN (SELECT hash FROM files ORDER BY last_seen ASC "
        "LIMIT max(0, (SELECT count(*) FROM files) - ?))"));
    query.addBindValue(maxFiles);
    query.exec();

    exec(query, QStringLiteral(
        "DELETE FROM names WHERE NOT EXISTS (SELECT 1 FROM files WHERE files.hash = names.hash)"));
    db.commit();
}

void SeenFileWriter::fillFilter()
{
    if (!m_isOpen || !m_filter)
        return;
    QSqlQuery query(QSqlDatabase::database(m_connection));
    query.setForwardOnly(true);
    if (!exec(query, QStringLiteral("SELECT hash FROM files")))
        return;   // not ready: every lookup asks the file
    while (query.next())
        m_filter->add(query.value(0).toByteArray());
    m_filter->setReady();
}

void SeenFileWriter::close()
{
    if (m_isOpen) {
        { QSqlDatabase db = QSqlDatabase::database(m_connection); db.close(); }
        m_isOpen = false;
    }
    QSqlDatabase::removeDatabase(m_connection);
}

// ---------------------------------------------------------------------------
// SeenFileFilter
// ---------------------------------------------------------------------------

void SeenFileFilter::add(const QByteArray& hash)
{
    if (hash.size() != 16)
        return;
    for (int i = 0; i < kProbes; ++i) {
        const quint32 bit = bitOf(hash, i);
        m_bits[bit / 64].fetch_or(quint64(1) << (bit % 64), std::memory_order_relaxed);
    }
}

bool SeenFileFilter::mayContain(const QByteArray& hash) const
{
    if (hash.size() != 16 || !m_ready.load(std::memory_order_acquire))
        return true;
    for (int i = 0; i < kProbes; ++i) {
        const quint32 bit = bitOf(hash, i);
        if (!(m_bits[bit / 64].load(std::memory_order_relaxed) & (quint64(1) << (bit % 64))))
            return false;
    }
    return true;
}

quint32 SeenFileFilter::bitOf(const QByteArray& hash, int probe)
{
    // an MD4 is random already: its words are the hash functions
    return qFromLittleEndian<quint32>(hash.constData() + probe * 4) % quint32(kWords * 64);
}

// ---------------------------------------------------------------------------
// SeenFileIndex
// ---------------------------------------------------------------------------

struct SeenFileIndex::Queries {
    explicit Queries(const QSqlDatabase& database) : db(database), progress(db), file(db), names(db)
    {
        for (QSqlQuery* q : {&progress, &file, &names})
            q->setForwardOnly(true);
        ok = progress.prepare(QStringLiteral("SELECT seq FROM progress WHERE id = 0"))
            && file.prepare(QStringLiteral("SELECT first_seen, last_seen, seen_count FROM files WHERE hash = ?"))
            && names.prepare(QStringLiteral("SELECT name FROM names WHERE hash = ?"));
    }
    QSqlDatabase db;
    QSqlQuery progress;
    QSqlQuery file;
    QSqlQuery names;
    bool ok = false;
};

SeenFileIndex::SeenFileIndex(QObject* parent)
    : QObject(parent)
{
    qRegisterMetaType<eMule::SeenFileIndex::Batch>();

    m_flushTimer.setSingleShot(true);
    m_flushTimer.setInterval(kFlushMs);
    connect(&m_flushTimer, &QTimer::timeout, this, &SeenFileIndex::flush);

    m_pruneTimer.setInterval(kPruneEveryMs);
    connect(&m_pruneTimer, &QTimer::timeout, this, [this] {
        prune(QDateTime::currentSecsSinceEpoch());
    });
}

SeenFileIndex::~SeenFileIndex()
{
    close();
}

bool SeenFileIndex::open(const QString& path)
{
    close();

    if (!QSqlDatabase::isDriverAvailable(QStringLiteral("QSQLITE"))) {
        logWarning(QStringLiteral("No SQLite driver in this Qt — files seen in searches are not remembered"));
        return false;
    }

    m_thread = new QThread(this);
    m_thread->setObjectName(QStringLiteral("SeenFiles"));
    m_committed->store(0);
    m_lastSeq = 0;
    m_filter = std::make_shared<SeenFileFilter>();
    m_writer = new SeenFileWriter(m_committed, m_filter);
    m_writer->moveToThread(m_thread);
    // else the last batch of a burst stays in memory until the next lookup
    connect(m_writer, &SeenFileWriter::written, this, &SeenFileIndex::dropCommitted);
    m_thread->start();

    bool opened = false;
    QMetaObject::invokeMethod(m_writer, "open", Qt::BlockingQueuedConnection,
                              Q_RETURN_ARG(bool, opened), Q_ARG(QString, path));
    if (opened) {
        // After the writer: the schema exists by now. Never written through.
        m_readConnection = nextConnectionName("read");
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_readConnection);
        db.setDatabaseName(path);
        opened = db.open();
        if (!opened)
            logWarning(QStringLiteral("seenfiles.db: cannot open %1 for reading — %2")
                           .arg(path, db.lastError().text()));
        else
            m_queries = std::make_unique<Queries>(db);
        opened = opened && m_queries->ok;
    }
    if (!opened) {
        close();
        return false;
    }

    m_open = true;
    m_pruneTimer.start();
    prune(QDateTime::currentSecsSinceEpoch());
    QMetaObject::invokeMethod(m_writer, "fillFilter", Qt::QueuedConnection);   // after the prune
    return true;
}

void SeenFileIndex::setLimits(const Limits& limits)
{
    m_limits = limits;
}

void SeenFileIndex::note(const uint8* fileHash, const QString& name, uint64 size, qint64 nowSecs)
{
    if (!isActive() || !fileHash)
        return;

    const QByteArray key(reinterpret_cast<const char*>(fileHash), 16);
    Sighting& seen = m_pending[key];
    if (seen.count == 0) {
        seen.firstSeen = nowSecs;
        m_filter->add(key);
    }
    seen.lastSeen = nowSecs;
    seen.size = size;
    ++seen.count;
    if (const QString kept = repairUtf8Mojibake(name).left(kMaxNameChars); !kept.isEmpty())
        ++seen.names[kept];

    if (m_pending.size() >= kFlushAtPending)
        flush();
    else
        scheduleFlush();
}

SeenFileIndex::Info SeenFileIndex::lookup(const uint8* fileHash)
{
    Info info;
    if (!isActive() || !fileHash)
        return info;
    const QByteArray key(reinterpret_cast<const char*>(fileHash), 16);

    if (!m_filter->mayContain(key))
        return info;   // most results of a search: no file asked

    // What is on disk, with the last batch it holds, from one snapshot: a batch committed
    // meanwhile would else be counted twice or not at all. A batch given up is never in
    // the file, so the writer's own count (read before) goes in too.
    QSet<QString> names;
    quint64 committed = m_committed->load(std::memory_order_acquire);
    Queries& q = *m_queries;
    const bool snapshot = q.db.transaction();
    if (q.progress.exec() && q.progress.next())
        committed = std::max(committed, q.progress.value(0).toULongLong());
    q.progress.finish();
    q.file.bindValue(0, key);
    if (q.file.exec() && q.file.next()) {
        info.firstSeen = q.file.value(0).toLongLong();
        info.lastSeen = q.file.value(1).toLongLong();
        info.seenCount = q.file.value(2).toUInt();
        info.known = true;
        q.names.bindValue(0, key);
        if (q.names.exec())
            while (q.names.next())
                names.insert(repairUtf8Mojibake(q.names.value(0).toString()));
        q.names.finish();
    }
    q.file.finish();   // an open read would keep the WAL from being reused
    if (snapshot)
        q.db.commit();

    // ...plus what was not committed at the read, and what still waits
    for (const auto& [seq, batch] : m_inFlight)
        if (const auto it = batch.constFind(key); seq > committed && it != batch.constEnd())
            addSighting(info, names, *it);
    if (const auto it = m_pending.constFind(key); it != m_pending.constEnd())
        addSighting(info, names, *it);
    dropCommitted();

    info.names = std::min(static_cast<int>(names.size()), m_limits.maxNamesPerFile);
    info.nameList = QStringList(names.cbegin(), names.cend());
    info.nameList.sort();
    info.nameList.resize(info.names);
    return info;
}

void SeenFileIndex::flush()
{
    m_flushTimer.stop();
    if (!m_open || m_pending.isEmpty())
        return;
    dropCommitted();
    Batch batch;
    batch.swap(m_pending);
    // was: BlockingQueuedConnection, so a lookup right after saw it. A start joining
    // thousands of shared files waited on SQLite per 5000 (a LowID when a server's
    // callback came then). Lookups count m_inFlight until the writer commits it.
    const quint64 seq = ++m_lastSeq;
    QMetaObject::invokeMethod(m_writer, "write", Qt::QueuedConnection,
                              Q_ARG(eMule::SeenFileIndex::Batch, batch),
                              Q_ARG(int, m_limits.maxNamesPerFile), Q_ARG(quint64, seq));
    m_inFlight.emplace_back(seq, std::move(batch));
}

void SeenFileIndex::waitForWrites()
{
    if (!m_writer)
        return;
    QMetaObject::invokeMethod(m_writer, [] {}, Qt::BlockingQueuedConnection);
    dropCommitted();
}

void SeenFileIndex::prune(qint64 nowSecs)
{
    if (!m_open)
        return;
    // was: BlockingQueuedConnection; three full-table deletes behind every queued batch
    QMetaObject::invokeMethod(m_writer, "prune", Qt::QueuedConnection,
                              Q_ARG(qint64, nowSecs), Q_ARG(qint64, m_limits.maxAgeSecs),
                              Q_ARG(int, m_limits.maxFiles));
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void SeenFileIndex::scheduleFlush()
{
    if (!m_flushTimer.isActive())
        m_flushTimer.start();
}

void SeenFileIndex::dropCommitted()
{
    const quint64 committed = m_committed->load(std::memory_order_acquire);
    while (!m_inFlight.empty() && m_inFlight.front().first <= committed)
        m_inFlight.pop_front();
}

void SeenFileIndex::addSighting(Info& info, QSet<QString>& names, const Sighting& seen)
{
    info.firstSeen = info.known ? std::min(info.firstSeen, seen.firstSeen) : seen.firstSeen;
    info.lastSeen = std::max(info.lastSeen, seen.lastSeen);
    info.seenCount += seen.count;
    info.known = true;
    for (auto n = seen.names.keyBegin(); n != seen.names.keyEnd(); ++n)
        names.insert(repairUtf8Mojibake(*n));
}

void SeenFileIndex::close()
{
    if (m_open)
        flush();
    m_open = false;
    m_flushTimer.stop();
    m_pruneTimer.stop();
    m_pending.clear();

    m_queries.reset();   // before its connection
    if (!m_readConnection.isEmpty()) {
        { QSqlDatabase db = QSqlDatabase::database(m_readConnection, false); db.close(); }
        QSqlDatabase::removeDatabase(m_readConnection);
        m_readConnection.clear();
    }
    if (m_thread) {
        QMetaObject::invokeMethod(m_writer, "close", Qt::BlockingQueuedConnection);   // after the writes
        m_inFlight.clear();
        m_thread->quit();
        m_thread->wait();
        delete m_writer;
        m_writer = nullptr;
        delete m_thread;
        m_thread = nullptr;
    }
}

} // namespace eMule
