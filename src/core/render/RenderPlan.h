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

#include <QString>
#include <QVector>

#include <algorithm>
#include <cstddef>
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
    bool muted = false;
    Fade fadeIn;
    Fade fadeOut;

    int64_t end() const { return timelineStart + length; }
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

    bool empty() const { return clips.isEmpty(); }
};

} // namespace ses::core
