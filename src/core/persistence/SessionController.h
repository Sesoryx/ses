#pragma once
// SessionController — binds the in-memory ProjectModel to the project bundle.
//
// Owns the ProjectStore and SnapshotJournal and keeps three things aligned:
// the model JSON, the journal cursor, and the saved project.json. Every
// committed command appends one journal entry (batched on the journal worker);
// undo/redo move the journal cursor without deleting history; RestoreSnapshot
// is a normal QUndoCommand, so a history jump is undoable in one step. Autosave
// is idle-debounced to 30 s and sustains failure (disk full / permission) by
// suspending itself until the user explicitly retries.

#include "core/persistence/ProjectStore.h"
#include "core/persistence/SnapshotJournal.h"

#include <QObject>
#include <QTimer>
#include <QVector>

namespace ses::core {

class ProjectModel;

class SessionController : public QObject {
    Q_OBJECT
public:
    static constexpr int kAutosaveIdleMs = 30000;

    SessionController(QString bundlePath, ProjectModel* model, QObject* parent = nullptr);
    ~SessionController() override;

    ProjectStore& store() { return store_; }
    const ProjectStore& store() const { return store_; }
    SnapshotJournal& journal() { return journal_; }
    const SnapshotJournal& journal() const { return journal_; }

    // Opens the bundle (creating a new one when missing), applies the loaded or
    // recovered project to the model, and aligns the journal with that state.
    LoadResult load();
    // Creates/overwrites the bundle from p and adopts it as the current session.
    PersistStatus createFrom(const Project& p, QString* error = nullptr);
    PersistStatus save(QString* error = nullptr);
    void close();

    bool isOpen() const { return opened_; }
    bool isReadOnly() const { return readOnly_; }
    QString bundlePath() const { return store_.bundlePath(); }

    RecoveryInfo scanRecovery() const { return store_.scanRecovery(); }
    // Recovery evidence captured when load() opened the bundle (before it
    // cleared the clean-shutdown marker).
    const RecoveryInfo& recovery() const { return lastRecovery_; }
    LoadResult loadAutosave(const QString& path) { return store_.loadAutosave(path); }

    // Restore a journal entry as a RestoreSnapshotCommand. Returns the new undo
    // stack index, or -1 when the entry is not restorable.
    int restoreEntry(int journalEntryIndex);

    // Autosave lifecycle.
    void setAutosaveEnabled(bool enabled);
    bool isAutosaveEnabled() const { return autosaveEnabled_; }
    bool isAutosaveSuspended() const { return autosaveSuspended_; }
    void scheduleAutosave();
    void retryAutosave();

    void flush();
    bool waitForIdle(int timeoutMs = 15000);

signals:
    void loaded(const LoadResult& result);
    void saved(const QString& path);
    void saveFailed(const QString& reason);
    void journalFailed(const QString& reason);
    void autosaveWritten(const QString& path);
    void autosaveSuspended(const QString& reason);
    void readOnlyChanged(bool readOnly);

private:
    void onCommandPushed(quint64 serial, const QString& text);
    void onUndoIndexChanged(int index);
    void onJournalAppended(int entryIndex, quint64 commandSeq);
    void onJournalFailed(const QString& reason);
    void onAutosaveTimeout();
    void alignJournalWithModel();
    void applyProject(const Project& p);
    void setReadOnly(bool readOnly);
    void writeAutosaveNow();

    ProjectStore store_;
    SnapshotJournal journal_;
    ProjectModel* model_ = nullptr;

    bool opened_ = false;
    bool readOnly_ = true;
    bool loading_ = false;
    bool autosaveEnabled_ = true;
    bool autosaveSuspended_ = false;

    quint64 commandSeq_ = 0;
    QVector<int> indexToJournal_;             // undo index -> journal entry
    QHash<quint64, int> scheduledIndex_;      // command seq -> undo index

    QTimer autosaveTimer_;
    RecoveryInfo lastRecovery_;
};

} // namespace ses::core
