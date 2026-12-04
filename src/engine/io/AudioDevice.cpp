#include "engine/io/AudioDevice.h"

#include "engine/rt/RtAllocationGuard.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ses::engine {

namespace {

// Master SRC scratch (ROADMAP §3.3): sized once in init(), never resized on
// RT. The demand-driven render keeps the carry bounded to roughly one device
// block of project frames plus the latency margin.
constexpr std::size_t kSrcInCapFrames = 8192;
constexpr std::size_t kSrcOutCapFrames = 2048; // one soxr output block
constexpr std::size_t kSrcMarginFrames = 64;   // soxr latency headroom
constexpr int kSrcMaxIter = 64;                // pathological-input guard

} // namespace

bool AudioDevice::open(int sampleRate, ma_uint32 periodFrames, int deviceRate)
{
    return init(nullptr, 0, sampleRate, periodFrames, deviceRate);
}

bool AudioDevice::openOnBackend(ma_backend backend, int sampleRate,
                                ma_uint32 periodFrames, int deviceRate)
{
    return init(&backend, 1, sampleRate, periodFrames, deviceRate);
}

bool AudioDevice::init(const ma_backend* backends, ma_uint32 backendCount,
                       int sampleRate, ma_uint32 periodFrames, int deviceRate)
{
    close();
    if (sampleRate <= 0)
        return false;
    projectRate_ = sampleRate;

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.sampleRate                = static_cast<ma_uint32>(deviceRate > 0
                                                           ? deviceRate
                                                           : sampleRate);
    cfg.periodSizeInFrames        = periodFrames;                       // 256
    cfg.periodSizeInMilliseconds  = 0;   // MUST be zero when frames are given (§2.10)
    cfg.performanceProfile        = ma_performance_profile_low_latency;
    cfg.playback.format           = ma_format_f32;
    cfg.playback.channels         = 2;
    cfg.playback.pDeviceID        = nullptr; // default device; enumeration in §2.5
    cfg.dataCallback              = &AudioDevice::dataCallback;
    cfg.notificationCallback      = &AudioDevice::notificationCallback;
    cfg.pUserData                 = this;
    cfg.noPreSilencedOutputBuffer = MA_TRUE; // BlockMixer::render already zeroes the buffer
    cfg.noClip                    = MA_TRUE; // the master limiter is ours (P4); miniaudio must not clip
    // stopCallback is DEPRECATED — the notification callback is used instead.

    const ma_result result = (backends != nullptr)
        ? ma_device_init_ex(backends, backendCount, nullptr, &cfg, &device_)
        : ma_device_init(nullptr, &cfg, &device_);
    if (result != MA_SUCCESS)
        return false;
    initialized_ = true;

    // The device may run at a rate other than the project rate (DESIGN §4.1,
    // §3.3): the master output is then resampled with soxr — instance and
    // scratch built here, off-RT; the callback only calls process().
    if (actualSampleRate() != projectRate_) {
        if (!src_.init(projectRate_, actualSampleRate(), 2,
                       Resampler::Quality::Realtime)) {
            close();
            return false;
        }
        srcIn_.assign(kSrcInCapFrames * 2, 0.0f);
        srcOut_.assign(kSrcOutCapFrames * 2, 0.0f);
        srcCarry_ = 0;
        srcOutFrames_ = 0;
        srcRenderPos_ = 0;
        srcPlayRem_ = 0;
    }
    return true;
}

void AudioDevice::close()
{
    if (initialized_) {
        closing_.store(true, std::memory_order_release);
        ma_device_uninit(&device_);
        initialized_ = false;
        closing_.store(false, std::memory_order_release);
    }
    src_.close();
    srcIn_.clear();
    srcIn_.shrink_to_fit();
    srcOut_.clear();
    srcOut_.shrink_to_fit();
    srcCarry_ = 0;
    srcOutFrames_ = 0;
    srcRenderPos_ = 0;
    srcPlayRem_ = 0;
}

bool AudioDevice::start()
{
    return initialized_ && ma_device_start(&device_) == MA_SUCCESS;
}

void AudioDevice::stop()
{
    if (initialized_)
        ma_device_stop(&device_);
}

int AudioDevice::actualSampleRate() const
{
    return static_cast<int>(device_.sampleRate);
}

void AudioDevice::dataCallback(ma_device* dev, void* out, const void* /*in*/, ma_uint32 frames)
{
    // DESIGN §13: arms the test interposer (if loaded) for the whole callback.
    RtAllocationScope allocScope;
    auto* self = static_cast<AudioDevice*>(dev->pUserData);
    self->applyCommands(); // ring drain; seek/playhead/loop happen here, at block boundaries

    const int64_t head = self->playhead_.load(std::memory_order_relaxed);
    float* dst = static_cast<float*>(out);
    const bool playing = self->playing_.load(std::memory_order_relaxed);
    if (playing) {
        // P2: the published plan is the source of truth (renderProject reads
        // the slot). With no plan published the raw mixer views still render,
        // which keeps the P1 headless tests meaningful.
        if (self->src_.active()) {
            // plan.render (project rate) → soxr → device out (§3.3); the
            // playhead/loop wrap happen inside, in project frames.
            self->renderThroughSrc(dst, frames);
        } else {
            self->renderProject(dst, frames, head);
            int64_t next = head + frames;
            if (self->loop_ && self->loopEnd_ > self->loopStart_ && next >= self->loopEnd_)
                next = self->loopStart_; // loop wrap; keep cursor reset simple in P1
            self->playhead_.store(next, std::memory_order_relaxed);
        }
    } else {
        std::fill_n(dst, static_cast<size_t>(frames) * 2, 0.0f);
    }

    // Master peak + RMS (reduced on the RT thread, off the widget path).
    // Per-track levels arrive from PlanMixer (post-chain track sums, folded
    // across every sub-block of this callback, snapshot once here). The
    // master scan runs on the device-rate output the user actually hears.
    float peak = 0.0f;
    double sumsq = 0.0;
    if (playing) {
        for (ma_uint32 i = 0; i < frames * 2; ++i) {
            const float a = std::abs(dst[i]);
            if (a > peak)
                peak = a;
            sumsq += double(dst[i]) * double(dst[i]);
        }
    }
    const float masterRms =
        playing && frames > 0 ? float(std::sqrt(sumsq / (double(frames) * 2.0))) : 0.0f;
    Telemetry t{};
    t.playhead = head;
    t.masterPeak = peak;
    t.masterRms = masterRms;
    t.xruns = self->xruns_;
    t.underruns = self->underruns_;
    if (playing) {
        PlanMixer::TrackMeterSnapshot meters;
        self->planMixer_.takeTrackMeters(meters);
        t.trackCount = meters.trackCount;
        t.trackFrames = meters.frames;
        for (int i = 0; i < meters.trackCount; ++i) {
            t.trackPeak[i] = meters.peak[i];
            t.trackRms[i] = meters.rms[i];
        }
    } else {
        // Parked: report silence and drop any stale folded meters so a
        // stopped meter can never freeze at its last live level.
        self->planMixer_.clearTrackMeters();
    }
    self->telemetry_.push(t); // dropped when full — telemetry loss is acceptable, blocking is not
}

// RT: mixer.render at the project rate → soxr_process → device out (ROADMAP
// §3.3). All scratch was allocated in init(); nothing here allocates, locks,
// or blocks. soxr always writes into the full preallocated output scratch and
// surplus output is carried to the next block: handing it a shrinking 5-frame
// tail at block boundaries made it stall, which surfaced as an underrun.
void AudioDevice::renderThroughSrc(float* dst, std::size_t frames)
{
    const int64_t head = playhead_.load(std::memory_order_relaxed);
    int64_t renderPos = srcRenderPos_; // may lead the audible playhead
    const double ratio = double(projectRate_) / double(actualSampleRate());
    std::size_t written = 0;

    // Deliver output carried from the previous block first.
    if (srcOutFrames_ > 0) {
        const std::size_t n = std::min(frames, srcOutFrames_);
        std::memcpy(dst, srcOut_.data(), n * 2 * sizeof(float));
        written = n;
        srcOutFrames_ -= n;
        if (srcOutFrames_ > 0) {
            std::memmove(srcOut_.data(), srcOut_.data() + n * 2,
                         srcOutFrames_ * 2 * sizeof(float));
        }
    }

    std::size_t bufFrames = srcCarry_; // holds [renderPos + consumed, …)
    std::size_t consumed = 0;
    int guard = 0;
    while (written < frames && guard++ < kSrcMaxIter) {
        if (bufFrames == 0) {
            const std::size_t want = std::min(
                kSrcInCapFrames,
                std::size_t(double(frames - written) * ratio) + kSrcMarginFrames);
            renderProject(srcIn_.data(), want, renderPos + static_cast<int64_t>(consumed));
            bufFrames = want;
        }
        std::size_t idone = 0;
        const std::size_t made = src_.process(srcIn_.data(), bufFrames,
                                              srcOut_.data(), kSrcOutCapFrames, idone);
        consumed += idone;
        bufFrames -= idone;
        if (idone > 0 && bufFrames > 0) {
            std::memmove(srcIn_.data(), srcIn_.data() + idone * 2,
                         bufFrames * 2 * sizeof(float));
        }
        if (made > 0) {
            const std::size_t n = std::min(made, frames - written);
            std::memcpy(dst + written * 2, srcOut_.data(), n * 2 * sizeof(float));
            written += n;
            srcOutFrames_ = made - n;
            if (srcOutFrames_ > 0) {
                std::memmove(srcOut_.data(), srcOut_.data() + n * 2,
                             srcOutFrames_ * 2 * sizeof(float));
            }
        } else if (idone == 0) {
            // No input consumed and no output produced: feed more input. The
            // scratch cap and the iteration guard keep this bounded.
            if (bufFrames >= kSrcInCapFrames)
                break;
            const std::size_t extra = std::min(
                kSrcInCapFrames - bufFrames,
                std::max<std::size_t>(kSrcMarginFrames, frames * 2));
            renderProject(srcIn_.data() + bufFrames * 2, extra,
                          renderPos + static_cast<int64_t>(consumed + bufFrames));
            bufFrames += extra;
        }
    }
    srcCarry_ = bufFrames;
    srcRenderPos_ = renderPos + static_cast<int64_t>(consumed);

    // The audible head advances with output actually delivered, at the exact
    // project/device ratio (integer remainder carried), not with the input the
    // resampler consumed ahead of its output carry.
    const int64_t scaled = static_cast<int64_t>(written) * projectRate_ + srcPlayRem_;
    const int64_t advance = scaled / actualSampleRate();
    srcPlayRem_ = scaled % actualSampleRate();
    int64_t next = head + advance;
    if (loop_ && loopEnd_ > loopStart_ && next >= loopEnd_) {
        next = loopStart_; // loop wrap at the block boundary (P1 simplicity)
        // Carried input/output was rendered past the loop end — drop it.
        src_.reset();
        srcCarry_ = 0;
        srcOutFrames_ = 0;
        srcRenderPos_ = loopStart_;
        srcPlayRem_ = 0;
    }
    playhead_.store(next, std::memory_order_relaxed);

    if (written < frames) {
        // Honest underrun: the chain could not fill the device block.
        std::fill_n(dst + written * 2, (frames - written) * 2, 0.0f);
        ++underruns_;
    }
}

// RT: render one block of the published plan. The plan pointer is loaded once
// per block (acquire) — the GUI may publish a new plan immediately after, and
// that only affects the next block. With no plan published the raw mixer
// views render, so the P1 headless tests keep working unchanged. Streaming
// underruns from the mixer fold into the same telemetry counter as soxr
// shortfalls (DESIGN §9.2): the buffer the callback hands the device is
// never short, silence fills the gap.
void AudioDevice::renderProject(float* dst, std::size_t frames, int64_t head)
{
    const core::RenderPlan* plan = slot_.acquire();
    if (plan) {
        planMixer_.render(*plan, head, frames, dst);
        underruns_ += planMixer_.takeUnderruns();
    } else {
        mixer_.render(head, frames, dst);
    }
}

void AudioDevice::notificationCallback(const ma_device_notification* n)
{
    auto* self = static_cast<AudioDevice*>(n->pDevice->pUserData);
    if (self->closing_.load(std::memory_order_acquire))
        return; // teardown noise, not a loss the GUI should recover from
    DeviceEvent e{};
    switch (n->type) {
    case ma_device_notification_type_started:            e.kind = DeviceEvent::Started; break;
    case ma_device_notification_type_stopped:            e.kind = DeviceEvent::Stopped; break;
    case ma_device_notification_type_rerouted:           e.kind = DeviceEvent::Rerouted; break;
    case ma_device_notification_type_interruption_began: e.kind = DeviceEvent::InterruptionBegan; break;
    case ma_device_notification_type_interruption_ended: e.kind = DeviceEvent::InterruptionEnded; break;
    default: return; // unlocked, etc.
    }
    self->events_.push(e);
}

void AudioDevice::applyCommands()
{
    RtCommand cmd;
    while (commands_.pop(cmd)) {
        switch (cmd.kind) {
        case RtCommand::Play:
            playing_.store(true, std::memory_order_relaxed);
            break;
        case RtCommand::Stop:
            playing_.store(false, std::memory_order_relaxed);
            if (src_.active()) {
                src_.reset(); // mute the stale tail while parked (§3.3)
                srcCarry_ = 0;
                srcOutFrames_ = 0;
                srcRenderPos_ = playhead_.load(std::memory_order_relaxed);
                srcPlayRem_ = 0;
            }
            break;
        case RtCommand::Seek:
            // Streaming-cursor-reset flag arrives with the decode pool (P2);
            // RT is never blocked (DESIGN §4.4).
            playhead_.store(cmd.a, std::memory_order_relaxed);
            if (src_.active()) {
                src_.reset(); // §3.3: mute the old tail, or it stays audible after a seek
                srcCarry_ = 0;
                srcOutFrames_ = 0;
                srcRenderPos_ = cmd.a;
                srcPlayRem_ = 0;
            }
            break;
        case RtCommand::SetLoop:
            loopStart_ = cmd.a;
            loopEnd_ = cmd.b;
            loop_ = cmd.x != 0.0f && loopEnd_ > loopStart_;
            break;
        case RtCommand::SetAbFader:
            // P4: fader motion is a parameter command — the mixer smooths it
            // with the 10 ms click-suppression ramp (DESIGN §4.5).
            planMixer_.setAbFader(cmd.x);
            break;
        case RtCommand::SetAbMode:
            planMixer_.setAbMode(cmd.a != 0 ? PlanMixer::AbMode::Split
                                            : PlanMixer::AbMode::Crossfade);
            break;
        }
    }
}

} // namespace ses::engine
