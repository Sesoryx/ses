#pragma once
// ses::engine — RT plan mixer (DESIGN.md §4.2/§4.5, ROADMAP P2 + P4 slice 1).
//
// Reads an immutable core::RenderPlan and renders one block through the
// complete mix graph: per-clip stage (gain/pan/automation/fades) → per-track
// sum + FX chain → A/B routing → bus A/B chains → equal-power crossfade or
// split → master gain + soft limiter. No allocation, no locks, no Qt, no
// logging — the callback rules of DESIGN §2/§4 apply to everything in this
// header and its caller.
//
// Same math as the offline bounce (DESIGN §4.7): export == playback by
// construction. Golden-render tests compare the two. The DSP itself lives
// once in core/render/Fx.h; this class only schedules it.
//
// RT state rule (DESIGN §4.2): the plan carries immutable coefficients and
// routing; filter history, envelopes and the A/B fader smoother live here,
// outside the plan, in fixed-capacity storage sized at construction. Chain
// state resets (bounded, allocation-free) when a chain's coefficient hash
// changes, so a rebuilt-but-unchanged plan never clicks.
//
// P4 automation: lanes on the plan (master.gain, ab.fader, per-insert FX
// params, per-clip track.mute) are evaluated per sample through the shared
// evaluator in core/render/Automation.h — the same code the bounce and the
// UI overlay call. Per-sample FX values land in preallocated scratch here
// (kFxParams x kMaxBlockFrames), never on the heap in the callback.
//
// Plans with no mix graph (mix.structured == false) render as the raw clip
// sum — the P2 behavior, kept as the unit-test path for the per-clip stage.

#include "core/render/RenderPlan.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ses::engine {

class PlanMixer {
public:
    static constexpr std::size_t kMaxClips = 64;
    // Streaming-ring scratch chunk in frames (one master-SRC demand block is
    // 8192 project frames; larger blocks are looped over this scratch).
    static constexpr std::size_t kStreamScratchFrames = 8192;
    // RT scratch is sized to these at construction (ROADMAP P4: "RT state
    // carries envelopes and filter history sized at publication" — fixed
    // capacity, so publication itself can never allocate on the RT thread).
    static constexpr int kMaxTracks = core::PlanMix::kMaxTracks;
    static constexpr std::size_t kMaxFxPerChain = core::PlanMix::kMaxFxPerChain;
    static constexpr std::size_t kMaxBlockFrames = 4096;

    enum class AbMode : uint8_t { Crossfade = 0, Split = 1 };

    PlanMixer();

    // Streaming underruns counted since the last takeUnderruns(). The
    // counter is incremented on the render (RT) thread and may be drained
    // from that same thread (AudioDevice) — atomic only so tests that peek
    // from the GUI thread stay race-free.
    uint32_t takeUnderruns() noexcept
    {
        return underruns_.exchange(0, std::memory_order_relaxed);
    }
    uint32_t underruns() const noexcept
    {
        return underruns_.load(std::memory_order_relaxed);
    }

    // ---- A/B parameter commands (RT-safe, no allocation) --------------------------
    // Fader motion is a parameter command, not a plan rebuild (DESIGN §4.5).
    // setAbFader() targets the 10 ms click-suppression ramp; snapAb() jumps
    // the smoother (project load, export start, tests) so a static position
    // renders exactly.
    void setAbFader(float x) noexcept;
    void setAbMode(AbMode mode) noexcept;
    void snapAb(float x, AbMode mode) noexcept;
    float abFaderTarget() const noexcept { return abTarget_; }
    float abFaderSmoothed() const noexcept { return abSmoothed_; }
    AbMode abMode() const noexcept { return abMode_; }

    // Renders [playhead, playhead+frames) of `plan` into `output` (interleaved
    // stereo, replaced). `plan` must stay alive and immutable for the whole
    // call — the slot guarantees that across the callback.
    void render(const core::RenderPlan& plan, long long playhead,
                std::size_t frames, float* output) noexcept;

    // Offline loop over the same mixer (DESIGN §4.7 "export == playback"):
    // renders `frames` samples from playhead 0 in 256-frame blocks and
    // returns the full stereo buffer. Non-RT (allocates) — used by the P4
    // bounce and by golden-render tests.
    std::vector<float> renderOffline(const core::RenderPlan& plan,
                                     std::size_t frames);

    // ---- per-track metering (P4) -------------------------------------------
    // Reduced peak/RMS per track, measured after each track's FX chain and
    // before A/B routing. render() folds every chunk into fixed-capacity RT
    // accumulators (no allocation, no locks); takeTrackMeters() snapshots and
    // resets them. Called on the RT thread by AudioDevice once per device
    // callback, so several sub-blocks (master SRC) fold into one snapshot.
    // trackCount is 0 for unstructured (raw-sum) plans and for the BlockMixer
    // fallback — honest absence, never fabricated meters. Tracks past the
    // 32-track mixer cap take the loose path and have no meter (see the
    // known boundary in the roadmap). RMS is over both channels:
    // sqrt(mean(sample^2)) across frames*2 samples.
    struct TrackMeterSnapshot {
        uint8_t trackCount = 0;
        float peak[kMaxTracks] = {};
        float rms[kMaxTracks] = {};
        uint32_t frames = 0; // project frames folded into peak/rms
    };
    void takeTrackMeters(TrackMeterSnapshot& out) noexcept;
    // Discards any folded meters without reporting them (seek/stop, tests).
    void clearTrackMeters() noexcept;

    // True when no clip in the plan overlaps [playhead, playhead+frames).
    bool silentAt(const core::RenderPlan& plan, long long playhead,
                 std::size_t frames) const noexcept;

private:
    // One insert chain's RT state: one FxState slot per insert plus the
    // coefficient hash that detects topology changes (bounded reset).
    struct ChainState {
        core::FxState fx[kMaxFxPerChain];
        uint64_t hash = 0;
        bool seen = false;
    };

    void renderChunk(const core::RenderPlan& plan, long long playhead,
                     std::size_t frames, float* output) noexcept;
    // Sums one clip into `dest` (the per-clip stage; shared by every path).
    void mixClipInto(const core::PlanClip& clip, long long playhead,
                     std::size_t frames, float* dest);
    // Runs one insert chain: static or per-sample gain (gainLane), then each
    // insert with its optional per-sample parameter overlay.
    void runChain(const core::PlanChain& chain, ChainState& state,
                  float* buf, std::size_t frames, long long playhead,
                  int sampleRate) noexcept;
    // Fills `mod` (pointers into modScratch_) from the chain's lanes for one
    // insert. No lanes for the insert leaves `mod` empty (the static path).
    void fillFxMods(const core::PlanChain& chain, std::size_t insert,
                    long long playhead, std::size_t frames, int sampleRate,
                    core::FxMod& mod) noexcept;

    std::vector<float> streamScratch_; // RT-owned after the ctor
    std::vector<float> trackScratch_;  // one track sum, kMaxBlockFrames stereo
    std::vector<float> busScratch_;    // bus A + bus B, kMaxBlockFrames stereo each
    std::vector<float> modScratch_;    // kFxParams x kMaxBlockFrames per-sample FX values
    std::vector<float> gainScratch_;   // kMaxBlockFrames per-sample chain gain
    mutable std::atomic<uint32_t> underruns_{0};

    ChainState trackState_[kMaxTracks];
    ChainState busState_[2]; // A, B
    ChainState masterState_;
    // Per-track meter accumulators (RT-owned, fixed capacity): running peak
    // and sum-of-squares folded by renderChunk(), snapshot by
    // takeTrackMeters(). Sized to the mixer cap, never resized on RT.
    float trackPeakAcc_[kMaxTracks] = {};
    double trackSumsqAcc_[kMaxTracks] = {};
    uint64_t trackFramesAcc_ = 0;
    uint8_t trackCountAcc_ = 0; // metered track count of folded chunks
    float abTarget_ = 0.5f;
    float abSmoothed_ = 0.5f;
    AbMode abMode_ = AbMode::Crossfade;
};

} // namespace ses::engine