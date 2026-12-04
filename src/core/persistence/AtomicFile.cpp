#include "core/persistence/AtomicFile.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <cstring>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ses::core {

namespace {

// Project state is bounded by the journal's 256 MiB snapshot cap; anything
// larger is not a document this build can own. Refusing it keeps a hostile
// file from driving an unbounded allocation before validation runs.
constexpr qint64 kMaxDocumentBytes = 512ll * 1024 * 1024;

std::atomic<quint64> s_tempCounter{0};

QString errnoText()
{
    return QString::fromLocal8Bit(std::strerror(errno));
}

// Writes `bytes` to an already-open QFile and forces it to stable storage.
bool writeAll(QFile& f, const QByteArray& bytes, QString* error)
{
    if (f.write(bytes) != bytes.size()) {
        if (error)
            *error = f.errorString().isEmpty() ? errnoText() : f.errorString();
        return false;
    }
    if (!f.flush()) {
        if (error)
            *error = f.errorString().isEmpty() ? errnoText() : f.errorString();
        return false;
    }
#ifdef Q_OS_UNIX
    const int fd = f.handle();
    if (fd >= 0 && ::fsync(fd) != 0) {
        if (error)
            *error = errnoText();
        return false;
    }
#endif
    return true;
}

} // namespace

bool writeFileAtomic(const QString& path, const QByteArray& bytes, QString* error)
{
    if (path.isEmpty()) {
        if (error)
            *error = QStringLiteral("empty destination path");
        return false;
    }
    const QFileInfo target(path);
    const QString dir = target.absolutePath();
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("cannot create directory %1").arg(dir);
        return false;
    }

    // Same directory → same filesystem → rename is atomic. The pid+counter
    // template makes concurrent writers of one path harmless even within one
    // process (the GUI and journal workers share a pid).
    const QString temp = dir + QStringLiteral("/.%1.%2.%3.tmp")
                             .arg(target.fileName())
                             .arg(QCoreApplication::applicationPid())
                             .arg(s_tempCounter.fetch_add(1, std::memory_order_relaxed));
    {
        QFile f(temp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error)
                *error = f.errorString().isEmpty() ? errnoText() : f.errorString();
            return false;
        }
        if (!writeAll(f, bytes, error)) {
            f.close();
            QFile::remove(temp);
            return false;
        }
        f.close();
    }

#ifdef Q_OS_UNIX
    if (::rename(QFile::encodeName(temp).constData(), QFile::encodeName(path).constData()) != 0) {
        if (error)
            *error = errnoText();
        QFile::remove(temp);
        return false;
    }
#else
    QFile::remove(path);
    if (::rename(QFile::encodeName(temp).constData(), QFile::encodeName(path).constData()) != 0) {
        if (error)
            *error = errnoText();
        QFile::remove(temp);
        return false;
    }
#endif
    QString syncError;
    if (!syncDirectory(dir, &syncError)) {
        // The data and rename succeeded; only durability of the directory
        // entry is in doubt. Surface the reason but do not report the write
        // as failed — the file is already the new complete state.
        if (error)
            *error = QStringLiteral("directory sync failed: %1").arg(syncError);
    }
    return true;
}

bool readFileBytes(const QString& path, QByteArray* out, QString* error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = f.errorString().isEmpty() ? errnoText() : f.errorString();
        return false;
    }
    // Reject known-oversized regular files before allocating; then grow in
    // bounded chunks so a special file with no size (pipe/procfs) is also
    // stopped at the limit without ever allocating the whole object.
    if (f.size() > kMaxDocumentBytes) {
        if (error)
            *error = QStringLiteral("file is larger than the %1 byte document limit")
                         .arg(kMaxDocumentBytes);
        return false;
    }
    QByteArray bytes;
    if (f.size() > 0)
        bytes.reserve(int(f.size()));
    while (bytes.size() <= kMaxDocumentBytes) {
        const qint64 room = kMaxDocumentBytes + 1 - bytes.size();
        const QByteArray chunk = f.read(std::min<qint64>(room, 1024 * 1024));
        if (chunk.isEmpty())
            break;
        bytes += chunk;
    }
    if (bytes.size() > kMaxDocumentBytes) {
        if (error)
            *error = QStringLiteral("file is larger than the %1 byte document limit")
                         .arg(kMaxDocumentBytes);
        return false;
    }
    if (f.error() != QFile::NoError) {
        if (error)
            *error = f.errorString().isEmpty() ? errnoText() : f.errorString();
        return false;
    }
    if (out)
        *out = bytes;
    return true;
}

bool syncDirectory(const QString& dir, QString* error)
{
#ifdef Q_OS_UNIX
    const int fd = ::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        if (error)
            *error = errnoText();
        return false;
    }
    const int rc = ::fsync(fd);
    const int saved = errno;
    ::close(fd);
    if (rc != 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(saved));
        return false;
    }
    return true;
#else
    Q_UNUSED(dir);
    Q_UNUSED(error);
    return true;
#endif
}

void removeTemporary(const QString& path)
{
    const QFileInfo fi(path);
    const QString dir = fi.absolutePath();
    QDir d(dir);
    const auto entries = d.entryList({ QStringLiteral(".%1.*.tmp").arg(fi.fileName()) }, QDir::Files);
    for (const auto& e : entries)
        QFile::remove(dir + QLatin1Char('/') + e);
}

} // namespace ses::core
