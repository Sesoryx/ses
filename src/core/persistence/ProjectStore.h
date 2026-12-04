#pragma once
// ProjectStore — the portable project bundle (DESIGN.md §11).
//
//   MyProject.ego/
//    ├─ project.json            current state, atomic write
//    ├─ project.lock            single-writer (QLockFile)
//    ├─ history/index.json      snapshot journal cursor + entries
//    ├─ history/objects/        content-addressed zstd project snapshots
//    ├─ media/                  copy-on-import audio
//    ├─ renders/                AI outputs + bounces
//    ├─ peaks/                  disposable waveform LOD cache
//    └─ autosave/               rotating autosave snapshots (last 3)
//
// Every disk write goes temp → flush → fsync → atomic rename. The lock is
// acquired before reading; contention opens the project read-only. Media
// imports hash while copying into a temporary file and publish the final
// `<sha256>.<ext>` name atomically, so relink-by-hash is just a directory
// scan. A corrupt project.json falls back to the newest valid journal object.

#include "core/model/Project.h"
#include "core/persistence/ProjectValidation.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

class QLockFile;

namespace ses::core {

enum class PersistStatus {
    Ok,
    NotFound,
    Corrupt,
    SchemaTooNew,
    Locked,
    PermissionDenied,
    DiskFull,
    IoError,
    InvalidArgument,
};

struct MediaImport {
    bool ok = false;
    QString error;
    QString contentHash; // "sha256:<hex>"
    QString storedPath;  // bundle-relative for copied media, absolute for references
    qint64 bytes = 0;
    bool copied = false;
};

struct AutosaveCandidate {
    QString path;
    qint64 timestamp = 0; // ms since epoch, parsed from the file name
    qint64 rawSize = 0;   // compressed bytes on disk
    QString contentHash;
};

struct RecoveryInfo {
    bool crashDetected = false;
    QVector<AutosaveCandidate> autosaves; // newest first
    QString journalHash;                  // newest valid journal object
    qint64 journalTimestamp = 0;
    QString reason;
};

struct LoadResult {
    PersistStatus status = PersistStatus::NotFound;
    QString error;
    Project project;
    bool readOnly = false;
    bool recoveredFromJournal = false;
    QString recoveredHash;
    qint64 recoveredTimestamp = 0;
    QStringList missingMedia;
};

class ProjectStore {
public:
    static constexpr int kSchemaVersion = Project::kSchemaVersion;
    static constexpr int kAutosaveGenerations = 3;

    explicit ProjectStore(QString bundlePath);
    ~ProjectStore();

    QString bundlePath() const { return root_; }
    QString projectFile() const;
    QString lockFile() const;
    QString historyDir() const;
    QString historyIndexFile() const;
    QString objectsDir() const;
    QString mediaDir() const;
    QString rendersDir() const;
    QString peaksDir() const;
    QString autosaveDir() const;
    QString cleanMarkerFile() const;

    bool ensureLayout(QString* error = nullptr);

    // Single writer: the first instance wins; a contended open is read-only.
    PersistStatus lock(QString* error = nullptr);
    void unlock();
    bool isLocked() const;

    LoadResult load();
    PersistStatus save(const Project& p, QString* error = nullptr);
    PersistStatus saveTo(const Project& p, const QString& file, QString* error = nullptr);

    // JSON form used on disk: media paths are bundle-relative. In memory the
    // model keeps absolute paths so the caches stay keyed by real files.
    QByteArray projectJsonForDisk(const Project& p) const;
    Project projectFromDisk(const QJsonObject& root) const;

    // Crash marker: beginSession() clears it, a clean close writes it back.
    void beginSession();
    void markCleanShutdown(qint64 timestamp = 0);
    bool hasCleanShutdownMarker() const;
    qint64 cleanShutdownTimestamp() const;
    RecoveryInfo scanRecovery() const;

    QString writeAutosave(const Project& p, qint64 timestamp = 0, QString* error = nullptr);
    QVector<AutosaveCandidate> listAutosaves() const;
    LoadResult loadAutosave(const QString& path);
    int pruneAutosaves(int keep = kAutosaveGenerations);

    MediaImport copyMedia(const QString& sourcePath);
    MediaImport referenceMedia(const QString& sourcePath);
    QString findMediaByHash(const QString& contentHash) const;
    // Bundle auto-relink: a media item whose file is gone but whose bytes are
    // already content-addressed in media/ takes the stored path again. Runs on
    // load before missingMedia() is computed (DESIGN §11.1/§9.4).
    void relinkMissingMedia(Project& p) const;
    QString resolveMediaPath(const QString& path) const;
    QStringList missingMedia(const Project& p) const;

    QString mediaPathForHash(const QString& contentHash) const;

    static PersistStatus classifyIoError(const QString& error);
    static QString canonicalJson(const Project& p);
    static QString hashBytes(const QByteArray& bytes); // sha256 hex
    static QString hexHash(const QString& contentHash);

private:
    void relativizeMediaPaths(Project& p) const;
    void absolutizeMediaPaths(Project& p) const;
    LoadResult journalFallback() const;

    QString root_;
    QLockFile* lock_ = nullptr;
};

} // namespace ses::core
