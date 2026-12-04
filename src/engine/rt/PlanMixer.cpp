// PlanMixer implementation (ROADMAP P2 + P4 slice 1, DESIGN §4.2/§4.5/§4.6).
// RT-safe: the only operations are reads of the immutable plan, float math
// and writes into preallocated scratch. `noexcept` because the callback must
// never throw. The DSP itself is core/render/Fx.h (one shared implementation).

#include "engine/rt/PlanMixer.h"

#include "core/render/Automation.h"
#include "core/render/FadeCurve.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ses::engine {

namespace {

// Per-sample fade multiplier for a clip at source frame `src` (absolute
// within the clip window). Both fades evaluate the shared core curve math, so
// playback and bounce agree exactly (DESIGN §4.6/§4.7).
inline float fadeGainAt(const core::PlanClip& clip, int64_t src,
                        core::FadeCurveType inCurve, core::FadeCurveType outCurve) noexcept
{
    float g = 1.0f;
    if (clip.fadeIn.length > 0 && src < clip.fadeIn.length) {
        const double p = double(src) / double(clip.fadeIn.length);
        g *= float(core::fadeInGain(inCurve, p));
    }
    if (clip.fadeOut.length > 0) {
        // fromEnd counts the frames still to play after this one; p=1 at the
        // LAST played frame so the fade-out reaches silence before the clip
        // ends (click-free, mirrors fadeInGain starting silent at src 0).
        const int64_t fromEnd = clip.length - 1 - src;
        if (fromEnd >= 0 && fromEnd < clip.fadeOut.length) {
            const double p = 1.0 - double(fromEnd) / double(clip.fadeOut.length);
            g *= float(core::fadeOutGain(outCurve, p));
        }
    }
    return g;
}

// ---- chain state identity -------------------------------------------------------------

// FNV-1a over the exact float fields of a chain's coefficients. Two chains
// with equal coefficients share state (no reset — a rebuilt-but-identical
// plan never clicks); any coefficient change resets that chain's history.
// Fields are hashed individually (never raw struct bytes) so padding can
// never make the hash nondeterministic.
inline uint64_t hashU32(uint32_t v, uint64_t h) noexcept
{
    for (int i = 0; i < 4; ++i) {
        h ^= (v >> (8 * i)) & 0xffu;
        h *= 1099511628211ULL;
    }
    return h;
}

inline uint64_t hashFloat(float v, uint64_t h) noexcept
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    return hashU32(bits, h);
}

uint64_t fxHash(const core::FxSpec& s, uint64_t h) noexcept
{
    h = hashU32(uint32_t(s.kind), h);
    switch (s.kind) {
    case core::FxSpec::Kind::None:
        break;
    case core::FxSpec::Kind::Gain:
        h = hashFloat(s.gain, h);
        break;
    case core::FxSpec::Kind::Eq3:
        for (const core::BiquadCoeffs& c : s.eq) {
            h = hashFloat(c.b0, h);
            h = hashFloat(c.b1, h);
            h = hashFloat(c.b2, h);
            h = hashFloat(c.a1, h);
            h = hashFloat(c.a2, h);
        }
        break;
    case core::FxSpec::Kind::Comp:
        h = hashFloat(s.compThreshold, h);
        h = hashFloat(s.compSlope, h);
        h = hashFloat(s.compAtkCoef, h);
        h = hashFloat(s.compRelCoef, h);
        h = hashFloat(s.compMakeup, h);
        break;
    case core::FxSpec::Kind::Limiter:
        h = hashFloat(s.limCeiling, h);
        h = hashFloat(s.limKnee, h);
        h = hashFloat(s.limRelCoef, h);
        break;
    }
    return h;
}

uint64_t chainHash(const core::PlanChain& chain) noexcept
{
    uint64_t h = 14695981039346656037ULL;
    h = hashFloat(chain.gain, h);
    for (const core::FxSpec& s : chain.fx)
        h = fxHash(s, h);
    return h != 0 ? h : 1; // 0 marks "never seen"
}

} // namespace

PlanMixer::PlanMixer()
    : streamScratch_(kStreamScratchFrames * 2, 0.0f)
    , trackScratch_(kMaxBlockFrames * 2, 0.0f)
    , busScratch_(kMaxBlockFrames * 4, 0.0f)
    , modScratch_(std::size_t(core::kFxParams) * kMaxBlockFrames, 0.0f)
    , gainScratch_(kMaxBlockFrames, 0.0f)
{
}

void PlanMixer::setAbFader(float x) noexcept
{
    abTarget_ = std::isfinite(x) ? std::clamp(x, 0.0f, 1.0f) : 0.5f;
}

void PlanMixer::setAbMode(AbMode mode) noexcept
{
    abMode_ = mode;
}

void PlanMixer::snapAb(float x, AbMode mode) noexcept
{
    setAbFader(x);
    abSmoothed_ = abTarget_;
    abMode_ = mode;
}

void PlanMixer::takeTrackMeters(TrackMeterSnapshot& out) noexcept
{
    out.trackCount = 0;
    out.frames = 0;
    for (int t = 0; t < kMaxTracks; ++t) {
        out.peak[t] = 0.0f;
        out.rms[t] = 0.0f;
    }
    // The accumulator carries no track count of its own: the count is the
    // plan's metered track count as of the last metered chunk. It is stashed
    // in the accumulator frame counter's companion by renderChunk via
    // trackCountAcc_ (see below); frames == 0 means nothing was folded since
    // the last take, so there is nothing to report.
    if (trackFramesAcc_ == 0)
        return;
    out.trackCount = trackCountAcc_;
    out.frames = static_cast<uint32_t>(trackFramesAcc_);
    const double denom = double(trackFramesAcc_) * 2.0;
    for (int t = 0; t < trackCountAcc_; ++t) {
        out.peak[t] = trackPeakAcc_[t];
        const double sumsq = trackSumsqAcc_[t];
        out.rms[t] = sumsq > 0.0 ? float(std::sqrt(sumsq / denom)) : 0.0f;
    }
    clearTrackMeters();
}

void PlanMixer::clearTrackMeters() noexcept
{
    for (int t = 0; t < kMaxTracks; ++t) {
        trackPeakAcc_[t] = 0.0f;
        trackSumsqAcc_[t] = 0.0;
    }
    trackFramesAcc_ = 0;
    trackCountAcc_ = 0;
}

void PlanMixer::fillFxMods(const core::PlanChain& chain, std::size_t insert,
                           long long playhead, std::size_t frames,
                           int sampleRate, core::FxMod& mod) noexcept
{
    for (const core::PlanFxLane& lane : chain.fxLanes) {
        if (lane.fx != insert || lane.points.isEmpty())
            continue;
        if (lane.param == core::FxParam::None || lane.param == core::FxParam::Count)
            continue;
        float* values = modScratch_.data() + (int(lane.param) - 1) * kMaxBlockFrames;
        // The limiter knee tracks the same sample's ceiling; both arrays are
        // filled from one lane value so automation cannot cross the law.
        float* knee = lane.param == core::FxParam::LimCeiling
                          ? modScratch_.data()
                                + (int(core::FxParam::LimKnee) - 1) * kMaxBlockFrames
                          : nullptr;
        for (std::size_t i = 0; i < frames; ++i) {
            double v = core::automationValueAt(
                lane.points, 0.0, playhead + static_cast<long long>(i));
            v = core::clampAutomationValue(core::AutomationTargetKind::Fx, lane.param, v);
            values[i] = core::fxParamDspValue(lane.param, v, double(sampleRate));
            if (knee)
                knee[i] = core::fxParamDspValue(core::FxParam::LimKnee, v, double(sampleRate));
        }
        mod.set(lane.param, values);
        if (knee)
            mod.set(core::FxParam::LimKnee, knee);
    }
}

void PlanMixer::runChain(const core::PlanChain& chain, ChainState& state,
                         float* buf, std::size_t frames, long long playhead,
                         int sampleRate) noexcept
{
    const uint64_t h = chainHash(chain);
    if (!state.seen || state.hash != h) {
        for (core::FxState& s : state.fx)
            s.reset(); // bounded: kMaxFxPerChain small POD resets
        state.hash = h;
        state.seen = true;
    }
    if (!chain.gainLane.isEmpty()) {
        // master.gain automation (P4): the lane replaces the static gain per
        // sample, through the shared evaluator (steps land on exact samples).
        float* curve = gainScratch_.data();
        for (std::size_t i = 0; i < frames; ++i) {
            const double v = core::automationValueAt(
                chain.gainLane, 1.0, playhead + static_cast<long long>(i));
            curve[i] = float(core::clampAutomationValue(
                core::AutomationTargetKind::MasterGain, core::FxParam::None, v));
        }
        for (std::size_t i = 0; i < frames; ++i) {
            buf[i * 2] *= curve[i];
            buf[i * 2 + 1] *= curve[i];
        }
    } else {
        const float g = std::isfinite(chain.gain) ? std::max(0.0f, chain.gain) : 1.0f;
        if (g != 1.0f) { // skip the multiply so identity chains stay bit-exact
            for (std::size_t i = 0; i < frames * 2; ++i)
                buf[i] *= g;
        }
    }
    const std::size_t n = std::min(chain.fx.size(), kMaxFxPerChain);
    for (std::size_t i = 0; i < n; ++i) {
        core::FxMod mod;
        fillFxMods(chain, i, playhead, frames, sampleRate, mod);
        core::processFx(chain.fx[i], state.fx[i], buf, frames,
                        mod.empty() ? nullptr : &mod);
    }
}

// The per-clip stage: scheduling + gain/pan/automation/fades — identical for
// the raw-sum path and every bus of the mix graph (DESIGN §4.6).
void PlanMixer::mixClipInto(const core::PlanClip& clip, long long playhead,
                            std::size_t frames, float* dest)
{
    const bool streaming = clip.stream != nullptr;
    if (clip.muted || clip.length <= 0 || (!streaming && !clip.samples))
        return;

    std::size_t outOffset = 0;
    std::size_t sourceOffset = 0;
    using UnsignedTimeline = std::make_unsigned_t<long long>;
    if (playhead < clip.timelineStart) {
        const auto untilStart = static_cast<UnsignedTimeline>(clip.timelineStart)
            - static_cast<UnsignedTimeline>(playhead);
        if (untilStart >= frames)
            return;
        outOffset = static_cast<std::size_t>(untilStart);
    } else {
        const auto elapsed = static_cast<UnsignedTimeline>(playhead)
            - static_cast<UnsignedTimeline>(clip.timelineStart);
        if (elapsed >= UnsignedTimeline(clip.length))
            return;
        sourceOffset = static_cast<std::size_t>(elapsed);
    }

    const std::size_t count = std::min(frames - outOffset, std::size_t(clip.length - sourceOffset));
    if (count == 0)
        return;

    const float gain = std::isfinite(clip.gain) ? clip.gain : 0.0f;
    const float pan = std::isfinite(clip.pan) ? std::clamp(clip.pan, -1.0f, 1.0f) : 0.0f;
    const float trackGain = std::isfinite(clip.trackGain) ? clip.trackGain : 0.0f;
    // Per-sample track stage (DESIGN §4.2/§4.6): clip gain x the
    // track.gain automation (fallback: static track gain) x fades; pan
    // likewise from track.pan automation. Stateless, allocation-free;
    // the math is the golden-tested core::automationValueAt, so RT and
    // the bounce agree exactly. Empty lanes read the statics.
    const auto samplePan = [&](int64_t src, float& leftPan, float& rightPan) {
        const float autoPan = float(core::automationValueAt(
            clip.panAutomation, pan, clip.timelineStart + src));
        const float ap = std::isfinite(autoPan) ? std::clamp(autoPan, -1.0f, 1.0f) : 0.0f;
        leftPan = ap > 0.0f ? 1.0f - ap : 1.0f;
        rightPan = ap < 0.0f ? 1.0f + ap : 1.0f;
    };

    if (clip.gainAutomation.isEmpty() && clip.panAutomation.isEmpty()
        && clip.muteAutomation.isEmpty()
        && clip.fadeIn.length <= 0 && clip.fadeOut.length <= 0) {
        float leftPan = 1.0f, rightPan = 1.0f;
        samplePan(0, leftPan, rightPan);
        const float stageGain = gain * trackGain;
        if (streaming) {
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
                    underran = true;
                const float* src = streamScratch_.data();
                float* dst = dest + (outOffset + done) * 2;
                for (std::size_t i = 0; i < chunk; ++i) {
                    const float left = src[i * 2];
                    const float right = src[i * 2 + 1];
                    dst[i * 2] += (std::isfinite(left) ? left : 0.0f) * stageGain * leftPan;
                    dst[i * 2 + 1] += (std::isfinite(right) ? right : 0.0f) * stageGain * rightPan;
                }
                done += chunk;
            }
            if (underran)
                underruns_.fetch_add(1, std::memory_order_relaxed);
        } else {
            const float* src = clip.samples + (clip.sourceOffset + sourceOffset) * 2;
            float* dst = dest + outOffset * 2;
            for (std::size_t i = 0; i < count; ++i) {
                const float left = src[i * 2];
                const float right = src[i * 2 + 1];
                dst[i * 2] += (std::isfinite(left) ? left : 0.0f) * stageGain * leftPan;
                dst[i * 2 + 1] += (std::isfinite(right) ? right : 0.0f) * stageGain * rightPan;
            }
        }
        return;
    }
    const core::FadeCurveType fadeInCurve = core::fadeCurveFromString(clip.fadeIn.curve);
    const core::FadeCurveType fadeOutCurve = core::fadeCurveFromString(clip.fadeOut.curve);
    const bool muteLane = !clip.muteAutomation.isEmpty();
    const auto sampleGain = [&](int64_t src) -> float {
        // track.mute gate (P4): a step lands on its exact sample (DESIGN §5.5).
        if (muteLane && core::automationMutedAt(clip.muteAutomation, clip.timelineStart + src))
            return 0.0f;
        const float autoGain = float(core::automationValueAt(
            clip.gainAutomation, trackGain, clip.timelineStart + src));
        return gain * (std::isfinite(autoGain) ? autoGain : 0.0f)
            * fadeGainAt(clip, src, fadeInCurve, fadeOutCurve);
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
                dest[(outOffset + done + i) * 2]
                    += (std::isfinite(left) ? left : 0.0f) * g * leftPan;
                dest[(outOffset + done + i) * 2 + 1]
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
            dest[(outOffset + i) * 2] += (std::isfinite(left) ? left : 0.0f) * g * leftPan;
            dest[(outOffset + i) * 2 + 1] += (std::isfinite(right) ? right : 0.0f) * g * rightPan;
        }
    }
}

void PlanMixer::renderChunk(const core::RenderPlan& plan, long long playhead,
                            std::size_t frames, float* output) noexcept
{
    if (!plan.mix.structured) {
        // Raw clip sum (P2 behavior): no mix graph on the plan, so the
        // per-clip stage renders straight to the output. Unit-test path.
        std::fill_n(output, frames * 2, 0.0f);
        std::size_t used = 0;
        for (const core::PlanClip& clip : plan.clips) {
            if (used >= kMaxClips)
                break; // bounded per-block work (the RT budget rule)
            if (clip.muted || clip.length <= 0 || (!clip.stream && !clip.samples))
                continue;
            mixClipInto(clip, playhead, frames, output);
            ++used;
        }
        return;
    }

    // ---- P4 mix graph: track buses → A/B buses → crossfade/split → master ----
    float* busA = busScratch_.data();
    float* busB = busScratch_.data() + kMaxBlockFrames * 2;
    std::fill_n(busA, frames * 2, 0.0f);
    std::fill_n(busB, frames * 2, 0.0f);

    std::size_t used = 0;
    const int nTracks = std::min<int>(int(plan.mix.tracks.size()), kMaxTracks);
    for (int t = 0; t < nTracks; ++t) {
        const core::PlanTrackBus& bus = plan.mix.tracks[std::size_t(t)];
        float* sum = trackScratch_.data();
        std::fill_n(sum, frames * 2, 0.0f);
        for (const core::PlanClip& clip : plan.clips) {
            if (clip.trackBus != t)
                continue;
            if (used >= kMaxClips)
                break;
            if (clip.muted || clip.length <= 0 || (!clip.stream && !clip.samples))
                continue;
            mixClipInto(clip, playhead, frames, sum);
            ++used;
        }
        runChain(bus, trackState_[t], sum, frames, playhead, plan.sampleRate);
        // Per-track metering (P4): reduce peak + sum-of-squares over the
        // post-chain track sum, before A/B routing. Fixed-capacity
        // accumulators only — no allocation, no branches on the sample data
        // beyond the finite guard the clip stage already applies. Non-finite
        // samples cannot arrive here (the clip stage sanitises), but the
        // guard keeps a rogue chain from poisoning the meter.
        {
            float peak = trackPeakAcc_[t];
            double sumsq = trackSumsqAcc_[t];
            for (std::size_t i = 0; i < frames * 2; ++i) {
                const float v = sum[i];
                if (std::isfinite(v)) {
                    const float a = std::abs(v);
                    if (a > peak)
                        peak = a;
                    sumsq += double(v) * double(v);
                }
            }
            trackPeakAcc_[t] = peak;
            trackSumsqAcc_[t] = sumsq;
        }
        const bool toA = bus.abRoute != 1;
        const bool toB = bus.abRoute != 0;
        if (toA && toB) {
            for (std::size_t i = 0; i < frames * 2; ++i) {
                busA[i] += sum[i];
                busB[i] += sum[i];
            }
        } else if (toA) {
            for (std::size_t i = 0; i < frames * 2; ++i)
                busA[i] += sum[i];
        } else if (toB) {
            for (std::size_t i = 0; i < frames * 2; ++i)
                busB[i] += sum[i];
        }
    }
    if (nTracks > 0) {
        trackFramesAcc_ += frames; // once per chunk, shared by all tracks
        trackCountAcc_ = uint8_t(nTracks);
    }

    // Loose clips (no/overflowing track bus): both buses, no track chain.
    {
        float* sum = trackScratch_.data();
        bool any = false;
        for (const core::PlanClip& clip : plan.clips) {
            if (clip.trackBus >= 0 && clip.trackBus < nTracks)
                continue;
            if (used >= kMaxClips)
                break;
            if (clip.muted || clip.length <= 0 || (!clip.stream && !clip.samples))
                continue;
            if (!any)
                std::fill_n(sum, frames * 2, 0.0f);
            mixClipInto(clip, playhead, frames, sum);
            any = true;
            ++used;
        }
        if (any) {
            for (std::size_t i = 0; i < frames * 2; ++i) {
                busA[i] += sum[i];
                busB[i] += sum[i];
            }
        }
    }

    runChain(plan.mix.busA, busState_[0], busA, frames, playhead, plan.sampleRate);
    runChain(plan.mix.busB, busState_[1], busB, frames, playhead, plan.sampleRate);

    // A/B combine (DESIGN §4.5). The fader position is smoothed with a 10 ms
    // per-sample linear ramp (click suppression); the mode is an instant
    // parameter change (a rare popover action, not fader motion). With an
    // ab.fader lane on the plan the lane IS the fader position at every
    // sample (P4 automation): steps land exactly and the command smoother is
    // bypassed while the lane drives.
    const float rampStep = 1.0f / std::max(1.0f, 0.010f * float(plan.sampleRate));
    float x = abSmoothed_;
    if (!plan.mix.abFaderLane.isEmpty()) {
        for (std::size_t i = 0; i < frames; ++i) {
            x = float(core::clampAutomationValue(
                core::AutomationTargetKind::AbFader, core::FxParam::None,
                core::automationValueAt(plan.mix.abFaderLane, 0.5,
                                        playhead + static_cast<long long>(i))));
            if (abMode_ == AbMode::Split) {
                float gL = 1.0f, gR = 1.0f;
                core::abSplitGains(x, gL, gR);
                const float monoA = 0.5f * (busA[i * 2] + busA[i * 2 + 1]);
                const float monoB = 0.5f * (busB[i * 2] + busB[i * 2 + 1]);
                output[i * 2] = monoA * gL;
                output[i * 2 + 1] = monoB * gR;
            } else {
                float gA = 1.0f, gB = 0.0f;
                core::abCrossfadeGains(x, gA, gB);
                output[i * 2] = busA[i * 2] * gA + busB[i * 2] * gB;
                output[i * 2 + 1] = busA[i * 2 + 1] * gA + busB[i * 2 + 1] * gB;
            }
        }
        // A later lane-less plan ramps on from here (click-free), and the
        // command smoother keeps its own state meanwhile.
    } else if (x == abTarget_) {
        if (abMode_ == AbMode::Split) {
            float gL = 1.0f, gR = 1.0f;
            core::abSplitGains(x, gL, gR);
            for (std::size_t i = 0; i < frames; ++i) {
                const float monoA = 0.5f * (busA[i * 2] + busA[i * 2 + 1]);
                const float monoB = 0.5f * (busB[i * 2] + busB[i * 2 + 1]);
                output[i * 2] = monoA * gL;
                output[i * 2 + 1] = monoB * gR;
            }
        } else {
            float gA = 1.0f, gB = 0.0f;
            core::abCrossfadeGains(x, gA, gB);
            for (std::size_t i = 0; i < frames; ++i) {
                output[i * 2] = busA[i * 2] * gA + busB[i * 2] * gB;
                output[i * 2 + 1] = busA[i * 2 + 1] * gA + busB[i * 2 + 1] * gB;
            }
        }
    } else if (abMode_ == AbMode::Split) {
        // A → left ear, B → right ear; the fader is a balance (§4.5).
        for (std::size_t i = 0; i < frames; ++i) {
            const float d = abTarget_ - x;
            x += d > rampStep ? rampStep : (d < -rampStep ? -rampStep : d);
            float gL = 1.0f, gR = 1.0f;
            core::abSplitGains(x, gL, gR);
            const float monoA = 0.5f * (busA[i * 2] + busA[i * 2 + 1]);
            const float monoB = 0.5f * (busB[i * 2] + busB[i * 2 + 1]);
            output[i * 2] = monoA * gL;
            output[i * 2 + 1] = monoB * gR;
        }
    } else {
        for (std::size_t i = 0; i < frames; ++i) {
            const float d = abTarget_ - x;
            x += d > rampStep ? rampStep : (d < -rampStep ? -rampStep : d);
            float gA = 1.0f, gB = 0.0f;
            core::abCrossfadeGains(x, gA, gB);
            output[i * 2] = busA[i * 2] * gA + busB[i * 2] * gB;
            output[i * 2 + 1] = busA[i * 2 + 1] * gA + busB[i * 2 + 1] * gB;
        }
    }
    abSmoothed_ = x;

    // Master chain: gain + soft limiter (MasterState).
    runChain(plan.mix.master, masterState_, output, frames, playhead, plan.sampleRate);
}

void PlanMixer::render(const core::RenderPlan& plan, long long playhead,
                       std::size_t frames, float* output) noexcept
{
    if (!output || frames == 0)
        return;
    std::size_t done = 0;
    while (done < frames) {
        const std::size_t chunk = std::min(frames - done, kMaxBlockFrames);
        renderChunk(plan, playhead + static_cast<long long>(done), chunk,
                    output + done * 2);
        done += chunk;
    }
}

std::vector<float> PlanMixer::renderOffline(const core::RenderPlan& plan, std::size_t frames)
{
    // Live meters are a playback concept: the offline loop must not fold
    // into (or report) them, and must not accumulate stale values across
    // repeated bounces.
    clearTrackMeters();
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