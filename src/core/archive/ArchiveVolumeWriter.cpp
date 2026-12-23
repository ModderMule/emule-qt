#include "pch.h"
/// @file ArchiveVolumeWriter.cpp
/// @brief Archive volumes of one size for hoster uploads.

#include "archive/ArchiveVolumeWriter.h"

#include "utils/Log.h"

#include <QCollator>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <memory>

namespace eMule {

namespace {

constexpr qint64 kReadChunk = 1024 * 1024;
constexpr int kCancelPollMs = 100;

/// libarchive's output: cut into files of partBytes each
struct Cutter {
    const ArchiveVolumeWriter::Options* opt = nullptr;
    const ArchiveVolumeWriter::Sink* sink = nullptr;
    std::vector<ArchiveVolumeWriter::Volume> volumes;
    std::unique_ptr<QFile> file;
    std::uint64_t inFile = 0;
    QString error;

    bool openNext()
    {
        if (file && !closeCurrent())
            return false;
        const int index = int(volumes.size());
        // named as one of many until the end shows there is only one
        const QString path = QDir(opt->dir).filePath(ArchiveVolumeWriter::volumeName(opt->baseName, index, index + 2));
        file = std::make_unique<QFile>(path);
        if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            error = QStringLiteral("cannot write %1: %2").arg(path, file->errorString());
            file.reset();
            return false;
        }
        volumes.push_back({path, 0});
        inFile = 0;
        return true;
    }

    bool closeCurrent()
    {
        if (!file)
            return true;
        file->close();
        const bool ok = file->error() == QFileDevice::NoError;
        if (!ok)
            error = QStringLiteral("cannot write %1: %2").arg(file->fileName(), file->errorString());
        file.reset();
        return ok;
    }

    la_ssize_t write(const char* data, std::size_t len)
    {
        std::size_t done = 0;
        while (done < len) {
            if ((!file || inFile >= opt->partBytes) && !openNext())
                return -1;
            const std::size_t n = std::min<std::uint64_t>(len - done, opt->partBytes - inFile);
            if (file->write(data + done, qint64(n)) != qint64(n)) {
                error = QStringLiteral("cannot write %1: %2").arg(file->fileName(), file->errorString());
                return -1;
            }
            if (*sink)
                (*sink)(int(volumes.size()) - 1, data + done, qint64(n));
            inFile += n;
            volumes.back().size += n;
            done += n;
        }
        return la_ssize_t(len);
    }
};

la_ssize_t writeCb(struct archive*, void* ctx, const void* data, size_t len)
{
    return static_cast<Cutter*>(ctx)->write(static_cast<const char*>(data), len);
}

void removeAll(const std::vector<ArchiveVolumeWriter::Volume>& volumes)
{
    for (const auto& v : volumes)
        QFile::remove(v.path);
}

/// Files in o.dir named o.baseName*; compared by hand, a name may hold wildcards.
QStringList filesOf(const ArchiveVolumeWriter::Options& o)
{
    QStringList names = QDir(o.dir).entryList(QDir::Files);
    names.removeIf([&o](const QString& n) { return !n.startsWith(o.baseName); });
    return names;
}

QString archiveError(struct archive* a)
{
    const char* e = archive_error_string(a);
    return e ? QString::fromUtf8(e) : QStringLiteral("libarchive error");
}

} // namespace

ArchiveVolumeWriter::Result ArchiveVolumeWriter::writeZip(const std::vector<Input>& inputs, const Options& o, const Sink& sink,
                                                          const std::atomic<bool>* cancel)
{
    Result r;
    if (inputs.empty() || o.baseName.isEmpty() || o.partBytes == 0) {
        r.error = QStringLiteral("nothing to pack");
        return r;
    }
    Cutter cut;
    cut.opt = &o;
    cut.sink = &sink;
    std::unique_ptr<struct archive, decltype(&archive_write_free)> a(archive_write_new(), &archive_write_free);
    if (!a) {
        r.error = QStringLiteral("libarchive: out of memory");
        return r;
    }
    archive_write_set_format_zip(a.get());
    // stored: volumes stay the input's bytes plus headers, and packing costs no CPU
    archive_write_set_options(a.get(), "zip:compression=store");
    archive_write_set_bytes_per_block(a.get(), 0);
    if (!o.password.isEmpty()) {
        if (archive_write_set_options(a.get(), "zip:encryption=aes256") != ARCHIVE_OK
            || archive_write_set_passphrase(a.get(), o.password.toUtf8().constData()) != ARCHIVE_OK) {
            r.error = QStringLiteral("this libarchive writes no encrypted zip: %1").arg(archiveError(a.get()));
            return r;
        }
    }
    if (archive_write_open2(a.get(), &cut, nullptr, &writeCb, nullptr, nullptr) != ARCHIVE_OK) {
        r.error = archiveError(a.get());
        return r;
    }
    const auto fail = [&](const QString& why) {
        archive_write_fail(a.get());
        a.reset();
        cut.closeCurrent();
        removeAll(cut.volumes);
        r.volumes.clear();
        r.error = why;
        return r;
    };
    std::vector<char> buf(kReadChunk);
    for (const auto& [path, name] : inputs) {
        QFile in(path);
        if (!in.open(QIODevice::ReadOnly))
            return fail(QStringLiteral("cannot read %1: %2").arg(path, in.errorString()));
        const QFileInfo fi(path);
        std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> e(archive_entry_new(), &archive_entry_free);
        archive_entry_set_pathname_utf8(e.get(), name.toUtf8().constData());
        archive_entry_set_filetype(e.get(), AE_IFREG);
        archive_entry_set_perm(e.get(), 0644);
        archive_entry_set_size(e.get(), la_int64_t(fi.size()));
        // only mtime: atime/ctime/uid/gid would make two packings of one file differ
        archive_entry_set_mtime(e.get(), o.mtime ? time_t(o.mtime) : time_t(fi.lastModified().toSecsSinceEpoch()), 0);
        archive_entry_set_uid(e.get(), 0);
        archive_entry_set_gid(e.get(), 0);
        if (archive_write_header(a.get(), e.get()) < ARCHIVE_WARN)
            return fail(cut.error.isEmpty() ? archiveError(a.get()) : cut.error);
        for (;;) {
            if (cancel && cancel->load())
                return fail(QStringLiteral("cancelled"));
            const qint64 n = in.read(buf.data(), kReadChunk);
            if (n < 0)
                return fail(QStringLiteral("cannot read %1: %2").arg(path, in.errorString()));
            if (n == 0)
                break;
            if (archive_write_data(a.get(), buf.data(), std::size_t(n)) != la_ssize_t(n))
                return fail(cut.error.isEmpty() ? archiveError(a.get()) : cut.error);
        }
        if (archive_write_finish_entry(a.get()) < ARCHIVE_WARN)
            return fail(cut.error.isEmpty() ? archiveError(a.get()) : cut.error);
    }
    if (archive_write_close(a.get()) != ARCHIVE_OK)
        return fail(cut.error.isEmpty() ? archiveError(a.get()) : cut.error);
    if (!cut.closeCurrent())
        return fail(cut.error);
    // one volume: a plain .zip
    if (cut.volumes.size() == 1) {
        const QString single = QDir(o.dir).filePath(volumeName(o.baseName, 0, 1));
        QFile::remove(single);
        if (!QFile::rename(cut.volumes.front().path, single))
            return fail(QStringLiteral("cannot rename %1").arg(cut.volumes.front().path));
        cut.volumes.front().path = single;
    }
    r.volumes = std::move(cut.volumes);
    return r;
}

ArchiveVolumeWriter::Result ArchiveVolumeWriter::runExternal(const QString& commandTemplate, const QString& input, const Options& o,
                                                             const std::atomic<bool>* cancel)
{
    Result r;
    const QStringList cmd = expandCommand(commandTemplate, input, o);
    if (cmd.isEmpty()) {
        r.error = QStringLiteral("no archiver command");
        return r;
    }
    const QDir dir(o.dir);
    const QStringList before = filesOf(o);
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.setWorkingDirectory(o.dir);
    p.start(cmd.front(), cmd.mid(1));
    // both waits look at cancel often: a stopping core leaves this thread soon, never the tool
    const QDeadlineTimer startBy(30000);
    while (!p.waitForStarted(kCancelPollMs) && p.state() == QProcess::Starting && !startBy.hasExpired()
           && !(cancel && cancel->load())) {
    }
    if (p.state() == QProcess::Starting && cancel && cancel->load()) {
        p.kill();
        r.error = QStringLiteral("cancelled");
        return r;
    }
    if (p.state() == QProcess::Starting || p.error() == QProcess::FailedToStart) {
        r.error = QStringLiteral("cannot start %1: %2").arg(cmd.front(), p.errorString());
        return r;
    }
    // the password never goes to the log
    logDebug(QStringLiteral("ArchiveVolumeWriter: %1 for %2").arg(QFileInfo(cmd.front()).fileName(), o.baseName));
    while (!p.waitForFinished(kCancelPollMs)) {
        p.readAll();   // keep the pipe drained
        if (cancel && cancel->load()) {
            p.kill();
            p.waitForFinished(5000);
            for (const QString& n : filesOf(o))
                if (!before.contains(n))
                    QFile::remove(dir.filePath(n));
            r.error = QStringLiteral("cancelled");
            return r;
        }
        if (p.state() == QProcess::NotRunning)
            break;
    }
    const QString out = QString::fromLocal8Bit(p.readAll()).trimmed();
    QStringList made;
    for (const QString& n : filesOf(o))
        if (!before.contains(n))
            made.append(n);
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0 || made.isEmpty()) {
        for (const QString& n : made)
            QFile::remove(dir.filePath(n));
        r.error = QStringLiteral("%1 failed (exit %2): %3").arg(QFileInfo(cmd.front()).fileName()).arg(p.exitCode()).arg(out.right(300));
        return r;
    }
    QCollator natural;
    natural.setNumericMode(true);
    std::ranges::sort(made, [&natural](const QString& a, const QString& b) { return natural.compare(a, b) < 0; });
    for (const QString& n : made)
        r.volumes.push_back({dir.filePath(n), std::uint64_t(QFileInfo(dir.filePath(n)).size())});
    return r;
}

void ArchiveVolumeWriter::removeVolumes(const Options& o)
{
    if (o.dir.isEmpty() || o.baseName.isEmpty())
        return;
    const QDir dir(o.dir);
    for (const QString& n : filesOf(o))
        QFile::remove(dir.filePath(n));
}

QStringList ArchiveVolumeWriter::expandCommand(const QString& commandTemplate, const QString& input, const Options& o)
{
    const QString out = QDir(o.dir).filePath(o.baseName);
    QStringList args;
    for (QString tok : QProcess::splitCommand(commandTemplate)) {
        if (tok.contains(u"{password}") && o.password.isEmpty())
            continue;
        tok.replace(QStringLiteral("{in}"), input)
            .replace(QStringLiteral("{out}"), out)
            .replace(QStringLiteral("{dir}"), o.dir)
            .replace(QStringLiteral("{name}"), o.baseName)
            .replace(QStringLiteral("{partMB}"), QString::number(o.partBytes >> 20))
            .replace(QStringLiteral("{part}"), QString::number(o.partBytes))
            .replace(QStringLiteral("{password}"), o.password);
        args.append(tok);
    }
    return args;
}

QString ArchiveVolumeWriter::volumeName(const QString& baseName, int index, int count)
{
    const QString zip = baseName + QStringLiteral(".zip");
    if (count <= 1)
        return zip;
    return zip + QStringLiteral(".%1").arg(index + 1, 3, 10, QLatin1Char('0'));
}

bool ArchiveVolumeWriter::supportsPassword()
{
    std::unique_ptr<struct archive, decltype(&archive_write_free)> a(archive_write_new(), &archive_write_free);
    if (!a)
        return false;
    archive_write_set_format_zip(a.get());
    return archive_write_set_options(a.get(), "zip:encryption=aes256") == ARCHIVE_OK;
}

} // namespace eMule
