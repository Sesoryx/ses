#pragma once
// ses::engine — streaming prefetch decode pool (ROADMAP §2.7, P2 task 4).
//
// Short files are fully decoded into MediaCache arenas (DecodePool). Long
// files are instead played from a per-clip StreamingRing (core/media) that
// a worker fills ahead of the playhead — the RT consumer never blocks and
// an underrun is silence for that clip (DESIGN §4.3).
//
//   * shouldStream() is the import-side gate on projected project-rate
//     frames (60 s at 48 kHz): the whole-arena path stays the default for
//     normal clips, the ring only carries files that would pin tens of
//     megabytes per clip for no user-visible gain.
//   * StreamingDecoder decodes one file incrementally: native-rate chunks
//     through the same ma_decoder/libsndfile routes as decodeFile(), soxr
//     VHQ to the target rate, seekable by output frame. Allocation and
//     blocking are fine (worker thread only, never RT).
//   * StreamingPrefetchPool owns up to two pump workers. Each request
//     starts a two-phase worker: (1) a peak-only scan that publishes the
//     completed PeakPyramid on the GUI thread (peaksReady) so the timeline
//     shows the waveform immediately, then (2) the prefetch pump that
//     decodes ahead of the ring's want position and re-seeks on
//     forward/backward playhead jumps (seek, loop) the mixer reports via
//     StreamingRing::setWant — RT never signals the worker directly.
//
// Threading (DESIGN §3): the pool is a QObject on the GUI thread; ring
// creation and cache insertion happen in request() on the GUI thread; the
// scan/pump run on QThreadPool workers; peaks cross back as a queued signal
// carrying a copied pyramid (the borrowed-output rule never applies here —
// this is our own value type). Pumps run until the pool is stopped
// (waitForDone/destructor), exactly like a long decode would.

#include "core/media/StreamingCache.h"

#include <QObject>
#include <QSet>
#include <QString>
#include <QThreadPool>

#include <atomic>
#include <cstdint>
#include <memory>

namespace ses::engine {

// Files whose decoded length exceeds this are streamed, not fully decoded.
// 60 s of interleaved stereo f32 at 48 kHz ≈ 23 MB per clip: below that the
// whole arena is simpler (sample-exact random access, one pass) and cheap.
inline constexpr int64_t kStreamingThresholdSeconds = 60;
inline constexpr int64_t kStreamingThresholdFrames = 48000 * kStreamingThresholdSeconds;

inline bool shouldStream(int64_t projectFramesAtTargetRate)
{
    return projectFramesAtTargetRate > kStreamingThresholdFrames;
}

// Incremental, seekable decoder → interleaved f32 stereo at targetRate.
// One instance decodes one file; not thread-safe (one worker owns it).
class StreamingDecoder {
public:
    StreamingDecoder();
    ~StreamingDecoder();
    StreamingDecoder(const StreamingDecoder&) = delete;
    StreamingDecoder& operator=(const StreamingDecoder&) = delete;

    // Opens the file at its native rate (ma_decoder primary, libsndfile
    // fallback — same routing as decodeFile). False when neither opens it.
    bool open(const QString& path, int targetRate = 48000);
    void close();

    bool opened() const { return nativeRate_ > 0; }
    int nativeRate() const { return nativeRate_; }
    int targetRate() const { return targetRate_; }
    // Total output frames at targetRate, or -1 when the container does not
    // report a length (ma_decoder Vorbis) — decode then runs to EOF.
    int64_t totalFrames() const { return totalFrames_; }
    int64_t nextOutputFrame() const { return nextFrame_; }
    bool atEof() const { return eof_; }

    // Seeks the output position to outputFrame (clamped to [0, total]).
    // Resets the import resampler; stale converted tail is dropped. Falls
    // back to reopen + forward decode when the container cannot seek.
    bool seekToOutputFrame(int64_t outputFrame);

    // Decodes up to maxFrames output frames into out (interleaved stereo).
    // Returns the frames produced (0 at EOF). The resampler flush tail is
    // delivered after the last native chunk. out must hold maxFrames*2.
    std::size_t readFrames(float* out, std::size_t maxFrames);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int nativeRate_ = 0;
    int targetRate_ = 48000;
    int64_t totalFrames_ = -1;
    int64_t nextFrame_ = 0;
    bool eof_ = false;
};

// Prefetch pool: feeds StreamingRings in a StreamingCache off the GUI thread.
class StreamingPrefetchPool : public QObject {
    Q_OBJECT
public:
    explicit StreamingPrefetchPool(core::StreamingCache* cache, int targetRate = 48000,
                                   QObject* parent = nullptr,
                                   QThreadPool* sharedPool = nullptr);
    ~StreamingPrefetchPool() override;

    // Starts streaming `path`. Creates the ring + cache entry on the GUI
    // thread (the RenderPlan can reference the ring immediately; early
    // blocks underrun as silence until prefetch lands), then starts the
    // worker. totalFrames is the file length at the target rate (probe).
    // Duplicates in flight are ignored. ready() fires synchronously.
    void request(const QString& path, int64_t totalFrames, int sampleRate);

    bool busy() const { return !inFlight_.isEmpty(); }
    int inFlight() const { return inFlight_.size(); }

    // Stops every pump worker and waits for them. Tests + shutdown.
    void waitForDone();

signals:
    void ready(const QString& path);
    void peaksReady(const QString& path, const core::PeakPyramid& peaks);
    void failed(const QString& path, const QString& error);

private:
    void finishPeaks(const QString& path, const core::PeakPyramid& peaks);
    void finishFailed(const QString& path, const QString& error);

    core::StreamingCache* cache_ = nullptr;
    int targetRate_ = 48000;
    QThreadPool* pool_ = nullptr; // shared or owned (ownedPool_)
    std::unique_ptr<QThreadPool> ownedPool_;
    QSet<QString> inFlight_;
    std::atomic<bool> active_{true};
};

} // namespace ses::engine
