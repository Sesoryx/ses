#include "core/media/MediaProbe.h"
#include "core/render/FadeCurve.h"
#include "core/render/RenderPlan.h"
#include "core/render/RenderPlanBuilder.h"
#include "engine/Engine.h"
#include "engine/dsp/Resampler.h"
#include "engine/io/AudioDevice.h"
#include "engine/io/Decode.h"
#include "engine/io/Export.h"
#include "core/media/MediaCache.h"
#include "core/media/StreamingCache.h"
#include "core/media/StreamingRing.h"
#include "engine/io/StreamingDecode.h"
#include "engine/BlockMixer.h"
#include "engine/SpscRing.h"
#include "engine/rt/PlanMixer.h"
#include "engine/rt/RenderPlanSlot.h"

#include <QFile>
#include <QCryptographicHash>
#include <QSignalSpy>
#include <QThread>
#include <QTemporaryDir>
#include <QtTest>

#include <sndfile.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <thread>
#include <vector>

using namespace ses::engine;
using ses::core::Fade;
using ses::core::PlanClip;
using ses::core::RenderPlan;

namespace {

// Sine fixture in a caller-chosen container (OGG/Vorbis, WAV, …). Returns
// false when this libsndfile build lacks the encoder — tests then skip honestly.
bool writeSineFile(const QString& path, double seconds, int sampleRate, int format)
{
    SF_INFO info{};
    info.samplerate = sampleRate;
    info.channels = 2;
    info.format = format;
    SNDFILE* file = sf_open(path.toUtf8().constData(), SFM_WRITE, &info);
    if (!file)
        return false;
    constexpr int kChunk = 512;
    std::vector<float> buf(std::size_t(kChunk) * 2);
    const int64_t total = int64_t(seconds * sampleRate);
    for (int64_t i = 0; i < total; i += kChunk) {
        const int n = int(std::min<int64_t>(kChunk, total - i));
        for (int j = 0; j < n; ++j) {
            const float v = 0.5f * std::sin(2.0 * M_PI * 440.0 * double(i + j) / sampleRate);
            buf[std::size_t(j) * 2] = v;
            buf[std::size_t(j) * 2 + 1] = v;
        }
        sf_writef_float(file, buf.data(), n);
    }
    sf_close(file);
    return true;
}

bool writeTestOgg(const QString& path, double seconds, int sampleRate)
{
    return writeSineFile(path, seconds, sampleRate, SF_FORMAT_OGG | SF_FORMAT_VORBIS);
}

// File hash for repeated-bounce equality (ROADMAP P4).
QString fileSha256(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(f.readAll());
    return QString::fromLatin1(h.result().toHex());
}

// Reads every frame of a stereo f32 file through libsndfile (export output).
std::vector<float> readFloatFile(const QString& path, int* sampleRate = nullptr,
                                 int* channels = nullptr, int64_t* frames = nullptr)
{
    SF_INFO info{};
    SNDFILE* file = sf_open(path.toUtf8().constData(), SFM_READ, &info);
    if (!file)
        return {};
    if (sampleRate)
        *sampleRate = info.samplerate;
    if (channels)
        *channels = info.channels;
    if (frames)
        *frames = info.frames;
    std::vector<float> out(std::size_t(info.frames) * std::size_t(info.channels));
    sf_readf_float(file, out.data(), info.frames);
    sf_close(file);
    return out;
}

// Minimal project with one clip of `wav` at `timelineStart` (48 kHz).
 ses::core::Project makeExportProject(const QString& wav, int64_t wavFrames,
                                      int64_t timelineStart = 0)
{
    ses::core::Project p;
    p.sampleRate = 48000;
    ses::core::MediaItem m;
    m.id = QStringLiteral("m1");
    m.path = wav;
    m.format = QStringLiteral("wav");
    m.sampleRate = 48000;
    m.channels = 2;
    m.frames = wavFrames;
    p.mediaPool.append(m);
    ses::core::Track t;
    t.id = QStringLiteral("t1");
    t.name = QStringLiteral("VOX");
    ses::core::Clip c;
    c.id = QStringLiteral("c1");
    c.mediaId = QStringLiteral("m1");
    c.name = QFileInfo(wav).completeBaseName();
    c.timelineStart = timelineStart;
    c.sourceOffset = 0;
    c.length = wavFrames;
    t.clips.append(c);
    p.tracks.append(t);
    return p;
}

// seconds of 440 Hz stereo sine (0.5 amplitude) at sampleRate.
std::vector<float> makeTone(int sampleRate, double seconds)
{
    const std::size_t frames = std::size_t(seconds * sampleRate);
    std::vector<float> pcm(frames * 2);
    for (std::size_t i = 0; i < frames; ++i) {
        const float v = float(0.5 * std::sin(2.0 * M_PI * 440.0 * double(i) / sampleRate));
        pcm[i * 2] = v;
        pcm[i * 2 + 1] = v;
    }
    return pcm;
}

// Frequency from sign changes on channel 0 over the whole buffer.
double toneHertz(const std::vector<float>& pcm, int sampleRate)
{
    const std::size_t frames = pcm.size() / 2;
    if (frames < 2)
        return 0.0;
    int crossings = 0;
    for (std::size_t i = 1; i < frames; ++i)
        if ((pcm[(i - 1) * 2] < 0.0f) != (pcm[i * 2] < 0.0f))
            ++crossings;
    return crossings / 2.0 / (double(frames) / double(sampleRate));
}

// Converts a whole buffer through the streaming API (push + flush), mirroring
// the offline import path. Empty result = the resampler got stuck.
std::vector<float> convertAll(Resampler& rs, const std::vector<float>& in)
{
    std::vector<float> out;
    std::vector<float> scratch(in.size() + 1024);
    const std::size_t frames = in.size() / 2;
    std::size_t done = 0;
    while (done < frames) {
        std::size_t consumed = 0;
        const std::size_t made = rs.process(in.data() + done * 2, frames - done,
                                            scratch.data(), scratch.size() / 2,
                                            consumed);
        out.insert(out.end(), scratch.begin(),
                   scratch.begin() + std::ptrdiff_t(made * 2));
        done += consumed;
        if (consumed == 0 && made == 0)
            return {};
    }
    for (int guard = 0; guard < 64; ++guard) {
        std::size_t consumed = 0;
        const std::size_t made = rs.process(nullptr, 0, scratch.data(),
                                            scratch.size() / 2, consumed);
        if (made == 0)
            break;
        out.insert(out.end(), scratch.begin(),
                   scratch.begin() + std::ptrdiff_t(made * 2));
    }
    return out;
}

} // namespace

class TestEngineCore : public QObject {
    Q_OBJECT
private:
    // Drains telemetry until pred() sees a matching sample or the deadline
    // passes. Returns the last telemetry observed (or the initial value).
    static Telemetry waitFor(AudioDevice& dev, Telemetry start,
                             const std::function<bool(const Telemetry&)>& pred)
    {
        Telemetry t = start;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            while (dev.nextTelemetry(t)) {
                if (pred(t))
                    return t;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return t;
    }

    // Device notifications arrive from miniaudio's own thread; under TSan they
    // can land after start()/stop() returns. Poll instead of assuming timing.
    template <typename Source>
    static bool waitForDeviceEvent(Source& source, DeviceEvent::Kind kind)
    {
        DeviceEvent event{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            while (source.nextDeviceEvent(event)) {
                if (event.kind == kind)
                    return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // Same idea for the Engine facade: polls state() until pred() matches or
    // the deadline passes.
    static TransportState waitForState(DeviceEngine& engine, int sleepMs,
                                        const std::function<bool(const TransportState&)>& pred)
    {
        TransportState st;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            st = engine.state();
            if (pred(st))
                return st;
            if (sleepMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
        return st;
    }

private slots:
    void spscBoundsAndOrder()
    {
        SpscRing<int, 2> ring;
        int value = 0;
        QVERIFY(!ring.pop(value));
        QVERIFY(ring.push(11));
        QVERIFY(ring.push(22));
        QVERIFY(!ring.push(33));
        QVERIFY(ring.pop(value));
        QCOMPARE(value, 11);
        QVERIFY(ring.push(33));
        QVERIFY(ring.pop(value));
        QCOMPARE(value, 22);
        QVERIFY(ring.pop(value));
        QCOMPARE(value, 33);
        QVERIFY(!ring.pop(value));
    }

    void blockMixerSchedulesClips()
    {
        const float source[] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f };
        BlockMixer mixer;
        QVERIFY(mixer.setClip(0, { source, 3, 2, 2.0f, 0.0f, false }));
        float output[10]{};
        mixer.render(0, 5, output);
        const float expected[] = { 0, 0, 0, 0, 0.2f, 0.4f, 0.6f, 0.8f, 1.0f, 1.2f };
        for (int i = 0; i < 10; ++i)
            QVERIFY(std::abs(output[i] - expected[i]) < 1e-6f);
    }

    void blockMixerAddsPanAndMute()
    {
        const float source[] = { 0.5f, 0.25f, 0.5f, 0.25f };
        BlockMixer mixer;
        QVERIFY(mixer.setClip(0, { source, 2, 0, 1.0f, -1.0f, false }));
        QVERIFY(mixer.setClip(1, { source, 2, 0, 1.0f, 0.0f, true }));
        float output[4]{};
        mixer.render(0, 2, output);
        QCOMPARE(output[0], 0.5f);
        QCOMPARE(output[1], 0.0f);
        QCOMPARE(output[2], 0.5f);
        QCOMPARE(output[3], 0.0f);
    }

    void blockMixerRejectsInvalidClip()
    {
        BlockMixer mixer;
        QVERIFY(!mixer.setClip(BlockMixer::MaxClips, {}));
        QVERIFY(!mixer.setClip(0, { nullptr, 1, 0, 1.0f, 0.0f, false }));
        const float sample = 0.0f;
        QVERIFY(!mixer.setClip(0, { &sample,
                                    std::numeric_limits<std::size_t>::max() / 2 + 1,
                                    0, 1.0f, 0.0f, false }));
    }

    void audioDeviceNullBackendOpenStartStop()
    {
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        QCOMPARE(dev.actualSampleRate(), 48000);
        QVERIFY(!dev.masterSrcActive()); // matching rates — no SRC chain
        QVERIFY(dev.start());
        QVERIFY(waitForDeviceEvent(dev, DeviceEvent::Started));
        dev.stop();
        QVERIFY(waitForDeviceEvent(dev, DeviceEvent::Stopped));
        QVERIFY(!dev.playing());
        dev.close();
        QVERIFY(!dev.start()); // closed device refuses to start
    }

    void audioDeviceCloseDoesNotReportDeviceLoss()
    {
        // close() is API-initiated teardown. Recovery closes the old device
        // before reopening; a Stopped event here would restart the retry loop.
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        QVERIFY(dev.start());
        QVERIFY(waitForDeviceEvent(dev, DeviceEvent::Started));
        DeviceEvent e{};
        while (dev.nextDeviceEvent(e)) { } // drain anything already queued
        dev.close();
        // Teardown notifications must be suppressed; give an in-flight one time
        // to arrive before asserting the ring stays empty.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        QVERIFY(!dev.nextDeviceEvent(e));
    }

    void audioDeviceTransportCommandsOnNullBackend()
    {
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        QVERIFY(dev.start());

        // Silence while stopped: playhead never leaves zero.
        Telemetry t{};
        t = waitFor(dev, t, [](const Telemetry& x) { return x.playhead == 0; });
        QVERIFY(dev.sendCommand({RtCommand::Stop}));

        // Play → playhead advances past one period.
        QVERIFY(dev.sendCommand({RtCommand::Play}));
        t = waitFor(dev, t, [](const Telemetry& x) { return x.playhead >= 256; });

        // Seek to 1000 → the next block reports exactly that head.
        QVERIFY(dev.sendCommand({RtCommand::Seek, 1000, 0, 0.0f}));
        t = waitFor(dev, t, [](const Telemetry& x) { return x.playhead == 1000; });

        // Loop [1000, 1128) wraps: the head stays inside the loop region.
        QVERIFY(dev.sendCommand({RtCommand::SetLoop, 1000, 1128, 1.0f}));
        t = waitFor(dev, t, [](const Telemetry& x) {
            return x.playhead >= 1000 && x.playhead < 1128 && x.playhead != 1000;
        });
        QVERIFY(t.playhead < 1128);

        QVERIFY(dev.sendCommand({RtCommand::Stop}));
        dev.stop();
        dev.close();
    }

    void audioDeviceMixerRendersThroughCallback()
    {
        // One clip through the off-RT mixer handle; the callback's master peak
        // must reflect the mixed samples while playing.
        static const float source[] = { 0.5f, 0.5f, 0.5f, 0.5f };
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        BlockMixer::ClipView clip;
        clip.samples = source;
        clip.frames = 2;
        clip.timelineStart = 0;
        QVERIFY(dev.mixer().setClip(0, clip));
        QVERIFY(dev.start());
        QVERIFY(dev.sendCommand({RtCommand::Play}));
        Telemetry t{};
        t = waitFor(dev, t, [](const Telemetry& x) { return x.masterPeak > 0.4f; });
        QVERIFY(t.masterPeak <= 1.0f);
        dev.stop();
        dev.close();
    }

    void deviceEngineFacadeIsInertWhenUnavailable()
    {
        // No device open → every call is an honest no-op and state() stays at
        // the transport origin (the UI falls back to preview mode).
        DeviceEngine engine;
        QVERIFY(!engine.available());
        QCOMPARE(engine.actualSampleRate(), 0);
        engine.play();
        engine.stop();
        engine.seek(1000);
        engine.setLoop(true, 0, 100);
        engine.setAbFader(0.25);
        const TransportState st = engine.state();
        QVERIFY(!st.playing);
        QVERIFY(!st.loop);
        QCOMPARE(st.playhead, int64_t(0));
        Telemetry t{};
        QVERIFY(!engine.nextTelemetry(t));
        DeviceEvent e{};
        QVERIFY(!engine.nextDeviceEvent(e));
        engine.close(); // no-op
        QVERIFY(!engine.available());
    }

    void deviceEngineFacadeTransportOnNullBackend()
    {
        DeviceEngine engine;
        QVERIFY(engine.openOnNullBackend(48000, 256));
        QVERIFY(engine.available());
        QCOMPARE(engine.actualSampleRate(), 48000);

        TransportState st = engine.state();
        QVERIFY(!st.playing);
        QCOMPARE(st.playhead, int64_t(0));
        QCOMPARE(st.loopStart, int64_t(0));
        QCOMPARE(st.loopEnd, int64_t(0));

        // play() lazily starts the device pump (an idle app holds no running
        // device) and the Play command lands at the next block boundary.
        engine.play();
        st = waitForState(engine, 1, [](const TransportState& s) {
            return s.playing && s.playhead >= 256;
        });
        QVERIFY(st.playing);
        QVERIFY(st.playhead >= 256);
        QVERIFY(engine.start()); // explicit start is idempotent

        QVERIFY(waitForDeviceEvent(engine, DeviceEvent::Started)); // the pump announced itself

        // Stop parks the playhead — then the Seek is sample-exact and stable.
        engine.stop();
        st = waitForState(engine, 1, [](const TransportState& s) { return !s.playing; });
        QVERIFY(!st.playing);
        engine.seek(1000);
        st = waitForState(engine, 1, [](const TransportState& s) { return s.playhead == 1000; });
        QCOMPARE(st.playhead, int64_t(1000));
        QVERIFY(!st.playing);

        // Loop [1000, 1400) wraps at block boundaries: the head cycles
        // 1000 → 1256 → 1000 … and never leaves the region.
        engine.setLoop(true, 1000, 1400);
        st = engine.state();
        QVERIFY(st.loop);
        QCOMPARE(st.loopStart, int64_t(1000));
        QCOMPARE(st.loopEnd, int64_t(1400));
        engine.play();
        st = waitForState(engine, 1, [](const TransportState& s) {
            return s.playhead >= 1000 && s.playhead < 1400 && s.playhead != 1000;
        });
        QCOMPARE(st.playhead, int64_t(1256)); // inside the loop region, past the start
        st = waitForState(engine, 1, [](const TransportState& s) { return s.playhead == 1000; });
        QCOMPARE(st.playhead, int64_t(1000)); // wrapped back — not 1512

        // Telemetry flows through the facade while the pump runs (the ring
        // keeps the freshest head: 1000 or 1256 inside the loop region).
        Telemetry t{};
        bool gotTelemetry = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            while (engine.nextTelemetry(t))
                gotTelemetry = true;
            if (gotTelemetry)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        QVERIFY(gotTelemetry);
        QVERIFY(t.playhead >= 1000 && t.playhead < 1400);

        // Loop off → the playhead escapes the region again.
        engine.setLoop(false, 1000, 1400);
        QVERIFY(!engine.state().loop);
        st = waitForState(engine, 1, [](const TransportState& s) { return s.playhead >= 1400; });
        QVERIFY(st.playhead >= 1400);

        engine.stop();
        st = waitForState(engine, 1, [](const TransportState& s) { return !s.playing; });
        QVERIFY(!st.playing);
        engine.close();
        QVERIFY(!engine.available());
    }

    void resamplerPassesThroughWhenRatesMatch()
    {
        Resampler rs;
        QVERIFY(rs.init(48000, 48000, 2, Resampler::Quality::Offline));
        QVERIFY(!rs.active());
        const std::vector<float> in = makeTone(48000, 0.01);
        const std::vector<float> out = convertAll(rs, in);
        QCOMPARE(out.size(), in.size());
        for (std::size_t i = 0; i < in.size(); ++i)
            QCOMPARE(out[i], in[i]); // exact — no soxr instance, zero latency
    }

    void resamplerKeepsPitchAcrossRates()
    {
        const int from[] = { 44100, 48000, 48000 };
        const int to[] = { 48000, 44100, 22050 }; // import up, device-style down, TTS rate (§3.1)
        for (int c = 0; c < 3; ++c) {
            Resampler rs;
            QVERIFY(rs.init(from[c], to[c], 2, Resampler::Quality::Offline));
            QVERIFY(rs.active());
            const std::vector<float> in = makeTone(from[c], 0.5);
            const std::vector<float> out = convertAll(rs, in);
            QVERIFY(!out.empty());

            // 0.5 s of audio comes out as 0.5 s at the new rate (± flush tail).
            const double frames = double(out.size() / 2);
            const double expected = 0.5 * to[c];
            QVERIFY2(std::abs(frames - expected) <= 16.0,
                     qPrintable(QStringLiteral("%1→%2: %3 frames, expected %4")
                                    .arg(from[c])
                                    .arg(to[c])
                                    .arg(frames)
                                    .arg(expected)));

            // The tone is still 440 Hz and its amplitude survives.
            const double hz = toneHertz(out, to[c]);
            QVERIFY2(std::abs(hz - 440.0) < 8.0,
                     qPrintable(QStringLiteral("%1→%2: %3 Hz")
                                    .arg(from[c])
                                    .arg(to[c])
                                    .arg(hz)));
            float peak = 0.0f;
            for (float v : out)
                peak = std::max(peak, std::abs(v));
            QVERIFY(peak > 0.4f);
            QVERIFY(peak < 0.6f);
        }
    }

    void resamplerResetDropsStaleTail()
    {
        Resampler rs;
        QVERIFY(rs.init(44100, 48000, 2, Resampler::Quality::Realtime));
        // Loud DC into a tiny output window: frames stay queued inside soxr.
        const std::vector<float> dc(4410 * 2, 0.5f);
        std::vector<float> small(200, 0.0f);
        std::size_t consumed = 0;
        rs.process(dc.data(), 4410, small.data(), 100, consumed);
        rs.reset(); // the §3.3 seek behavior: the old tail must not stay audible

        std::vector<float> tail(8192 * 2, 0.0f);
        std::size_t flushed = 0;
        for (int i = 0; i < 8 && flushed == 0; ++i) {
            std::size_t eaten = 0;
            flushed = rs.process(nullptr, 0, tail.data(), tail.size() / 2, eaten);
        }
        float peak = 0.0f;
        for (std::size_t i = 0; i < flushed * 2; ++i)
            peak = std::max(peak, std::abs(tail[i]));
        QVERIFY2(peak < 0.05f,
                 "reset must drop the queued tail — a stale DC tail would read 0.5");
    }

    void audioDeviceMasterSrcEngagesOnRateMismatch()
    {
        // Timeline at the 48 kHz project rate, device at 44.1 kHz: the master
        // chain is mixer.render → soxr → device out (ROADMAP §3.3), and the
        // playhead advances in project frames (~256 × 48000/44100 ≈ 280 per
        // device block), not in device frames.
        static const std::vector<float> source(48000 * 2 * 2, 0.5f); // 2 s of 0.5
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256, 44100));
        QCOMPARE(dev.actualSampleRate(), 44100);
        QVERIFY(dev.masterSrcActive());
        QVERIFY(dev.mixer().setClip(0, { source.data(), source.size() / 2, 0, 1.0f, 0.0f, false }));
        QVERIFY(dev.start());
        QVERIFY(dev.sendCommand({RtCommand::Play}));

        std::vector<int64_t> heads;
        float peak = 0.0f;
        Telemetry t{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline && t.playhead < 48000) {
            while (dev.nextTelemetry(t)) {
                heads.push_back(t.playhead);
                peak = std::max(peak, t.masterPeak);
                if (t.playhead >= 48000)
                    break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        QVERIFY(t.playhead >= 48000); // one second of project time elapsed
        QVERIFY(peak > 0.4f);         // the resampled chain carries the clip
        QCOMPARE(t.underruns, 0u);    // every device block was filled

        // Median per-block advance across the run (dropped telemetry samples
        // only produce multiples of the true delta and cannot skew the median).
        std::vector<int64_t> deltas;
        for (std::size_t i = 1; i < heads.size(); ++i)
            if (heads[i] > heads[i - 1])
                deltas.push_back(heads[i] - heads[i - 1]);
        QVERIFY(deltas.size() >= 8);
        std::nth_element(deltas.begin(), deltas.begin() + std::ptrdiff_t(deltas.size() / 2),
                         deltas.end());
        const int64_t median = deltas[deltas.size() / 2];
        QVERIFY2(median >= 276 && median <= 284,
                 qPrintable(QStringLiteral("median block advance %1 project frames — "
                                           "expected ≈280 (device frames would read 256)")
                                .arg(median)));

        dev.stop();
        dev.close();
    }

    void blockMixerHandlesExtremeTimelineAndNonFiniteValues()
    {
        const float source[] = { 1.0f, std::numeric_limits<float>::quiet_NaN(),
                                 std::numeric_limits<float>::infinity(), -1.0f };
        BlockMixer mixer;
        QVERIFY(mixer.setClip(0, { source, 2, std::numeric_limits<long long>::max(),
                                   std::numeric_limits<float>::quiet_NaN(),
                                   std::numeric_limits<float>::infinity(), false }));
        float output[4] = { 9, 9, 9, 9 };
        mixer.render(std::numeric_limits<long long>::min(), 2, output);
        QCOMPARE(output[0], 0.0f);
        QCOMPARE(output[1], 0.0f);
        mixer.render(std::numeric_limits<long long>::max(), 2, output);
        QCOMPARE(output[0], 1.0f); // invalid gain/pan are made safe
        QCOMPARE(output[1], 0.0f); // non-finite source samples are silence
        QCOMPARE(output[2], 0.0f);
        QCOMPARE(output[3], -1.0f);

        float sentinel = 7.0f;
        mixer.render(0, std::numeric_limits<std::size_t>::max() / 2 + 1, &sentinel);
        QCOMPARE(sentinel, 7.0f); // reject output-size overflow without writing
    }

    // TSan gate ordering (do not move below the decode tests): GCC 16 and Clang
    // libtsan share a thread-registry bookkeeping bug — after QThreadPool workers
    // exit (decodePoolFillsMediaCache), the next pthread_create trips
    // "CHECK failed: sanitizer_thread_registry.cpp:186 live_.try_emplace". A 25-line
    // pure-Qt repro (QThreadPool teardown, then pthread_create) reproduces it with
    // no ses code, so it is a toolchain artifact, not a race here. The device tests
    // (this one, deviceStreamsPlanThroughRingAndCountsUnderruns, and the P4
    // publishRejectsInvalidPlanAndKeepsLastValidAudible) plus the P4
    // exportWorkerReportsProgressAndFinishes (QThreadPool) are the only tests that
    // create threads after the pool test would have run — keep them above the
    // decode tests; everything after pool teardown creates no threads.
    void devicePlaysPublishedPlanThroughCallback()
    {
        // End-to-end P2: a real plan published into the device slot, played on
        // the null backend, must produce the clip's samples in the callback.
        resetArena(makeTone(48000, 0.2)); // 0.5 amplitude
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        dev.planSlot().publish(new RenderPlan(singleClipPlan(0)));
        QVERIFY(dev.start());
        QVERIFY(dev.sendCommand({ RtCommand::Play }));

        // The master peak must reach the clip's amplitude (0.5), proving the
        // plan path — not the raw mixer fallback — produced the samples.
        Telemetry t{};
        t = waitFor(dev, t, [](const Telemetry& x) { return x.masterPeak > 0.45f; });
        QVERIFY(t.masterPeak <= 0.55f);

        // The transport advances: a later window is past the first block. The
        // matching telemetry may be the very first (playhead = block start).
        t = waitFor(dev, t, [](const Telemetry& x) { return x.playhead >= 256; });
        QVERIFY(t.playhead >= 256);

        // Muting the plan's clip silences the output: publish a muted plan.
        dev.planSlot().publish(new RenderPlan(singleClipPlan(0, 1.0f, 0.0f, true)));
        Telemetry s{};
        s = waitFor(dev, t, [](const Telemetry& x) {
            return x.playhead > 1000 && x.masterPeak < 0.01f;
        });
        QVERIFY(s.masterPeak < 0.01f);

        dev.sendCommand({ RtCommand::Stop });
        dev.stop();
        dev.close();
    }

    // Same TSan ordering rule as devicePlaysPublishedPlanThroughCallback:
    // keep every device-creating test above the decode pool tests.
    void deviceStreamsPlanThroughRingAndCountsUnderruns()
    {
        // End-to-end P2 task 4: a streaming clip plays through the callback
        // once prefetched; an empty ring is silence + an honest underrun
        // count, never a block.
        using ses::core::StreamingRing;
        auto ring = std::make_shared<StreamingRing>(8192);
        ring->setTotalFrames(8192);
        RenderPlan streaming;
        streaming.sampleRate = 48000;
        PlanClip pc;
        pc.stream = ring.get();
        pc.arenaFrames = 8192;
        pc.length = 8192;
        streaming.clips.append(pc);
        streaming.streamRefs.push_back(ring); // plan holds the ring (builder's job)

        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        dev.planSlot().publish(new RenderPlan(streaming));
        dev.planSlot().reclaim();
        QVERIFY(dev.start());
        QVERIFY(dev.sendCommand({ RtCommand::Play }));

        // Empty ring: silence, but telemetry reports underruns.
        Telemetry t{};
        t = waitFor(dev, t, [](const Telemetry& x) { return x.underruns > 0; });
        QVERIFY(t.masterPeak < 0.01f);

        // Prefetch DC 0.5 ahead of the playhead: the same plan now sounds.
        std::vector<float> dc(8192 * 2, 0.5f);
        ring->setWant(0);
        QCOMPARE(ring->writeFrames(dc.data(), 8192), std::size_t(8192));
        t = waitFor(dev, t, [](const Telemetry& x) { return x.masterPeak > 0.45f; });
        QVERIFY(t.masterPeak <= 0.55f);

        dev.sendCommand({ RtCommand::Stop });
        dev.stop();
        dev.close();
    }

    void publishRejectsInvalidPlanAndKeepsLastValidAudible()
    {
        // A plan with invalid coefficients is rejected at publish time: the
        // last valid plan must REMAIN audible (ROADMAP §5.1) — never a
        // partially applied graph and never a hole.
        DeviceEngine engine;
        if (!engine.openOnNullBackend())
            QSKIP("null audio backend unavailable");

        // DC 0.25 into both buses: the A/B center reads 0.25·√2 ≈ 0.3536.
        const std::vector<float> quiet(48000 * 10 * 2, 0.25f);
        const std::vector<float> hot(48000 * 10 * 2, 1.0f); // would slam the limiter
        engine.publishPlan(new RenderPlan(structuredPlan({ quiet }, { 2 })));
        engine.play();

        Telemetry t{};
        float peak = 0.0f;
        for (int i = 0; i < 400 && peak < 0.1f; ++i) {
            while (engine.nextTelemetry(t))
                peak = std::max(peak, t.masterPeak);
            if (peak < 0.1f)
                QThread::msleep(5);
        }
        QVERIFY2(peak > 0.2f && peak < 0.5f,
                 qPrintable(QStringLiteral("valid plan peak %1").arg(peak)));

        // A rejected plan (here: the builder's flag on invalid FX) is freed,
        // never published — the quiet plan must keep sounding.
        auto* invalid = new RenderPlan(structuredPlan({ hot }, { 2 }));
        invalid->mix.valid = false;
        engine.publishPlan(invalid);

        float maxAfter = 0.0f;
        for (int i = 0; i < 100; ++i) {
            while (engine.nextTelemetry(t))
                maxAfter = std::max(maxAfter, t.masterPeak);
            QThread::msleep(5);
        }
        QVERIFY2(maxAfter < 0.5f, "the rejected plan became audible");
        engine.stop();
    }

    // Same TSan ordering rule as devicePlaysPublishedPlanThroughCallback:
    // keep every device-creating test above the decode pool tests.
    void deviceReportsPerTrackPeakAndRms()
    {
        // End-to-end P4 metering: a structured plan through the null-backend
        // callback must carry per-track peak/RMS plus master RMS in telemetry.
        const std::vector<float> dc(48000 * 2, 0.5f); // DC 0.5, 1 s
        AudioDevice dev;
        QVERIFY(dev.openOnBackend(ma_backend_null, 48000, 256));
        dev.planSlot().publish(new RenderPlan(structuredPlan({ dc }, { 2 })));
        QVERIFY(dev.start());
        QVERIFY(dev.sendCommand({ RtCommand::Play }));

        Telemetry t{};
        t = waitFor(dev, t, [](const Telemetry& x) {
            return x.trackCount == 1 && x.trackPeak[0] > 0.45f;
        });
        QVERIFY(t.trackPeak[0] <= 0.55f);
        QVERIFY(t.trackFrames > 0);
        // DC through an identity chain: RMS == peak (both channels, both
        // senses of the DC value). Master RMS rides the device-rate output.
        QVERIFY(std::abs(t.trackRms[0] - t.trackPeak[0]) < 0.02f);
        QVERIFY(t.masterRms > 0.3f);
        QVERIFY(t.masterRms <= t.masterPeak + 0.02f);

        // Stopping drops the meters to silence (no frozen live level).
        // Only the Stop command: the pump keeps running (as Transport::stop
        // does) so silence telemetry still flows while parked.
        QVERIFY(dev.sendCommand({ RtCommand::Stop }));
        Telemetry s{};
        s = waitFor(dev, t, [](const Telemetry& x) {
            return x.masterPeak < 0.01f && x.masterRms < 0.01f && x.trackCount == 0;
        });
        QVERIFY(s.masterPeak < 0.01f);
        QVERIFY(s.trackCount == 0);
        dev.stop();
        dev.close();
    }

    void decodeWavToProjectRateWithPeakLods()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/tone.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0, 48000, 2));

        DecodedAudio out;
        QVERIFY2(decodeFile(wav, out), qPrintable(out.error));
        QVERIFY(out.error.isEmpty());
        QCOMPARE(out.sampleRate, 48000);
        QCOMPARE(out.channels, 2);
        QCOMPARE(out.frames, int64_t(48000));
        QCOMPARE(out.pcm.size(), std::size_t(96000));
        float peak = 0.0f;
        for (float v : out.pcm) {
            QVERIFY(std::isfinite(v));
            peak = std::max(peak, std::abs(v));
        }
        QVERIFY(peak > 0.1f);

        // Peak LODs are folded in the same read pass (§2.7); a ground-truth
        // fold of the decoded PCM must match bucket for bucket.
        QVERIFY(out.peaks.valid());
        const ses::core::PeakLevel& level = out.peaks.levels.first();
        QCOMPARE(level.samplesPerBucket, ses::core::PeakPyramid::kBaseSpan);
        const int64_t buckets = (out.frames + level.samplesPerBucket - 1) / level.samplesPerBucket;
        QCOMPARE(level.min.size(), int(buckets));
        QVector<float> gmin(int(buckets), 1.0f), gmax(int(buckets), -1.0f);
        for (int64_t i = 0; i < out.frames; ++i) {
            float m = (out.pcm[std::size_t(i) * 2] + out.pcm[std::size_t(i) * 2 + 1]) * 0.5f;
            if (!std::isfinite(m))
                m = 0.0f;
            m = std::clamp(m, -1.0f, 1.0f);
            const int b = int(i / level.samplesPerBucket);
            gmin[b] = std::min(gmin[b], m);
            gmax[b] = std::max(gmax[b], m);
        }
        for (int b = 0; b < gmin.size(); ++b) {
            QCOMPARE(level.min[b], gmin[b]);
            QCOMPARE(level.max[b], gmax[b]);
        }
    }

    void decodeRejectsGarbageHonestly()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString junk = dir.path() + QStringLiteral("/junk.flac");
        QFile f(junk);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("this is not audio at all");
        f.close();

        DecodedAudio out;
        QVERIFY(!decodeFile(junk, out));
        QVERIFY(!out.error.isEmpty());
        QVERIFY(out.pcm.empty());
        QCOMPARE(out.frames, int64_t(0));
    }

    void decodeOggFallsBackToSndfileAndResamples()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString ogg = dir.path() + QStringLiteral("/tone.ogg");
        if (!writeTestOgg(ogg, 0.5, 44100))
            QSKIP("this libsndfile build has no OGG/Vorbis encoder — external .ogg files still decode");

        DecodedAudio out;
        QVERIFY2(decodeFile(ogg, out), qPrintable(out.error));
        QCOMPARE(out.sampleRate, 48000); // 44.1 kHz source → project rate
        QCOMPARE(out.channels, 2);
        // 0.5 s at 44.1 kHz → 24000 frames at 48 kHz (± resampler tail).
        QVERIFY(std::abs(out.frames - 24000) <= 32);
        float peak = 0.0f;
        for (float v : out.pcm) {
            QVERIFY(std::isfinite(v));
            peak = std::max(peak, std::abs(v));
        }
        QVERIFY(peak > 0.1f);
        QVERIFY(out.peaks.valid());
        // 44.1→48 kHz import keeps the pitch (soxr VHQ, §2.8).
        QVERIFY(std::abs(toneHertz(out.pcm, 48000) - 440.0) < 8.0);
    }

    void decodeWavImportResamplesToProjectRate()
    {
        // 44.1 kHz WAV through the ma_decoder route: decoded at the native
        // rate, imported through soxr VHQ (ROADMAP §2.8/§3.2).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/tone44.wav");
        QVERIFY(writeSineFile(wav, 0.5, 44100, SF_FORMAT_WAV | SF_FORMAT_PCM_16));

        DecodedAudio out;
        QVERIFY2(decodeFile(wav, out), qPrintable(out.error));
        QCOMPARE(out.sampleRate, 48000);
        QCOMPARE(out.channels, 2);
        QVERIFY(std::abs(out.frames - 24000) <= 16); // 0.5 s at 48 kHz (± flush tail)
        QVERIFY(std::abs(toneHertz(out.pcm, 48000) - 440.0) < 8.0);
        QVERIFY(out.peaks.valid());
    }

    void probeReportsFileMetadata()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/p.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0, 48000, 2));
        int rate = 0, channels = 0;
        int64_t frames = 0;
        QString error;
        QVERIFY(probeFile(wav, rate, channels, frames, error));
        QCOMPARE(rate, 48000);
        QCOMPARE(channels, 2);
        QCOMPARE(frames, int64_t(48000));

        const QString junk = dir.path() + QStringLiteral("/p.bin");
        QFile f(junk);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("garbage");
        f.close();
        QVERIFY(!probeFile(junk, rate, channels, frames, error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(frames, int64_t(0));
    }

    void decodePoolFillsMediaCache()
    {
        // One shared 2-thread budget for both decode pools (DESIGN §3):
        // a single QThreadPool for the test (also keeps the TSan
        // thread-registry gate happy — see the device-test ordering note).
        QThreadPool threads;
        threads.setMaxThreadCount(2);
        ses::core::MediaCache cache;
        DecodePool pool(&cache, 48000, nullptr, &threads);
        QSignalSpy readySpy(&pool, &DecodePool::ready);
        QSignalSpy failSpy(&pool, &DecodePool::failed);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/pool.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0, 48000, 2));

        pool.request(wav);
        QVERIFY(readySpy.wait(10000));
        QCOMPARE(readySpy.count(), 1);
        QCOMPARE(readySpy.first().at(0).toString(), wav);
        QCOMPARE(cache.size(), 1);

        const auto buffer = cache.find(wav);
        QVERIFY(buffer);
        QCOMPARE(buffer->frames, int64_t(48000));
        QCOMPARE(buffer->sampleRate, 48000);
        QVERIFY(buffer->peaks.valid());

        // A cached path answers immediately — no second decode.
        pool.request(wav);
        QCOMPARE(readySpy.count(), 2);

        // Failures are honest and leave the cache clean.
        const QString junk = dir.path() + QStringLiteral("/pool.flac");
        QFile f(junk);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("not audio");
        f.close();
        pool.request(junk);
        QVERIFY(failSpy.wait(10000));
        QCOMPARE(failSpy.count(), 1);
        QVERIFY(!failSpy.first().at(1).toString().isEmpty());
        QVERIFY(!cache.contains(junk));

        pool.waitForDone();
        QVERIFY(!pool.busy());

        // The streaming prefetch pool feeds a long-file ring the same way:
        // peaks land via peaksReady, the ring fills from the worker, and the
        // builder turns it into an audible streaming clip. Kept inside this
        // post-device pool test on purpose (TSan registry ordering: no new
        // thread-creating test may follow pool teardown).
        //
        // TSan: skipped — a second QThreadPool/start after the decode pool's
        // workers have churned trips libtsan's thread-registry CHECK
        // (sanitizer_thread_registry.cpp:186), reproduced with a 25-line pure
        // Qt program on GCC 16 + Clang (see the device-test note above). The
        // async spool path is covered natively (ctest); ring/mixer/decoder
        // streaming coverage still runs under TSan below.
#if defined(__SANITIZE_THREAD__)
        // spool async intentionally skipped under TSan (toolchain artifact)
#else
        {
            ses::core::StreamingCache scache;
            StreamingPrefetchPool spool(&scache, 48000, nullptr, &threads);
            QSignalSpy peaksSpy(&spool, &StreamingPrefetchPool::peaksReady);
            const QString swav = dir.path() + QStringLiteral("/stream-pool.wav");
            QVERIFY(ses::core::writeTestWav(swav, 1.0, 48000, 2));
            spool.request(swav, 48000, 48000);
            QVERIFY(peaksSpy.wait(10000));
            QCOMPARE(peaksSpy.count(), 1);
            QVERIFY(scache.find(swav));
            QVERIFY(scache.find(swav)->peaks.valid());
            QVERIFY(scache.find(swav)->ring);
            // The pump fills the ring ahead of want=0.
            const auto ring = scache.find(swav)->ring;
            bool filled = false;
            for (int i = 0; i < 200 && !filled; ++i) {
                filled = ring->hasFrames(0, 8192);
                if (!filled)
                    QThread::msleep(10);
            }
            QVERIFY2(filled, "prefetch pump did not fill the ring");
            // Forward jump: the pump re-seeks and refills at the new want
            // (the DESIGN §4.4 seek path, no explicit signal needed).
            ring->setWant(20000);
            bool jumped = false;
            for (int i = 0; i < 200 && !jumped; ++i) {
                jumped = ring->hasFrames(20000, 4096);
                if (!jumped)
                    QThread::msleep(10);
            }
            QVERIFY2(jumped, "prefetch pump did not follow a forward seek");
            // Backward jump: the pump rewinds and refills at 0 again.
            ring->setWant(0);
            bool rewound = false;
            for (int i = 0; i < 200 && !rewound; ++i) {
                rewound = ring->hasFrames(0, 4096);
                if (!rewound)
                    QThread::msleep(10);
            }
            QVERIFY2(rewound, "prefetch pump did not follow a backward seek");
            std::vector<float> first(256 * 2);
            QCOMPARE(ring->readFrames(0, first.data(), 256), std::size_t(256));
            float peak = 0.0f;
            for (float v : first)
                peak = std::max(peak, std::abs(v));
            QVERIFY(peak > 0.05f); // the WAV fixture's sine actually arrived
            spool.waitForDone();
            QVERIFY(!spool.busy());
        }
#endif
    }

    void streamingDecoderResamples44k()
    {
        // 44.1 kHz source through the streaming decoder: length and pitch
        // survive the chunked soxr import conversion.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/stream44.wav");
        QVERIFY(writeSineFile(wav, 0.5, 44100, SF_FORMAT_WAV | SF_FORMAT_PCM_16));
        StreamingDecoder dec;
        QVERIFY(dec.open(wav, 48000));
        QCOMPARE(dec.nativeRate(), 44100);
        std::vector<float> pcm;
        std::vector<float> buf(4096 * 2);
        while (!dec.atEof()) {
            const std::size_t got = dec.readFrames(buf.data(), 4096);
            if (got == 0)
                break;
            pcm.insert(pcm.end(), buf.begin(), buf.begin() + std::ptrdiff_t(got * 2));
        }
        const int64_t frames = int64_t(pcm.size() / 2);
        QVERIFY(std::abs(frames - 24000) <= 32);
        QVERIFY(std::abs(toneHertz(pcm, 48000) - 440.0) < 8.0);
    }

    // ---- render plan + slot (P2) --------------------------------------------------

private:
    // Stable backing store for the samples a plan points at. The plan holds a
    // raw pointer, so the arena must outlive every render call in the test.
    inline static std::vector<float> arena;
    static void resetArena(const std::vector<float>& values)
    {
        arena = values;
    }

    // A plan over the current `arena` (one value per frame, both channels)
    // starting at `start`, with optional gain/pan/mute/fade.
    static RenderPlan singleClipPlan(int64_t start = 0, float gain = 1.0f,
                                     float pan = 0.0f, bool muted = false,
                                     Fade fadeIn = {}, Fade fadeOut = {})
    {
        RenderPlan plan;
        plan.sampleRate = 48000;
        PlanClip pc;
        pc.samples = arena.data();
        pc.arenaFrames = int64_t(arena.size() / 2);
        pc.timelineStart = start;
        pc.length = int64_t(arena.size() / 2);
        pc.gain = gain;
        pc.pan = pan;
        pc.muted = muted;
        pc.fadeIn = fadeIn;
        pc.fadeOut = fadeOut;
        plan.clips.append(std::move(pc));
        return plan;
    }

    // ---- P4 mix-graph fixtures -----------------------------------------------------

    // A structured plan (the builder's shape) over caller-supplied arenas: one
    // track bus + one clip per arena. The arenas are copied into AudioBuffers
    // held by plan.bufferRefs, so the plan owns its PCM exactly like the real
    // builder (DESIGN §4.3) and the caller's vectors may go out of scope.
    static RenderPlan structuredPlan(const std::vector<std::vector<float>>& arenas,
                                     const std::vector<uint8_t>& routes)
    {
        RenderPlan plan;
        plan.sampleRate = 48000;
        plan.mix.structured = true;
        for (std::size_t t = 0; t < arenas.size(); ++t) {
            ses::core::PlanTrackBus bus;
            bus.abRoute = routes[t];
            plan.mix.tracks.append(bus);
            auto buffer = std::make_shared<ses::core::AudioBuffer>();
            buffer->pcm = arenas[t];
            buffer->sampleRate = 48000;
            buffer->channels = 2;
            buffer->frames = int64_t(arenas[t].size() / 2);
            PlanClip pc;
            pc.samples = buffer->pcm.data();
            pc.arenaFrames = buffer->frames;
            pc.length = buffer->frames;
            pc.trackBus = int(t);
            pc.gain = 1.0f;
            pc.trackGain = 1.0f;
            plan.clips.append(pc);
            plan.bufferRefs.push_back(std::move(buffer));
        }
        return plan;
    }

private slots:
    void planMixerRendersGainPanAndMute()
    {
        // DC 0.5: gain/pan math is directly readable on the output.
        resetArena(std::vector<float>(8 * 2, 0.5f));
        PlanMixer mixer;
        float out[8 * 2];

        // Full gain, center pan: the tone passes at 0.5.
        mixer.render(singleClipPlan(0, 1.0f, 0.0f), 0, 8, out);
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[1], 0.5f);

        // Hard-left pan: right channel silent.
        mixer.render(singleClipPlan(0, 1.0f, -1.0f), 0, 8, out);
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[1], 0.0f);

        // Gain 0.25.
        mixer.render(singleClipPlan(0, 0.25f, 0.0f), 0, 8, out);
        QCOMPARE(out[0], 0.125f);

        // Muted clip: silence, and the buffer is replaced (not accumulated).
        std::fill_n(out, 16, 7.0f);
        mixer.render(singleClipPlan(0, 1.0f, 0.0f, true), 0, 8, out);
        QCOMPARE(out[0], 0.0f);
        QCOMPARE(out[15], 0.0f);
    }

    void planMixerSchedulesByTimeline()
    {
        PlanMixer mixer;
        float out[8 * 2];

        // Clip starts at frame 4: frames 0..3 silent, 4..7 loud (DC fixture).
        resetArena(std::vector<float>(32 * 2, 0.5f));
        mixer.render(singleClipPlan(4), 0, 8, out);
        QCOMPARE(out[0], 0.0f);
        QCOMPARE(out[8], 0.5f);

        // Playhead inside the clip: the source offset advances with it.
        const std::vector<float> tone = makeTone(48000, 0.02);
        resetArena(tone);

        // Playhead inside the clip: the source offset advances with it.
        mixer.render(singleClipPlan(0), 2, 2, out);
        const float expected = tone[4]; // source frame 2
        QVERIFY(std::abs(out[0] - expected) < 1e-6f);

        // Past the clip: silence.
        mixer.render(singleClipPlan(0), 48000, 4, out);
        QCOMPARE(out[0], 0.0f);

        // Overlapping clips on the same block sum (DC 0.5: 0.5 + 0.5*0.5).
        resetArena(std::vector<float>(8 * 2, 0.5f));
        RenderPlan two;
        two.sampleRate = 48000;
        PlanClip a;
        a.samples = arena.data();
        a.arenaFrames = arena.size() / 2;
        a.length = arena.size() / 2;
        PlanClip b = a;
        b.gain = 0.5f;
        two.clips.append(a);
        two.clips.append(b);
        mixer.render(two, 0, 8, out);
        QCOMPARE(out[0], 0.75f); // 0.5 + 0.5*0.5
    }

    void planMixerFadesAreSampleExact()
    {
        // DC 1.0 so the fade curve is directly readable on the output.
        resetArena(std::vector<float>(8 * 2, 1.0f));
        PlanMixer mixer;
        float out[8 * 2];

        const Fade in{ 4, QStringLiteral("linear"), {} };
        mixer.render(singleClipPlan(0, 1.0f, 0.0f, false, in, {}), 0, 4, out);
        // linear fade-in: p = src/4 → 0, 0.25, 0.5, 0.75
        const float expected[] = { 0.0f, 0.25f, 0.5f, 0.75f };
        for (int i = 0; i < 4; ++i)
            QVERIFY(std::abs(out[i * 2] - expected[i]) < 1e-6f);

        // Equal-power fade-out over the last 4 frames.
        const Fade outFade{ 4, QStringLiteral("equalPower"), {} };
        std::fill_n(out, 16, 0.0f);
        mixer.render(singleClipPlan(0, 1.0f, 0.0f, false, {}, outFade), 4, 4, out);
        // p = 1 - fromEnd/4 → 0.25, 0.5, 0.75, 1.0 → cos(p·π/2)
        const float expectedOut[] = { 0.9238795f, 0.7071068f, 0.3826834f, 0.0f };
        for (int i = 0; i < 4; ++i)
            QVERIFY(std::abs(out[i * 2] - expectedOut[i]) < 1e-5f);
    }

    void planMixerAppliesTrackGainAndAutomation()
    {
        PlanMixer mixer;
        float out[8 * 2];
        resetArena(std::vector<float>(8 * 2, 1.0f)); // DC: gains read directly

        const auto clipWith = [&](const std::vector<ses::core::AutomationPoint>& gainLane,
                                  const std::vector<ses::core::AutomationPoint>& panLane,
                                  float trackGain, float clipGain, float staticPan) {
            RenderPlan plan;
            plan.sampleRate = 48000;
            PlanClip pc;
            pc.samples = arena.data();
            pc.arenaFrames = 8;
            pc.length = 8;
            pc.trackGain = trackGain;
            pc.gain = clipGain;
            pc.pan = staticPan;
            pc.gainAutomation = QVector<ses::core::AutomationPoint>(gainLane.begin(), gainLane.end());
            pc.panAutomation = QVector<ses::core::AutomationPoint>(panLane.begin(), panLane.end());
            plan.clips.append(pc);
            return plan;
        };

        // Static track gain multiplies alongside clip gain; no lane needed.
        mixer.render(clipWith({}, {}, 0.5f, 0.25f, 0.0f), 0, 8, out);
        QVERIFY(std::abs(out[0] - 0.125f) < 1e-6f);
        QVERIFY(std::abs(out[1] - 0.125f) < 1e-6f);

        // A linear gain lane overrides the static value and ramps per sample.
        mixer.render(clipWith({ { 0, 0.25, QStringLiteral("linear") }, { 8, 1.0, QStringLiteral("linear") } },
                              {}, 0.5f, 1.0f, 0.0f),
                     0, 8, out);
        QVERIFY(std::abs(out[0 * 2] - 0.25f) < 1e-6f);      // lane start, not the 0.5 static
        QVERIFY(std::abs(out[4 * 2] - 0.625f) < 1e-6f);
        QVERIFY(std::abs(out[7 * 2] - 0.90625f) < 1e-6f);

        // A step lane holds the left value until the next point.
        mixer.render(clipWith({ { 0, 0.5, QStringLiteral("step") }, { 4, 1.0, QStringLiteral("linear") } },
                              {}, 1.0f, 1.0f, 0.0f),
                     0, 8, out);
        QVERIFY(std::abs(out[0 * 2] - 0.5f) < 1e-6f);
        QVERIFY(std::abs(out[3 * 2] - 0.5f) < 1e-6f);
        QVERIFY(std::abs(out[4 * 2] - 1.0f) < 1e-6f);
        QVERIFY(std::abs(out[7 * 2] - 1.0f) < 1e-6f); // held past the last point

        // A pan lane ramps the balance; the static pan is only the fallback.
        mixer.render(clipWith({}, { { 0, 0.0, QStringLiteral("linear") }, { 8, 1.0, QStringLiteral("linear") } },
                              1.0f, 1.0f, 0.0f),
                     0, 8, out);
        QVERIFY(std::abs(out[0 * 2] - 1.0f) < 1e-6f); // pan 0: both full
        QVERIFY(std::abs(out[4 * 2] - 0.5f) < 1e-6f); // pan 0.5: left at half
        QVERIFY(std::abs(out[4 * 2 + 1] - 1.0f) < 1e-6f); // right stays full

        // The same lane on a streaming clip reads the same values (RT == bounce).
        ses::core::StreamingRing ring(16);
        ring.setTotalFrames(16);
        const std::vector<float> dc(16 * 2, 1.0f);
        ring.setWant(0);
        QCOMPARE(ring.writeFrames(dc.data(), 16), std::size_t(16));
        RenderPlan streamPlan;
        streamPlan.sampleRate = 48000;
        PlanClip sc;
        sc.stream = &ring;
        sc.arenaFrames = 16;
        sc.length = 16;
        sc.trackGain = 1.0f;
        sc.gain = 1.0f;
        sc.gainAutomation = QVector<ses::core::AutomationPoint>{ { 0, 0.25, QStringLiteral("linear") },
                                                                   { 8, 1.0, QStringLiteral("linear") } };
        streamPlan.clips.append(sc);
        mixer.render(streamPlan, 0, 8, out);
        QVERIFY(std::abs(out[0 * 2] - 0.25f) < 1e-6f);
        QVERIFY(std::abs(out[4 * 2] - 0.625f) < 1e-6f);
        QVERIFY(std::abs(out[7 * 2] - 0.90625f) < 1e-6f);
    }

    void renderOfflineMatchesBlockRenderGolden()
    {
        // Hand-built plan (the builder half is pinned in tst_core): DC arenas
        // make every expected sample exact. The offline loop must match the
        // RT block render bit-for-bit — export == playback (DESIGN §4.7).
        const std::vector<float> half(2048 * 2, 0.5f);
        const std::vector<float> one(2048 * 2, 1.0f);
        RenderPlan plan;
        plan.sampleRate = 48000;
        PlanClip a;
        a.samples = half.data();
        a.arenaFrames = 2048;
        a.timelineStart = 0;
        a.length = 1024;
        a.gain = 1.0f;
        a.trackGain = 1.0f;
        a.gainAutomation = QVector<ses::core::AutomationPoint>{ { 0, 0.0, QStringLiteral("linear") },
                                                                   { 1024, 1.0, QStringLiteral("linear") } };
        plan.clips.append(a);
        PlanClip b;
        b.samples = one.data();
        b.arenaFrames = 2048;
        b.timelineStart = 256;
        b.length = 768;
        b.gain = 1.0f;
        b.trackGain = 1.0f;
        plan.clips.append(b);

        PlanMixer mixer;
        const std::vector<float> offline = mixer.renderOffline(plan, 2048);
        QCOMPARE(offline.size(), std::size_t(4096));
        // Golden values: 0.5 x ramp + the companion clip 256..1023.
        QCOMPARE(offline[0 * 2], 0.0f);      // the ramp starts silent
        QCOMPARE(offline[256 * 2], 1.125f);  // 0.125 + 1.0
        QCOMPARE(offline[512 * 2], 1.25f);   // 0.25 + 1.0
        QCOMPARE(offline[1024 * 2], 0.0f);   // both clips ended

        // Manual 256-frame block renders stitch the same bytes — the loop
        // seam cannot drift by even one sample.
        std::vector<float> manual(4096, 0.0f);
        for (std::size_t block = 0; block < 2048; block += 256)
            mixer.render(plan, static_cast<long long>(block), 256, manual.data() + block * 2);
        QCOMPARE(manual.size(), offline.size());
        std::size_t mismatch = offline.size();
        for (std::size_t i = 0; i < offline.size(); ++i)
            if (manual[i] != offline[i]) {
                mismatch = i;
                break;
            }
        QVERIFY2(mismatch == offline.size(),
                 qPrintable(QStringLiteral("block/offline seam differs at float %1").arg(mismatch)));

        // Deterministic, and an empty bounce is a valid empty buffer.
        QVERIFY(mixer.renderOffline(plan, 2048) == offline);
        QVERIFY(mixer.renderOffline(plan, 0).empty());
    }

    void streamingDecoderMatchesFullDecode()
    {
        // Chunked streaming decode must be sample-identical to the
        // whole-file decode for a project-rate WAV (no SRC involved).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/stream.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0, 48000, 2));

        DecodedAudio full;
        QVERIFY2(decodeFile(wav, full), qPrintable(full.error));
        QCOMPARE(full.frames, int64_t(48000));

        StreamingDecoder dec;
        QVERIFY(dec.open(wav, 48000));
        QCOMPARE(dec.nativeRate(), 48000);
        QCOMPARE(dec.totalFrames(), int64_t(48000));
        std::vector<float> chunked;
        std::vector<float> buf(4096 * 2);
        int64_t streamed = 0;
        while (!dec.atEof()) {
            const std::size_t got = dec.readFrames(buf.data(), 4096);
            if (got == 0)
                break;
            chunked.insert(chunked.end(), buf.begin(), buf.begin() + std::ptrdiff_t(got * 2));
            streamed += static_cast<int64_t>(got);
        }
        QCOMPARE(streamed, full.frames);
        QCOMPARE(chunked.size(), full.pcm.size());
        for (std::size_t i = 0; i < chunked.size(); ++i)
            QCOMPARE(chunked[i], full.pcm[i]); // exact: same route, same SRC
        QVERIFY(dec.atEof());
        QCOMPARE(dec.readFrames(buf.data(), 4096), std::size_t(0)); // EOF is sticky
    }

    void streamingDecoderSeeksByOutputFrame()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/seek.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0, 48000, 2));
        DecodedAudio full;
        QVERIFY(decodeFile(wav, full));

        StreamingDecoder dec;
        QVERIFY(dec.open(wav, 48000));
        std::vector<float> drop(4096 * 2);
        QVERIFY(dec.seekToOutputFrame(10000));
        QCOMPARE(dec.nextOutputFrame(), int64_t(10000));
        std::vector<float> out(256 * 2);
        QCOMPARE(dec.readFrames(out.data(), 256), std::size_t(256));
        for (int i = 0; i < 256; ++i) {
            QCOMPARE(out[i * 2], full.pcm[(10000 + i) * 2]);
            QCOMPARE(out[i * 2 + 1], full.pcm[(10000 + i) * 2 + 1]);
        }
        // Forward seek skips; backward seek re-reads the same samples.
        QVERIFY(dec.seekToOutputFrame(20000));
        QCOMPARE(dec.readFrames(out.data(), 256), std::size_t(256));
        QCOMPARE(out[0], full.pcm[20000 * 2]);
        QVERIFY(dec.seekToOutputFrame(10000));
        QCOMPARE(dec.readFrames(out.data(), 256), std::size_t(256));
        QCOMPARE(out[0], full.pcm[10000 * 2]);
        (void)drop;
    }

    void shouldStreamThresholdIsHonest()
    {
        QVERIFY(!shouldStream(0));
        QVERIFY(!shouldStream(kStreamingThresholdFrames));
        QVERIFY(shouldStream(kStreamingThresholdFrames + 1));
        QVERIFY(shouldStream(48000 * 120));
    }

    void planMixerStreamingMatchesArena()
    {
        // The same clip rendered from a fully prefetched ring and from an
        // arena pointer must be sample-identical (export == playback).
        using ses::core::StreamingRing;
        auto ring = std::make_shared<StreamingRing>(8192);
        ring->setTotalFrames(1024);
        std::vector<float> pcm(1024 * 2);
        for (int i = 0; i < 1024; ++i) {
            pcm[i * 2] = 0.25f;
            pcm[i * 2 + 1] = 0.75f;
        }
        ring->setWant(0);
        QCOMPARE(ring->writeFrames(pcm.data(), 1024), std::size_t(1024));

        RenderPlan viaRing;
        viaRing.sampleRate = 48000;
        PlanClip a;
        a.samples = nullptr;
        a.stream = ring.get();
        a.arenaFrames = 1024;
        a.length = 1024;
        viaRing.clips.append(a);

        RenderPlan viaArena;
        viaArena.sampleRate = 48000;
        PlanClip b;
        b.samples = pcm.data();
        b.arenaFrames = 1024;
        b.length = 1024;
        viaArena.clips.append(b);

        PlanMixer mixer;
        float outRing[256 * 2]{};
        float outArena[256 * 2]{};
        // Mid-clip block: offset 512.
        mixer.render(viaRing, 512, 256, outRing);
        mixer.render(viaArena, 512, 256, outArena);
        for (int i = 0; i < 256 * 2; ++i)
            QCOMPARE(outRing[i], outArena[i]);
        QCOMPARE(outRing[0], 0.25f);
        QCOMPARE(outRing[1], 0.75f);
        // Fully prefetched: no underruns counted.
        QCOMPARE(mixer.takeUnderruns(), uint32_t(0));
    }

    void planMixerStreamingUnderrunIsSilenceAndCounted()
    {
        using ses::core::StreamingRing;
        auto ring = std::make_shared<StreamingRing>(256);
        ring->setTotalFrames(256);
        // Nothing prefetched: the mixer must output silence (no block) and
        // count the underrun for telemetry (DESIGN §4.3/§9.2).
        RenderPlan plan;
        plan.sampleRate = 48000;
        PlanClip c;
        c.stream = ring.get();
        c.arenaFrames = 256;
        c.length = 256;
        plan.clips.append(c);

        PlanMixer mixer;
        float out[256 * 2];
        std::fill_n(out, 256 * 2, 7.0f);
        mixer.render(plan, 0, 256, out);
        for (float v : out)
            QCOMPARE(v, 0.0f);
        QCOMPARE(mixer.takeUnderruns(), uint32_t(1));
        QCOMPARE(mixer.takeUnderruns(), uint32_t(0)); // drained
        // Partial prefetch (first half): the tail is silence, still counted.
        std::vector<float> half(128 * 2, 0.5f);
        ring->setWant(0);
        QCOMPARE(ring->writeFrames(half.data(), 128), std::size_t(128));
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[128 * 2], 0.0f);
        QCOMPARE(mixer.takeUnderruns(), uint32_t(1));
    }

    void planSlotPublishesAndReclaimsAfterGrace()
    {
        ses::engine::RenderPlanSlot slot(2); // grace of 2 blocks

        resetArena(makeTone(48000, 0.001));
        auto* first = new RenderPlan(singleClipPlan());
        auto* second = new RenderPlan(singleClipPlan());
        slot.publish(first);
        QCOMPARE(slot.current(), first);
        slot.publish(second); // first is now retired
        QCOMPARE(slot.current(), second);

        // The consumer is mid-block on `second` — nothing may be freed yet.
        slot.acquire();
        slot.reclaim();
        QCOMPARE(slot.current(), second);

        // After the grace window the retired plan is gone; the live one stays.
        slot.acquire();
        slot.acquire();
        slot.reclaim();
        QCOMPARE(slot.current(), second);
        // A second reclaim is idempotent (no double free).
        slot.reclaim();
        QCOMPARE(slot.current(), second);
    }

    // ---- P4 slice 3: per-track peak/RMS metering -----------------------------------

    void planMixerReportsPerTrackPeakAndRms()
    {
        // DC 0.5 on track 0, silence on track 1: peak == RMS == 0.5 on the
        // sounding track (post-chain, pre-A/B), silence on the other.
        const std::vector<float> dc(256 * 2, 0.5f);
        const std::vector<float> silence(256 * 2, 0.0f);
        const RenderPlan plan = structuredPlan({ dc, silence }, { 2, 2 });

        PlanMixer mixer;
        mixer.snapAb(0.5f, PlanMixer::AbMode::Crossfade);
        float out[256 * 2];
        mixer.render(plan, 0, 256, out);

        PlanMixer::TrackMeterSnapshot m;
        mixer.takeTrackMeters(m);
        QCOMPARE(m.trackCount, uint8_t(2));
        QCOMPARE(m.frames, uint32_t(256));
        QCOMPARE(m.peak[0], 0.5f);
        QCOMPARE(m.rms[0], 0.5f);
        QCOMPARE(m.peak[1], 0.0f);
        QCOMPARE(m.rms[1], 0.0f);

        // A take resets: nothing folded since the last snapshot.
        PlanMixer::TrackMeterSnapshot empty;
        mixer.takeTrackMeters(empty);
        QCOMPARE(empty.trackCount, uint8_t(0));
        QCOMPARE(empty.frames, uint32_t(0));
    }

    void planMixerRmsMatchesSineGolden()
    {
        // 440 Hz sine at 0.5 amplitude: RMS = peak / sqrt(2). The fixture
        // spans whole cycles (4800 frames = 44 cycles at 440 Hz/48 kHz is
        // not integral, so assert a tolerance, not bit equality).
        const std::vector<float> tone = makeTone(48000, 0.1); // 4800 frames
        const RenderPlan plan = structuredPlan({ tone }, { 2 });
        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        std::vector<float> out(tone.size());
        mixer.render(plan, 0, tone.size() / 2, out.data());
        PlanMixer::TrackMeterSnapshot m;
        mixer.takeTrackMeters(m);
        QCOMPARE(m.trackCount, uint8_t(1));
        QCOMPARE(m.frames, uint32_t(4800));
        QVERIFY(std::abs(m.peak[0] - 0.5f) < 0.01f);
        QVERIFY(std::abs(m.rms[0] - 0.5f / float(M_SQRT2)) < 0.01f);
        QVERIFY(m.rms[0] < m.peak[0]); // RMS of AC never exceeds peak
    }

    void planMixerMetersFoldAcrossBlocks()
    {
        // Two 256-frame renders (DC 0.5, then DC 0.25) fold into one
        // snapshot: peak is the max, RMS is the power mean over 512 frames.
        const std::vector<float> hot(256 * 2, 0.5f);
        const std::vector<float> quiet(256 * 2, 0.25f);
        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        float out[256 * 2];
        mixer.render(structuredPlan({ hot }, { 2 }), 0, 256, out);
        mixer.render(structuredPlan({ quiet }, { 2 }), 0, 256, out);
        PlanMixer::TrackMeterSnapshot m;
        mixer.takeTrackMeters(m);
        QCOMPARE(m.frames, uint32_t(512));
        QCOMPARE(m.peak[0], 0.5f);
        const float expected = float(std::sqrt((0.25 + 0.0625) / 2.0)); // ~0.395
        QVERIFY(std::abs(m.rms[0] - expected) < 1e-5f);
    }

    void planMixerMetersArePostChain()
    {
        // A 0.5-gain insert on the track bus halves the metered level: the
        // reduction point is after the track FX chain, not at the clips.
        const std::vector<float> dc(256 * 2, 0.5f);
        RenderPlan plan = structuredPlan({ dc }, { 2 });
        ses::core::FxSpec gain;
        gain.kind = ses::core::FxSpec::Kind::Gain;
        gain.gain = 0.5f;
        plan.mix.tracks[0].fx.push_back(gain);
        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        float out[256 * 2];
        mixer.render(plan, 0, 256, out);
        PlanMixer::TrackMeterSnapshot m;
        mixer.takeTrackMeters(m);
        QCOMPARE(m.peak[0], 0.25f);
        QCOMPARE(m.rms[0], 0.25f);
    }

    void planMixerMetersIdleForUnstructuredPlans()
    {
        // Hand-built raw-sum plans have no track buses: honest absence.
        resetArena(std::vector<float>(256 * 2, 0.5f));
        PlanMixer mixer;
        float out[256 * 2];
        mixer.render(singleClipPlan(0), 0, 256, out);
        PlanMixer::TrackMeterSnapshot m;
        mixer.takeTrackMeters(m);
        QCOMPARE(m.trackCount, uint8_t(0));
        QCOMPARE(m.frames, uint32_t(0));

        // The offline bounce must not report live meters either.
        const std::vector<float> bounce = mixer.renderOffline(singleClipPlan(0), 256);
        QCOMPARE(bounce.size(), std::size_t(512));
        mixer.takeTrackMeters(m);
        QCOMPARE(m.trackCount, uint8_t(0));
        QCOMPARE(m.frames, uint32_t(0));
    }

    // ---- P4 slice 1: A/B buses, FX chains, master chain ------------------------------

    void abBusesNullCoherentlyWhenIdentical()
    {
        // One track routed into both buses with identical content: A-only and
        // B-only must render bit-identical (the DESIGN §4.5 null test).
        const std::vector<float> dc(256 * 2, 0.5f);
        const RenderPlan plan = structuredPlan({ dc }, { 2 });

        PlanMixer aMixer, bMixer;
        aMixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        bMixer.snapAb(1.0f, PlanMixer::AbMode::Crossfade);
        float a[256 * 2], b[256 * 2];
        aMixer.render(plan, 0, 256, a);
        bMixer.render(plan, 0, 256, b);
        for (int i = 0; i < 256 * 2; ++i)
            QCOMPARE(a[i], b[i]);
        QCOMPARE(a[0], 0.5f);

        // The equal-power center puts each bus at −3 dB (DESIGN §4.5).
        PlanMixer center;
        center.snapAb(0.5f, PlanMixer::AbMode::Crossfade);
        float out[256 * 2];
        center.render(plan, 0, 256, out);
        QVERIFY(std::fabs(out[0] - 0.5f * float(M_SQRT2)) < 1e-5f);
    }

    void abEqualPowerSweepHoldsConstantPower()
    {
        // Quadrature 300 Hz tones (exact 160-sample periods) on A and B:
        // with gA² + gB² = 1 the summed power is constant across the sweep.
        // Tolerance is fixed BEFORE measurement: ±0.05 dB.
        constexpr int kRate = 48000, kFreq = 300, kFrames = 4800; // 30 periods
        std::vector<float> aTone(kFrames * 2), bTone(kFrames * 2);
        for (int i = 0; i < kFrames; ++i) {
            const double w = 2.0 * M_PI * kFreq * double(i) / kRate;
            aTone[std::size_t(i) * 2] = aTone[std::size_t(i) * 2 + 1] = 0.5f * float(std::sin(w));
            bTone[std::size_t(i) * 2] = bTone[std::size_t(i) * 2 + 1] = 0.5f * float(std::cos(w));
        }
        const RenderPlan plan = structuredPlan({ aTone, bTone }, { 0, 1 });
        const double expected = 0.5 / std::sqrt(2.0);
        const double tolerance = expected * (std::pow(10.0, 0.05 / 20.0) - 1.0);

        for (double x : { 0.0, 0.25, 0.5, 0.75, 1.0 }) {
            PlanMixer mixer;
            mixer.snapAb(float(x), PlanMixer::AbMode::Crossfade);
            const std::vector<float> out = mixer.renderOffline(plan, kFrames);
            double power = 0.0;
            for (int i = 0; i < kFrames; ++i)
                power += double(out[std::size_t(i) * 2]) * double(out[std::size_t(i) * 2]);
            const double rms = std::sqrt(power / kFrames);
            QVERIFY2(std::fabs(rms - expected) <= tolerance,
                     qPrintable(QStringLiteral("fader %1: rms %2, expected %3")
                                    .arg(x).arg(rms).arg(expected)));
        }
    }

    void abSplitModeIsolatesBuses()
    {
        // Track 0 → A only, track 1 → B only: split mode folds A into the
        // left ear and B into the right, and the balance attenuates only its
        // own ear ("split channels contain only their assigned bus").
        const std::vector<float> aDc(256 * 2, 0.5f), bDc(256 * 2, -0.25f);
        const RenderPlan plan = structuredPlan({ aDc, bDc }, { 0, 1 });

        PlanMixer mixer;
        float out[256 * 2];

        // Center: both ears at full level in their own ear (DESIGN §4.5).
        mixer.snapAb(0.5f, PlanMixer::AbMode::Split);
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[1], -0.25f);

        // A end: B's ear is exactly silent — only the assigned bus remains.
        mixer.snapAb(0.0f, PlanMixer::AbMode::Split);
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[1], 0.0f);

        // B end: A's ear is exactly silent.
        mixer.snapAb(1.0f, PlanMixer::AbMode::Split);
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.0f);
        QCOMPARE(out[1], -0.25f);
    }

    void abFaderRampIsClickFree()
    {
        // A fader move is a 10 ms per-sample ramp; with DC on A the output IS
        // the crossfade gain, so every sample step must be bounded by the
        // curve's max slope (π/2 over 480 samples at 48 kHz) and monotone.
        const std::vector<float> aDc(1024 * 2, 1.0f);
        const RenderPlan plan = structuredPlan({ aDc }, { 0 });

        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        std::vector<float> out(1024 * 2);
        mixer.render(plan, 0, 256, out.data());
        mixer.setAbFader(1.0f); // smooth move — the RT parameter command
        for (std::size_t block = 256; block < 1024; block += 256)
            mixer.render(plan, static_cast<long long>(block), 256, out.data() + block * 2);

        const float maxStep = float(M_PI / 2.0) / 480.0f * 1.001f;
        float prev = out[0];
        QVERIFY(std::isfinite(prev));
        for (int i = 1; i < 1024; ++i) {
            const float v = out[std::size_t(i) * 2];
            QVERIFY(std::isfinite(v));
            QVERIFY(std::fabs(v - prev) <= maxStep); // no click
            QVERIFY(v <= prev + 1e-6f);              // monotone: no wobble
            QCOMPARE(out[std::size_t(i) * 2 + 1], out[std::size_t(i) * 2]);
            prev = v;
        }
        // The ramp lands exactly on the target (no asymptotic drift).
        QCOMPARE(out[1023 * 2], 0.0f);
    }

    void fxChainsApplyAcrossTrackBusAndMaster()
    {
        // Track FX → bus chain → master chain multiply in order; the master
        // soft limiter stays out of the way below its knee.
        const std::vector<float> dc(256 * 2, 1.0f);
        RenderPlan plan = structuredPlan({ dc }, { 1 }); // track → B only

        ses::core::FxSpec trackGainFx;
        trackGainFx.kind = ses::core::FxSpec::Kind::Gain;
        trackGainFx.gain = 0.5f;
        plan.mix.tracks[0].fx.push_back(trackGainFx);
        plan.mix.busB.gain = 0.5f;
        plan.mix.master.gain = 0.5f;
        ses::core::FxSpec limiter;
        limiter.kind = ses::core::FxSpec::Kind::Limiter; // default −0.3 dBFS ceiling
        plan.mix.master.fx.push_back(limiter);

        PlanMixer mixer;
        mixer.snapAb(1.0f, PlanMixer::AbMode::Crossfade); // B only
        float out[256 * 2];
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.125f); // 1.0 x 0.5 (track) x 0.5 (bus B) x 0.5 (master)

        // A-only hears nothing from a B-routed track.
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        mixer.render(plan, 0, 256, out);
        QCOMPARE(out[0], 0.0f);
    }

    void structuredOfflineMatchesBlockRender()
    {
        // Export == playback (DESIGN §4.7) through the FULL P4 mix graph:
        // automation, A/B blending, bus inserts and the master chain must
        // render identical bytes offline and block-by-block.
        const std::vector<float> half(2048 * 2, 0.5f), one(2048 * 2, 1.0f);
        RenderPlan plan = structuredPlan({ half, one }, { 2, 1 });
        PlanClip& a = plan.clips[0];
        a.timelineStart = 0;
        a.length = 1024;
        a.gainAutomation = QVector<ses::core::AutomationPoint>{ { 0, 0.0, QStringLiteral("linear") },
                                                                 { 1024, 1.0, QStringLiteral("linear") } };
        PlanClip& b = plan.clips[1];
        b.timelineStart = 256;
        b.length = 768;
        ses::core::FxSpec gainFx;
        gainFx.kind = ses::core::FxSpec::Kind::Gain;
        gainFx.gain = 0.75f;
        plan.mix.busB.fx.push_back(gainFx);
        plan.mix.master.gain = 0.5f;

        PlanMixer offline, manual;
        offline.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        manual.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        const std::vector<float> bounce = offline.renderOffline(plan, 2048);
        QCOMPARE(bounce.size(), std::size_t(4096));
        std::vector<float> blocks(4096, 0.0f);
        for (std::size_t block = 0; block < 2048; block += 256)
            manual.render(plan, static_cast<long long>(block), 256, blocks.data() + block * 2);
        for (std::size_t i = 0; i < bounce.size(); ++i)
            QCOMPARE(blocks[i], bounce[i]);

        // Deterministic: a repeated bounce hashes identical.
        PlanMixer again;
        again.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        QVERIFY(again.renderOffline(plan, 2048) == bounce);
    }

    // ---- P4 automation: sample-indexed golden renders per target ----------------------

    void automationMasterGainLandsOnExactSamples()
    {
        // DC 1.0 with no inserts: the output IS the master.gain lane value at
        // every sample, and a step lands on its exact sample.
        const std::vector<float> dc(256 * 2, 1.0f);
        RenderPlan plan = structuredPlan({ dc }, { 0 });
        plan.mix.master.gainLane = QVector<ses::core::AutomationPoint>{
            { 0, 1.0, QStringLiteral("step") },
            { 128, 0.5, QStringLiteral("step") } };

        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade); // A-only, gA == 1 exactly
        std::vector<float> out(256 * 2);
        mixer.render(plan, 0, 256, out.data());
        for (int i = 0; i < 128; ++i) {
            QCOMPARE(out[std::size_t(i) * 2], 1.0f);
            QCOMPARE(out[std::size_t(i) * 2 + 1], 1.0f);
        }
        for (int i = 128; i < 256; ++i) {
            QCOMPARE(out[std::size_t(i) * 2], 0.5f); // the step lands exactly at 128
            QCOMPARE(out[std::size_t(i) * 2 + 1], 0.5f);
        }

        // The lane replaces the static master gain entirely (the track.gain
        // rule), and a non-finite/out-of-range value clamps to its domain.
        plan.mix.master.gain = 0.25f;
        plan.mix.master.gainLane = QVector<ses::core::AutomationPoint>{
            { 0, -3.0, QStringLiteral("linear") },
            { 8, 12.0, QStringLiteral("linear") } };
        PlanMixer clamped;
        clamped.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        clamped.render(plan, 0, 8, out.data());
        QCOMPARE(out[0], 0.0f);   // -3 clamps to 0
        QCOMPARE(out[8 * 2 - 2], 4.0f); // 12 clamps to the 4.0 gain ceiling
    }

    void automationAbFaderLandsOnExactSamples()
    {
        // Track A (DC 0.5) and track B (DC 0.25); an ab.fader step at sample
        // 128 switches buses exactly there and overrides the RT command.
        const std::vector<float> aDc(256 * 2, 0.5f), bDc(256 * 2, 0.25f);
        RenderPlan plan = structuredPlan({ aDc, bDc }, { 0, 1 });
        plan.mix.abFaderLane = QVector<ses::core::AutomationPoint>{
            { 0, 0.0, QStringLiteral("step") },
            { 128, 1.0, QStringLiteral("step") } };

        PlanMixer mixer;
        mixer.snapAb(0.5f, PlanMixer::AbMode::Crossfade); // overridden by the lane
        QCOMPARE(mixer.abFaderTarget(), 0.5f);
        std::vector<float> out(256 * 2);
        mixer.render(plan, 0, 256, out.data());
        for (int i = 0; i < 128; ++i) {
            QCOMPARE(out[std::size_t(i) * 2], 0.5f);     // A only
            QCOMPARE(out[std::size_t(i) * 2 + 1], 0.5f);
        }
        for (int i = 128; i < 256; ++i) {
            QCOMPARE(out[std::size_t(i) * 2], 0.25f);    // B only, exactly at 128
            QCOMPARE(out[std::size_t(i) * 2 + 1], 0.25f);
        }
    }

    void automationFxParamsLandOnExactSamples()
    {
        // A gain insert with a step lane on its gain: the audio changes on the
        // exact sample.
        const std::vector<float> dc(256 * 2, 1.0f);
        RenderPlan plan = structuredPlan({ dc }, { 0 });
        ses::core::FxSpec gainFx;
        gainFx.kind = ses::core::FxSpec::Kind::Gain;
        gainFx.gain = 0.5f; // the static fallback, overridden by the lane
        plan.mix.tracks[0].fx.push_back(gainFx);
        plan.mix.tracks[0].fxLanes.push_back(ses::core::PlanFxLane{
            0, ses::core::FxParam::Gain,
            QVector<ses::core::AutomationPoint>{ { 0, 0.25, QStringLiteral("step") },
                                                { 128, 1.0, QStringLiteral("step") } } });

        PlanMixer mixer;
        mixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        std::vector<float> out(256 * 2);
        mixer.render(plan, 0, 256, out.data());
        for (int i = 0; i < 128; ++i)
            QCOMPARE(out[std::size_t(i) * 2], 0.25f);
        for (int i = 128; i < 256; ++i)
            QCOMPARE(out[std::size_t(i) * 2], 1.0f); // lands exactly at 128

        // A constant automated lane renders bit-identically to the same
        // static parameter: one conversion table (Fx.h), zero drift.
        RenderPlan staticPlan = structuredPlan({ dc }, { 0 });
        ses::core::FxInstance gain;
        gain.id = QStringLiteral("g");
        gain.type = QStringLiteral("gain");
        gain.params = QJsonObject{ { QStringLiteral("gain"), 0.75 } };
        ses::core::FxSpec staticSpec;
        QVERIFY(ses::core::makeFxSpec(gain, 48000, staticSpec));
        staticPlan.mix.tracks[0].fx.push_back(staticSpec);
        RenderPlan lanePlan = structuredPlan({ dc }, { 0 });
        lanePlan.mix.tracks[0].fx.push_back(staticSpec);
        lanePlan.mix.tracks[0].fxLanes.push_back(ses::core::PlanFxLane{
            0, ses::core::FxParam::Gain,
            QVector<ses::core::AutomationPoint>{ { 0, 0.75, QStringLiteral("linear") } } });
        PlanMixer a, b;
        a.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        b.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        const std::vector<float> renderedStatic = a.renderOffline(staticPlan, 256);
        const std::vector<float> renderedLane = b.renderOffline(lanePlan, 256);
        QCOMPARE(renderedLane.size(), renderedStatic.size());
        for (std::size_t i = 0; i < renderedStatic.size(); ++i)
            QCOMPARE(renderedLane[i], renderedStatic[i]);

        // limiter ceilingDb automation: DC 1.0 sits above the ceiling, so the
        // output IS the ceiling at every sample — another exact landing and
        // another pin of the shared conversion.
        RenderPlan limPlan = structuredPlan({ dc }, { 0 });
        ses::core::FxInstance limiter;
        limiter.id = QStringLiteral("l");
        limiter.type = QStringLiteral("limiter");
        limiter.params = QJsonObject{ { QStringLiteral("ceilingDb"), -0.3 } };
        ses::core::FxSpec limSpec;
        QVERIFY(ses::core::makeFxSpec(limiter, 48000, limSpec));
        limPlan.mix.master.fx.push_back(limSpec);
        limPlan.mix.master.fxLanes.push_back(ses::core::PlanFxLane{
            0, ses::core::FxParam::LimCeiling,
            QVector<ses::core::AutomationPoint>{ { 0, -0.3, QStringLiteral("step") },
                                                { 128, -6.0, QStringLiteral("step") } } });
        PlanMixer limMixer;
        limMixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        std::vector<float> limOut(256 * 2);
        limMixer.render(limPlan, 0, 256, limOut.data());
        const float high = ses::core::fxParamDspValue(ses::core::FxParam::LimCeiling, -0.3, 48000.0);
        const float low = ses::core::fxParamDspValue(ses::core::FxParam::LimCeiling, -6.0, 48000.0);
        QVERIFY(std::abs(high - 0.96605f) < 1e-4f); // -0.3 dBFS
        QVERIFY(std::abs(low - 0.501187f) < 1e-4f); // -6 dBFS
        for (int i = 0; i < 128; ++i)
            QCOMPARE(limOut[std::size_t(i) * 2], high);
        for (int i = 128; i < 256; ++i)
            QCOMPARE(limOut[std::size_t(i) * 2], low); // lands exactly at 128
    }

    void automationMuteGateLandsOnExactSamples()
    {
        // Raw-sum plan (no mix graph): a track.mute step silences exactly at
        // its sample and stays silent.
        resetArena(std::vector<float>(256 * 2, 0.5f));
        RenderPlan plan;
        plan.sampleRate = 48000;
        PlanClip pc;
        pc.samples = arena.data();
        pc.arenaFrames = 256;
        pc.length = 256;
        pc.gain = 1.0f;
        pc.trackGain = 1.0f;
        pc.muteAutomation = QVector<ses::core::AutomationPoint>{
            { 0, 0.0, QStringLiteral("step") },
            { 128, 1.0, QStringLiteral("step") } };
        plan.clips.append(pc);

        PlanMixer mixer;
        std::vector<float> out(256 * 2);
        mixer.render(plan, 0, 256, out.data());
        for (int i = 0; i < 128; ++i)
            QCOMPARE(out[std::size_t(i) * 2], 0.5f);
        for (int i = 128; i < 256; ++i) {
            QCOMPARE(out[std::size_t(i) * 2], 0.0f); // the gate lands exactly at 128
            QCOMPARE(out[std::size_t(i) * 2 + 1], 0.0f);
        }
    }

    void automationRendersIdenticallyOfflineAndBlock()
    {
        // Export == playback (DESIGN §4.7) across the whole automation
        // surface: master.gain, ab.fader, FX params and the mute gate with
        // exp/step/linear lanes crossing block boundaries render identical
        // bytes for any block layout.
        const std::vector<float> a(2048 * 2, 0.5f), b(2048 * 2, -0.25f);
        RenderPlan plan = structuredPlan({ a, b }, { 2, 1 });
        PlanClip& ca = plan.clips[0];
        ca.timelineStart = 0;
        ca.length = 1536;
        ca.gainAutomation = QVector<ses::core::AutomationPoint>{
            { 0, 0.25, QStringLiteral("exp") },
            { 1536, 1.0, QStringLiteral("linear") } };
        ca.muteAutomation = QVector<ses::core::AutomationPoint>{
            { 0, 0.0, QStringLiteral("step") },
            { 1200, 1.0, QStringLiteral("step") } };
        PlanClip& cb = plan.clips[1];
        cb.timelineStart = 256;
        cb.length = 1024;
        ses::core::FxSpec gainFx;
        gainFx.kind = ses::core::FxSpec::Kind::Gain;
        gainFx.gain = 0.5f;
        plan.mix.busB.fx.push_back(gainFx);
        plan.mix.busB.fxLanes.push_back(ses::core::PlanFxLane{
            0, ses::core::FxParam::Gain,
            QVector<ses::core::AutomationPoint>{ { 0, 0.5, QStringLiteral("step") },
                                                { 300, 2.0, QStringLiteral("exp") },
                                                { 900, 1.0, QStringLiteral("linear") } } });
        plan.mix.master.gainLane = QVector<ses::core::AutomationPoint>{
            { 0, 1.0, QStringLiteral("linear") },
            { 2048, 0.4, QStringLiteral("linear") } };
        plan.mix.abFaderLane = QVector<ses::core::AutomationPoint>{
            { 0, 0.0, QStringLiteral("step") },
            { 700, 1.0, QStringLiteral("step") } };

        PlanMixer offline, manual, again;
        offline.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        manual.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        again.snapAb(0.3f, PlanMixer::AbMode::Crossfade);
        const std::vector<float> bounce = offline.renderOffline(plan, 2048);
        QCOMPARE(bounce.size(), std::size_t(4096));

        // A deliberately odd block size (100 frames) proves the seam cannot
        // drift: every evaluation is absolute in the sample index.
        std::vector<float> blocks(4096, 0.0f);
        for (std::size_t done = 0; done < 2048; done += 100) {
            const std::size_t chunk = std::min<std::size_t>(100, 2048 - done);
            manual.render(plan, static_cast<long long>(done), chunk, blocks.data() + done * 2);
        }
        for (std::size_t i = 0; i < bounce.size(); ++i)
            QCOMPARE(blocks[i], bounce[i]);
        QVERIFY(again.renderOffline(plan, 2048) == bounce);
    }

    // ---- P4 offline export -------------------------------------------------------
    // Export renders through the same PlanMixer at the 48 kHz master boundary
    // with private buffers, so the file equals manual block playback exactly.

    void exportWavFloatEqualsPlaybackMidRange()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.1, 48000, 2)); // 4800 frames
        ses::core::Project p = makeExportProject(wav, 4800);
        // Fades + a track.gain ramp make the comparison sample-indexed.
        p.tracks[0].clips[0].fadeIn = Fade{ 480, QStringLiteral("linear"), {} };
        p.tracks[0].clips[0].fadeOut = Fade{ 480, QStringLiteral("linear"), {} };
        ses::core::AutomationLane gain;
        gain.id = QStringLiteral("a1");
        gain.target = QStringLiteral("track.gain");
        gain.defaultValue = 1.0;
        gain.points = QVector<ses::core::AutomationPoint>{
            { 0, 0.5, QStringLiteral("linear") },
            { 4800, 1.0, QStringLiteral("linear") } };
        p.tracks[0].automation.append(gain);

        // Manual playback over the private arena the exporter decodes.
        DecodedAudio decoded;
        QVERIFY(decodeFile(wav, decoded, 48000));
        ses::core::MediaCache cache;
        auto buf = std::make_shared<ses::core::AudioBuffer>();
        buf->pcm = decoded.pcm;
        buf->sampleRate = decoded.sampleRate;
        buf->channels = decoded.channels;
        buf->frames = decoded.frames;
        buf->peaks = decoded.peaks;
        cache.insert(wav, buf);
        ses::core::RenderPlanBuilder builder(&cache, nullptr);
        bool ok = false;
        const auto plan = builder.build(p, &ok);
        QVERIFY(ok);
        PlanMixer mixer;
        mixer.snapAb(float(p.ab.fader), PlanMixer::AbMode::Crossfade);
        constexpr int64_t kStart = 1000;
        constexpr int64_t kFrames = 2000;
        std::vector<float> expected(kFrames * 2, 0.0f);
        for (int64_t done = 0; done < kFrames;) {
            const std::size_t chunk = std::size_t(std::min<int64_t>(256, kFrames - done));
            mixer.render(plan, kStart + done, chunk, expected.data() + done * 2);
            done += int64_t(chunk);
        }
        QVERIFY(std::any_of(expected.begin(), expected.end(), [](float v) { return v != 0.0f; }));

        ExportOptions opts;
        opts.destination = dir.filePath(QStringLiteral("out.wav"));
        opts.startSample = kStart;
        opts.frames = kFrames;
        opts.format = ExportFormat::Wav;
        opts.bitDepth = 32;
        const ExportResult r = runExport(p, opts);
        QVERIFY(r.ok);
        QCOMPARE(r.frames, kFrames);
        int rate = 0, ch = 0;
        int64_t frames = 0;
        const auto got = readFloatFile(opts.destination, &rate, &ch, &frames);
        QCOMPARE(rate, 48000);
        QCOMPARE(ch, 2);
        QCOMPARE(frames, kFrames);
        QCOMPARE(got.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i)
            QCOMPARE(got[i], expected[i]); // float WAV is bit-exact
    }

    void exportRepeatedBounceHashIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.05, 48000, 2));
        const ses::core::Project p = makeExportProject(wav, 2400);
        const struct Case { ExportFormat fmt; int bits; const char* ext; } cases[] = {
            { ExportFormat::Wav, 32, "wav" },
            { ExportFormat::Wav, 16, "wav" },
            { ExportFormat::Flac, 24, "flac" },
        };
        for (const auto& c : cases) {
            const QString a = dir.filePath(QStringLiteral("a.") + QLatin1String(c.ext));
            const QString b = dir.filePath(QStringLiteral("b.") + QLatin1String(c.ext));
            ExportOptions oa, ob;
            oa.destination = a;
            oa.startSample = 0;
            oa.frames = 2400;
            oa.format = c.fmt;
            oa.bitDepth = c.bits;
            ob = oa;
            ob.destination = b;
            QVERIFY(runExport(p, oa).ok);
            QVERIFY(runExport(p, ob).ok);
            QCOMPARE(fileSha256(a), fileSha256(b)); // file-level repeatability
        }
    }

    void exportPcmDitherIsDeterministicAndSeeded()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.05, 48000, 2));
        const ses::core::Project p = makeExportProject(wav, 2400);
        const QString a = dir.filePath(QStringLiteral("a.wav"));
        const QString b = dir.filePath(QStringLiteral("b.wav"));
        const QString c = dir.filePath(QStringLiteral("c.wav"));
        ExportOptions oa;
        oa.destination = a;
        oa.startSample = 0;
        oa.frames = 2400;
        oa.format = ExportFormat::Wav;
        oa.bitDepth = 16;
        oa.ditherSeed = 0x12345678u;
        ExportOptions ob = oa;
        ob.destination = b;
        ExportOptions oc = oa;
        oc.destination = c;
        oc.ditherSeed = 0x87654321u;
        const ExportResult ra = runExport(p, oa);
        QVERIFY(ra.ok);
        QCOMPARE(ra.ditherSeed, 0x12345678u);
        QCOMPARE(ra.bitDepth, 16);
        QVERIFY(ra.bytes > 0);
        QVERIFY(runExport(p, ob).ok);
        QVERIFY(runExport(p, oc).ok);
        QCOMPARE(fileSha256(a), fileSha256(b)); // same seed, same bytes
        QVERIFY(fileSha256(a) != fileSha256(c)); // seed feeds the dither
    }

    void exportValidationAndCancellationLeaveNoFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.05, 48000, 2));
        const ses::core::Project p = makeExportProject(wav, 2400);

        // Empty range is rejected before any file exists.
        ExportOptions empty;
        empty.destination = dir.filePath(QStringLiteral("empty.wav"));
        empty.startSample = 0;
        empty.frames = 0;
        empty.format = ExportFormat::Wav;
        empty.bitDepth = 16;
        QString err;
        QVERIFY(!validateExport(p, empty, &err));
        QVERIFY(!QFileInfo(empty.destination).exists());
        QVERIFY(!runExport(p, empty).ok);
        QVERIFY(!QFileInfo(empty.destination).exists());

        // Missing required media (absolute path gone) is rejected pre-file.
        ses::core::Project broken = makeExportProject(
            dir.filePath(QStringLiteral("does-not-exist.wav")), 2400);
        ExportOptions missing;
        missing.destination = dir.filePath(QStringLiteral("missing.wav"));
        missing.startSample = 0;
        missing.frames = 100;
        missing.format = ExportFormat::Wav;
        missing.bitDepth = 16;
        QVERIFY(!validateExport(broken, missing, &err));
        QVERIFY(!runExport(broken, missing).ok);
        QVERIFY(!QFileInfo(missing.destination).exists());

        // Cancellation preserves a pre-existing destination byte-for-byte.
        const QString sentinel = dir.filePath(QStringLiteral("sentinel.wav"));
        {
            QFile f(sentinel);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("SENTINEL");
        }
        ExportOptions cancel;
        cancel.destination = sentinel;
        cancel.startSample = 0;
        cancel.frames = 2400;
        cancel.format = ExportFormat::Wav;
        cancel.bitDepth = 16;
        std::atomic<bool> flag{true};
        const ExportResult rc = runExport(p, cancel, &flag);
        QVERIFY(rc.cancelled);
        QFile f(sentinel);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("SENTINEL"));

        // Mid-render cancellation (from the progress callback) leaves no file.
        ExportOptions mid;
        mid.destination = dir.filePath(QStringLiteral("mid.wav"));
        mid.startSample = 0;
        mid.frames = 2400;
        mid.format = ExportFormat::Wav;
        mid.bitDepth = 16;
        std::atomic<bool> flag2{false};
        const ExportResult rm = runExport(p, mid, &flag2, [&flag2](const ExportProgress&) {
            flag2.store(true);
        });
        QVERIFY(rm.cancelled);
        QVERIFY(!QFileInfo(mid.destination).exists());
    }

    void exportStreamingUnderrunCannotAlterPcm()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.05, 48000, 2));
        const ses::core::Project p = makeExportProject(wav, 2400);

        // Live ring is empty (underrun): playback over it is silence.
        ses::core::StreamingCache scache;
        auto ring = std::make_shared<ses::core::StreamingRing>(8192);
        ring->setTotalFrames(2400);
        auto sm = std::make_shared<ses::core::StreamingMedia>();
        sm->ring = ring;
        sm->sampleRate = 48000;
        sm->totalFrames = 2400;
        scache.insert(wav, sm);
        ses::core::RenderPlanBuilder liveBuilder(nullptr, &scache);
        bool ok = false;
        const auto livePlan = liveBuilder.build(p, &ok);
        QVERIFY(ok);
        QVERIFY(!livePlan.clips.isEmpty());
        QVERIFY(livePlan.clips.first().stream != nullptr); // ring path taken
        PlanMixer liveMixer;
        liveMixer.snapAb(0.0f, PlanMixer::AbMode::Crossfade);
        std::vector<float> live(256 * 2, 7.0f);
        liveMixer.render(livePlan, 0, 256, live.data());
        QVERIFY(std::all_of(live.begin(), live.end(), [](float v) { return v == 0.0f; }));
        QVERIFY(liveMixer.takeUnderruns() > 0);

        // Export decodes independently: tone, not silence, equalling the arena path.
        ExportOptions opts;
        opts.destination = dir.filePath(QStringLiteral("out.wav"));
        opts.startSample = 0;
        opts.frames = 256;
        opts.format = ExportFormat::Wav;
        opts.bitDepth = 32;
        QVERIFY(runExport(p, opts).ok);
        const auto got = readFloatFile(opts.destination);
        QCOMPARE(got.size(), live.size());
        QVERIFY(std::any_of(got.begin(), got.end(), [](float v) { return v != 0.0f; }));
        QVERIFY(!std::equal(got.begin(), got.end(), live.begin())); // underrun did not leak
    }

    void exportWorkerReportsProgressAndFinishes()
    {
        // TSan: skipped — a QThreadPool start after the decode pool's workers
        // have churned trips libtsan's thread-registry CHECK
        // (sanitizer_thread_registry.cpp:186), reproduced with a 25-line pure
        // Qt program on GCC 16 (see devicePlaysPublishedPlanThroughCallback).
        // The async worker path is covered natively (ctest); runExport itself
        // (decode, render, file IO) runs under TSan via the sync tests above.
#if defined(__SANITIZE_THREAD__)
        QSKIP("QThreadPool thread-registry artifact (see note above)");
#else
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.filePath(QStringLiteral("tone.wav"));
        QVERIFY(ses::core::writeTestWav(wav, 0.05, 48000, 2));
        const ses::core::Project p = makeExportProject(wav, 2400);
        ExportOptions opts;
        opts.destination = dir.filePath(QStringLiteral("out.wav"));
        opts.startSample = 0;
        opts.frames = 2400;
        opts.format = ExportFormat::Wav;
        opts.bitDepth = 16;
        ExportWorker worker(p, opts);
        QSignalSpy progressSpy(&worker, &ExportWorker::progress);
        QSignalSpy finishedSpy(&worker, &ExportWorker::finished);
        QVERIFY(progressSpy.isValid());
        QVERIFY(finishedSpy.isValid());
        worker.start();
        QTRY_VERIFY(finishedSpy.count() == 1);
        QVERIFY(progressSpy.count() >= 1);
        const auto r = qvariant_cast<ExportResult>(finishedSpy.at(0).at(0));
        QVERIFY(r.ok);
        QCOMPARE(r.destination, opts.destination);
        QCOMPARE(r.frames, int64_t(2400));
        int64_t lastFrames = 0;
        qint64 lastBytes = 0;
        for (const auto& call : progressSpy) {
            const auto pr = qvariant_cast<ExportProgress>(call.at(0));
            QVERIFY(pr.framesDone >= lastFrames); // never moves backward
            QVERIFY(pr.bytesWritten >= lastBytes);
            QVERIFY(pr.framesDone <= pr.framesTotal);
            lastFrames = pr.framesDone;
            lastBytes = pr.bytesWritten;
        }
        QVERIFY(QFileInfo(opts.destination).exists());
#endif
    }

};

QTEST_GUILESS_MAIN(TestEngineCore)
#include "tst_engine.moc"