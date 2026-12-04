#include "core/persistence/SessionController.h"

#include "core/commands/Commands.h"
#include "core/model/ProjectModel.h"

#include <QHash>

#include <algorithm>

namespace ses::core {

SessionController::SessionController(QString bundlePath, ProjectModel* model, QObject* parent)
    : QObject(parent)
    , store_(std::move(bundlePath))
    , journal_(store_.bundlePath())
    , model_(model)
    , autosaveTimer_(this)
{
    autosaveTimer_.setSingleShot(true);
    connect(&autosaveTimer_, &QTimer::timeout, this, &SessionController::onAutosaveTimeout);

    if (model_) {
        connect(model_, &ProjectModel::commandPushed, this, &SessionController::onCommandPushed);
        connect(&model_->undoStack(), &QUndoStack::indexChanged, this,
                &SessionController::onUndoIndexChanged);
    }
    connect(&journal_, &SnapshotJournal::appended, this, &SessionController::onJournalAppended);
    connect(&journal_, &SnapshotJournal::failed, this, &SessionController::onJournalFailed);
}

SessionController::~SessionController()
{
    close();
}

LoadResult SessionController::load()
{
    // Capture crash evidence before beginSession() clears the marker.
    lastRecovery_ = store_.scanRecovery();

    LoadResult result = store_.load();
    const bool wasReadOnly = readOnly_;
    readOnly_ = result.readOnly;
    opened_ = false;

    if (result.status == PersistStatus::Ok) {
        loading_ = true;
        applyProject(result.project);
        loading_ = false;

        scheduledIndex_.clear();
        commandSeq_ = 0;
        opened_ = true;

        QString journalError;
        if (!journal_.open(&journalError) && !journalError.isEmpty())
            emit journalFailed(journalError);

        if (!readOnly_) {
            store_.beginSession();
            // Start from the newest committed snapshot, then align it with the
            // loaded project.json. A crash can leave the journal ahead; aligning
            // appends the saved state as the new tip instead of deleting history.
            if (journal_.count() > 0)
                journal_.setCursor(journal_.count() - 1);
            alignJournalWithModel();
        } else {
            indexToJournal_ = QVector<int>{ journal_.cursor() };
        }
    } else {
        indexToJournal_.clear();
    }

    if (wasReadOnly != readOnly_)
        emit readOnlyChanged(readOnly_);
    emit loaded(result);
    return result;
}

PersistStatus SessionController::createFrom(const Project& p, QString* error)
{
    close();
    lastRecovery_ = RecoveryInfo{}; // a brand-new bundle has no crash history

    QString layoutError;
    if (!store_.ensureLayout(&layoutError)) {
        if (error)
            *error = layoutError;
        return PersistStatus::InvalidArgument;
    }
    const PersistStatus lockStatus = store_.lock(&layoutError);
    if (lockStatus != PersistStatus::Ok) {
        if (error)
            *error = layoutError;
        return lockStatus;
    }
    QString journalError;
    if (!journal_.open(&journalError) && !journalError.isEmpty()) {
        if (error)
            *error = journalError;
        journal_.close();
        store_.unlock();
        return PersistStatus::Corrupt;
    }
    QString saveError;
    const PersistStatus status = store_.save(p, &saveError);
    if (status != PersistStatus::Ok) {
        if (error)
            *error = saveError;
        journal_.close();
        store_.unlock();
        return status;
    }

    loading_ = true;
    applyProject(p);
    loading_ = false;
    opened_ = true;
    readOnly_ = false;
    commandSeq_ = 0;
    scheduledIndex_.clear();
    if (journal_.count() > 0)
        journal_.setCursor(journal_.count() - 1);
    alignJournalWithModel();
    store_.beginSession();
    emit readOnlyChanged(false);
    return PersistStatus::Ok;
}

void SessionController::applyProject(const Project& p)
{
    if (model_ == nullptr)
        return;
    model_->undoStack().clear();
    model_->setProjectState(p);
    model_->undoStack().clear();
}

void SessionController::alignJournalWithModel()
{
    if (!opened_ || readOnly_ || model_ == nullptr)
        return;
    const QByteArray current = model_->project().toCanonicalJson();
    QString error;
    if (journal_.count() > 0) {
        const int tip = journal_.count() - 1;
        if (journal_.entryJson(tip) == current) {
            journal_.setCursor(tip);
        } else {
            journal_.append(current, tr("Open project"), 0, &error);
            if (!error.isEmpty())
                emit journalFailed(error);
        }
    } else {
        journal_.append(current, tr("Open project"), 0, &error);
        if (!error.isEmpty())
            emit journalFailed(error);
    }
    indexToJournal_ = QVector<int>{ journal_.cursor() };
}

PersistStatus SessionController::save(QString* error)
{
    if (!opened_) {
        if (error)
            *error = tr("no project is open");
        return PersistStatus::NotFound;
    }
    if (readOnly_) {
        if (error)
            *error = tr("the project was opened read-only");
        return PersistStatus::Locked;
    }
    journal_.flush();
    QString saveError;
    const PersistStatus status = store_.save(model_->project(), &saveError);
    if (status == PersistStatus::Ok) {
        model_->undoStack().setClean();
        emit saved(store_.projectFile());
        return status;
    }
    if (error)
        *error = saveError;
    emit saveFailed(saveError);
    if (status == PersistStatus::DiskFull || status == PersistStatus::PermissionDenied) {
        autosaveSuspended_ = true;
        emit autosaveSuspended(saveError);
    }
    return status;
}

void SessionController::close()
{
    autosaveTimer_.stop();
    if (opened_) {
        journal_.flush();
        const bool idle = journal_.waitForIdle(5000);
        if (!readOnly_ && idle)
            store_.markCleanShutdown();
    }
    journal_.close();
    store_.unlock();
    opened_ = false;
    scheduledIndex_.clear();
    indexToJournal_.clear();
}

void SessionController::flush()
{
    journal_.flush();
}

bool SessionController::waitForIdle(int timeoutMs)
{
    return journal_.waitForIdle(timeoutMs);
}

void SessionController::setReadOnly(bool readOnly)
{
    if (readOnly_ == readOnly)
        return;
    readOnly_ = readOnly;
    emit readOnlyChanged(readOnly_);
}

int SessionController::restoreEntry(int journalEntryIndex)
{
    if (!opened_ || readOnly_ || model_ == nullptr)
        return -1;
    Project target;
    QString error;
    if (!journal_.restoreTarget(journalEntryIndex, &target, &error)) {
        emit journalFailed(error);
        return -1;
    }
    Project before = model_->project();
    model_->push(new RestoreSnapshotCommand(model_, std::move(before), std::move(target),
                                            tr("Restore snapshot")));
    return model_->undoStack().index();
}

void SessionController::onCommandPushed(quint64 serial, const QString& text)
{
    Q_UNUSED(serial);
    if (loading_ || !opened_ || readOnly_ || model_ == nullptr)
        return;
    ++commandSeq_;
    scheduledIndex_.insert(commandSeq_, model_->undoStack().index());
    journal_.scheduleAppend(model_->project(), text.isEmpty() ? tr("Edit") : text, commandSeq_);
    scheduleAutosave();
}

void SessionController::onUndoIndexChanged(int index)
{
    if (loading_ || !opened_ || readOnly_)
        return;
    // A push emits indexChanged before commandPushed. Mapping that index would
    // point the journal cursor at the old redo branch and defeat its truncation.
    if (model_ != nullptr && model_->pushing())
        return;
    if (index >= 0 && index < indexToJournal_.size() && indexToJournal_[index] >= 0)
        journal_.setCursor(indexToJournal_[index]);
    scheduleAutosave();
}

void SessionController::onJournalAppended(int entryIndex, quint64 commandSeq)
{
    const auto it = scheduledIndex_.find(commandSeq);
    if (it == scheduledIndex_.end())
        return;
    const int stackIndex = it.value();
    scheduledIndex_.erase(it);
    if (stackIndex < 0)
        return;
    if (stackIndex >= indexToJournal_.size())
        indexToJournal_.resize(stackIndex + 1, -1);
    indexToJournal_[stackIndex] = entryIndex;
}

void SessionController::onJournalFailed(const QString& reason)
{
    emit journalFailed(reason);
    const PersistStatus status = ProjectStore::classifyIoError(reason);
    if (status == PersistStatus::DiskFull || status == PersistStatus::PermissionDenied) {
        autosaveSuspended_ = true;
        emit autosaveSuspended(reason);
    }
}

void SessionController::setAutosaveEnabled(bool enabled)
{
    autosaveEnabled_ = enabled;
    if (!enabled)
        autosaveTimer_.stop();
    else
        scheduleAutosave();
}

void SessionController::scheduleAutosave()
{
    if (!opened_ || readOnly_ || !autosaveEnabled_ || autosaveSuspended_)
        return;
    autosaveTimer_.start(kAutosaveIdleMs);
}

void SessionController::retryAutosave()
{
    autosaveSuspended_ = false;
    if (autosaveEnabled_)
        writeAutosaveNow();
}

void SessionController::onAutosaveTimeout()
{
    writeAutosaveNow();
}

void SessionController::writeAutosaveNow()
{
    if (!opened_ || readOnly_ || !autosaveEnabled_ || autosaveSuspended_ || model_ == nullptr)
        return;
    QString error;
    const QString path = store_.writeAutosave(model_->project(), 0, &error);
    if (path.isEmpty()) {
        autosaveSuspended_ = true;
        emit autosaveSuspended(error);
        return;
    }
    emit autosaveWritten(path);
}

} // namespace ses::core
