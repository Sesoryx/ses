#include "core/persistence/SnapshotJournal.h"

#include "core/persistence/ProjectValidation.h"
#include "core/persistence/AtomicFile.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTimer>

#include <zstd.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ses::core {

namespace {

constexpr int kZstdLevel = 3;

// Journal object names are content hashes this process wrote (lowercase
// sha256 hex). Anything else in index.json is untrusted input and must never
// be joined into a filesystem path — a hash such as "../../x" would otherwise
// turn a history load into an arbitrary-file read.
bool isValidObjectHash(const QString& hash)
{
    if (hash.size() != 64)
        return false;
    for (const QChar c : hash) {
        const ushort u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f')))
            return false;
    }
    return true;
}

QString sha256Hex(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

qint64 clampedI64(double d, qint64 def = 0)
{
    if (!std::isfinite(d))
        return def;
    if (d >= 9223372036854775808.0)
        return std::numeric_limits<qint64>::max();
    if (d <= -9223372036854775808.0)
        return std::numeric_limits<qint64>::min();
    return qint64(d);
}

quint64 clampedU64(double d, quint64 def = 0)
{
    if (!std::isfinite(d) || d < 0.0)
        return def;
    if (d >= 18446744073709551616.0)
        return std::numeric_limits<quint64>::max();
    return quint64(d);
}

QByteArray serializeIndex(const QVector<JournalEntry>& entries, int cursor, quint64 nextSeq)
{
    QJsonArray array;
    for (const auto& e : entries)
        array.append(e.toJson());
    const QJsonObject root{
        { QStringLiteral("schemaVersion"), SnapshotJournal::kSchemaVersion },
        { QStringLiteral("cursor"), cursor },
        { QStringLiteral("nextSeq"), double(nextSeq) },
        { QStringLiteral("entries"), array },
    };
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

bool compressFrame(const QByteArray& raw, QByteArray* compressed, QString* error)
{
    if (raw.size() > std::numeric_limits<int>::max() / 2) {
        if (error)
            *error = QStringLiteral("snapshot is too large to compress");
        return false;
    }
    const size_t bound = ZSTD_compressBound(size_t(raw.size()));
    QByteArray out;
    out.resize(int(bound));
    const size_t written = ZSTD_compress(out.data(), bound, raw.constData(), size_t(raw.size()), kZstdLevel);
    if (ZSTD_isError(written)) {
        if (error)
            *error = QString::fromLatin1(ZSTD_getErrorName(written));
        return false;
    }
    out.resize(int(written));
    *compressed = out;
    return true;
}

} // namespace

// ---- JournalEntry -----------------------------------------------------------

QJsonObject JournalEntry::toJson() const
{
    return {
        { QStringLiteral("seq"), double(seq) },
        { QStringLiteral("commandSeq"), double(commandSeq) },
        { QStringLiteral("hash"), hash },
        { QStringLiteral("parentHash"), parentHash },
        { QStringLiteral("label"), label },
        { QStringLiteral("ts"), double(timestamp) },
        { QStringLiteral("rawSize"), double(rawSize) },
    };
}

JournalEntry JournalEntry::fromJson(const QJsonObject& o)
{
    JournalEntry e;
    e.seq = clampedU64(o.value(QStringLiteral("seq")).toDouble());
    e.commandSeq = clampedU64(o.value(QStringLiteral("commandSeq")).toDouble());
    e.hash = o.value(QStringLiteral("hash")).toString();
    e.parentHash = o.value(QStringLiteral("parentHash")).toString();
    e.label = o.value(QStringLiteral("label")).toString();
    e.timestamp = clampedI64(o.value(QStringLiteral("ts")).toDouble());
    e.rawSize = clampedI64(o.value(QStringLiteral("rawSize")).toDouble());
    return e;
}

// ---- SnapshotJournal --------------------------------------------------------

SnapshotJournal::SnapshotJournal(QString bundleRoot, QObject* parent)
    : QObject(parent)
    , root_(std::move(bundleRoot))
{
    coalesceTimer_ = new QTimer(this);
    coalesceTimer_->setSingleShot(true);
    connect(coalesceTimer_, &QTimer::timeout, this, [this] { submitPending(); });
    workerThread_.setObjectName(QStringLiteral("ses-journal"));
}

SnapshotJournal::~SnapshotJournal()
{
    if (coalesceTimer_)
        coalesceTimer_->stop();
    flush();
    waitForIdle(5000);
    if (workerThread_.isRunning()) {
        workerThread_.quit();
        workerThread_.wait(5000);
    }
    delete worker_;
    worker_ = nullptr;
}

void SnapshotJournal::setCoalesceInterval(int ms)
{
    coalesceMs_ = std::max(0, ms);
}

QString SnapshotJournal::historyDir() const
{
    return root_ + QStringLiteral("/history");
}

QString SnapshotJournal::indexFile() const
{
    return historyDir() + QStringLiteral("/index.json");
}

QString SnapshotJournal::objectsDir() const
{
    return historyDir() + QStringLiteral("/objects");
}

QString SnapshotJournal::objectPath(const QString& hash) const
{
    if (!isValidObjectHash(hash))
        return {};
    return objectsDir() + QLatin1Char('/') + objectFileName(hash);
}

bool SnapshotJournal::objectExists(const QString& hash) const
{
    return !hash.isEmpty() && QFileInfo::exists(objectPath(hash));
}

QString SnapshotJournal::objectFileName(const QString& hash)
{
    return hash + QStringLiteral(".json.zst");
}

QString SnapshotJournal::hashJson(const QByteArray& canonical)
{
    return sha256Hex(canonical);
}

qint64 SnapshotJournal::maxRawSize()
{
    return 256ll * 1024 * 1024;
}

bool SnapshotJournal::decompressBounded(const QByteArray& compressed, QByteArray* raw,
                                        qint64 maxRaw, QString* error)
{
    if (compressed.isEmpty()) {
        if (error)
            *error = QStringLiteral("empty zstd frame");
        return false;
    }
    const unsigned long long frameSize =
        ZSTD_getFrameContentSize(compressed.constData(), size_t(compressed.size()));
    if (frameSize == ZSTD_CONTENTSIZE_ERROR) {
        if (error)
            *error = QStringLiteral("not a zstd frame");
        return false;
    }
    if (frameSize == ZSTD_CONTENTSIZE_UNKNOWN) {
        if (error)
            *error = QStringLiteral("zstd frame has no declared size");
        return false;
    }
    // The declared size is checked against the bound *before* the buffer is
    // allocated: a hostile/truncated frame can never drive an unbounded
    // allocation (DESIGN §6.2).
    if (frameSize > quint64(maxRaw)) {
        if (error)
            *error = QStringLiteral("zstd frame declares %1 bytes, above the %2 byte bound")
                         .arg(qulonglong(frameSize))
                         .arg(maxRaw);
        return false;
    }
    if (frameSize > quint64(std::numeric_limits<int>::max())) {
        if (error)
            *error = QStringLiteral("zstd frame is too large for this build");
        return false;
    }
    QByteArray out;
    out.resize(int(frameSize));
    const size_t written = ZSTD_decompress(out.data(), size_t(out.size()), compressed.constData(),
                                          size_t(compressed.size()));
    if (ZSTD_isError(written)) {
        if (error)
            *error = QString::fromLatin1(ZSTD_getErrorName(written));
        return false;
    }
    if (written != size_t(frameSize)) {
        if (error)
            *error = QStringLiteral("zstd frame size mismatch");
        return false;
    }
    if (raw)
        *raw = out;
    return true;
}

bool SnapshotJournal::open(QString* error)
{
    close();
    ++projectGeneration_; // completions from a previous session are stale
    if (root_.isEmpty()) {
        if (error)
            *error = QStringLiteral("empty bundle root");
        return false;
    }
    if (!QDir().mkpath(objectsDir())) {
        if (error)
            *error = QStringLiteral("cannot create %1").arg(objectsDir());
        return false;
    }
    if (!loadIndex(error))
        return false;
    open_ = true;
    return true;
}

void SnapshotJournal::close()
{
    if (coalesceTimer_)
        coalesceTimer_->stop();
    pending_.clear();
    entries_.clear();
    cursor_ = -1;
    nextSeq_ = 1;
    open_ = false;
    ++projectGeneration_; // discard in-flight completions from the old index
}

bool SnapshotJournal::loadIndex(QString* error)
{
    entries_.clear();
    cursor_ = -1;
    nextSeq_ = 1;
    QFile f(indexFile());
    if (!f.exists())
        return true; // first open: an empty journal is a valid state
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = f.errorString();
        return false;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        // A corrupt index is not fatal: history is recovery data, and the
        // project JSON remains the source of truth. Start empty and report.
        if (error)
            *error = QStringLiteral("history index is corrupt (%1) — starting a fresh journal")
                         .arg(pe.errorString());
        return true;
    }
    const QJsonObject root = doc.object();
    for (const auto& v : root.value(QStringLiteral("entries")).toArray()) {
        if (!v.isObject())
            continue;
        const JournalEntry e = JournalEntry::fromJson(v.toObject());
        if (!isValidObjectHash(e.hash) || e.rawSize <= 0 || e.rawSize > maxRawSize())
            continue; // malformed/hostile entry: skipped transparently
        entries_.append(e);
        nextSeq_ = std::max(nextSeq_, e.seq + 1);
    }
    const qint64 storedCursorValue =
        clampedI64(root.value(QStringLiteral("cursor")).toDouble(), -1);
    int storedCursor = storedCursorValue < 0
                           ? -1
                           : (storedCursorValue > std::numeric_limits<int>::max()
                                  ? std::numeric_limits<int>::max()
                                  : int(storedCursorValue));
    if (entries_.isEmpty())
        storedCursor = -1;
    else
        storedCursor = std::clamp(storedCursor, 0, int(entries_.size()) - 1);
    cursor_ = storedCursor;
    return true;
}

bool SnapshotJournal::writeIndex(QString* error)
{
    return writeFileAtomic(indexFile(), serializeIndex(entries_, cursor_, nextSeq_), error);
}

int SnapshotJournal::setCursor(int entryIndex)
{
    if (entries_.isEmpty()) {
        cursor_ = -1;
        return -1;
    }
    const int next = std::clamp(entryIndex, 0, int(entries_.size()) - 1);
    if (next == cursor_)
        return cursor_;
    cursor_ = next;
    QString error;
    writeIndex(&error);
    emit cursorChanged(cursor_);
    return cursor_;
}

int SnapshotJournal::undo()
{
    if (cursor_ <= 0)
        return cursor_;
    return setCursor(cursor_ - 1);
}

int SnapshotJournal::redo()
{
    if (cursor_ + 1 >= entries_.size())
        return cursor_;
    return setCursor(cursor_ + 1);
}

bool SnapshotJournal::readObject(const QString& hash, QByteArray* raw, QString* error) const
{
    if (!isValidObjectHash(hash)) {
        if (error)
            *error = QStringLiteral("invalid object hash");
        return false;
    }
    QByteArray compressed;
    if (!readFileBytes(objectPath(hash), &compressed, error))
        return false;
    QByteArray bytes;
    if (!decompressBounded(compressed, &bytes, maxRawSize(), error))
        return false;
    if (sha256Hex(bytes) != hash) {
        if (error)
            *error = QStringLiteral("object %1 fails its content hash").arg(hash);
        return false;
    }
    if (raw)
        *raw = bytes;
    return true;
}

bool SnapshotJournal::validateEntry(int entryIndex, QString* error) const
{
    if (entryIndex < 0 || entryIndex >= entries_.size()) {
        if (error)
            *error = QStringLiteral("journal entry %1 does not exist").arg(entryIndex);
        return false;
    }
    const JournalEntry& e = entries_[entryIndex];
    QByteArray raw;
    if (!readObject(e.hash, &raw, error))
        return false;
    if (raw.size() != e.rawSize) {
        if (error)
            *error = QStringLiteral("journal object %1 is %2 bytes, expected %3")
                         .arg(e.hash)
                         .arg(raw.size())
                         .arg(e.rawSize);
        return false;
    }
    const ValidationResult v = validateProjectJson(raw, nullptr);
    if (!v.ok) {
        if (error)
            *error = v.error;
        return false;
    }
    return true;
}

bool SnapshotJournal::restoreTarget(int entryIndex, Project* out, QString* error) const
{
    if (!validateEntry(entryIndex, error))
        return false;
    QByteArray raw;
    if (!readObject(entries_[entryIndex].hash, &raw, error))
        return false;
    const ValidationResult v = validateProjectJson(raw, out);
    if (!v.ok) {
        if (error)
            *error = v.error;
        return false;
    }
    return true;
}

QByteArray SnapshotJournal::entryJson(int entryIndex) const
{
    if (entryIndex < 0 || entryIndex >= entries_.size())
        return {};
    QByteArray raw;
    if (!readObject(entries_[entryIndex].hash, &raw, nullptr))
        return {};
    return raw;
}

int SnapshotJournal::appendEntry(const QString& hash, qint64 rawSize, const QString& label,
                                 quint64 commandSeq, QString* error)
{
    const QVector<JournalEntry> before = entries_;
    const int beforeCursor = cursor_;
    const quint64 beforeNextSeq = nextSeq_;

    // A new command after undo replaces only the redo branch; objects survive
    // until GC.
    if (cursor_ + 1 < entries_.size()) {
        entries_.resize(cursor_ + 1);
        ++branchGeneration_;
    }

    JournalEntry e;
    e.seq = nextSeq_++;
    e.commandSeq = commandSeq;
    e.hash = hash;
    e.parentHash = (cursor_ >= 0) ? entries_[cursor_].hash : QString();
    e.label = label;
    e.timestamp = QDateTime::currentMSecsSinceEpoch();
    e.rawSize = rawSize;
    entries_.append(e);
    cursor_ = int(entries_.size()) - 1;

    if (!writeIndex(error)) {
        entries_ = before;
        cursor_ = beforeCursor;
        nextSeq_ = beforeNextSeq;
        return -1;
    }
    pruneToCaps();
    emit appended(cursor_, commandSeq);
    emit cursorChanged(cursor_);
    return cursor_;
}

int SnapshotJournal::append(const QByteArray& projectJson, const QString& label, quint64 commandSeq,
                            QString* error)
{
    if (!open_) {
        if (error)
            *error = QStringLiteral("journal is not open");
        return -1;
    }
    if (projectJson.isEmpty()) {
        if (error)
            *error = QStringLiteral("empty snapshot");
        return -1;
    }
    const ValidationResult v = validateProjectJson(projectJson, nullptr);
    if (!v.ok) {
        if (error)
            *error = v.error;
        return -1;
    }

    const QString hash = hashJson(projectJson);
    const qint64 rawSize = projectJson.size();
    if (cursor_ >= 0 && entries_[cursor_].hash == hash)
        return cursor_; // consecutive identical state: dedup, never grow history

    if (!objectExists(hash)) {
        QByteArray compressed;
        if (!compressFrame(projectJson, &compressed, error))
            return -1;
        // Object first: a visible index entry is guaranteed to reference a
        // durable object (DESIGN §2 P3).
        if (!writeFileAtomic(objectPath(hash), compressed, error))
            return -1;
    }

    return appendEntry(hash, rawSize, label, commandSeq, error);
}

int SnapshotJournal::append(const Project& p, const QString& label, quint64 commandSeq, QString* error)
{
    return append(p.toCanonicalJson(), label, commandSeq, error);
}

void SnapshotJournal::bumpProjectGeneration()
{
    ++projectGeneration_;
    if (coalesceTimer_)
        coalesceTimer_->stop();
    pending_.clear();
}

void SnapshotJournal::scheduleAppend(const Project& p, const QString& label, quint64 commandSeq)
{
    if (!open_)
        return;
    // Serialize on the caller (GUI) thread against a stable model; the worker
    // only hashes/compresses/writes the owned bytes.
    Request r;
    r.json = p.toCanonicalJson();
    r.label = label;
    r.commandSeq = commandSeq;
    r.projectGeneration = projectGeneration_;
    r.branchGeneration = branchGeneration_;
    pending_.append(r);
    if (coalesceMs_ <= 0)
        submitPending();
    else
        coalesceTimer_->start(coalesceMs_);
}

void SnapshotJournal::submitPending()
{
    if (!open_ || pending_.isEmpty() || inFlight_ > 0)
        return;
    if (coalesceTimer_)
        coalesceTimer_->stop();

    const QVector<Request> batch = pending_;
    pending_.clear();
    if (worker_ == nullptr) {
        worker_ = new QObject;
        worker_->moveToThread(&workerThread_);
        workerThread_.start();
    }

    const QString dir = objectsDir();
    QVector<Encoded> seed;
    seed.reserve(batch.size());
    for (int i = 0; i < batch.size(); ++i) {
        Encoded e;
        e.requestId = nextRequestId_++;
        e.projectGeneration = batch[i].projectGeneration;
        e.branchGeneration = batch[i].branchGeneration;
        e.commandSeq = batch[i].commandSeq;
        e.label = batch[i].label;
        seed.append(e);
    }
    inFlight_ = 1;

    QMetaObject::invokeMethod(
        worker_,
        [this, batch, seed, dir]() mutable {
            QVector<Encoded> results = seed;
            for (int i = 0; i < batch.size(); ++i) {
                Encoded& r = results[i];
                const QByteArray& json = batch[i].json;
                r.rawSize = json.size();
                r.hash = SnapshotJournal::hashJson(json);
                if (r.hash.isEmpty()) {
                    r.error = QStringLiteral("cannot hash snapshot");
                    continue;
                }
                const QString path =
                    dir + QLatin1Char('/') + SnapshotJournal::objectFileName(r.hash);
                if (QFileInfo::exists(path))
                    continue;
                QByteArray compressed;
                QString error;
                if (!compressFrame(json, &compressed, &error))
                    r.error = error;
                else if (!writeFileAtomic(path, compressed, &error))
                    r.error = error;
            }
            QMetaObject::invokeMethod(
                this, [this, results] { onEncoded(results); }, Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
}

void SnapshotJournal::onEncoded(const QVector<Encoded>& results)
{
    inFlight_ = 0;
    for (const Encoded& r : results) {
        if (!r.error.isEmpty()) {
            emit failed(r.error);
            continue;
        }
        // Stale generation: the object may be unreachable, but it may not move
        // the cursor or replace the active index (DESIGN §6.2).
        if (r.projectGeneration != projectGeneration_)
            continue;
        if (cursor_ >= 0 && entries_[cursor_].hash == r.hash)
            continue; // identical state: dedup
        QString error;
        if (appendEntry(r.hash, r.rawSize, r.label, r.commandSeq, &error) < 0)
            emit failed(error);
    }
    if (!pending_.isEmpty())
        submitPending();
}

void SnapshotJournal::flush()
{
    if (coalesceTimer_)
        coalesceTimer_->stop();
    submitPending();
}

bool SnapshotJournal::waitForIdle(int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    flush();
    while (inFlight_ > 0 || !pending_.isEmpty()) {
        if (!pending_.isEmpty() && inFlight_ == 0)
            submitPending();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (timer.elapsed() > timeoutMs)
            return false;
        QThread::msleep(1);
    }
    return true;
}

qint64 SnapshotJournal::objectBytes() const
{
    qint64 total = 0;
    for (const auto& e : entries_) {
        const QFileInfo fi(objectPath(e.hash));
        if (fi.exists())
            total += fi.size();
    }
    return total;
}

int SnapshotJournal::pruneToCaps()
{
    int removed = 0;
    qint64 bytes = objectBytes();
    while (cursor_ > 0
           && (entries_.size() > caps_.maxEntries || bytes > caps_.maxBytes)) {
        const QString oldHash = entries_.first().hash;
        entries_.removeFirst();
        --cursor_;
        ++removed;
        bool stillReferenced = false;
        for (const auto& e : entries_) {
            if (e.hash == oldHash) {
                stillReferenced = true;
                break;
            }
        }
        if (!stillReferenced) {
            const QFileInfo fi(objectPath(oldHash));
            if (fi.exists())
                bytes -= fi.size();
        }
    }
    if (removed > 0) {
        QString error;
        writeIndex(&error);
        garbageCollect();
    }
    return removed;
}

int SnapshotJournal::garbageCollect()
{
    QSet<QString> referenced;
    for (const auto& e : entries_)
        referenced.insert(e.hash);

    QDir dir(objectsDir());
    int removed = 0;
    for (const QFileInfo& fi : dir.entryInfoList({ QStringLiteral("*.json.zst") }, QDir::Files)) {
        QString hash = fi.fileName();
        hash.chop(int(QStringLiteral(".json.zst").size()));
        if (!referenced.contains(hash) && QFile::remove(fi.absoluteFilePath()))
            ++removed;
    }
    // Orphaned temp files from an interrupted write die on the next pass.
    for (const QFileInfo& fi : dir.entryInfoList({ QStringLiteral(".*.tmp") }, QDir::Files))
        QFile::remove(fi.absoluteFilePath());
    return removed;
}

} // namespace ses::core
