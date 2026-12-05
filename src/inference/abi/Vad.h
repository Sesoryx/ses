#pragma once

// The no-download Silero VAD path over the audio.cpp C ABI. Silero VAD ships
// inside the audio.cpp framework (assets/framework/models/silero_vad), needs no
// model download, and supplies both offline segmentation and pull-based
// streaming voice activity. This driver exercises and encodes the ABI
// contract for the rest of the inference layer:
//
//   - every borrowed output (segments, activity entries, event result views)
//     is copied into an owned value type before its producer is freed;
//   - statuses map through mapStatus() with the per-thread last error copied
//     immediately on the calling thread;
//   - task tokens are validated against the ABI vocabulary before any
//     capability check;
//   - a session is created per run from a resident model and freed after
//     (DESIGN §7.3); handles keep their parents alive, so out-of-order frees
//     are safe and are exercised directly in the tests through Handles.h.

#include "inference/Error.h"

#include <QString>

#include <cstdint>
#include <vector>

#if defined(SES_HAS_AUDIOCPP)
#include "inference/abi/Handles.h"
#endif

namespace ses::inference::abi {

// Speech region in absolute input frames (the sample base of the PCM fed in).
struct VadSegment {
    std::int64_t startSample = 0;
    std::int64_t endSample = 0;
};

// One voice-activity event from the pull-based streaming surface.
struct VadActivity {
    enum class Kind : std::uint8_t { SpeechStart, SpeechEnd, SpeechSegment };

    Kind kind = Kind::SpeechSegment;
    std::int64_t sample = 0;
    float probability = 0.0f;
};

struct VadStreamPolicy {
    std::int64_t preferredChunkSamples = 0;
    double preferredChunkSeconds = 0.0;
};

#if defined(SES_HAS_AUDIOCPP)

// Move-only owner of the loaded bundled Silero VAD model (and its registry).
// Inert when default-constructed; load() reports why a load failed.
class SileroVad {
public:
    SileroVad() = default;
    SileroVad(SileroVad&&) = default;
    SileroVad& operator=(SileroVad&&) = default;
    SileroVad(const SileroVad&) = delete;
    SileroVad& operator=(const SileroVad&) = delete;

    // Loads Silero VAD from `modelDir` (the audio.cpp framework model
    // directory, e.g. .../assets/framework/models/silero_vad) on the CPU
    // backend with `threads` host threads (clamped to 1..8 per DESIGN §7.3).
    // On failure the returned value is inert and `error` explains why. The
    // thread count is captured at load and every session created afterwards
    // inherits it, matching "we set threads per session" (§7.3).
    static SileroVad load(const QString& modelDir, int threads, Error* error = nullptr);

    bool isValid() const { return static_cast<bool>(model_); }

    // Offline task. One session per call, freed before returning. `samples` is
    // interleaved float PCM; segment offsets are in input frames.
    Error runOffline(const float* samples, size_t frames, int sampleRate,
                     int channels, std::vector<VadSegment>* outSegments);

    // Pull-based streaming task. A Stream owns its session from open() until
    // it is destroyed; the parent SileroVad must outlive it (handles keep
    // parents alive, so even that is safe, but do not rely on it).
    class Stream {
    public:
        Stream() = default;
        Stream(Stream&&) = default;
        Stream& operator=(Stream&&) = default;
        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;

        bool isOpen() const { return static_cast<bool>(session_); }

        // Resets any stream already in flight. `policy` is optional.
        Error start(VadStreamPolicy* policy = nullptr);

        // Feeds one chunk. Voice-activity events — both the event produced by
        // this push and anything the family queued itself — and any segments
        // carried by the events' result views are copied before each event is
        // freed. Either out vector may be null.
        Error push(const float* samples, size_t frames, int sampleRate,
                   int channels, std::int64_t startSample,
                   std::vector<VadActivity>* outActivity,
                   std::vector<VadSegment>* outSegments);

        // Final result. Segments are copied before the result is freed.
        Error finish(std::vector<VadSegment>* outSegments);

        Error reset();

    private:
        friend class SileroVad;
        explicit Stream(SessionHandle session);
        SessionHandle session_;
    };

    // Opens a streaming session ("vad"/"streaming"). Refused with
    // NotAvailable when the task token is unknown to this build or the model
    // does not advertise vad/streaming.
    Error openStream(Stream* outStream);

private:
    SileroVad(RegistryHandle registry, ModelHandle model, int threads);

    RegistryHandle registry_;
    ModelHandle model_;
    int threads_ = 2;
};

#endif // SES_HAS_AUDIOCPP

} // namespace ses::inference::abi
