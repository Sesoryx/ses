#include "core/persistence/ProjectStore.h"

#include "core/persistence/AtomicFile.h"
#include "core/persistence/ProjectValidation.h"
#include "core/persistence/SnapshotJournal.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLockFile>
#include <QUuid>

#include <zstd.h>

#include <algorithm>
#include <limits>

#ifdef Q_OS_UNIX
#  include <cerrno>
#  include <cstring>
#  include <unistd.h>
#endif

namespace ses::core {

namespace {

constexpr int kSnapshotZstdLevel = 3;
constexpr int kImportChunk = 256 * 1024;

QString lockErrorString(const QLockFile& lock)
{
    switch (lock.error()) {
    case QLockFile::NoError:
        return {};
    case QLockFile::LockFailedError:
        return QStringLiteral("another session holds this project lock");
    case QLockFile::PermissionError:
        return QStringLiteral("permission denied");
    case QLockFile::UnknownError:
        break;
    }
    return QStringLiteral("unknown lock error");
}

void setError(QString* out, const QString& message)
{
    if (out)
        *out = message;
}

bool compressSnapshot(const QByteArray& raw, QByteArray* compressed, QString* error)
{
    if (raw.size() > std::numeric_limits<int>::max() / 2) {
        setError(error, QStringLiteral("project snapshot is too large to compress"));
        return false;
    }
    const size_t bound = ZSTD_compressBound(size_t(raw.size()));
    QByteArray out;
    out.resize(int(bound));
    const size_t written =
        ZSTD_compress(out.data(), bound, raw.constData(), size_t(raw.size()), kSnapshotZstdLevel);
    if (ZSTD_isError(written)) {
        setError(error, QString::fromLatin1(ZSTD_getErrorName(written)));
        return false;
    }
    out.resize(int(written));
    *compressed = out;
    return true;
}

QString sanitizedExtension(const QString& suffix)
{
    QString ext;
    for (const QChar c : suffix) {
        if (c.isLetterOrNumber())
            ext.append(c.toLower());
        if (ext.size() == 8)
            break;
    }
    return ext.isEmpty() ? QStringLiteral("bin") : ext;
}

bool parseAutosaveName(const QString& fileName, qint64* timestamp, QString* hash)
{
    if (!fileName.startsWith(QStringLiteral("autosave-"))
        || !fileName.endsWith(QStringLiteral(".json.zst")))
        return false;
    QString body = fileName;
    body.remove(0, int(QStringLiteral("autosave-").size()));
    body.chop(int(QStringLiteral(".json.zst").size()));
    const int dash = body.indexOf(QLatin1Char('-'));
    if (dash <= 0)
        return false;
    bool ok = false;
    const qint64 ts = body.left(dash).toLongLong(&ok);
    if (!ok || ts <= 0)
        return false;
    const QString h = body.mid(dash + 1);
    if (h.size() != 64)
        return false;
    for (const QChar c : h) {
        const QChar ec = c.toLower();
        if (!c.isDigit() && (ec < QLatin1Char('a') || ec > QLatin1Char('f')))
            return false;
    }
    if (timestamp)
        *timestamp = ts;
    if (hash)
        *hash = h;
    return true;
}

} // namespace

ProjectStore::ProjectStore(QString bundlePath)
    : root_(std::move(bundlePath))
{
}

ProjectStore::~ProjectStore()
{
    unlock();
    delete lock_;
    lock_ = nullptr;
}

QString ProjectStore::projectFile() const
{
    return root_ + QStringLiteral("/project.json");
}

QString ProjectStore::lockFile() const
{
    return root_ + QStringLiteral("/project.lock");
}

QString ProjectStore::historyDir() const
{
    return root_ + QStringLiteral("/history");
}

QString ProjectStore::historyIndexFile() const
{
    return historyDir() + QStringLiteral("/index.json");
}

QString ProjectStore::objectsDir() const
{
    return historyDir() + QStringLiteral("/objects");
}

QString ProjectStore::mediaDir() const
{
    return root_ + QStringLiteral("/media");
}

QString ProjectStore::rendersDir() const
{
    return root_ + QStringLiteral("/renders");
}

QString ProjectStore::peaksDir() const
{
    return root_ + QStringLiteral("/peaks");
}

QString ProjectStore::autosaveDir() const
{
    return root_ + QStringLiteral("/autosave");
}

QString ProjectStore::cleanMarkerFile() const
{
    return root_ + QStringLiteral("/.clean-shutdown");
}

bool ProjectStore::ensureLayout(QString* error)
{
    const QFileInfo rootInfo(root_);
    if (rootInfo.exists() && !rootInfo.isDir()) {
        setError(error, QStringLiteral("bundle path is not a directory: %1").arg(root_));
        return false;
    }
    const QStringList dirs{
        root_,           historyDir(), objectsDir(), mediaDir(),
        rendersDir(),    peaksDir(),   autosaveDir(),
    };
    for (const QString& dir : dirs) {
        if (!QDir().mkpath(dir)) {
            setError(error, QStringLiteral("cannot create %1").arg(dir));
            return false;
        }
    }
    return true;
}

PersistStatus ProjectStore::lock(QString* error)
{
    if (lock_ && lock_->isLocked())
        return PersistStatus::Ok;
    QString layoutError;
    if (!ensureLayout(&layoutError)) {
        setError(error, layoutError);
        return PersistStatus::InvalidArgument;
    }
    if (lock_ == nullptr) {
        lock_ = new QLockFile(lockFile());
        // A live process keeps its lock regardless of age; staleness is only
        // inferred from a dead pid/host, which is what crash recovery needs.
        lock_->setStaleLockTime(0);
    }
    if (lock_->tryLock(200))
        return PersistStatus::Ok;
    const PersistStatus status =
        (lock_->error() == QLockFile::LockFailedError) ? PersistStatus::Locked
                                                        : PersistStatus::PermissionDenied;
    setError(error, status == PersistStatus::Locked
                    ? QStringLiteral("project is locked by another session (%1)").arg(lockErrorString(*lock_))
                    : lockErrorString(*lock_));
    return status;
}

void ProjectStore::unlock()
{
    if (lock_ && lock_->isLocked())
        lock_->unlock();
}

bool ProjectStore::isLocked() const
{
    return lock_ != nullptr && lock_->isLocked();
}

LoadResult ProjectStore::load()
{
    LoadResult result;
    QString layoutError;
    if (!ensureLayout(&layoutError)) {
        result.status = PersistStatus::InvalidArgument;
        result.error = layoutError;
        result.readOnly = true;
        return result;
    }

    QString lockError;
    const PersistStatus lockStatus = lock(&lockError);
    result.readOnly = (lockStatus != PersistStatus::Ok);
    if (lockStatus != PersistStatus::Ok && lockStatus != PersistStatus::Locked) {
        result.status = lockStatus;
        result.error = lockError;
        return result;
    }
    if (lockStatus == PersistStatus::Locked)
        result.error = lockError; // opened read-only: surfaced by the UI

    const QFileInfo projectInfo(projectFile());
    if (!projectInfo.exists() || !projectInfo.isFile()) {
        const LoadResult fallback = journalFallback();
        if (fallback.status == PersistStatus::Ok) {
            result = fallback;
            result.readOnly = result.readOnly || !isLocked();
            return result;
        }
        result.status = PersistStatus::NotFound;
        if (result.error.isEmpty())
            result.error = QStringLiteral("project.json does not exist in %1").arg(root_);
        return result;
    }

    QByteArray bytes;
    QString readError;
    if (!readFileBytes(projectFile(), &bytes, &readError)) {
        result.status = classifyIoError(readError);
        result.error = readError;
        result.readOnly = true;
        return result;
    }

    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &pe);
    const ValidationResult validation =
        doc.isObject() ? validateProjectJson(doc.object(), nullptr) : ValidationResult{};
    if (doc.isObject() && validation.ok) {
        result.status = PersistStatus::Ok;
        result.project = projectFromDisk(doc.object());
        result.missingMedia = missingMedia(result.project);
        return result;
    }
    if (doc.isObject() && validation.reason == ValidationError::SchemaTooNew) {
        result.status = PersistStatus::SchemaTooNew;
        result.error = validation.error;
        result.readOnly = true;
        return result;
    }

    // Corrupt / truncated / semantically invalid project.json: the journal is
    // the recovery source of truth. A newer schema is refused above instead.
    const LoadResult fallback = journalFallback();
    if (fallback.status == PersistStatus::Ok) {
        result = fallback;
        result.readOnly = result.readOnly || !isLocked();
        return result;
    }
    result.status = PersistStatus::Corrupt;
    result.readOnly = true;
    if (doc.isObject())
        result.error = validation.error;
    else
        result.error = QStringLiteral("project.json is not a JSON object (%1)").arg(pe.errorString());
    if (!fallback.error.isEmpty())
        result.error += QStringLiteral("; no restorable snapshot: ") + fallback.error;
    return result;
}

LoadResult ProjectStore::journalFallback() const
{
    LoadResult result;
    SnapshotJournal journal(root_);
    QString error;
    if (!journal.open(&error)) {
        result.status = classifyIoError(error);
        result.error = error;
        return result;
    }
    if (journal.count() == 0) {
        result.status = PersistStatus::Corrupt;
        result.error = QStringLiteral("journal history is empty");
        return result;
    }
    for (int i = journal.count() - 1; i >= 0; --i) {
        Project project;
        QString restoreError;
        if (!journal.restoreTarget(i, &project, &restoreError))
            continue;
        absolutizeMediaPaths(project);
        relinkMissingMedia(project);
        result.status = PersistStatus::Ok;
        result.project = std::move(project);
        result.recoveredFromJournal = true;
        result.recoveredHash = journal.entries()[i].hash;
        result.recoveredTimestamp = journal.entries()[i].timestamp;
        result.missingMedia = missingMedia(result.project);
        result.readOnly = !isLocked();
        return result;
    }
    result.status = PersistStatus::Corrupt;
    result.error = QStringLiteral("no journal snapshot validates");
    return result;
}

PersistStatus ProjectStore::save(const Project& p, QString* error)
{
    if (!isLocked()) {
        setError(error, QStringLiteral("read-only: the project lock is not held"));
        return PersistStatus::Locked;
    }
    QString layoutError;
    if (!ensureLayout(&layoutError)) {
        setError(error, layoutError);
        return PersistStatus::InvalidArgument;
    }
    return saveTo(p, projectFile(), error);
}

PersistStatus ProjectStore::saveTo(const Project& p, const QString& file, QString* error)
{
    const QByteArray json = projectJsonForDisk(p);
    QString writeError;
    if (writeFileAtomic(file, json, &writeError))
        return PersistStatus::Ok;
    setError(error, writeError);
    return classifyIoError(writeError);
}

QByteArray ProjectStore::projectJsonForDisk(const Project& p) const
{
    Project copy = p;
    relativizeMediaPaths(copy);
    return copy.toCanonicalJson();
}

Project ProjectStore::projectFromDisk(const QJsonObject& root) const
{
    Project p = Project::fromJson(root);
    absolutizeMediaPaths(p);
    relinkMissingMedia(p);
    return p;
}

void ProjectStore::relativizeMediaPaths(Project& p) const
{
    const QString cleanRoot = QDir::cleanPath(root_);
    const QString prefix = cleanRoot + QLatin1Char('/');
    for (auto& media : p.mediaPool) {
        if (media.path.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(media.path);
        if (clean.startsWith(prefix))
            media.path = clean.mid(prefix.size());
    }
}

void ProjectStore::absolutizeMediaPaths(Project& p) const
{
    for (auto& media : p.mediaPool) {
        if (media.path.isEmpty())
            continue;
        if (QFileInfo(media.path).isAbsolute())
            continue;
        media.path = QDir::cleanPath(root_ + QLatin1Char('/') + media.path);
    }
}

void ProjectStore::beginSession()
{
    QFile::remove(cleanMarkerFile());
}

void ProjectStore::markCleanShutdown(qint64 timestamp)
{
    if (timestamp <= 0)
        timestamp = QDateTime::currentMSecsSinceEpoch();
    writeFileAtomic(cleanMarkerFile(), QByteArray("clean\n" + QByteArray::number(timestamp)), nullptr);
}

bool ProjectStore::hasCleanShutdownMarker() const
{
    return QFileInfo::exists(cleanMarkerFile());
}

qint64 ProjectStore::cleanShutdownTimestamp() const
{
    QByteArray bytes;
    if (!readFileBytes(cleanMarkerFile(), &bytes, nullptr))
        return 0;
    bool ok = false;
    const qint64 ts = bytes.trimmed().split('\n').last().toLongLong(&ok);
    return ok ? ts : 0;
}

RecoveryInfo ProjectStore::scanRecovery() const
{
    RecoveryInfo info;
    info.autosaves = listAutosaves();

    SnapshotJournal journal(root_);
    journal.open(nullptr);
    for (int i = journal.count() - 1; i >= 0; --i) {
        QString error;
        if (!journal.validateEntry(i, &error))
            continue;
        info.journalHash = journal.entries()[i].hash;
        info.journalTimestamp = journal.entries()[i].timestamp;
        break;
    }

    const qint64 newestAutosave = info.autosaves.isEmpty() ? 0 : info.autosaves.first().timestamp;
    const QFileInfo projectInfo(projectFile());
    const qint64 projectTime =
        projectInfo.exists() ? projectInfo.lastModified().toMSecsSinceEpoch() : 0;
    const bool hasCandidates = newestAutosave > 0 || info.journalTimestamp > 0;
    const bool newer = newestAutosave > projectTime || info.journalTimestamp > projectTime;
    const bool clean = hasCleanShutdownMarker();
    info.crashDetected = !clean && hasCandidates && newer;
    if (info.crashDetected) {
        info.reason = QStringLiteral("previous session ended unexpectedly");
        if (newestAutosave > 0)
            info.reason += QStringLiteral("; newest autosave %1").arg(newestAutosave);
        if (info.journalTimestamp > 0)
            info.reason += QStringLiteral("; journal snapshot %1").arg(info.journalTimestamp);
    }
    return info;
}

QString ProjectStore::writeAutosave(const Project& p, qint64 timestamp, QString* error)
{
    if (timestamp <= 0)
        timestamp = QDateTime::currentMSecsSinceEpoch();
    QString layoutError;
    if (!ensureLayout(&layoutError)) {
        setError(error, layoutError);
        return {};
    }
    const QByteArray json = projectJsonForDisk(p);
    QByteArray compressed;
    QString compressError;
    if (!compressSnapshot(json, &compressed, &compressError)) {
        setError(error, compressError);
        return {};
    }
    const QString hash = hashBytes(json);
    const QString fileName =
        QStringLiteral("autosave-%1-%2.json.zst").arg(timestamp).arg(hash);
    const QString path = autosaveDir() + QLatin1Char('/') + fileName;
    QString writeError;
    if (!writeFileAtomic(path, compressed, &writeError)) {
        setError(error, writeError);
        return {};
    }
    pruneAutosaves(kAutosaveGenerations);
    return path;
}

QVector<AutosaveCandidate> ProjectStore::listAutosaves() const
{
    QVector<AutosaveCandidate> result;
    const QDir dir(autosaveDir());
    for (const QFileInfo& fi :
         dir.entryInfoList({ QStringLiteral("autosave-*.json.zst") }, QDir::Files)) {
        qint64 timestamp = 0;
        QString hash;
        if (!parseAutosaveName(fi.fileName(), &timestamp, &hash))
            continue;
        AutosaveCandidate c;
        c.path = fi.absoluteFilePath();
        c.timestamp = timestamp;
        c.rawSize = fi.size();
        c.contentHash = QStringLiteral("sha256:") + hash;
        result.append(c);
    }
    std::sort(result.begin(), result.end(), [](const AutosaveCandidate& a, const AutosaveCandidate& b) {
        if (a.timestamp != b.timestamp)
            return a.timestamp > b.timestamp;
        return a.path > b.path;
    });
    return result;
}

LoadResult ProjectStore::loadAutosave(const QString& path)
{
    LoadResult result;
    QByteArray compressed;
    QString readError;
    if (!readFileBytes(path, &compressed, &readError)) {
        result.status = classifyIoError(readError);
        result.error = readError;
        result.readOnly = true;
        return result;
    }
    qint64 timestamp = 0;
    QString expectedHash;
    const bool named = parseAutosaveName(QFileInfo(path).fileName(), &timestamp, &expectedHash);

    QByteArray raw;
    QString zstdError;
    if (!SnapshotJournal::decompressBounded(compressed, &raw, SnapshotJournal::maxRawSize(), &zstdError)) {
        result.status = PersistStatus::Corrupt;
        result.error = zstdError;
        result.readOnly = true;
        return result;
    }
    if (named && hashBytes(raw) != expectedHash) {
        result.status = PersistStatus::Corrupt;
        result.error = QStringLiteral("autosave content does not match its file name");
        result.readOnly = true;
        return result;
    }
    const ValidationResult validation = validateProjectJson(raw, nullptr);
    if (!validation.ok) {
        result.status = validation.reason == ValidationError::SchemaTooNew
                            ? PersistStatus::SchemaTooNew
                            : PersistStatus::Corrupt;
        result.error = validation.error;
        result.readOnly = true;
        return result;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(raw);
    result.project = projectFromDisk(doc.object());
    result.missingMedia = missingMedia(result.project);
    result.status = PersistStatus::Ok;
    result.readOnly = !isLocked();
    result.recoveredTimestamp = timestamp;
    result.recoveredHash = named ? expectedHash : QString();
    return result;
}

int ProjectStore::pruneAutosaves(int keep)
{
    const QVector<AutosaveCandidate> autosaves = listAutosaves();
    int removed = 0;
    for (int i = std::max(0, keep); i < autosaves.size(); ++i) {
        if (QFile::remove(autosaves[i].path))
            ++removed;
    }
    // Orphaned temp files from an interrupted write die on the next pass.
    QDir dir(autosaveDir());
    for (const QFileInfo& fi : dir.entryInfoList({ QStringLiteral(".*.tmp") }, QDir::Files))
        QFile::remove(fi.absoluteFilePath());
    return removed;
}

MediaImport ProjectStore::copyMedia(const QString& sourcePath)
{
    MediaImport result;
    const QFileInfo source(sourcePath);
    if (!source.exists() || !source.isFile()) {
        result.error = QStringLiteral("source media does not exist: %1").arg(sourcePath);
        return result;
    }
    QFile in(sourcePath);
    if (!in.open(QIODevice::ReadOnly)) {
        result.error = in.errorString();
        return result;
    }
    QString layoutError;
    if (!ensureLayout(&layoutError)) {
        result.error = layoutError;
        return result;
    }

    const QString ext = sanitizedExtension(source.suffix());
    const QString tempName = QStringLiteral(".import-%1.tmp")
                                 .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QString tempPath = mediaDir() + QLatin1Char('/') + tempName;
    QFile out(tempPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        result.error = out.errorString();
        return result;
    }

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    qint64 total = 0;
    QString writeError;
    bool ok = true;
    while (ok) {
        const QByteArray chunk = in.read(kImportChunk);
        if (chunk.isEmpty())
            break;
        hasher.addData(chunk);
        if (out.write(chunk) != chunk.size()) {
            writeError = out.errorString();
            ok = false;
            break;
        }
        total += chunk.size();
    }
    if (ok && !out.flush()) {
        writeError = out.errorString();
        ok = false;
    }
#ifdef Q_OS_UNIX
    if (ok) {
        const int fd = int(out.handle());
        if (fd < 0 || ::fsync(fd) != 0) {
            writeError = QString::fromLocal8Bit(std::strerror(errno));
            ok = false;
        }
    }
#endif
    out.close();
    if (!ok) {
        QFile::remove(tempPath);
        result.error = writeError;
        return result;
    }

    const QString hex = QString::fromLatin1(hasher.result().toHex());
    const QString finalName = hex + QLatin1Char('.') + ext;
    const QString finalPath = mediaDir() + QLatin1Char('/') + finalName;
    if (QFileInfo::exists(finalPath)) {
        QFile::remove(tempPath); // dedup by content: the canonical object wins
        result.copied = false;
    } else if (!QFile::rename(tempPath, finalPath)) {
        QFile::remove(tempPath);
        result.error = QStringLiteral("cannot publish %1").arg(finalPath);
        return result;
    } else {
        result.copied = true;
        syncDirectory(mediaDir(), nullptr);
    }

    result.ok = true;
    result.contentHash = QStringLiteral("sha256:") + hex;
    result.storedPath = QStringLiteral("media/") + finalName;
    result.bytes = total;
    return result;
}

MediaImport ProjectStore::referenceMedia(const QString& sourcePath)
{
    MediaImport result;
    QFile in(sourcePath);
    if (!in.open(QIODevice::ReadOnly)) {
        result.error = in.errorString();
        return result;
    }
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    qint64 total = 0;
    while (true) {
        const QByteArray chunk = in.read(kImportChunk);
        if (chunk.isEmpty())
            break;
        hasher.addData(chunk);
        total += chunk.size();
    }
    const QString hex = QString::fromLatin1(hasher.result().toHex());
    result.ok = true;
    result.contentHash = QStringLiteral("sha256:") + hex;
    result.storedPath = QFileInfo(sourcePath).absoluteFilePath();
    result.bytes = total;
    result.copied = false;
    return result;
}

QString ProjectStore::findMediaByHash(const QString& contentHash) const
{
    const QString hex = hexHash(contentHash);
    if (hex.isEmpty())
        return {};
    const QDir dir(mediaDir());
    const QFileInfoList matches =
        dir.entryInfoList({ hex + QStringLiteral(".*") }, QDir::Files);
    if (matches.isEmpty())
        return {};
    return QStringLiteral("media/") + matches.first().fileName();
}

void ProjectStore::relinkMissingMedia(Project& p) const
{
    for (auto& media : p.mediaPool) {
        if (media.path.isEmpty())
            continue;
        if (QFileInfo::exists(resolveMediaPath(media.path)))
            continue;
        const QString found = findMediaByHash(media.contentHash);
        if (!found.isEmpty())
            media.path = resolveMediaPath(found);
    }
}

QString ProjectStore::resolveMediaPath(const QString& path) const
{
    if (path.isEmpty())
        return {};
    if (QFileInfo(path).isAbsolute())
        return QDir::cleanPath(path);
    return QDir::cleanPath(root_ + QLatin1Char('/') + path);
}

QStringList ProjectStore::missingMedia(const Project& p) const
{
    QStringList missing;
    for (const auto& media : p.mediaPool) {
        if (media.path.isEmpty())
            continue;
        if (!QFileInfo::exists(resolveMediaPath(media.path)))
            missing.append(media.path);
    }
    return missing;
}

QString ProjectStore::mediaPathForHash(const QString& contentHash) const
{
    return findMediaByHash(contentHash);
}

PersistStatus ProjectStore::classifyIoError(const QString& error)
{
    if (error.isEmpty())
        return PersistStatus::Ok;
    const QString lower = error.toLower();
    if (lower.contains(QStringLiteral("no space left")) || lower.contains(QStringLiteral("disk full"))
        || lower.contains(QStringLiteral("enospc")))
        return PersistStatus::DiskFull;
    if (lower.contains(QStringLiteral("permission denied"))
        || lower.contains(QStringLiteral("read-only file system"))
        || lower.contains(QStringLiteral("operation not permitted")))
        return PersistStatus::PermissionDenied;
    if (lower.contains(QStringLiteral("no such file")) || lower.contains(QStringLiteral("not found")))
        return PersistStatus::NotFound;
    return PersistStatus::IoError;
}

QString ProjectStore::canonicalJson(const Project& p)
{
    return QString::fromUtf8(p.toCanonicalJson());
}

QString ProjectStore::hashBytes(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString ProjectStore::hexHash(const QString& contentHash)
{
    QString hex = contentHash.trimmed().toLower();
    if (hex.startsWith(QStringLiteral("sha256:")))
        hex.remove(0, int(QStringLiteral("sha256:").size()));
    // Only a real sha256 digest may be used as a filename glob. A hostile
    // project can otherwise inject wildcards into findMediaByHash().
    if (hex.size() != 64)
        return {};
    for (const QChar c : hex) {
        const ushort u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f')))
            return {};
    }
    return hex;
}

} // namespace ses::core
