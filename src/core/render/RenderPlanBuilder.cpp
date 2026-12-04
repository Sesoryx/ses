// RenderPlanBuilder implementation (ROADMAP P2, DESIGN §4.2/§4.3).
//
// The build is deterministic and cheap: one pass over tracks/clips, solo/mute
// resolution, then a PlanClip per audible clip pointing into the arena. The
// GUI holds the arena shared_ptrs in the plan (bufferRefs) so a live/retired
// plan can never outlive the PCM it points at.

#include "core/render/RenderPlanBuilder.h"

#include "core/render/Automation.h"

#include <QFileInfo>
#include <QSet>

#include <algorithm>

namespace ses::core {

namespace {

// The first lane with `target`, if any. Build-time only: the plan carries
// one gain and one pan lane per clip, whatever stray lanes the project has.
const AutomationLane* laneFor(const Track& track, const QString& target)
{
    for (const AutomationLane& lane : track.automation)
        if (lane.target == target)
            return &lane;
    return nullptr;
}

// Copy a lane's points into plan form: absolute timeline samples, sorted by
// t (JSON loads are not guaranteed sorted). An empty lane bakes as "no
// automation" (empty array), so playback falls back to the static value.
QVector<AutomationPoint> bakeLane(const AutomationLane* lane)
{
    if (!lane || lane->points.isEmpty())
        return {};
    QVector<AutomationPoint> points = lane->points;
    std::sort(points.begin(), points.end(),
              [](const AutomationPoint& a, const AutomationPoint& b) { return a.t < b.t; });
    return points;
}

// P4 slice 1: freeze one insert chain (gain + FX coefficients) into plan
// form. Returns false when the chain is unbuildable (unknown enabled type,
// invalid coefficients, or more inserts than the RT scratch holds) — the
// caller then marks the whole plan invalid rather than applying part of it.
// `indexMap` (optional) records where each model insert landed in out.fx
// (-1 for a disabled insert, which is not in the audio path) so automation
// lanes can address "fx.<id>.<param>" by FxInstance id.
bool buildChain(const QVector<FxInstance>& chain, float gain, int sampleRate,
                PlanChain& out, QVector<int>* indexMap = nullptr)
{
    if (!std::isfinite(gain) || gain < 0.0f)
        return false;
    out.gain = gain;
    out.fx.clear();
    if (indexMap)
        indexMap->fill(-1, chain.size());
    for (int i = 0; i < chain.size(); ++i) {
        const FxInstance& fx = chain[i];
        if (out.fx.size() >= PlanMix::kMaxFxPerChain)
            return false;
        FxSpec spec;
        if (!makeFxSpec(fx, sampleRate, spec))
            return false;
        if (spec.kind != FxSpec::Kind::None) { // disabled inserts are not in the path
            if (indexMap)
                (*indexMap)[i] = int(out.fx.size());
            out.fx.push_back(spec);
        }
    }
    return true;
}

// Track::abRouting → plan route: 0 = A, 1 = B, 2 = both (DESIGN §4.5).
uint8_t routeFor(const Track& track)
{
    if (track.abRouting == QLatin1String("A"))
        return 0;
    if (track.abRouting == QLatin1String("B"))
        return 1;
    return 2;
}

} // namespace

RenderPlan RenderPlanBuilder::build(const Project& project, bool* ok)
{
    RenderPlan plan;
    plan.sampleRate = project.sampleRate > 0 ? project.sampleRate : 48000;
    plan.mix.structured = true; // the builder always emits the P4 mix graph
    bool valid = true;
    plan.clips.reserve(project.clipCount());

    // Solo resolution: one soloed track silences every non-soloed track.
    plan.anySolo = std::any_of(project.tracks.begin(), project.tracks.end(),
                               [](const Track& t) { return t.solo; });

    // Hold the arenas/rings on the GUI side; the plan keeps them until
    // reclaimed. Keyed by path so a source is not held twice.
    std::vector<std::shared_ptr<const AudioBuffer>> refs;
    refs.reserve(std::size_t(project.mediaPool.size()));
    std::vector<std::shared_ptr<StreamingRing>> streamRefs;
    QSet<QString> seenPaths;
    QSet<QString> seenStreams;

    // Model-insert → plan-insert maps (P4 automation): recorded while each
    // chain freezes so "fx.<id>.<param>" lanes can address their insert.
    QVector<QVector<int>> trackMaps(project.tracks.size());
    QVector<int> busAMap, busBMap;

    for (int trackIdx = 0; trackIdx < project.tracks.size(); ++trackIdx) {
        const Track& track = project.tracks[trackIdx];
        const bool audible = plan.trackAudible(track);
        // One track bus per track (P4). Index order is the track order; the
        // mixer's fixed capacity is honest about overflow: tracks beyond
        // PlanMix::kMaxTracks lose their FX/routing (their clips take the
        // loose path into both buses) instead of failing the whole plan.
        const int trackIndex = int(plan.mix.tracks.size());
        PlanTrackBus trackBus;
        trackBus.gain = 1.0f; // track gain/automation are baked per clip
        trackBus.abRoute = routeFor(track);
        if (!buildChain(track.fxChain, 1.0f, plan.sampleRate, trackBus, &trackMaps[trackIdx]))
            valid = false; // unbuildable chain: the plan is rejected wholesale
        plan.mix.tracks.append(trackBus);
        const QVector<AutomationPoint> trackGainLane =
            bakeLane(laneFor(track, QStringLiteral("track.gain")));
        const QVector<AutomationPoint> trackPanLane =
            bakeLane(laneFor(track, QStringLiteral("track.pan")));
        const QVector<AutomationPoint> trackMuteLane =
            bakeLane(laneFor(track, QStringLiteral("track.mute")));
        for (const Clip& clip : track.clips) {
            if (!audible || clip.muted || clip.length <= 0)
                continue;

            const MediaItem* media = project.mediaById(clip.mediaId);
            if (!media)
                continue;
            // Unresolved media is skipped, not silently played from a stale
            // cache entry. Relative test paths get the benefit of the doubt
            // because they are only meaningful against a bundle root.
            const QFileInfo mediaInfo(media->path);
            if (media->path.isEmpty()
                || (mediaInfo.isAbsolute() && !mediaInfo.exists()))
                continue;
            std::shared_ptr<const AudioBuffer> buffer;
            if (cache_)
                buffer = cache_->find(media->path);
            std::shared_ptr<StreamingMedia> streamMedia;
            if (streamingCache_ && (!buffer || buffer->frames <= 0
                                    || buffer->sampleRate != plan.sampleRate))
                streamMedia = streamingCache_->find(media->path);
            // Per-track stage (DESIGN §4.2): bake the static gain/pan and the
            // track.gain/track.pan automation lanes onto every clip.
            const auto fillTrackStage =
                [&trackIndex, &trackGainLane, &trackPanLane, &trackMuteLane](PlanClip& pc, const Track& track) {
                pc.trackGain = float(track.gain);
                pc.gainAutomation = trackGainLane;
                pc.panAutomation = trackPanLane;
                pc.muteAutomation = trackMuteLane;
                // Overflow tracks (beyond the mixer's fixed capacity) take
                // the loose path: both buses, no track FX — never silent.
                pc.trackBus = trackIndex < PlanMix::kMaxTracks ? trackIndex : -1;
            };

            if (buffer && buffer->frames > 0
                && buffer->sampleRate == plan.sampleRate) {
                // Whole-arena path (short files): direct pointer into PCM.
                if (!seenPaths.contains(media->path)) {
                    refs.push_back(buffer);
                    seenPaths.insert(media->path);
                }
                PlanClip pc;
                pc.samples = buffer->pcm.data();
                pc.arenaFrames = buffer->frames;
                pc.sourceOffset = std::clamp<int64_t>(clip.sourceOffset, 0, buffer->frames);
                pc.timelineStart = std::max<int64_t>(0, clip.timelineStart);
                pc.length = std::clamp<int64_t>(clip.length, 0, buffer->frames - pc.sourceOffset);
                if (pc.length <= 0)
                    continue;
                pc.gain = clip.gain;
                pc.pan = track.pan;
                fillTrackStage(pc, track);
                pc.muted = false; // already resolved into `audible`
                pc.fadeIn = clip.fadeIn;
                pc.fadeOut = clip.fadeOut;
                plan.clips.append(std::move(pc));
                continue;
            }

            if (!streamMedia || !streamMedia->ring
                || streamMedia->totalFrames <= 0
                || streamMedia->sampleRate != plan.sampleRate)
                continue; // undecoded or not at the project rate: honest silence

            // Streaming path (long files): the mixer pulls from the ring.
            // Missing prefetch is silence per block (an underrun), never a
            // build failure — playback starts as soon as any data lands.
            const int64_t total = streamMedia->totalFrames;
            if (!seenStreams.contains(media->path)) {
                streamRefs.push_back(streamMedia->ring);
                seenStreams.insert(media->path);
            }
            PlanClip pc;
            pc.samples = nullptr;
            pc.stream = streamMedia->ring.get();
            pc.arenaFrames = total;
            pc.sourceOffset = std::clamp<int64_t>(clip.sourceOffset, 0, total);
            pc.timelineStart = std::max<int64_t>(0, clip.timelineStart);
            pc.length = std::clamp<int64_t>(clip.length, 0, total - pc.sourceOffset);
            if (pc.length <= 0)
                continue;
            pc.gain = clip.gain;
            pc.pan = track.pan;
            fillTrackStage(pc, track);
            pc.muted = false; // already resolved into `audible`
            pc.fadeIn = clip.fadeIn;
            pc.fadeOut = clip.fadeOut;
            plan.clips.append(std::move(pc));
        }
    }

    // Stable mixer order: by timeline start, then media order for determinism.
    std::stable_sort(plan.clips.begin(), plan.clips.end(),
                     [](const PlanClip& a, const PlanClip& b) {
                         if (a.timelineStart != b.timelineStart)
                             return a.timelineStart < b.timelineStart;
                         return a.samples < b.samples;
                     });

    // P4 slice 1: the A/B bus chains and the master chain (DESIGN §4.5).
    if (!buildChain(project.ab.busA.fxChain, float(project.ab.busA.gain), plan.sampleRate, plan.mix.busA, &busAMap))
        valid = false;
    if (!buildChain(project.ab.busB.fxChain, float(project.ab.busB.gain), plan.sampleRate, plan.mix.busB, &busBMap))
        valid = false;
    // Master = gain + the soft limiter from MasterState (P4 master chain).
    if (!buildChain({}, float(project.master.gain), plan.sampleRate, plan.mix.master))
        valid = false;
    FxInstance limiter;
    limiter.type = QStringLiteral("limiter");
    limiter.params = QJsonObject{ { QStringLiteral("ceilingDb"), project.master.limiterCeiling },
                                  { QStringLiteral("releaseMs"), project.master.limiterRelease } };
    FxSpec limiterSpec;
    if (!makeFxSpec(limiter, plan.sampleRate, limiterSpec))
        valid = false;
    else
        plan.mix.master.fx.push_back(limiterSpec);

    plan.mix.valid = valid;
    if (ok)
        *ok = valid;

    // P4 automation: resolve the global ParamPath targets (DESIGN §5.5) —
    // ab.fader, master.gain and fx.<id>.<param>. Lanes live on tracks, so
    // every track is scanned in track order and the FIRST lane per
    // destination wins (deterministic). Unknown targets and targets that
    // resolve to nothing (absent fx id, disabled insert, undeclared param)
    // are preserved in the model but never resolved into the plan.
    const auto resolveFxInsert = [&](const QString& id, const QString& param,
                                     PlanChain*& chainOut, int& insertOut,
                                     FxParam& paramOut) -> bool {
        const auto inChain = [&](const QVector<FxInstance>& items, const QVector<int>& map,
                                 PlanChain& chain) -> bool {
            for (int mi = 0; mi < items.size(); ++mi) {
                if (items[mi].id != id)
                    continue;
                const int insert = map[mi];
                if (insert < 0)
                    return false; // disabled insert: not in the audio path
                if (!resolveFxParam(items[mi].type, param, paramOut))
                    return false; // param is not declared automatable
                chainOut = &chain;
                insertOut = insert;
                return true;
            }
            return false;
        };
        for (int ti = 0; ti < project.tracks.size(); ++ti) {
            if (inChain(project.tracks[ti].fxChain, trackMaps[ti], plan.mix.tracks[ti]))
                return true;
        }
        if (inChain(project.ab.busA.fxChain, busAMap, plan.mix.busA))
            return true;
        return inChain(project.ab.busB.fxChain, busBMap, plan.mix.busB);
    };

    for (const Track& track : project.tracks) {
        for (const AutomationLane& lane : track.automation) {
            const AutomationTarget target = parseAutomationTarget(lane.target);
            if (!target.known())
                continue; // preserved in the JSON, never resolved (DESIGN §11.2)
            const QVector<AutomationPoint> points = bakeLane(&lane);
            if (points.isEmpty())
                continue; // an empty lane is "no automation"
            switch (target.kind) {
            case AutomationTargetKind::AbFader:
                if (plan.mix.abFaderLane.isEmpty())
                    plan.mix.abFaderLane = points;
                break;
            case AutomationTargetKind::MasterGain:
                if (plan.mix.master.gainLane.isEmpty())
                    plan.mix.master.gainLane = points;
                break;
            case AutomationTargetKind::Fx: {
                PlanChain* chain = nullptr;
                int insert = -1;
                FxParam param = FxParam::None;
                if (!resolveFxInsert(target.entityId, target.param, chain, insert, param))
                    break;
                const auto& lanes = chain->fxLanes;
                const bool duplicate = std::any_of(
                    lanes.begin(), lanes.end(), [&](const PlanFxLane& l) {
                        return l.fx == uint8_t(insert) && l.param == param;
                    });
                if (!duplicate)
                    chain->fxLanes.push_back(PlanFxLane{ uint8_t(insert), param, points });
                break;
            }
            default:
                break; // track.* targets are baked per clip above
            }
        }
    }

    plan.bufferRefs = std::move(refs);
    plan.streamRefs = std::move(streamRefs);
    return plan;
}

} // namespace ses::core
