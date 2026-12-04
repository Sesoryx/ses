#pragma once
// ses::core — immutable render plan (DESIGN.md §4.3, ROADMAP P2).
//
// The GUI builds a complete plan from the Project, then publishes it through
// the atomic RenderPlanSlot (engine/rt/RenderPlanSlot.h). The audio callback
// only ever reads a published plan: no half-built graph, no locks. A plan is
// deeply immutable after publish — clip views, fade lengths, automation
// breakpoints and raw `const float*` pointers into MediaCache arenas.
//
// Media arenas are owned by the GUI-side core::MediaCache (short files)
// and long-file StreamingRings by core::StreamingCache (P2 task 4). A plan
// holds raw pointers, so the GUI must not drop a plan that still points
// into an arena/ring the cache could evict: bufferRefs/streamRefs hand
// the slot a shared_ptr per source at publish time (GUI thread only,
// before the atomic swap), and the slot's reclaim() clears them after the
// grace period. That keeps the caches' use_count() > 1 while any live or
// retired plan references the source, exactly the DESIGN §4.3 rule.
//
// Qt6::Core + std only — no engine, no GUI. Golden-render tests consume the
// same structs the RT mixer does.

#include "core/media/AudioBuffer.h"
#include "core/media/StreamingRing.h"
#include "core/model/Project.h"
#include "core/render/Fx.h"

#include <QString>
#include <QVector>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ses::core {

// One clip scheduled onto the RT mixer: a window into an arena (short
// files) or a streaming prefetch ring (long files, P2 task 4) plus the
// per-sample gain math the callback applies.
struct PlanClip {
    const float* samples = nullptr;   // interleaved stereo f32 @ the plan rate
    const StreamingRing* stream = nullptr; // long-file source; when set the
                                           // mixer reads `stream` instead of
                                           // `samples` (missing frames = silence)
    int64_t arenaFrames = 0;          // frames available at `samples`/ring
    int64_t sourceOffset = 0;         // first source frame the clip window starts at
    int64_t timelineStart = 0;        // absolute project sample of the clip start
    int64_t length = 0;               // frames the clip plays
    float gain = 1.0f;                // clip gain
    float pan = 0.0f;                 // static track pan, -1 .. 1
    // Static track gain (DESIGN §4.2 per-track stage) plus the baked
    // track.gain/track.pan automation lanes (absolute timeline samples,
    // sorted by t). Empty arrays read the statics, so plans built before
    // automation existed keep rendering unchanged. Lane semantics live in
    // core/render/Automation.h; an empty lane bakes as "no automation".
    float trackGain = 1.0f;
    QVector<AutomationPoint> gainAutomation;
    QVector<AutomationPoint> panAutomation;
    // track.mute automation (P4): a gate evaluated per sample through the
    // shared evaluator (value >= 0.5 mutes). Empty = the static resolution.
    QVector<AutomationPoint> muteAutomation;
    bool muted = false;
    Fade fadeIn;
    Fade fadeOut;
    // P4 mix graph: index into RenderPlan::mix::tracks (the clip's track
    // bus). -1 (or out of range) means "loose": the clip sums into both
    // buses with no track FX chain. Plans without a mix graph ignore this.
    int trackBus = -1;

    int64_t end() const { return timelineStart + length; }
};

// One automation lane attached to an insert (P4 automation): which insert in
// the chain's fx array, which declared parameter (core::FxParam), and the
// lane's sorted breakpoints in lane units. Filled per sample through the
// shared evaluator (core/render/Automation.h) and converted with the one
// DSP mapping in core/render/Fx.h.
struct PlanFxLane {
    uint8_t fx = 0;                // index into PlanChain::fx
    FxParam param = FxParam::None; // declared parameter (never FxParam::LimKnee)
    QVector<AutomationPoint> points;
};

// One insert chain with immutable coefficients (P4 slice 1). `gain` is
// applied before the inserts. Track-bus chains carry gain 1: the static
// track gain and its automation are already baked per clip. When `gainLane`
// is non-empty it REPLACES `gain` per sample (master.gain automation; the
// same rule as track.gain lanes replacing the static track gain).
struct PlanChain {
    float gain = 1.0f;
    QVector<AutomationPoint> gainLane;
    std::vector<FxSpec> fx;
    std::vector<PlanFxLane> fxLanes;
};

// A track's sum bus: where its summed output routes for A/B auditioning
// (DESIGN §4.5). abRoute: 0 = A, 1 = B, 2 = both (Track::abRouting).
struct PlanTrackBus : PlanChain {
    uint8_t abRoute = 2;
};

// The complete mix graph (P4): per-track buses → bus A/B chains → A/B
// crossfade or split → master gain + soft limiter. Deeply immutable after
// publication; the fader position and mode are RT parameter commands, not
// plan state.
struct PlanMix {
    // Fixed mixer capacity (RT scratch is preallocated to these).
    static constexpr int kMaxTracks = 32;
    static constexpr int kMaxFxPerChain = 8;

    // False for hand-built plans with no mix graph: those render as the raw
    // clip sum (the P2 behavior, kept as the unit-test/legacy path). The
    // RenderPlanBuilder always emits a structured graph.
    bool structured = false;
    // False when any chain failed to build (invalid coefficients). Such a
    // plan must not be published: the last valid plan stays audible
    // (ROADMAP §5.1). The builder also reports this through build(ok).
    bool valid = true;

    QVector<PlanTrackBus> tracks; // PlanClip::trackBus indexes this
    PlanChain busA, busB;         // DESIGN §4.5 bus master chains
    PlanChain master;             // MasterState: gain + soft limiter
    // ab.fader automation (P4): non-empty lanes ARE the fader position at
    // every sample (steps land exactly) and override the RT fader command.
    QVector<AutomationPoint> abFaderLane;
};

// A published, deeply immutable arrangement snapshot.
struct RenderPlan {
    int sampleRate = 48000;
    QVector<PlanClip> clips; // mixer order; sorted by timelineStart for stable indexing

    // Set by the builder after solo resolution: a track sounds only when it is
    // not muted and either no track is soloed or it is soloed (DESIGN §4.2).
    bool anySolo = false;

    bool trackAudible(const Track& t) const
    {
        if (t.mute)
            return false;
        return !anySolo || t.solo;
    }

    // GUI-side arena holders taken at publish time (see the header note). Kept
    // alive until the slot reclaims the plan; never touched by RT.
    std::vector<std::shared_ptr<const AudioBuffer>> bufferRefs;
    // GUI-side streaming-ring holders, same lifetime as bufferRefs.
    std::vector<std::shared_ptr<StreamingRing>> streamRefs;

    // P4 mix graph (see PlanMix above).
    PlanMix mix;

    bool empty() const { return clips.isEmpty(); }
};

} // namespace ses::core
