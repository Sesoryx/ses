// PlanMixer implementation (ROADMAP P2, DESIGN §4.2/§4.6). RT-safe: the only
// operations are reads of the immutable plan, float math and writes into the
// caller's buffer. `noexcept` because the callback must never throw.

#include "engine/rt/PlanMixer.h"

#include "core/render/Automation.h"
#include "core/render/FadeCurve.h"

#include <algorithm>
#include <cmath>

namespace ses::engine {

namespace {

// Per-sample fade multiplier for a clip at source frame `src` (absolute
// within the clip window). Both fades evaluate the shared core curve math, so
// playback and bounce agree exactly (DESIGN §4.6/§4.7).
inline float fadeGainAt(const core::PlanClip& clip, int64_t src) noexcept
{
    float g = 1.0f;
    if (clip.fadeIn.length > 0 && src < clip.fadeIn.length) {
        const double p = double(src) / double(clip.fadeIn.length);
        g *= float(core::fadeInGain(core::fadeCurveFromString(clip.fadeIn.curve), p));
    }
    if (clip.fadeOut.length > 0) {
        // fromEnd counts the frames still to play after this one; p=1 at the
        // LAST played frame so the fade-out reaches silence before the clip
        // ends (click-free, mirrors fadeInGain starting silent at src 0).
        const int64_t fromEnd = clip.length - 1 - src;
        if (fromEnd >= 0 && fromEnd < clip.fadeOut.length) {
            const double p = 1.0 - double(fromEnd) / double(clip.fadeOut.length);
            g *= float(core::fadeOutGain(core::fadeCurveFromString(clip.fadeOut.curve), p));
        }
    }
    return g;
}

} // namespace

PlanMixer::PlanMixer()
    : streamScratch_(kStreamScratchFrames * 2, 0.0f)
{
}

void PlanMixer::render(const core::RenderPlan& plan, long long playhead,
                       std::size_t frames, float* output) const noexcept
{
    if (!output || frames == 0)
        return;
    std::fill_n(output, frames * 2, 0.0f);

    std::size_t used = 0;
    for (const core::PlanClip& clip : plan.clips) {
        if (used >= kMaxClips)
            break; // bounded scratch: the plan builder caps at kMaxClips
        const bool streaming = clip.stream != nullptr;
        if (clip.muted || clip.length <= 0 || (!streaming && !clip.samples))
            continue;

        std::size_t outOffset = 0;
        std::size_t sourceOffset = 0;
        using UnsignedTimeline = std::make_unsigned_t<long long>;
        if (playhead < clip.timelineStart) {
            const auto untilStart = static_cast<UnsignedTimeline>(clip.timelineStart)
                - static_cast<UnsignedTimeline>(playhead);
            if (untilStart >= frames)
                continue;
            outOffset = static_cast<std::size_t>(untilStart);
        } else {
            const auto elapsed = static_cast<UnsignedTimeline>(playhead)
                - static_cast<UnsignedTimeline>(clip.timelineStart);
            if (elapsed >= clip.length)
                continue;
            sourceOffset = static_cast<std::size_t>(elapsed);
        }

        const std::size_t count = std::min(frames - outOffset, std::size_t(clip.length - sourceOffset));
        if (count == 0)
            continue;

        const float gain = std::isfinite(clip.gain) ? clip.gain : 0.0f;
        const float pan = std::isfinite(clip.pan) ? std::clamp(clip.pan, -1.0f, 1.0f) : 0.0f;
        const float trackGain = std::isfinite(clip.trackGain) ? clip.trackGain : 0.0f;
        // Per-sample track stage (DESIGN §4.2/§4.6): clip gain x the
        // track.gain automation (fallback: static track gain) x fades; pan
        // likewise from track.pan automation. Stateless, allocation-free;
        // the math is the golden-tested core::automationValueAt, so RT and
        // the bounce agree exactly. Empty lanes read the statics.
        const auto sampleGain = [&](int64_t src) -> float {
            const float autoGain = float(core::automationValueAt(
                clip.gainAutomation, trackGain, clip.timelineStart + src));
            return gain * (std::isfinite(autoGain) ? autoGain : 0.0f) * fadeGainAt(clip, src);
        };
        const auto samplePan = [&](int64_t src, float& leftPan, float& rightPan) {
            const float autoPan = float(core::automationValueAt(
                clip.panAutomation, pan, clip.timelineStart + src));
            const float ap = std::isfinite(autoPan) ? std::clamp(autoPan, -1.0f, 1.0f) : 0.0f;
            leftPan = ap > 0.0f ? 1.0f - ap : 1.0f;
            rightPan = ap < 0.0f ? 1.0f + ap : 1.0f;
        };

        if (streaming) {
            // Long-file path (P2 task 4): pull the block from the prefetch
            // ring. The requested absolute source is published first so the
            // producer paces itself (it never overwrites unread data).
            const int64_t want = clip.sourceOffset + static_cast<int64_t>(sourceOffset);
            clip.stream->setWant(want);
            std::size_t done = 0;
            bool underran = false;
            while (done < count) {
                const std::size_t chunk = count - done < kStreamScratchFrames
                                              ? count - done
                                              : kStreamScratchFrames;
                const std::size_t got = clip.stream->readFrames(
                    want + static_cast<int64_t>(done), streamScratch_.data(), chunk);
                if (got < chunk)
                    underran = true; // silence for the missing tail (DESIGN §4.3)
                for (std::size_t i = 0; i < chunk; ++i) {
                    const int64_t src = int64_t(sourceOffset + done + i);
                    const float g = sampleGain(src);
                    float leftPan = 0.0f, rightPan = 0.0f;
                    samplePan(src, leftPan, rightPan);
                    const float left = streamScratch_[i * 2];
                    const float right = streamScratch_[i * 2 + 1];
                    output[(outOffset + done + i) * 2]
                        += (std::isfinite(left) ? left : 0.0f) * g * leftPan;
                    output[(outOffset + done + i) * 2 + 1]
                        += (std::isfinite(right) ? right : 0.0f) * g * rightPan;
                }
                done += chunk;
            }
            if (underran)
                underruns_.fetch_add(1, std::memory_order_relaxed);
        } else {
            const float* samples = clip.samples + (clip.sourceOffset + sourceOffset) * 2;
            for (std::size_t i = 0; i < count; ++i) {
                const int64_t src = int64_t(sourceOffset + i);
                const float g = sampleGain(src);
                float leftPan = 0.0f, rightPan = 0.0f;
                samplePan(src, leftPan, rightPan);
                const float left = samples[i * 2];
                const float right = samples[i * 2 + 1];
                output[(outOffset + i) * 2] += (std::isfinite(left) ? left : 0.0f) * g * leftPan;
                output[(outOffset + i) * 2 + 1] += (std::isfinite(right) ? right : 0.0f) * g * rightPan;
            }
        }
        ++used;
    }
}

std::vector<float> PlanMixer::renderOffline(const core::RenderPlan& plan, std::size_t frames) const
{
    constexpr std::size_t kBlock = 256;
    std::vector<float> out(frames * 2, 0.0f);
    for (std::size_t done = 0; done < frames;) {
        const std::size_t chunk = std::min(frames - done, kBlock);
        render(plan, static_cast<long long>(done), chunk, out.data() + done * 2);
        done += chunk;
    }
    return out;
}

bool PlanMixer::silentAt(const core::RenderPlan& plan, long long playhead,
                          std::size_t frames) const noexcept
{
    for (const core::PlanClip& clip : plan.clips) {
        if (clip.muted || clip.length <= 0 || (!clip.stream && !clip.samples))
            continue;
        if (playhead < clip.end() && clip.timelineStart < playhead + static_cast<long long>(frames))
            return false;
    }
    return true;
}

} // namespace ses::engine
