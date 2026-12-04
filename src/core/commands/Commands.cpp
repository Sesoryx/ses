#include "core/commands/Commands.h"

#include <algorithm>
#include <utility>
#include <QSet>

namespace ses::core {

// ---- tracks -----------------------------------------------------------------

AddTrackCommand::AddTrackCommand(ProjectModel* m, Track t, int index)
    : m_(m), track_(std::move(t)), index_(index)
{
    if (track_.id.isEmpty())
        track_.id = newId();
    setText(QObject::tr("Add track"));
}

void AddTrackCommand::redo()
{
    m_->insertTrack(index_ < 0 ? int(m_->project().tracks.size()) : index_, track_);
}

void AddTrackCommand::undo()
{
    m_->removeTrack(track_.id);
}

RemoveTrackCommand::RemoveTrackCommand(ProjectModel* m, QString trackId)
    : m_(m), id_(std::move(trackId))
{
    index_ = m_->trackIndex(id_);
    if (const Track* t = m_->project().trackById(id_)) {
        track_ = *t;
        valid_ = true;
    }
    setText(QObject::tr("Remove track"));
}

void RemoveTrackCommand::redo()
{
    if (valid_)
        m_->removeTrack(id_);
}

void RemoveTrackCommand::undo()
{
    if (valid_)
        m_->insertTrack(index_, track_);
}

ReorderTracksCommand::ReorderTracksCommand(ProjectModel* m, QString trackId, int newIndex)
    : m_(m), trackId_(std::move(trackId))
{
    before_ = m_->trackIndex(trackId_);
    if (before_ < 0)
        return;
    after_ = std::clamp(newIndex, 0, int(m_->project().tracks.size()) - 1);
    valid_ = true;
    setText(QObject::tr("Reorder tracks"));
}

void ReorderTracksCommand::redo()
{
    if (valid_)
        m_->moveTrack(trackId_, after_);
}

void ReorderTracksCommand::undo()
{
    if (valid_)
        m_->moveTrack(trackId_, before_);
}

// ---- clips ------------------------------------------------------------------

AddClipCommand::AddClipCommand(ProjectModel* m, QString trackId, Clip c, int index, QUndoCommand* parent)
    : QUndoCommand(parent), m_(m), trackId_(std::move(trackId)), clip_(std::move(c)), index_(index)
{
    if (clip_.id.isEmpty())
        clip_.id = newId();
    setText(QObject::tr("Add clip"));
}

void AddClipCommand::redo()
{
    m_->insertClip(trackId_, index_ < 0 ? 1000000 : index_, clip_);
}

void AddClipCommand::undo()
{
    m_->removeClip(clip_.id);
}

RemoveClipsCommand::RemoveClipsCommand(ProjectModel* m, QStringList clipIds)
    : m_(m)
{
    QSet<QString> seen;
    for (const auto& id : clipIds) {
        if (seen.contains(id))
            continue;
        seen.insert(id);
        const Track* t = nullptr;
        const Clip* c = m_->project().clipById(id, &t);
        if (c && t)
            removed_.append({ t->id, m_->clipIndex(id), *c });
    }
    // Remove in reverse document order so indices stay valid during redo.
    std::sort(removed_.begin(), removed_.end(), [](const Removed& a, const Removed& b) {
        if (a.trackId != b.trackId)
            return a.trackId < b.trackId;
        return a.index > b.index;
    });
    setText(QObject::tr("Remove clips"));
}

void RemoveClipsCommand::redo()
{
    for (const auto& r : removed_)
        m_->removeClip(r.clip.id);
}

void RemoveClipsCommand::undo()
{
    // Re-insert in ascending order per track.
    QVector<Removed> asc = removed_;
    std::sort(asc.begin(), asc.end(), [](const Removed& a, const Removed& b) {
        if (a.trackId != b.trackId)
            return a.trackId < b.trackId;
        return a.index < b.index;
    });
    for (const auto& r : asc)
        m_->insertClip(r.trackId, r.index, r.clip);
}

MoveClipsCommand::MoveClipsCommand(ProjectModel* m, QMap<QString, ClipTrim> after)
    : m_(m), after_(std::move(after))
{
    for (auto it = after_.begin(); it != after_.end(); ++it)
        before_.insert(it.key(), m_->clipTrim(it.key()));
    setText(QObject::tr("Move clips"));
}

bool MoveClipsCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const MoveClipsCommand*>(other);
    if (o->after_.size() != after_.size())
        return false;
    for (auto a = after_.cbegin(), b = o->after_.cbegin(); a != after_.cend(); ++a, ++b) {
        if (a.key() != b.key())
            return false;
    }
    after_ = o->after_; // keep original before_
    return true;
}

void MoveClipsCommand::redo()
{
    for (auto it = after_.begin(); it != after_.end(); ++it)
        m_->setClipTrim(it.key(), it.value());
}

void MoveClipsCommand::undo()
{
    for (auto it = before_.begin(); it != before_.end(); ++it)
        m_->setClipTrim(it.key(), it.value());
}

TrimClipCommand::TrimClipCommand(ProjectModel* m, QString clipId, ClipTrim after)
    : m_(m), clipId_(std::move(clipId)), after_(after)
{
    before_ = m_->clipTrim(clipId_);
    const Clip clip = m_->clipCopy(clipId_);
    beforeFadeIn_ = clip.fadeIn;
    beforeFadeOut_ = clip.fadeOut;
    setText(QObject::tr("Trim clip"));
}

bool TrimClipCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const TrimClipCommand*>(other);
    if (o->clipId_ != clipId_)
        return false;
    after_ = o->after_;
    m_->setClipFade(clipId_, true, beforeFadeIn_);
    m_->setClipFade(clipId_, false, beforeFadeOut_);
    m_->setClipTrim(clipId_, after_);
    return true;
}

void TrimClipCommand::redo()
{
    m_->setClipFade(clipId_, true, beforeFadeIn_);
    m_->setClipFade(clipId_, false, beforeFadeOut_);
    m_->setClipTrim(clipId_, after_);
}

void TrimClipCommand::undo()
{
    m_->setClipTrim(clipId_, before_);
    m_->setClipFade(clipId_, true, beforeFadeIn_);
    m_->setClipFade(clipId_, false, beforeFadeOut_);
}

SlipClipCommand::SlipClipCommand(ProjectModel* m, QString clipId, int64_t sourceOffset)
    : m_(m), clipId_(std::move(clipId)), after_(sourceOffset)
{
    before_ = m_->clipTrim(clipId_).sourceOffset;
    setText(QObject::tr("Slip clip"));
}

bool SlipClipCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const SlipClipCommand*>(other);
    if (o->clipId_ != clipId_)
        return false;
    after_ = o->after_; // keep original before_; redo() equals o->redo()
    return true;
}

void SlipClipCommand::redo()
{
    m_->setClipSourceOffset(clipId_, after_);
}

void SlipClipCommand::undo()
{
    m_->setClipSourceOffset(clipId_, before_);
}

CreateCrossfadeCommand::CreateCrossfadeCommand(ProjectModel* m, QString firstClipId,
                                               QString secondClipId, QString curve)
    : m_(m)
{
    const Track* t1 = nullptr;
    const Track* t2 = nullptr;
    const Clip* c1 = m_->project().clipById(firstClipId, &t1);
    const Clip* c2 = m_->project().clipById(secondClipId, &t2);
    if (!c1 || !c2 || t1 != t2 || c1 == c2)
        return;
    const Clip* out = c1; // the one starting first fades out
    const Clip* in = c2;
    if (in->timelineStart < out->timelineStart)
        std::swap(out, in);
    const int64_t overlap = std::min(out->end(), in->end()) - in->timelineStart;
    if (overlap <= 0)
        return;
    outId_ = out->id;
    inId_ = in->id;
    beforeOut_ = out->fadeOut;
    beforeIn_ = in->fadeIn;
    afterOut_ = Fade{ overlap, curve, {} };
    afterIn_ = Fade{ overlap, curve, {} };
    valid_ = true;
    setText(QObject::tr("Create crossfade"));
}

bool CreateCrossfadeCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const CreateCrossfadeCommand*>(other);
    if (!o->valid_ || o->outId_ != outId_ || o->inId_ != inId_)
        return false;
    afterOut_ = o->afterOut_; // the fresh overlap; keep the original before_
    afterIn_ = o->afterIn_;
    return true;
}

void CreateCrossfadeCommand::redo()
{
    if (!valid_)
        return;
    m_->setClipFade(outId_, false, afterOut_);
    m_->setClipFade(inId_, true, afterIn_);
}

void CreateCrossfadeCommand::undo()
{
    if (!valid_)
        return;
    m_->setClipFade(outId_, false, beforeOut_);
    m_->setClipFade(inId_, true, beforeIn_);
}

SetClipGainCommand::SetClipGainCommand(ProjectModel* m, QString clipId, double gain)
    : m_(m), clipId_(std::move(clipId)), after_(gain)
{
    before_ = m_->clipCopy(clipId_).gain;
    setText(QObject::tr("Set clip gain"));
}

bool SetClipGainCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const SetClipGainCommand*>(other);
    if (o->clipId_ != clipId_)
        return false;
    after_ = o->after_;
    return true;
}

void SetClipGainCommand::redo()
{
    m_->setClipGain(clipId_, after_);
}

void SetClipGainCommand::undo()
{
    m_->setClipGain(clipId_, before_);
}

SetFadeCommand::SetFadeCommand(ProjectModel* m, QString clipId, bool fadeIn, Fade f)
    : m_(m), clipId_(std::move(clipId)), fadeIn_(fadeIn), after_(std::move(f))
{
    const Clip c = m_->clipCopy(clipId_);
    before_ = fadeIn_ ? c.fadeIn : c.fadeOut;
    setText(QObject::tr("Set fade"));
}

bool SetFadeCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const SetFadeCommand*>(other);
    if (o->clipId_ != clipId_ || o->fadeIn_ != fadeIn_)
        return false;
    after_ = o->after_;
    return true;
}

void SetFadeCommand::redo()
{
    m_->setClipFade(clipId_, fadeIn_, after_);
}

void SetFadeCommand::undo()
{
    m_->setClipFade(clipId_, fadeIn_, before_);
}

SplitClipsCommand::SplitClipsCommand(ProjectModel* m, QString clipId, int64_t s, QUndoCommand* parent)
    : QUndoCommand(parent), m_(m)
{
    const Track* t = nullptr;
    const Clip* c = m_->project().clipById(clipId, &t);
    if (!c || !t)
        return;
    if (s <= c->timelineStart || s >= c->end())
        return;
    original_ = *c;
    trackId_ = t->id;
    index_ = m_->clipIndex(clipId);

    left_ = original_;
    left_.length = s - original_.timelineStart;
    left_.fadeIn.length = std::min(left_.fadeIn.length, left_.length);
    left_.fadeOut.length = std::min(left_.fadeOut.length, left_.length);

    right_ = original_;
    right_.id = newId();
    right_.timelineStart = s;
    right_.sourceOffset = original_.sourceOffset + (s - original_.timelineStart);
    right_.length = original_.length - (s - original_.timelineStart);
    right_.fadeIn.length = std::min(right_.fadeIn.length, right_.length);
    right_.fadeOut.length = std::min(right_.fadeOut.length, right_.length);

    valid_ = true;
    setText(QObject::tr("Split clip"));
}

void SplitClipsCommand::redo()
{
    if (!valid_)
        return;
    m_->replaceClip(original_.id, left_);
    m_->insertClip(trackId_, index_ + 1, right_);
}

void SplitClipsCommand::undo()
{
    if (!valid_)
        return;
    m_->removeClip(right_.id);
    m_->replaceClip(original_.id, original_);
}

// ---- track params / AB --------------------------------------------------------

SetTrackParamCommand::SetTrackParamCommand(ProjectModel* m, QString trackId, TrackField f, QVariant after)
    : m_(m), trackId_(std::move(trackId)), field_(f), after_(std::move(after))
{
    before_ = read();
    setText(QObject::tr("Set track parameter"));
}

QVariant SetTrackParamCommand::read() const
{
    const Track* t = m_->project().trackById(trackId_);
    if (!t)
        return {};
    switch (field_) {
    case TrackField::Name: return t->name;
    case TrackField::Color: return t->color;
    case TrackField::Gain: return t->gain;
    case TrackField::Pan: return t->pan;
    case TrackField::Mute: return t->mute;
    case TrackField::Solo: return t->solo;
    case TrackField::AbRouting: return t->abRouting;
    case TrackField::Order: return t->order;
    }
    return {};
}

bool SetTrackParamCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != id())
        return false;
    const auto* o = static_cast<const SetTrackParamCommand*>(other);
    if (o->trackId_ != trackId_ || o->field_ != field_)
        return false;
    after_ = o->after_;
    return true;
}

void SetTrackParamCommand::redo()
{
    m_->setTrackField(trackId_, field_, after_);
}

void SetTrackParamCommand::undo()
{
    m_->setTrackField(trackId_, field_, before_);
}

// ---- FX chain --------------------------------------------------------------

AddFxCommand::AddFxCommand(ProjectModel* m, QString trackId, FxInstance fx, int index)
    : m_(m), trackId_(std::move(trackId)), fx_(std::move(fx)), index_(index)
{
    if (fx_.id.isEmpty())
        fx_.id = newId();
    setText(QObject::tr("Add FX"));
}

void AddFxCommand::redo()
{
    m_->addFx(trackId_, index_, fx_);
}

void AddFxCommand::undo()
{
    m_->removeFx(trackId_, fx_.id);
}

RemoveFxCommand::RemoveFxCommand(ProjectModel* m, QString trackId, QString fxId)
    : m_(m), trackId_(std::move(trackId))
{
    bool ok = false;
    fx_ = m_->fxCopy(trackId_, fxId, &ok);
    if (ok) {
        index_ = m_->fxIndex(trackId_, fxId);
        valid_ = true;
    }
    setText(QObject::tr("Remove FX"));
}

void RemoveFxCommand::redo()
{
    if (valid_)
        m_->removeFx(trackId_, fx_.id);
}

void RemoveFxCommand::undo()
{
    if (valid_)
        m_->addFx(trackId_, index_, fx_);
}

SetFxParamCommand::SetFxParamCommand(ProjectModel* m, QString trackId, QString fxId,
                                     QString key, QJsonValue after)
    : m_(m), trackId_(std::move(trackId)), fxId_(std::move(fxId)), key_(std::move(key)),
      after_(std::move(after))
{
    bool ok = false;
    const FxInstance fx = m_->fxCopy(trackId_, fxId_, &ok);
    if (ok)
        before_ = fx.params.value(key_); // absent key → Undefined
    setText(QObject::tr("Set FX parameter"));
}

bool SetFxParamCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const SetFxParamCommand*>(other);
    if (o->trackId_ != trackId_ || o->fxId_ != fxId_ || o->key_ != key_)
        return false;
    after_ = o->after_; // keep original before_
    return true;
}

void SetFxParamCommand::redo()
{
    m_->setFxParam(trackId_, fxId_, key_, after_);
}

void SetFxParamCommand::undo()
{
    m_->setFxParam(trackId_, fxId_, key_, before_);
}

// ---- automation ------------------------------------------------------------

AddAutomationPointCommand::AddAutomationPointCommand(ProjectModel* m, QString trackId,
                                                     QString laneId, QString target,
                                                     double defaultValue, AutomationPoint point)
    : m_(m), trackId_(std::move(trackId)), laneId_(std::move(laneId)), target_(std::move(target)),
      defaultValue_(defaultValue), point_(std::move(point))
{
    createdLane_ = !m_->hasAutomationLane(trackId_, laneId_);
    replacedValid_ = !createdLane_
        && m_->automationPoint(trackId_, laneId_, point_.t, &replaced_);
    setText(QObject::tr("Add automation point"));
}

void AddAutomationPointCommand::redo()
{
    m_->addAutomationPoint(trackId_, laneId_, target_, defaultValue_, point_);
}

void AddAutomationPointCommand::undo()
{
    m_->removeAutomationPoint(trackId_, laneId_, point_.t);
    if (replacedValid_)
        m_->insertAutomationPoint(trackId_, laneId_, replaced_);
    if (createdLane_)
        m_->removeAutomationLane(trackId_, laneId_);
}

MoveAutomationPointCommand::MoveAutomationPointCommand(ProjectModel* m, QString trackId,
                                                       QString laneId, int64_t fromT,
                                                       AutomationPoint after)
    : m_(m), trackId_(std::move(trackId)), laneId_(std::move(laneId)), fromT_(fromT),
      after_(std::move(after))
{
    if (!m_->automationPoint(trackId_, laneId_, fromT_, &before_))
        return; // nothing to move
    if (after_.t < 0)
        after_.t = 0;
    if (after_.t != fromT_) {
        AutomationPoint displaced;
        if (m_->automationPoint(trackId_, laneId_, after_.t, &displaced))
            displaced_.append(displaced);
    }
    valid_ = true;
    setText(QObject::tr("Move automation point"));
}

bool MoveAutomationPointCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const MoveAutomationPointCommand*>(other);
    // Only absorb chained drags of the same point: the next step starts where
    // this one ended. Displaced points accumulate — undo restores them all.
    if (!o->valid_ || o->trackId_ != trackId_ || o->laneId_ != laneId_ || o->fromT_ != after_.t)
        return false;
    after_ = o->after_;
    displaced_ += o->displaced_;
    return true;
}

void MoveAutomationPointCommand::redo()
{
    if (!valid_)
        return;
    // Net effect of the whole drag: the original point and every point the
    // drag landed on are gone; the moved point sits at after_.t. Removing the
    // displaced points here keeps merged redo() == the incremental chain.
    m_->removeAutomationPoint(trackId_, laneId_, fromT_);
    for (const AutomationPoint& p : displaced_)
        m_->removeAutomationPoint(trackId_, laneId_, p.t);
    m_->insertAutomationPoint(trackId_, laneId_, after_);
}

void MoveAutomationPointCommand::undo()
{
    if (!valid_)
        return;
    m_->removeAutomationPoint(trackId_, laneId_, after_.t);
    m_->insertAutomationPoint(trackId_, laneId_, before_);
    for (const AutomationPoint& p : displaced_)
        m_->insertAutomationPoint(trackId_, laneId_, p);
}

RemoveAutomationPointsCommand::RemoveAutomationPointsCommand(ProjectModel* m, QString trackId,
                                                             QString laneId, QList<int64_t> times)
    : m_(m), trackId_(std::move(trackId)), laneId_(std::move(laneId))
{
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    for (int64_t at : times) {
        AutomationPoint p;
        if (m_->automationPoint(trackId_, laneId_, at, &p))
            removed_.append(p);
    }
    setText(QObject::tr("Remove automation points"));
}

void RemoveAutomationPointsCommand::redo()
{
    for (const AutomationPoint& p : removed_)
        m_->removeAutomationPoint(trackId_, laneId_, p.t);
}

void RemoveAutomationPointsCommand::undo()
{
    for (const AutomationPoint& p : removed_)
        m_->insertAutomationPoint(trackId_, laneId_, p);
}

SetAbFaderCommand::SetAbFaderCommand(ProjectModel* m, double value)
    : m_(m), after_(value)
{
    before_ = m_->project().ab.fader;
    setText(QObject::tr("A/B fader"));
}

bool SetAbFaderCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    after_ = static_cast<const SetAbFaderCommand*>(other)->after_;
    return true;
}

void SetAbFaderCommand::redo()
{
    m_->setAbFader(after_);
}

void SetAbFaderCommand::undo()
{
    m_->setAbFader(before_);
}

SetAbModeCommand::SetAbModeCommand(ProjectModel* m, QString mode)
    : m_(m), after_(std::move(mode))
{
    before_ = m_->project().ab.mode;
    setText(QObject::tr("A/B mode"));
}

void SetAbModeCommand::redo()
{
    m_->setAbMode(after_);
}

void SetAbModeCommand::undo()
{
    m_->setAbMode(before_);
}

SetAbRoutingCommand::SetAbRoutingCommand(ProjectModel* m, QString trackId, QString routing)
    : m_(m), trackId_(std::move(trackId)), after_(std::move(routing))
{
    if (const Track* t = m_->project().trackById(trackId_))
        before_ = t->abRouting;
    setText(QObject::tr("A/B routing"));
}

void SetAbRoutingCommand::redo()
{
    m_->setTrackField(trackId_, TrackField::AbRouting, after_);
}

void SetAbRoutingCommand::undo()
{
    m_->setTrackField(trackId_, TrackField::AbRouting, before_);
}

SetBusChainCommand::SetBusChainCommand(ProjectModel* m, bool busB, BusChain after)
    : m_(m), busB_(busB), after_(std::move(after))
{
    before_ = busB_ ? m_->project().ab.busB : m_->project().ab.busA;
    setText(QObject::tr("Set bus chain"));
}

bool SetBusChainCommand::mergeWith(const QUndoCommand* other)
{
    if (other->id() != Id)
        return false;
    const auto* o = static_cast<const SetBusChainCommand*>(other);
    if (o->busB_ != busB_)
        return false;
    after_ = o->after_; // keep original before_
    return true;
}

void SetBusChainCommand::redo()
{
    m_->setBusChain(busB_, after_);
}

void SetBusChainCommand::undo()
{
    m_->setBusChain(busB_, before_);
}

AbBusCommand::AbBusCommand(ProjectModel* m, Kind kind)
    : m_(m)
{
    before_ = m_->project().ab;
    after_ = before_;
    switch (kind) {
    case CopyAtoB:
        after_.busB = before_.busA;
        setText(QObject::tr("Copy A → B"));
        break;
    case Swap:
        std::swap(after_.busA, after_.busB);
        setText(QObject::tr("Swap A/B"));
        break;
    case Reset:
        after_.busA = BusChain{};
        after_.busB = BusChain{};
        after_.fader = 0.5;
        setText(QObject::tr("Reset A/B"));
        break;
    }
}

void AbBusCommand::redo()
{
    m_->setAbState(after_);
}

void AbBusCommand::undo()
{
    m_->setAbState(before_);
}

// ---- import / misc --------------------------------------------------------------

ImportMediaCommand::ImportMediaCommand(ProjectModel* m, MediaItem media, Clip clip, QString trackId)
    : m_(m), media_(std::move(media)), clip_(std::move(clip)), trackId_(std::move(trackId))
{
    if (media_.id.isEmpty())
        media_.id = newId();
    if (clip_.id.isEmpty())
        clip_.id = newId();
    clip_.mediaId = media_.id;
    if (trackId_.isEmpty() || !m_->project().trackById(trackId_)) {
        createdTrack_ = true;
        newTrack_.id = newId();
        newTrack_.name = QObject::tr("Audio 1");
        trackId_ = newTrack_.id;
    }
    setText(QObject::tr("Import %1").arg(clip_.name));
}

void ImportMediaCommand::redo()
{
    m_->addMedia(media_);
    if (createdTrack_)
        m_->insertTrack(int(m_->project().tracks.size()), newTrack_);
    m_->insertClip(trackId_, 1000000, clip_);
}

void ImportMediaCommand::undo()
{
    m_->removeClip(clip_.id);
    if (createdTrack_)
        m_->removeTrack(trackId_);
    m_->removeMedia(media_.id);
}

SetProjectNameCommand::SetProjectNameCommand(ProjectModel* m, QString name)
    : m_(m), after_(std::move(name))
{
    before_ = m_->project().name;
    setText(QObject::tr("Rename project"));
}

void SetProjectNameCommand::redo()
{
    m_->setProjectName(after_);
}

void SetProjectNameCommand::undo()
{
    m_->setProjectName(before_);
}

RelinkMediaCommand::RelinkMediaCommand(ProjectModel* m, QString mediaId, QString newPath,
                                       QString label, QUndoCommand* parent)
    : QUndoCommand(parent), m_(m), id_(std::move(mediaId)), after_(std::move(newPath))
{
    for (const auto& media : m_->project().mediaPool)
        if (media.id == id_) {
            before_ = media.path;
            break;
        }
    setText(label.isEmpty() ? QObject::tr("Relink media") : std::move(label));
}

void RelinkMediaCommand::redo()
{
    m_->setMediaPath(id_, after_);
}

void RelinkMediaCommand::undo()
{
    m_->setMediaPath(id_, before_);
}

RestoreSnapshotCommand::RestoreSnapshotCommand(ProjectModel* m, Project before, Project after,
                                               QString label)
    : m_(m), before_(std::move(before)), after_(std::move(after))
{
    setText(label.isEmpty() ? QObject::tr("Restore snapshot") : label);
}

void RestoreSnapshotCommand::redo()
{
    m_->setProjectState(after_);
}

void RestoreSnapshotCommand::undo()
{
    m_->setProjectState(before_);
}

AddMarkerCommand::AddMarkerCommand(ProjectModel* m, Marker marker)
    : m_(m), marker_(std::move(marker))
{
    if (marker_.id.isEmpty())
        marker_.id = newId();
    setText(QObject::tr("Add marker"));
}

void AddMarkerCommand::redo()
{
    m_->addMarker(marker_);
}

void AddMarkerCommand::undo()
{
    m_->removeMarker(marker_.id);
}

} // namespace ses::core