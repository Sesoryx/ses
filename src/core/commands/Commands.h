#pragma once
// Undo command catalog (DESIGN.md §6.1). Every command stores minimal
// before/after value copies; interactive drags merge into one undo step.

#include "core/model/ProjectModel.h"

#include <QJsonValue>
#include <QMap>
#include <QStringList>
#include <QUndoCommand>

namespace ses::core {

class AddTrackCommand : public QUndoCommand {
public:
    AddTrackCommand(ProjectModel* m, Track t, int index = -1);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    Track track_;
    int index_;
};

class RemoveTrackCommand : public QUndoCommand {
public:
    RemoveTrackCommand(ProjectModel* m, QString trackId);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString id_;
    Track track_;
    int index_ = 0;
    bool valid_ = false;
};

// Move one track in the display order (vector position). Track::order is
// untouched, so undo restores the exact JSON state.
class ReorderTracksCommand : public QUndoCommand {
public:
    ReorderTracksCommand(ProjectModel* m, QString trackId, int newIndex);
    bool isValid() const { return valid_; }
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    int before_ = 0, after_ = 0;
    bool valid_ = false;
};

class AddClipCommand : public QUndoCommand {
public:
    AddClipCommand(ProjectModel* m, QString trackId, Clip c, int index = -1, QUndoCommand* parent = nullptr);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    Clip clip_;
    int index_;
};

class RemoveClipsCommand : public QUndoCommand {
public:
    RemoveClipsCommand(ProjectModel* m, QStringList clipIds);
    void redo() override;
    void undo() override;

private:
    struct Removed {
        QString trackId;
        int index;
        Clip clip;
    };
    ProjectModel* m_;
    QVector<Removed> removed_;
};

class MoveClipsCommand : public QUndoCommand {
public:
    enum { Id = 1002 };
    MoveClipsCommand(ProjectModel* m, QMap<QString, ClipTrim> after);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QMap<QString, ClipTrim> before_, after_;
};

class TrimClipCommand : public QUndoCommand {
public:
    enum { Id = 1001 };
    TrimClipCommand(ProjectModel* m, QString clipId, ClipTrim after);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString clipId_;
    ClipTrim before_, after_;
    Fade beforeFadeIn_, beforeFadeOut_;
};

// Slip: shift the source window while the timeline window stays put. Merges
// into one undo step per drag (but never with TrimClipCommand — Id differs).
// A slip never touches length or fades, so a clamped drag can never bleed
// into other fields (QUndoStack re-runs redo() before merging, so the merged
// command's redo must reproduce the incremental state exactly).
class SlipClipCommand : public QUndoCommand {
public:
    enum { Id = 1004 };
    SlipClipCommand(ProjectModel* m, QString clipId, int64_t sourceOffset);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString clipId_;
    int64_t before_ = 0, after_ = 0;
};

// "Create crossfade": complementary fadeOut/fadeIn over the overlap of two
// clips on one track (DESIGN §5.4). No overlap or cross-track → invalid no-op.
class CreateCrossfadeCommand : public QUndoCommand {
public:
    enum { Id = 1006 };
    CreateCrossfadeCommand(ProjectModel* m, QString firstClipId, QString secondClipId,
                           QString curve = QStringLiteral("equalPower"));
    bool isValid() const { return valid_; }
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString outId_, inId_; // outId_ fades out, inId_ fades in
    Fade beforeOut_, beforeIn_, afterOut_, afterIn_;
    bool valid_ = false;
};

class SetClipGainCommand : public QUndoCommand {
public:
    enum { Id = 1003 };
    SetClipGainCommand(ProjectModel* m, QString clipId, double gain);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString clipId_;
    double before_, after_;
};

class SetFadeCommand : public QUndoCommand {
public:
    enum { Id = 1005 };
    SetFadeCommand(ProjectModel* m, QString clipId, bool fadeIn, Fade f);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString clipId_;
    bool fadeIn_;
    Fade before_, after_;
};

class SplitClipsCommand : public QUndoCommand {
public:
    // Splits at absolute timeline sample s; no-op when s is outside the clip.
    SplitClipsCommand(ProjectModel* m, QString clipId, int64_t s, QUndoCommand* parent = nullptr);
    bool isValid() const { return valid_; }
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    Clip original_;
    Clip left_;
    Clip right_;
    int index_ = 0;
    bool valid_ = false;
};

class SetTrackParamCommand : public QUndoCommand {
public:
    enum { IdBase = 1100 };
    SetTrackParamCommand(ProjectModel* m, QString trackId, TrackField f, QVariant after);
    int id() const override { return IdBase + int(field_); }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    QVariant read() const;
    ProjectModel* m_;
    QString trackId_;
    TrackField field_;
    QVariant before_, after_;
};

// ---- track FX chain (bus chains change via SetBusChainCommand) ----------------

class AddFxCommand : public QUndoCommand {
public:
    AddFxCommand(ProjectModel* m, QString trackId, FxInstance fx, int index = -1);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    FxInstance fx_;
    int index_ = -1;
};

class RemoveFxCommand : public QUndoCommand {
public:
    RemoveFxCommand(ProjectModel* m, QString trackId, QString fxId);
    bool isValid() const { return valid_; }
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    FxInstance fx_;
    int index_ = -1;
    bool valid_ = false;
};

// One FX parameter (drag-coalesced). An undefined `before` (key absent)
// removes the key on undo — the JSON state is restored exactly.
class SetFxParamCommand : public QUndoCommand {
public:
    enum { Id = 1150 };
    SetFxParamCommand(ProjectModel* m, QString trackId, QString fxId, QString key, QJsonValue after);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_, fxId_, key_;
    QJsonValue before_, after_;
};

// ---- automation (points are identified by t within a lane) -------------------

class AddAutomationPointCommand : public QUndoCommand {
public:
    // Creates the lane when missing (target/defaultValue describe it); undo
    // removes the point again and drops a lane this command created.
    AddAutomationPointCommand(ProjectModel* m, QString trackId, QString laneId,
                              QString target, double defaultValue, AutomationPoint point);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_, laneId_, target_;
    double defaultValue_ = 1.0;
    AutomationPoint point_;
    AutomationPoint replaced_;
    bool replacedValid_ = false;
    bool createdLane_ = false;
};

class MoveAutomationPointCommand : public QUndoCommand {
public:
    enum { Id = 1301 };
    MoveAutomationPointCommand(ProjectModel* m, QString trackId, QString laneId,
                               int64_t fromT, AutomationPoint after);
    bool isValid() const { return valid_; }
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_, laneId_;
    int64_t fromT_ = 0;
    AutomationPoint before_, after_;
    QVector<AutomationPoint> displaced_; // points the moves landed on (restored on undo)
    bool valid_ = false;
};

class RemoveAutomationPointsCommand : public QUndoCommand {
public:
    RemoveAutomationPointsCommand(ProjectModel* m, QString trackId, QString laneId,
                                  QList<int64_t> times);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_, laneId_;
    QVector<AutomationPoint> removed_; // sorted by t; unknown times are ignored
};

class SetAbFaderCommand : public QUndoCommand {
public:
    enum { Id = 1200 };
    SetAbFaderCommand(ProjectModel* m, double value);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    double before_, after_;
};

class SetAbModeCommand : public QUndoCommand {
public:
    SetAbModeCommand(ProjectModel* m, QString mode);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString before_, after_;
};

class SetAbRoutingCommand : public QUndoCommand {
public:
    SetAbRoutingCommand(ProjectModel* m, QString trackId, QString routing);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString trackId_;
    QString before_, after_;
};

// Replace one bus chain wholesale (drag-coalesced per bus).
class SetBusChainCommand : public QUndoCommand {
public:
    enum { Id = 1201 };
    SetBusChainCommand(ProjectModel* m, bool busB, BusChain after);
    int id() const override { return Id; }
    bool mergeWith(const QUndoCommand* other) override;
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    bool busB_ = false;
    BusChain before_, after_;
};

// Copy A→B, Swap A/B, Reset — one undoable bus-state change (§4.5).
class AbBusCommand : public QUndoCommand {
public:
    enum Kind { CopyAtoB, Swap, Reset };
    AbBusCommand(ProjectModel* m, Kind kind);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    AbState before_, after_;
};

// Import: new MediaItem + clip (+ track when the project has none). Atomic.
class ImportMediaCommand : public QUndoCommand {
public:
    ImportMediaCommand(ProjectModel* m, MediaItem media, Clip clip, QString trackId);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    MediaItem media_;
    Clip clip_;
    QString trackId_;
    Track newTrack_;
    bool createdTrack_ = false;
};

class SetProjectNameCommand : public QUndoCommand {
public:
    SetProjectNameCommand(ProjectModel* m, QString name);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString before_, after_;
};

class AddMarkerCommand : public QUndoCommand {
public:
    AddMarkerCommand(ProjectModel* m, Marker marker);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    Marker marker_;
};

// Relink a missing media item to a file that already passed the content-hash
// check. One undoable step; the MediaItem keeps its identity and hash.
class RelinkMediaCommand : public QUndoCommand {
public:
    RelinkMediaCommand(ProjectModel* m, QString mediaId, QString newPath, QString label = {},
                       QUndoCommand* parent = nullptr);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    QString id_, before_, after_;
};

// Jump to a journal snapshot. A macro command in spirit: one undo step restores
// the whole project exactly, including fields no other command covers. Pushing
// it appends a new journal entry (a restore is itself an edit, not a cursor
// move), so the redo branch after the jump is truncated like any other edit.
class RestoreSnapshotCommand : public QUndoCommand {
public:
    RestoreSnapshotCommand(ProjectModel* m, Project before, Project after, QString label);
    void redo() override;
    void undo() override;

private:
    ProjectModel* m_;
    Project before_, after_;
};

} // namespace ses::core