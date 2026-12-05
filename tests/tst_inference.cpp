#include "inference/abi/Runtime.h"
#include "inference/Catalog.h"

#if defined(SES_HAS_AUDIOCPP)
#include "inference/abi/Handles.h"
#include "inference/abi/Vad.h"
#endif

#include <QtTest>
#include <QFileInfo>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

using namespace ses::inference;
using namespace ses::inference::abi;

#if defined(SES_HAS_AUDIOCPP)
namespace {

// The no-download fixtures come from the audio.cpp tree that this build links
// against: the bundled framework model and the upstream speech sample. Env
// overrides let an archive-based build point elsewhere; when neither is
// present the tests skip instead of pretending to pass.
struct VadFixture {
    bool available = false;
    QString modelDir;
    QString sampleWav;
    std::vector<float> samples;
    size_t frames = 0;
    int sampleRate = 0;
    int channels = 0;

    static VadFixture resolve()
    {
        VadFixture fx;
        fx.modelDir = qEnvironmentVariable("SES_VAD_MODEL_DIR",
                                            QStringLiteral(SES_VAD_MODEL_DIR_DEFAULT));
        fx.sampleWav = qEnvironmentVariable("SES_VAD_SAMPLE_WAV",
                                             QStringLiteral(SES_VAD_SAMPLE_WAV_DEFAULT));
        if (fx.modelDir.isEmpty() || fx.sampleWav.isEmpty())
            return fx;
        if (!QFileInfo::exists(fx.modelDir) || !QFileInfo::exists(fx.sampleWav))
            return fx;
        if (!loadWav16Bit(fx.sampleWav, &fx))
            return fx;
        fx.available = true;
        return fx;
    }

private:
    // Minimal 16-bit PCM WAV reader for the fixture: the C ABI takes float PCM
    // and has no opinion on containers.
    static bool loadWav16Bit(const QString& path, VadFixture* out)
    {
        std::ifstream file(path.toStdString(), std::ios::binary);
        if (!file)
            return false;
        char header[12];
        if (!file.read(header, sizeof(header))
            || std::memcmp(header, "RIFF", 4) != 0
            || std::memcmp(header + 8, "WAVE", 4) != 0)
            return false;

        int channels = 0;
        int sampleRate = 0;
        size_t dataFrames = 0;
        std::vector<char> data;
        while (file) {
            char chunkHeader[8];
            if (!file.read(chunkHeader, sizeof(chunkHeader)))
                break;
            const auto readU32 = [](const unsigned char* p) {
                return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8)
                    | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
            };
            const unsigned char* uch = reinterpret_cast<const unsigned char*>(chunkHeader);
            const std::uint32_t size = readU32(uch + 4);
            if (std::memcmp(chunkHeader, "fmt ", 4) == 0) {
                char fmt[16];
                if (size < sizeof(fmt) || !file.read(fmt, sizeof(fmt)))
                    return false;
                const unsigned char* uf = reinterpret_cast<const unsigned char*>(fmt);
                channels = static_cast<std::uint16_t>(uf[2])
                    | (static_cast<std::uint16_t>(uf[3]) << 8);
                sampleRate = static_cast<int>(readU32(uf + 4));
                if (size > sizeof(fmt))
                    file.seekg(static_cast<std::streamoff>(size - sizeof(fmt)), std::ios::cur);
            } else if (std::memcmp(chunkHeader, "data", 4) == 0) {
                data.resize(size);
                if (!file.read(data.data(), static_cast<std::streamsize>(size)))
                    return false;
                dataFrames = size / (2 * size_t(qMax(1, channels)));
                break;
            } else {
                file.seekg(static_cast<std::streamoff>(size + (size & 1u)), std::ios::cur);
            }
        }
        if (data.empty() || channels < 1 || sampleRate <= 0)
            return false;

        out->channels = channels;
        out->sampleRate = sampleRate;
        out->frames = dataFrames;
        out->samples.resize(dataFrames * size_t(channels));
        for (size_t i = 0; i < out->samples.size(); ++i) {
            const unsigned char* p = reinterpret_cast<const unsigned char*>(data.data()) + i * 2;
            const std::int16_t pcm = std::int16_t(p[0]) | (std::int16_t(unsigned(p[1]) << 8));
            out->samples[i] = float(pcm) / 32768.0f;
        }
        return true;
    }
};

struct SegmentSet {
    std::vector<std::int64_t> start;
    std::vector<std::int64_t> end;

    bool sameAs(const SegmentSet& other) const
    {
        return start == other.start && end == other.end;
    }
};

} // namespace
#endif // SES_HAS_AUDIOCPP

class InferenceAbiTest final : public QObject {
    Q_OBJECT

private slots:
    void acceptsSameMajorAbi()
    {
        const auto expected = (0u << 16) | (3u << 8);
        const auto olderMinor = (0u << 16) | (2u << 8) | 7u;
        const auto newerMinor = (0u << 16) | (4u << 8);

        QVERIFY(hasCompatibleMajor(expected, expected));
        QVERIFY(hasCompatibleMajor(expected, olderMinor));
        QVERIFY(hasCompatibleMajor(expected, newerMinor));
    }

    void rejectsDifferentMajorAbi()
    {
        const auto expected = (0u << 16) | (3u << 8);
        const auto incompatible = (1u << 16) | (3u << 8);

        QVERIFY(!hasCompatibleMajor(expected, incompatible));
    }

    void gatesOptionalSymbolsByRuntimeMinor()
    {
        const auto abi02 = (0u << 16) | (2u << 8);
        const auto abi03 = (0u << 16) | (3u << 8);
        const auto wrongMajor = (1u << 16) | (9u << 8);

        QVERIFY(supportsFeature(abi02, OptionalFeature::RequestOptionArrays));
        QVERIFY(!supportsFeature(abi02, OptionalFeature::LogCallback));
        QVERIFY(supportsFeature(abi03, OptionalFeature::LogCallback));
        QVERIFY(!supportsFeature(wrongMajor, OptionalFeature::LogCallback));
    }

    void reportsRuntimeConfiguration()
    {
        const RuntimeInfo runtime = inspectRuntime();
#if defined(SES_HAS_AUDIOCPP)
        QVERIFY(runtime.linked);
        QVERIFY2(runtime.compatible, qPrintable(runtime.message));
        QVERIFY(!runtime.message.isEmpty());
#else
        QVERIFY(!runtime.linked);
        QVERIFY(!runtime.compatible);
        QVERIFY(runtime.message.contains(QStringLiteral("not configured")));
#endif
    }

    void catalogUsesPinnedBuildTargets()
    {
        const auto& entries = ses::inference::catalog();
        bool foundNiagara = false;
        bool foundSenseVoice = false;
        bool foundPocketTts = false;
        bool foundSanotts = false;
        bool foundMagenta = false;
        bool foundTinyVoca = false;
        for (const auto& entry : entries) {
            foundNiagara |= entry.packageId == QStringLiteral("niagara_19m_f32")
                && entry.buildTargetId == QStringLiteral("niagara_asr");
            foundSenseVoice |= entry.packageId == QStringLiteral("sensevoice_small_q8")
                && entry.buildTargetId == QStringLiteral("sense_asr");
            foundPocketTts |= entry.packageId
                == QStringLiteral("pocket_tts_small_english_2m_f32")
                && entry.buildTargetId == QStringLiteral("pocket_tts_small");
            foundSanotts |= entry.packageId == QStringLiteral("sanotts_tr_orig")
                && entry.buildTargetId == QStringLiteral("sanotts");
            foundMagenta |= entry.packageId == QStringLiteral("magenta_realtime_2_small_f16")
                && entry.buildTargetId == QStringLiteral("magenta_realtime_2");
            foundTinyVoca |= entry.buildTargetId == QStringLiteral("tiny_voca");
        }
        QVERIFY(foundNiagara);
        QVERIFY(foundSenseVoice);
        QVERIFY(foundPocketTts);
        QVERIFY(foundSanotts);
        QVERIFY(foundMagenta);
        QVERIFY(!foundTinyVoca);
    }

#if defined(SES_HAS_AUDIOCPP)
private slots:
    // The bundled, no-download Silero VAD path through the linked C ABI:
    // registry → model → offline session → borrowed-output copies. This is the
    // P5 acceptance gate and needs no model download and no network.
    void sileroVadOfflineAbiContract()
    {
        const VadFixture fx = VadFixture::resolve();
        if (!fx.available)
            QSKIP("bundled silero_vad weights or the speech fixture are absent in this configuration");

        // Freeing NULL is documented as a no-op; cleanup paths rely on it.
        audiocpp_registry_free(nullptr);
        audiocpp_model_free(nullptr);
        audiocpp_session_free(nullptr);
        audiocpp_result_free(nullptr);
        audiocpp_request_free(nullptr);
        audiocpp_options_free(nullptr);
        audiocpp_event_free(nullptr);

        RegistryHandle registry;
        {
            audiocpp_registry* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_registry_create(nullptr, &raw)).code, ErrCode::None);
            QVERIFY(raw != nullptr);
            registry.reset(raw);
        }

        // The registry knows silero_vad and reports out-of-range and NULL-out
        // misuse instead of crashing.
        const size_t families = audiocpp_registry_family_count(registry.get());
        QVERIFY(families > 0);
        bool foundSilero = false;
        for (size_t i = 0; i < families; ++i) {
            const char* family = nullptr;
            QCOMPARE(mapStatus(audiocpp_registry_family(registry.get(), i, &family)).code, ErrCode::None);
            if (family && std::strcmp(family, "silero_vad") == 0)
                foundSilero = true;
        }
        QVERIFY(foundSilero);
        QCOMPARE(mapStatus(audiocpp_registry_family(registry.get(), families, nullptr)).code,
                 ErrCode::InvalidArgument);
        QCOMPARE(mapStatus(audiocpp_registry_family(registry.get(), 0, nullptr)).code,
                 ErrCode::InvalidArgument);

        // An unknown family is reported as such, never as a generic failure.
        {
            audiocpp_model_config bogus{};
            bogus.family_hint = "no_such_family";
            audiocpp_model* raw = nullptr;
            const Error error = mapStatus(
                audiocpp_model_load(registry.get(), fx.modelDir.toUtf8().constData(),
                                    &bogus, nullptr, &raw));
            QCOMPARE(error.code, ErrCode::UnsupportedFamily);
            QVERIFY(!error.message.isEmpty());
            QCOMPARE(raw, nullptr);
        }

        ModelHandle model;
        {
            audiocpp_model_config config{};
            config.family_hint = "silero_vad";
            audiocpp_model* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_model_load(registry.get(), fx.modelDir.toUtf8().constData(),
                                                   &config, nullptr, &raw)).code, ErrCode::None);
            QVERIFY(raw != nullptr);
            model.reset(raw);
        }
        QVERIFY(std::strcmp(audiocpp_model_family(model.get()), "silero_vad") == 0);
        QVERIFY(audiocpp_model_description(model.get()) != nullptr);
        QVERIFY(audiocpp_model_supports(model.get(), "vad", "offline"));
        QVERIFY(audiocpp_model_supports(model.get(), "vad", "streaming"));
        QVERIFY(!audiocpp_model_supports(model.get(), "tts", "offline"));

        // Task tokens are validated against the ABI vocabulary before any
        // capability check.
        QVERIFY(isKnownTaskToken("vad"));
        QVERIFY(!isKnownTaskToken("nonsense"));

        const audiocpp_backend_config backend = cpuBackend(2);
        SessionHandle session;
        {
            audiocpp_session* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_session_create(model.get(), "vad", "offline", &backend,
                                                       nullptr, &raw)).code, ErrCode::None);
            QVERIFY(raw != nullptr);
            session.reset(raw);
        }

        auto runOnce = [&](SegmentSet* out) {
            RequestHandle request(audiocpp_request_create());
            QVERIFY(request != nullptr);
            QCOMPARE(mapStatus(audiocpp_request_set_audio(request.get(), fx.samples.data(),
                                                         fx.frames, fx.sampleRate,
                                                         fx.channels)).code, ErrCode::None);
            ResultHandle result;
            {
                audiocpp_result* raw = nullptr;
                QCOMPARE(mapStatus(audiocpp_session_run(session.get(), request.get(), &raw)).code,
                         ErrCode::None);
                QVERIFY(raw != nullptr);
                result.reset(raw);
            }

            // Copy the borrowed segments before the producer is freed.
            out->start.clear();
            out->end.clear();
            const size_t count = audiocpp_result_segment_count(result.get());
            for (size_t i = 0; i < count; ++i) {
                std::int64_t start = -1;
                std::int64_t end = -1;
                float confidence = -1.0f;
                const char* text = nullptr;
                QCOMPARE(mapStatus(audiocpp_result_segment(result.get(), i, &start, &end,
                                                           &confidence, &text)).code, ErrCode::None);
                QVERIFY(start >= 0 && end >= start);
                QVERIFY(end <= std::int64_t(fx.frames));
                QVERIFY(text != nullptr); // absent reads as "", never NULL
                out->start.push_back(start);
                out->end.push_back(end);
            }
            // Out-of-range access is reported, not crashed.
            QCOMPARE(audiocpp_result_segment(result.get(), count, nullptr, nullptr, nullptr, nullptr),
                     AUDIOCPP_ERR_OUT_OF_RANGE);
            // A VAD result carries no audio; NOT_AVAILABLE, not a crash.
            QCOMPARE(audiocpp_result_audio(result.get(), nullptr, nullptr, nullptr, nullptr),
                     AUDIOCPP_ERR_NOT_AVAILABLE);

            // The copies outlive the producer.
            result.reset();
            request.reset();
            QVERIFY(!out->start.empty());
        };

        SegmentSet first;
        SegmentSet second;
        runOnce(&first);
        runOnce(&second);
        QVERIFY(!first.start.empty());
        QVERIFY(first.sameAs(second)); // session reuse is the reason to embed

        // Handles keep their parents alive: freeing the model and the registry
        // out of order leaves the session usable, and only then is it freed.
        model.reset();
        registry.reset();
        SegmentSet afterFree;
        runOnce(&afterFree);
        QVERIFY(first.sameAs(afterFree));
        session.reset();
    }

    // The pull-based streaming surface over the same bundled model: policy,
    // push chunks, copied events, final result, and the offline/streaming
    // refusal semantics.
    void sileroVadStreamingAbiContract()
    {
        const VadFixture fx = VadFixture::resolve();
        if (!fx.available)
            QSKIP("bundled silero_vad weights or the speech fixture are absent in this configuration");

        RegistryHandle registry;
        {
            audiocpp_registry* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_registry_create(nullptr, &raw)).code, ErrCode::None);
            registry.reset(raw);
        }
        ModelHandle model;
        {
            audiocpp_model_config config{};
            config.family_hint = "silero_vad";
            audiocpp_model* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_model_load(registry.get(), fx.modelDir.toUtf8().constData(),
                                                   &config, nullptr, &raw)).code, ErrCode::None);
            model.reset(raw);
        }
        QVERIFY(model != nullptr);

        const audiocpp_backend_config backend = cpuBackend(2);
        SessionHandle stream;
        {
            audiocpp_session* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_session_create(model.get(), "vad", "streaming", &backend,
                                                       nullptr, &raw)).code, ErrCode::None);
            stream.reset(raw);
        }

        audiocpp_stream_input_kind input = AUDIOCPP_STREAM_INPUT_NONE;
        std::int64_t chunkSamples = 0;
        double chunkSeconds = 0.0;
        QCOMPARE(mapStatus(audiocpp_stream_policy(stream.get(), &input, nullptr,
                                                  &chunkSamples, &chunkSeconds)).code,
                 ErrCode::None);
        QCOMPARE(input, AUDIOCPP_STREAM_INPUT_AUDIO_CHUNKS);
        QVERIFY(chunkSamples > 0);
        // The seconds field is optional: Silero declares a chunk size in
        // samples but no preferred chunk duration, so 0 is a valid answer.

        QCOMPARE(mapStatus(audiocpp_stream_start(stream.get(), nullptr)).code, ErrCode::None);

        size_t activityEvents = 0;
        std::vector<VadActivity> activity;
        std::vector<VadSegment> eventSegments;
        for (size_t offset = 0; offset + size_t(chunkSamples) <= fx.frames;
             offset += size_t(chunkSamples)) {
            EventHandle event;
            {
                audiocpp_event* raw = nullptr;
                QCOMPARE(mapStatus(audiocpp_stream_push(stream.get(), fx.samples.data() + offset,
                                                        size_t(chunkSamples), fx.sampleRate,
                                                        fx.channels, std::int64_t(offset),
                                                        &raw)).code, ErrCode::None);
                event.reset(raw);
            }
            if (event) {
                const size_t count = audiocpp_event_voice_activity_count(event.get());
                for (size_t i = 0; i < count; ++i) {
                    audiocpp_voice_activity_kind kind = AUDIOCPP_VOICE_ACTIVITY_SPEECH_SEGMENT;
                    std::int64_t sample = -1;
                    float probability = -1.0f;
                    QCOMPARE(mapStatus(audiocpp_event_voice_activity(event.get(), i, &kind,
                                                                     &sample, &probability)).code,
                             ErrCode::None);
                    QVERIFY(kind == AUDIOCPP_VOICE_ACTIVITY_SPEECH_START
                            || kind == AUDIOCPP_VOICE_ACTIVITY_SPEECH_END
                            || kind == AUDIOCPP_VOICE_ACTIVITY_SPEECH_SEGMENT);
                    QVERIFY(probability >= 0.0f && probability <= 1.0f);
                    activity.push_back(VadActivity{
                        kind == AUDIOCPP_VOICE_ACTIVITY_SPEECH_START
                            ? VadActivity::Kind::SpeechStart
                            : kind == AUDIOCPP_VOICE_ACTIVITY_SPEECH_END
                                ? VadActivity::Kind::SpeechEnd
                                : VadActivity::Kind::SpeechSegment,
                        sample, probability});
                }
                activityEvents += count;
                QCOMPARE(audiocpp_event_voice_activity(event.get(), count, nullptr, nullptr, nullptr),
                         AUDIOCPP_ERR_OUT_OF_RANGE);

                // An event reads through the result accessors. The view is
                // owned by the event: freeing it must be a no-op and leave the
                // event usable, and the segments read from it are copied
                // before the event is freed.
                const audiocpp_result* view = audiocpp_event_as_result(event.get());
                QVERIFY(view != nullptr);
                const size_t before = audiocpp_result_segment_count(view);
                for (size_t i = 0; i < before; ++i) {
                    std::int64_t start = 0;
                    std::int64_t end = 0;
                    float confidence = 0.0f;
                    const char* text = nullptr;
                    QCOMPARE(mapStatus(audiocpp_result_segment(view, i, &start, &end,
                                                               &confidence, &text)).code,
                             ErrCode::None);
                    eventSegments.push_back(VadSegment{start, end});
                }
                audiocpp_result_free(const_cast<audiocpp_result*>(view));
                QCOMPARE(audiocpp_result_segment_count(view), before);
            }

            // Anything the family queued itself is drained; an empty queue is
            // AUDIOCPP_OK, not an error.
            for (;;) {
                audiocpp_event* raw = nullptr;
                QCOMPARE(mapStatus(audiocpp_stream_next_event(stream.get(), &raw)).code,
                         ErrCode::None);
                if (!raw)
                    break;
                EventHandle queued(raw);
                activityEvents += audiocpp_event_voice_activity_count(queued.get());
            }
        }

        ResultHandle finalResult;
        {
            audiocpp_result* raw = nullptr;
            QCOMPARE(mapStatus(audiocpp_stream_finish(stream.get(), &raw)).code, ErrCode::None);
            QVERIFY(raw != nullptr);
            finalResult.reset(raw);
        }
        std::vector<VadSegment> finalSegments;
        {
            // Copy the borrowed segments before the producer is freed.
            const size_t count = audiocpp_result_segment_count(finalResult.get());
            for (size_t i = 0; i < count; ++i) {
                std::int64_t start = 0;
                std::int64_t end = 0;
                float confidence = 0.0f;
                const char* text = nullptr;
                QCOMPARE(mapStatus(audiocpp_result_segment(finalResult.get(), i, &start, &end,
                                                           &confidence, &text)).code, ErrCode::None);
                finalSegments.push_back(VadSegment{start, end});
            }
            finalResult.reset();
        }

        // The streaming and offline algorithms differ, so what is asserted is
        // that the pull-based surface behaved over real speech audio.
        QVERIFY(activityEvents > 0 || !finalSegments.empty() || !eventSegments.empty());
        for (const VadActivity& entry : activity)
            QVERIFY(entry.probability >= 0.0f && entry.probability <= 1.0f);

        // A streaming session refuses the offline entry point.
        {
            audiocpp_result* raw = nullptr;
            QCOMPARE(audiocpp_session_run(stream.get(), nullptr, &raw),
                     AUDIOCPP_ERR_NOT_AVAILABLE);
            QCOMPARE(raw, nullptr);
        }

        QCOMPARE(mapStatus(audiocpp_stream_reset(stream.get())).code, ErrCode::None);
        stream.reset();
        model.reset();
        registry.reset();
    }

    // The SileroVad driver over the wrappers: load, offline and streaming
    // runs, failure reporting, and closed-stream refusal.
    void vadDriverRunsOfflineAndStreaming()
    {
        const VadFixture fx = VadFixture::resolve();
        if (!fx.available)
            QSKIP("bundled silero_vad weights or the speech fixture are absent in this configuration");

        // A missing model directory is a reported error, not a crash, and the
        // value stays inert.
        {
            Error error;
            SileroVad absent = SileroVad::load(QStringLiteral("/no/such/vad/dir"), 2, &error);
            QVERIFY(!absent.isValid());
            QVERIFY(!error.ok());
            QCOMPARE(error.code, ErrCode::ModelLoadFailed);
        }

        Error loadError;
        SileroVad vad = SileroVad::load(fx.modelDir, 2, &loadError);
        QVERIFY2(loadError.ok(), qPrintable(loadError.message));
        QVERIFY(vad.isValid());

        std::vector<VadSegment> offline;
        QCOMPARE(vad.runOffline(fx.samples.data(), fx.frames, fx.sampleRate, fx.channels,
                                &offline).code, ErrCode::None);
        QVERIFY(!offline.empty());
        for (const VadSegment& segment : offline) {
            QVERIFY(segment.startSample >= 0);
            QVERIFY(segment.endSample >= segment.startSample);
            QVERIFY(segment.endSample <= std::int64_t(fx.frames));
        }

        // A second offline run through a fresh session agrees with the first:
        // the driver never shares state between runs.
        std::vector<VadSegment> again;
        QCOMPARE(vad.runOffline(fx.samples.data(), fx.frames, fx.sampleRate, fx.channels,
                                &again).code, ErrCode::None);
        QCOMPARE(again.size(), offline.size());
        for (size_t i = 0; i < offline.size(); ++i) {
            QCOMPARE(again[i].startSample, offline[i].startSample);
            QCOMPARE(again[i].endSample, offline[i].endSample);
        }

        SileroVad::Stream stream;
        QCOMPARE(vad.openStream(&stream).code, ErrCode::None);
        QVERIFY(stream.isOpen());

        VadStreamPolicy policy;
        QCOMPARE(stream.start(&policy).code, ErrCode::None);
        QVERIFY(policy.preferredChunkSamples > 0);

        std::vector<VadActivity> activity;
        std::vector<VadSegment> eventSegments;
        const std::int64_t chunk = policy.preferredChunkSamples;
        for (std::int64_t offset = 0;
             offset + chunk <= std::int64_t(fx.frames); offset += chunk) {
            QCOMPARE(stream.push(fx.samples.data() + size_t(offset), size_t(chunk),
                                 fx.sampleRate, fx.channels, offset, &activity,
                                 &eventSegments).code, ErrCode::None);
        }
        for (const VadActivity& entry : activity)
            QVERIFY(entry.probability >= 0.0f && entry.probability <= 1.0f);

        std::vector<VadSegment> finalSegments;
        QCOMPARE(stream.finish(&finalSegments).code, ErrCode::None);
        QVERIFY(activity.size() + finalSegments.size() + eventSegments.size() > 0);

        // A reset stream can run again.
        QCOMPARE(stream.reset().code, ErrCode::None);
        QCOMPARE(stream.start(nullptr).code, ErrCode::None);
        std::vector<VadActivity> rerunActivity;
        QCOMPARE(stream.push(fx.samples.data(), size_t(chunk), fx.sampleRate, fx.channels,
                             0, &rerunActivity, nullptr).code, ErrCode::None);
        QCOMPARE(stream.finish(nullptr).code, ErrCode::None);

        // Refusals are honest: the driver requires a model and an open stream.
        {
            SileroVad::Stream closed;
            QCOMPARE(closed.start(nullptr).code, ErrCode::InvalidArgument);
            QCOMPARE(closed.push(fx.samples.data(), 16, fx.sampleRate, fx.channels, 0,
                                 nullptr, nullptr).code, ErrCode::InvalidArgument);
            QCOMPARE(closed.finish(nullptr).code, ErrCode::InvalidArgument);
            QCOMPARE(closed.reset().code, ErrCode::InvalidArgument);
        }
        {
            SileroVad inert;
            SileroVad::Stream inertStream;
            QCOMPARE(inert.openStream(&inertStream).code, ErrCode::InvalidArgument);
            std::vector<VadSegment> none;
            QCOMPARE(inert.runOffline(fx.samples.data(), fx.frames, fx.sampleRate, fx.channels,
                                      &none).code, ErrCode::InvalidArgument);
        }
    }
#endif // SES_HAS_AUDIOCPP
};

QTEST_GUILESS_MAIN(InferenceAbiTest)
#include "tst_inference.moc"
