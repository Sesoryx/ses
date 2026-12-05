#include "inference/abi/Vad.h"

#if defined(SES_HAS_AUDIOCPP)
#include <audiocpp.h>

namespace ses::inference::abi {

namespace {

constexpr const char* kSileroFamily = "silero_vad";
constexpr const char* kVadTask = "vad";
constexpr const char* kModeOffline = "offline";
constexpr const char* kModeStreaming = "streaming";

int clampThreads(int threads)
{
    // DESIGN §7.3: host threads are clamped to physical cores minus two,
    // between one and eight. The driver only enforces the range; the caller
    // decides the value.
    if (threads < 1)
        return 1;
    if (threads > 8)
        return 8;
    return threads;
}

VadActivity::Kind mapActivityKind(audiocpp_voice_activity_kind kind)
{
    switch (kind) {
    case AUDIOCPP_VOICE_ACTIVITY_SPEECH_START:
        return VadActivity::Kind::SpeechStart;
    case AUDIOCPP_VOICE_ACTIVITY_SPEECH_END:
        return VadActivity::Kind::SpeechEnd;
    case AUDIOCPP_VOICE_ACTIVITY_SPEECH_SEGMENT:
    default:
        return VadActivity::Kind::SpeechSegment;
    }
}

// Copies every segment of a result (or an event's borrowed result view) into
// owned storage. This is the borrowed-output contract in one place: the view
// dies with its producer, so nothing that outlives it may point into it.
void copySegments(const audiocpp_result* result, std::vector<VadSegment>* out)
{
    if (!out)
        return;
    const size_t count = audiocpp_result_segment_count(result);
    out->reserve(out->size() + count);
    for (size_t i = 0; i < count; ++i) {
        std::int64_t start = 0;
        std::int64_t end = 0;
        float confidence = 0.0f;
        const char* text = nullptr;
        if (audiocpp_result_segment(result, i, &start, &end, &confidence, &text)
            != AUDIOCPP_OK) {
            continue; // a malformed entry is skipped, never invented
        }
        out->push_back(VadSegment{start, end});
    }
}

// Copies the voice-activity entries of one event into owned storage.
void copyActivity(const audiocpp_event* event, std::vector<VadActivity>* out)
{
    if (!out)
        return;
    const size_t count = audiocpp_event_voice_activity_count(event);
    out->reserve(out->size() + count);
    for (size_t i = 0; i < count; ++i) {
        audiocpp_voice_activity_kind kind = AUDIOCPP_VOICE_ACTIVITY_SPEECH_SEGMENT;
        std::int64_t sample = 0;
        float probability = 0.0f;
        if (audiocpp_event_voice_activity(event, i, &kind, &sample, &probability)
            != AUDIOCPP_OK) {
            continue;
        }
        out->push_back(VadActivity{mapActivityKind(kind), sample, probability});
    }
}

} // namespace

SileroVad SileroVad::load(const QString& modelDir, int threads, Error* error)
{
    auto fail = [error](Error e) {
        if (error)
            *error = std::move(e);
        return SileroVad{};
    };

    if (!isKnownTaskToken(kVadTask))
        return fail(Error::make(ErrCode::NotAvailable,
                                QStringLiteral("This audio.cpp build does not serve the vad task.")));

    RegistryHandle registry;
    audiocpp_registry* rawRegistry = nullptr;
    if (Error e = mapStatus(audiocpp_registry_create(nullptr, &rawRegistry)); !e.ok())
        return fail(std::move(e));
    registry.reset(rawRegistry);

    audiocpp_model* rawModel = nullptr;
    audiocpp_model_config config{};
    config.family_hint = kSileroFamily;
    const QByteArray pathUtf8 = modelDir.toUtf8();
    if (Error e = mapStatus(audiocpp_model_load(registry.get(), pathUtf8.constData(),
                                                &config, nullptr, &rawModel));
        !e.ok()) {
        return fail(std::move(e));
    }
    ModelHandle model(rawModel);

    if (!audiocpp_model_supports(model.get(), kVadTask, kModeOffline)
        || !audiocpp_model_supports(model.get(), kVadTask, kModeStreaming)) {
        return fail(Error::make(ErrCode::NotAvailable,
                                QStringLiteral("The loaded VAD model does not advertise both offline and streaming vad.")));
    }

    if (error)
        *error = Error::success();
    return SileroVad(std::move(registry), std::move(model), threads);
}

SileroVad::SileroVad(RegistryHandle registry, ModelHandle model, int threads)
    : registry_(std::move(registry))
    , model_(std::move(model))
    , threads_(clampThreads(threads))
{
}

Error SileroVad::runOffline(const float* samples, size_t frames, int sampleRate,
                            int channels, std::vector<VadSegment>* outSegments)
{
    if (!isValid() || !samples || frames == 0 || !outSegments)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::runOffline called without a model, samples, or output."));

    outSegments->clear();

    const audiocpp_backend_config backend = cpuBackend(threads_);

    SessionHandle session;
    {
        audiocpp_session* rawSession = nullptr;
        if (Error e = mapStatus(audiocpp_session_create(model_.get(), kVadTask, kModeOffline,
                                                        &backend, nullptr, &rawSession));
            !e.ok())
            return e;
        session.reset(rawSession);
    }

    RequestHandle request(audiocpp_request_create());
    if (Error e = mapStatus(audiocpp_request_set_audio(request.get(), samples, frames,
                                                       sampleRate, channels));
        !e.ok())
        return e;

    ResultHandle result;
    {
        audiocpp_result* rawResult = nullptr;
        if (Error e = mapStatus(audiocpp_session_run(session.get(), request.get(), &rawResult));
            !e.ok())
            return e;
        result.reset(rawResult);
    }

    // Copy the borrowed segments before the producer is freed.
    copySegments(result.get(), outSegments);
    return Error::success();
}

SileroVad::Stream::Stream(SessionHandle session)
    : session_(std::move(session))
{
}

Error SileroVad::openStream(Stream* outStream)
{
    if (!outStream)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::openStream called without an output."));
    if (!isValid())
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::openStream called without a model."));

    const audiocpp_backend_config backend = cpuBackend(threads_);
    audiocpp_session* rawSession = nullptr;
    if (Error e = mapStatus(audiocpp_session_create(model_.get(), kVadTask, kModeStreaming,
                                                    &backend, nullptr, &rawSession));
        !e.ok())
        return e;
    *outStream = Stream(SessionHandle(rawSession));
    return Error::success();
}

Error SileroVad::Stream::start(VadStreamPolicy* policy)
{
    if (!session_)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::Stream used while closed."));

    audiocpp_stream_input_kind input = AUDIOCPP_STREAM_INPUT_NONE;
    audiocpp_stream_output_kind output = AUDIOCPP_STREAM_OUTPUT_FINAL_RESULT;
    std::int64_t chunkSamples = 0;
    double chunkSeconds = 0.0;
    if (Error e = mapStatus(audiocpp_stream_policy(session_.get(), &input, &output,
                                                   &chunkSamples, &chunkSeconds));
        !e.ok())
        return e;
    if (input != AUDIOCPP_STREAM_INPUT_AUDIO_CHUNKS)
        return Error::make(ErrCode::NotAvailable,
                           QStringLiteral("The vad stream does not consume audio chunks."));

    if (policy) {
        policy->preferredChunkSamples = chunkSamples;
        policy->preferredChunkSeconds = chunkSeconds;
    }

    return mapStatus(audiocpp_stream_start(session_.get(), nullptr));
}

Error SileroVad::Stream::push(const float* samples, size_t frames, int sampleRate,
                              int channels, std::int64_t startSample,
                              std::vector<VadActivity>* outActivity,
                              std::vector<VadSegment>* outSegments)
{
    if (!session_)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::Stream used while closed."));

    EventHandle event;
    {
        audiocpp_event* rawEvent = nullptr;
        if (Error e = mapStatus(audiocpp_stream_push(session_.get(), samples, frames,
                                                     sampleRate, channels, startSample,
                                                     &rawEvent));
            !e.ok())
            return e;
        event.reset(rawEvent);
    }

    // A NULL event is AUDIOCPP_OK, not an error: this chunk produced nothing.
    if (event) {
        copyActivity(event.get(), outActivity);
        if (outSegments) {
            // An event reads through the result accessors; the view is owned
            // by the event and dies with it, so copy before the free.
            copySegments(audiocpp_event_as_result(event.get()), outSegments);
        }
        event.reset();
    }

    // Drain anything the family queued itself. An empty queue is AUDIOCPP_OK.
    for (;;) {
        audiocpp_event* rawQueued = nullptr;
        if (Error e = mapStatus(audiocpp_stream_next_event(session_.get(), &rawQueued));
            !e.ok())
            return e;
        if (!rawQueued)
            break;
        EventHandle queued(rawQueued);
        copyActivity(queued.get(), outActivity);
        if (outSegments)
            copySegments(audiocpp_event_as_result(queued.get()), outSegments);
    }

    return Error::success();
}

Error SileroVad::Stream::finish(std::vector<VadSegment>* outSegments)
{
    if (!session_)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::Stream used while closed."));

    ResultHandle result;
    {
        audiocpp_result* rawResult = nullptr;
        if (Error e = mapStatus(audiocpp_stream_finish(session_.get(), &rawResult)); !e.ok())
            return e;
        result.reset(rawResult);
    }
    copySegments(result.get(), outSegments);
    return Error::success();
}

Error SileroVad::Stream::reset()
{
    if (!session_)
        return Error::make(ErrCode::InvalidArgument,
                           QStringLiteral("SileroVad::Stream used while closed."));
    return mapStatus(audiocpp_stream_reset(session_.get()));
}

} // namespace ses::inference::abi

#endif // SES_HAS_AUDIOCPP
