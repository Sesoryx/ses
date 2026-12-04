#pragma once
// SnapshotJournal — content-addressed JSON history (DESIGN.md §6.2 / §11.1).
//
//   history/
//    ├─ index.json                  ordered entries + cursor
//    └─ objects/<sha256>.json.zst   canonical project JSON, zstd level 3
//
// Every object is written (temp → fsync → rename) before the index entry that
// references it, so an interrupted commit leaves the previous valid
// index/object pair untouched. Undo/redo move a cursor and never delete
// history; a new command after undo truncates only the redo branch. Objects
// survive until GC.
//
// Async appends are coalesced (500 ms) and encoded on one journal worker.
// Requests carry project/branch generations; a stale completion may leave an
// unreachable object behind but can never move the cursor or replace the
// active index.

#include "core/model/Project.h"

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QThread>
#include <QVector>

class QTimer;

namespace ses::core {

struct JournalEntry {
    quint64 seq = 0;          // monotonic journal sequence
    quint64 commandSeq = 0;   // QUndoStack command sequence this snapshot follows
    QString hash;             // sha256 hex of the uncompressed JSON
    QString parentHash;       // hash of the entry this one was committed on top of
    QString label;            // command text shown in the History panel
    qint64 timestamp = 0;     // ms since epoch
    qint64 rawSize = 0;       // uncompressed bytes (decompress bound check)

    QJsonObject toJson() const;
    static JournalEntry fromJson(const QJsonObject& o);
};

struct JournalCaps {
    int maxEntries = 500;
    qint64 maxBytes = 256ll * 1024 * 1024;
};

class SnapshotJournal : public QObject {
    Q_OBJECT
public:
    static constexpr int kSchemaVersion = 1;
    static constexpr int kDefaultCoalesceMs = 500;

    explicit SnapshotJournal(QString bundleRoot, QObject* parent = nullptr);
    ~SnapshotJournal() override;

    QString bundleRoot() const { return root_; }
    QString historyDir() const;
    QString indexFile() const;
    QString objectsDir() const;

    void setCaps(const JournalCaps& caps) { caps_ = caps; }
    JournalCaps caps() const { return caps_; }
    void setCoalesceInterval(int ms);
    int coalesceInterval() const { return coalesceMs_; }

    // Loads history/index.json. A missing index opens an empty journal;
    // malformed entries are skipped (reported through the return value).
    bool open(QString* error = nullptr);
    void close();
    bool isOpen() const { return open_; }

    const QVector<JournalEntry>& entries() const { return entries_; }
    int count() const { return int(entries_.size()); }
    int cursor() const { return cursor_; }
    bool canUndo() const { return cursor_ > 0; }
    bool canRedo() const { return cursor_ + 1 < entries_.size(); }

    // Cursor moves. Journal-only: the caller drives ProjectModel/QUndoStack.
    int undo();
    int redo();
    int setCursor(int entryIndex);

    bool objectExists(const QString& hash) const;
    QString objectPath(const QString& hash) const;
    // Fully validates: compressed frame is decompressed with a hard bound,
    // raw size/hash are checked, JSON parses, schema is supported and the
    // project passes semantic validation.
    bool validateEntry(int entryIndex, QString* error = nullptr) const;
    bool readObject(const QString& hash, QByteArray* raw = nullptr, QString* error = nullptr) const;
    bool restoreTarget(int entryIndex, Project* out, QString* error = nullptr) const;
    QByteArray entryJson(int entryIndex) const;

    // Synchronous append: truncates the redo branch, writes the object first,
    // then the index and moves the cursor. Consecutive identical states are
    // deduped (returns the current cursor, no new entry). -1 on failure.
    int append(const QByteArray& projectJson, const QString& label, quint64 commandSeq,
               QString* error = nullptr);
    int append(const Project& p, const QString& label, quint64 commandSeq, QString* error = nullptr);

    // Async: serializes on the caller (GUI) thread now, then coalesces, hashes
    // + compresses + writes the object on the worker, and appends the index
    // entry on the GUI thread in completion order.
    void scheduleAppend(const Project& p, const QString& label, quint64 commandSeq);
    void flush();
    bool waitForIdle(int timeoutMs = 15000);

    quint64 projectGeneration() const { return projectGeneration_; }
    void bumpProjectGeneration();
    quint64 branchGeneration() const { return branchGeneration_; }

    // Caps: drop the oldest entries beyond 500 entries / 256 MiB while pinning
    // the cursor entry. GC then removes objects no index entry references.
    int pruneToCaps();
    int garbageCollect();
    qint64 objectBytes() const;

    static QString hashJson(const QByteArray& canonical);
    static QString objectFileName(const QString& hash);
    static bool decompressBounded(const QByteArray& compressed, QByteArray* raw,
                                  qint64 maxRaw, QString* error = nullptr);
    static qint64 maxRawSize(); // hard bound for any single snapshot

signals:
    void appended(int entryIndex, quint64 commandSeq);
    void failed(const QString& error);
    void cursorChanged(int cursor);

private:
    struct Request {
        QByteArray json;
        QString label;
        quint64 commandSeq = 0;
        quint64 projectGeneration = 0;
        quint64 branchGeneration = 0;
    };

    struct Encoded {
        quint64 requestId = 0;
        quint64 projectGeneration = 0;
        quint64 branchGeneration = 0;
        quint64 commandSeq = 0;
        QString label;
        QString hash;
        qint64 rawSize = 0;
        QString error;
        bool alreadyExisted = false;
    };

    void submitPending();
    void onEncoded(const QVector<Encoded>& results);
    bool writeIndex(QString* error = nullptr);
    bool loadIndex(QString* error = nullptr);
    int appendEntry(const QString& hash, qint64 rawSize, const QString& label,
                    quint64 commandSeq, QString* error);

    QString root_;
    QVector<JournalEntry> entries_;
    int cursor_ = -1;
    quint64 nextSeq_ = 1;
    bool open_ = false;
    JournalCaps caps_;
    int coalesceMs_ = kDefaultCoalesceMs;
    quint64 projectGeneration_ = 1;
    quint64 branchGeneration_ = 1;
    quint64 nextRequestId_ = 1;

    QTimer* coalesceTimer_ = nullptr;
    QVector<Request> pending_;
    int inFlight_ = 0;
    quint64 lastSubmittedRequest_ = 0;

    QThread workerThread_;
    QObject* worker_ = nullptr;
};

} // namespace ses::core
