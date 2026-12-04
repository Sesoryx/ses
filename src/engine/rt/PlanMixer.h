#pragma once
// ses::engine — RT plan mixer (DESIGN.md §4.2, ROADMAP P2).
//
// Reads an immutable core::RenderPlan and renders one block: clips are
// scheduled by timeline position, gain/pan/mute applied, fade-in/out evaluated
// per sample from the same core::fadeInGain/fadeOutGain the bounce renderer
// uses. No allocation, no locks, no Qt, no logging — the callback rules of
// DESIGN §2/§4 apply to everything in this header and its caller.
//
// Same math as the offline bounce (DESIGN §4.7): export == playback by
// construction. Golden-render tests compare the two.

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

    // Renders [playhead, playhead+frames) of `plan` into `output` (interleaved
    // stereo, replaced). `plan` must stay alive and immutable for the whole
    // call — the slot guarantees that across the callback.
    void render(const core::RenderPlan& plan, long long playhead,
                std::size_t frames, float* output) const noexcept;

    // Offline loop over the same mixer (DESIGN §4.7 "export == playback"):
    // renders `frames` samples from playhead 0 in 256-frame blocks and
    // returns the full stereo buffer. Non-RT (allocates) — used by the P4
    // bounce and by golden-render tests.
    std::vector<float> renderOffline(const core::RenderPlan& plan,
                                     std::size_t frames) const;

    // True when no clip in the plan overlaps [playhead, playhead+frames).
    bool silentAt(const core::RenderPlan& plan, long long playhead,
                  std::size_t frames) const noexcept;

private:
    mutable std::vector<float> streamScratch_; // RT-owned after the ctor
    mutable std::atomic<uint32_t> underruns_{0};
};

} // namespace ses::engine
