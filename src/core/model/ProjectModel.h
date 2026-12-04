#pragma once
// ProjectModel — single source of truth (DESIGN.md §6.1). Mutated only by
// QUndoCommand::redo()/undo() on the GUI thread. Emits changed() after every
// committed mutation so the shell can rebuild plans / mark dirty / schedule saves.

#include "core/model/Project.h"

#include <QObject>
#include <QString>
#include <QUndoStack>
#include <QVariant>

namespace ses::core {

enum class TrackField { Name, Color, Gain, Pan, Mute, Solo, AbRouting, Order };

class ProjectModel : public QObject {
    Q_OBJECT
public:
    explicit ProjectModel(QObject* parent = nullptr);

    Project& project() { return project_; }
    const Project& project() const { return project_; }
    QUndoStack& undoStack() { return stack_; }
    const QUndoStack& undoStack() const { return stack_; }
    void push(QUndoCommand* cmd);

    // True while QUndoStack::push is running. Index changes emitted during a
    // push are not undo/redo moves: the journal must truncate its redo branch
    // instead of mapping the new index onto the old branch (SessionController).
    bool pushing() const { return pushing_; }

    // ---- mutation API (called by commands; also emits change signals) ----
    void insertTrack(int index, const Track& t);
    void removeTrack(const QString& id);
    // Vector position is the display order; Track::order stays free-form
    // metadata (settable via setTrackField) and is never renumbered here, so
    // undo() restores the exact JSON state.
    void moveTrack(const QString& id, int index);
    int trackIndex(const QString& id) const;
    void setTrackField(const QString& id, TrackField f, const QVariant& v);

    void insertClip(const QString& trackId, int index, const Clip& c);
    void removeClip(const QString& clipId);
    void replaceClip(const QString& clipId, const Clip& c);
    void setClipTrim(const QString& clipId, const ClipTrim& t); // clamped to media bounds
    // Slip only: shifts the source window, length/start untouched (clamped to
    // keep the window inside the media).
    void setClipSourceOffset(const QString& clipId, int64_t sourceOffset);
    void setClipGain(const QString& clipId, double g);
    void setClipFade(const QString& clipId, bool fadeIn, const Fade& f);
    void setClipMuted(const QString& clipId, bool muted);

    void addMedia(const MediaItem& m);
    void removeMedia(const QString& id);
    // Relink only: content hash and identity stay, the file location changes.
    void setMediaPath(const QString& id, const QString& path);

    void setAbFader(double v);
    void setAbMode(const QString& mode);
    void setAbState(const AbState& s);
    void setBusChain(bool busB, const BusChain& chain);

    // Track FX chain.
    void addFx(const QString& trackId, int index, const FxInstance& fx);
    void removeFx(const QString& trackId, const QString& fxId);
    // Undefined `value` removes the key (exact undo of a fresh parameter).
    void setFxParam(const QString& trackId, const QString& fxId, const QString& key, const QJsonValue& value);

    // Automation. Points are kept sorted by t; a point at an occupied t
    // replaces it (commands track the displaced point for exact undo).
    bool hasAutomationLane(const QString& trackId, const QString& laneId) const;
    bool insertAutomationPoint(const QString& trackId, const QString& laneId, const AutomationPoint& p);
    // Creates the lane when missing (target/defaultValue describe it).
    bool addAutomationPoint(const QString& trackId, const QString& laneId, const QString& target,
                            double defaultValue, const AutomationPoint& p);
    bool removeAutomationPoint(const QString& trackId, const QString& laneId, int64_t at);
    bool removeAutomationLane(const QString& trackId, const QString& laneId);
    bool automationPoint(const QString& trackId, const QString& laneId, int64_t at,
                         AutomationPoint* out) const;

    // Wholesale replacement used by RestoreSnapshotCommand; always emitted as
    // a structural change so every view rebuilds from scratch.
    void setProjectState(const Project& p);

    void setProjectName(const QString& name);
    void addMarker(const Marker& m);
    void removeMarker(const QString& id);

    // ---- value reads used to capture command before-state ----
    ClipTrim clipTrim(const QString& clipId) const;
    Clip clipCopy(const QString& clipId) const;
    QString trackIdOfClip(const QString& clipId) const;
    int clipIndex(const QString& clipId) const;
    FxInstance fxCopy(const QString& trackId, const QString& fxId, bool* ok = nullptr) const;
    int fxIndex(const QString& trackId, const QString& fxId) const;

signals:
    void changed();          // any committed mutation (incl. undo/redo)
    void structureChanged(); // tracks/clips added or removed
    void dirtyChanged(bool dirty);
    // New command only (not undo/redo): the session controller journals it.
    void commandPushed(quint64 serial, const QString& text);

private:
    Project project_;
    QUndoStack stack_;
    quint64 pushSerial_ = 0;
    bool pushing_ = false;
};

} // namespace ses::core