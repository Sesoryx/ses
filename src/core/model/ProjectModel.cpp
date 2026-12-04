#include "core/model/ProjectModel.h"

#include <algorithm>

namespace ses::core {

namespace {

AutomationLane* findLane(Track* t, const QString& laneId)
{
    for (AutomationLane& lane : t->automation)
        if (lane.id == laneId)
            return &lane;
    return nullptr;
}

const AutomationLane* findLane(const Track* t, const QString& laneId)
{
    for (const AutomationLane& lane : t->automation)
        if (lane.id == laneId)
            return &lane;
    return nullptr;
}

void insertPoint(QVector<AutomationPoint>& points, const AutomationPoint& p)
{
    auto it = std::lower_bound(points.begin(), points.end(), p.t,
                               [](const AutomationPoint& a, int64_t at) { return a.t < at; });
    if (it != points.end() && it->t == p.t)
        *it = p; // one point per t: the caller tracks the displaced one
    else
        points.insert(it, p);
}

} // namespace


ProjectModel::ProjectModel(QObject* parent)
    : QObject(parent)
{
    connect(&stack_, &QUndoStack::cleanChanged, this, [this](bool clean) {
        emit dirtyChanged(!clean);
    });
}

void ProjectModel::push(QUndoCommand* cmd)
{
    ++pushSerial_;
    const QString text = cmd->text();
    pushing_ = true;
    stack_.push(cmd);
    pushing_ = false;
    emit commandPushed(pushSerial_, text);
}

void ProjectModel::insertTrack(int index, const Track& t)
{
    index = std::clamp(index, 0, int(project_.tracks.size()));
    project_.tracks.insert(index, t);
    emit structureChanged();
    emit changed();
}

void ProjectModel::removeTrack(const QString& id)
{
    for (int i = 0; i < project_.tracks.size(); ++i)
        if (project_.tracks[i].id == id) {
            project_.tracks.remove(i);
            emit structureChanged();
            emit changed();
            return;
        }
}

void ProjectModel::moveTrack(const QString& id, int index)
{
    const int from = trackIndex(id);
    if (from < 0)
        return;
    index = std::clamp(index, 0, int(project_.tracks.size()) - 1);
    if (index != from)
        project_.tracks.move(from, index);
    emit structureChanged();
    emit changed();
}

int ProjectModel::trackIndex(const QString& id) const
{
    for (int i = 0; i < project_.tracks.size(); ++i)
        if (project_.tracks[i].id == id)
            return i;
    return -1;
}

void ProjectModel::setTrackField(const QString& id, TrackField f, const QVariant& v)
{
    Track* t = project_.trackById(id);
    if (!t)
        return;
    switch (f) {
    case TrackField::Name: t->name = v.toString(); break;
    case TrackField::Color: t->color = v.toString(); break;
    case TrackField::Gain: t->gain = std::clamp(v.toDouble(), 0.0, 4.0); break;
    case TrackField::Pan: t->pan = std::clamp(v.toDouble(), -1.0, 1.0); break;
    case TrackField::Mute: t->mute = v.toBool(); break;
    case TrackField::Solo: t->solo = v.toBool(); break;
    case TrackField::AbRouting: {
        const QString r = v.toString();
        t->abRouting = (r == "A" || r == "B") ? r : QStringLiteral("both");
        break;
    }
    case TrackField::Order: t->order = v.toInt(); break;
    }
    emit changed();
}

void ProjectModel::insertClip(const QString& trackId, int index, const Clip& c)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return;
    index = std::clamp(index, 0, int(t->clips.size()));
    t->clips.insert(index, c);
    emit structureChanged();
    emit changed();
}

void ProjectModel::removeClip(const QString& clipId)
{
    for (auto& t : project_.tracks)
        for (int i = 0; i < t.clips.size(); ++i)
            if (t.clips[i].id == clipId) {
                t.clips.remove(i);
                emit structureChanged();
                emit changed();
                return;
            }
}

void ProjectModel::replaceClip(const QString& clipId, const Clip& c)
{
    if (Clip* clip = project_.clipById(clipId)) {
        *clip = c;
        emit changed();
    }
}

void ProjectModel::setClipTrim(const QString& clipId, const ClipTrim& t)
{
    Track* track = nullptr;
    Clip* c = project_.clipById(clipId, &track);
    if (!c)
        return;
    ClipTrim v = t;
    v.timelineStart = std::max<int64_t>(0, v.timelineStart);
    v.sourceOffset = std::max<int64_t>(0, v.sourceOffset);
    v.length = std::max<int64_t>(0, v.length);
    if (const MediaItem* m = project_.mediaById(c->mediaId); m && m->frames > 0) {
        v.sourceOffset = std::min(v.sourceOffset, m->frames);
        v.length = std::min(v.length, m->frames - v.sourceOffset);
    }
    c->timelineStart = v.timelineStart;
    c->sourceOffset = v.sourceOffset;
    c->length = v.length;
    // Fades cannot exceed the clip.
    c->fadeIn.length = std::min(c->fadeIn.length, c->length);
    c->fadeOut.length = std::min(c->fadeOut.length, c->length);
    emit changed();
}

void ProjectModel::setClipSourceOffset(const QString& clipId, int64_t sourceOffset)
{
    Clip* c = project_.clipById(clipId);
    if (!c)
        return;
    c->sourceOffset = std::max<int64_t>(0, sourceOffset);
    if (const MediaItem* m = project_.mediaById(c->mediaId); m && m->frames > 0) {
        const int64_t maxOffset = std::max<int64_t>(0, m->frames - c->length);
        c->sourceOffset = std::min(c->sourceOffset, maxOffset);
    }
    emit changed();
}

void ProjectModel::setClipGain(const QString& clipId, double g)
{
    if (Clip* c = project_.clipById(clipId)) {
        c->gain = std::clamp(g, 0.0, 4.0);
        emit changed();
    }
}

void ProjectModel::setClipFade(const QString& clipId, bool fadeIn, const Fade& f)
{
    if (Clip* c = project_.clipById(clipId)) {
        Fade v = f;
        v.length = std::clamp<int64_t>(v.length, 0, c->length);
        if (fadeIn)
            c->fadeIn = v;
        else
            c->fadeOut = v;
        emit changed();
    }
}

void ProjectModel::setClipMuted(const QString& clipId, bool muted)
{
    if (Clip* c = project_.clipById(clipId)) {
        c->muted = muted;
        emit changed();
    }
}

void ProjectModel::addMedia(const MediaItem& m)
{
    project_.mediaPool.append(m);
    emit changed();
}

void ProjectModel::removeMedia(const QString& id)
{
    for (int i = 0; i < project_.mediaPool.size(); ++i)
        if (project_.mediaPool[i].id == id) {
            project_.mediaPool.remove(i);
            emit changed();
            return;
        }
}

void ProjectModel::setMediaPath(const QString& id, const QString& path)
{
    for (auto& media : project_.mediaPool) {
        if (media.id != id || media.path == path)
            continue;
        media.path = path;
        emit changed();
        return;
    }
}

void ProjectModel::setAbFader(double v)
{
    project_.ab.fader = std::clamp(v, 0.0, 1.0);
    emit changed();
}

void ProjectModel::setAbMode(const QString& mode)
{
    project_.ab.mode = (mode == "split") ? QStringLiteral("split") : QStringLiteral("crossfade");
    emit changed();
}

void ProjectModel::setAbState(const AbState& s)
{
    project_.ab = s;
    emit changed();
}

void ProjectModel::setBusChain(bool busB, const BusChain& chain)
{
    if (busB)
        project_.ab.busB = chain;
    else
        project_.ab.busA = chain;
    emit changed();
}

void ProjectModel::addFx(const QString& trackId, int index, const FxInstance& fx)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return;
    t->fxChain.insert(std::clamp(index, 0, int(t->fxChain.size())), fx);
    emit changed();
}

void ProjectModel::removeFx(const QString& trackId, const QString& fxId)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return;
    for (int i = 0; i < t->fxChain.size(); ++i)
        if (t->fxChain[i].id == fxId) {
            t->fxChain.remove(i);
            emit changed();
            return;
        }
}

void ProjectModel::setFxParam(const QString& trackId, const QString& fxId,
                              const QString& key, const QJsonValue& value)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return;
    for (FxInstance& fx : t->fxChain)
        if (fx.id == fxId) {
            if (value.isUndefined())
                fx.params.remove(key);
            else
                fx.params.insert(key, value);
            emit changed();
            return;
        }
}

bool ProjectModel::hasAutomationLane(const QString& trackId, const QString& laneId) const
{
    const Track* t = project_.trackById(trackId);
    return t && findLane(t, laneId);
}

bool ProjectModel::insertAutomationPoint(const QString& trackId, const QString& laneId,
                                         const AutomationPoint& p)
{
    Track* t = project_.trackById(trackId);
    AutomationLane* lane = t ? findLane(t, laneId) : nullptr;
    if (!lane)
        return false;
    insertPoint(lane->points, p);
    emit changed();
    return true;
}

bool ProjectModel::addAutomationPoint(const QString& trackId, const QString& laneId,
                                      const QString& target, double defaultValue,
                                      const AutomationPoint& p)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return false;
    AutomationLane* lane = findLane(t, laneId);
    if (!lane) {
        AutomationLane created;
        created.id = laneId;
        created.target = target;
        created.defaultValue = defaultValue;
        t->automation.append(created);
        lane = &t->automation.last();
    }
    insertPoint(lane->points, p);
    emit changed();
    return true;
}

bool ProjectModel::removeAutomationPoint(const QString& trackId, const QString& laneId, int64_t at)
{
    Track* t = project_.trackById(trackId);
    AutomationLane* lane = t ? findLane(t, laneId) : nullptr;
    if (!lane)
        return false;
    auto it = std::lower_bound(lane->points.begin(), lane->points.end(), at,
                               [](const AutomationPoint& a, int64_t t0) { return a.t < t0; });
    if (it == lane->points.end() || it->t != at)
        return false;
    lane->points.erase(it);
    emit changed();
    return true;
}

bool ProjectModel::removeAutomationLane(const QString& trackId, const QString& laneId)
{
    Track* t = project_.trackById(trackId);
    if (!t)
        return false;
    for (int i = 0; i < t->automation.size(); ++i)
        if (t->automation[i].id == laneId) {
            t->automation.remove(i);
            emit changed();
            return true;
        }
    return false;
}

bool ProjectModel::automationPoint(const QString& trackId, const QString& laneId, int64_t at,
                                   AutomationPoint* out) const
{
    const Track* t = project_.trackById(trackId);
    const AutomationLane* lane = t ? findLane(t, laneId) : nullptr;
    if (!lane)
        return false;
    auto it = std::lower_bound(lane->points.begin(), lane->points.end(), at,
                               [](const AutomationPoint& a, int64_t t0) { return a.t < t0; });
    if (it == lane->points.end() || it->t != at)
        return false;
    if (out)
        *out = *it;
    return true;
}

void ProjectModel::setProjectState(const Project& p)
{
    project_ = p;
    emit structureChanged();
    emit changed();
}

void ProjectModel::setProjectName(const QString& name)
{
    project_.name = name;
    emit changed();
}

void ProjectModel::addMarker(const Marker& m)
{
    // Insert at the sorted position (after equal samples): existing markers
    // never move, so undo() restores the exact JSON state.
    auto it = std::upper_bound(project_.markers.begin(), project_.markers.end(), m.sample,
                               [](int64_t at, const Marker& mk) { return at < mk.sample; });
    project_.markers.insert(it, m);
    emit changed();
}

void ProjectModel::removeMarker(const QString& id)
{
    for (int i = 0; i < project_.markers.size(); ++i)
        if (project_.markers[i].id == id) {
            project_.markers.remove(i);
            emit changed();
            return;
        }
}

ClipTrim ProjectModel::clipTrim(const QString& clipId) const
{
    if (const Clip* c = project_.clipById(clipId))
        return { c->sourceOffset, c->length, c->timelineStart };
    return {};
}

Clip ProjectModel::clipCopy(const QString& clipId) const
{
    if (const Clip* c = project_.clipById(clipId))
        return *c;
    return {};
}

QString ProjectModel::trackIdOfClip(const QString& clipId) const
{
    const Track* t = nullptr;
    project_.clipById(clipId, &t);
    return t ? t->id : QString();
}

int ProjectModel::clipIndex(const QString& clipId) const
{
    const Track* t = nullptr;
    const Clip* c = project_.clipById(clipId, &t);
    if (!c || !t)
        return -1;
    return int(c - t->clips.data());
}

FxInstance ProjectModel::fxCopy(const QString& trackId, const QString& fxId, bool* ok) const
{
    if (const Track* t = project_.trackById(trackId))
        for (const FxInstance& fx : t->fxChain)
            if (fx.id == fxId) {
                if (ok)
                    *ok = true;
                return fx;
            }
    if (ok)
        *ok = false;
    return {};
}

int ProjectModel::fxIndex(const QString& trackId, const QString& fxId) const
{
    if (const Track* t = project_.trackById(trackId))
        for (int i = 0; i < t->fxChain.size(); ++i)
            if (t->fxChain[i].id == fxId)
                return i;
    return -1;
}

} // namespace ses::core