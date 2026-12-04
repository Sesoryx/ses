#pragma once
// ses::engine — offline bounce / export (ROADMAP P4, DESIGN §4.7).
//
// Export renders the project through the same RenderPlan + PlanMixer path as
// live playback, at the 48 kHz master equivalence boundary (before any
// device-only output conversion), into WAV or FLAC on disk. It never touches
// live StreamingRings or the RT thread: the worker decodes every needed file
// into private buffers (independent decoder cursors, never the live rings),
// builds a private plan over them, and renders the requested range block by
// block through PlanMixer::render. A live streaming underrun therefore cannot
// alter export PCM by construction.
//
// Files are written via libsndfile to a temporary file in the destination
// directory, the header is finalized by sf_close (which patches RIFF/data
// sizes), the temp file is fsynced, atomically renamed over the destination,
// and the directory is fsynced. Cancellation or failure deletes the temp file
// and leaves any existing destination untouched — no visible partial file.
// Bit-depth conversion is explicit: 32-bit float WAV carries the mixer float
// bit-exactly (no dither); PCM16/PCM24 quantize with TPDF dither from a
// recorded deterministic seed (default kDefaultDitherSeed), so repeated
// bounces with equal options are byte-identical. Progress is throttled to 10
// Hz and reports frames and bytes actually rendered.

#include "core/model/Project.h"

#include <QObject>
#include <QString>
#include <QThreadPool>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace ses::engine {

enum class ExportFormat : uint8_t { Wav = 0, Flac = 1 };

// Deterministic dither seed: repeated exports with equal options must be
// byte-identical, so the default is fixed, never time- or random-derived.
// A result whose seed is reported here is reproducible; float exports carry
// no dither at all (reported as no seed applied).
inline constexpr uint32_t kDefaultDitherSeed = 0x5EED2024u;

struct ExportOptions {
    QString destination; // final file path (atomic rename target)
    int64_t startSample = 0; // 48 kHz master sample of the export start
    int64_t frames = 0;      // export length in frames (> 0)
    ExportFormat format = ExportFormat::Wav;
    int bitDepth = 24; // 16 | 24 | 32 (32 = float on WAV)
    uint32_t ditherSeed = kDefaultDitherSeed;
};

struct ExportProgress {
    int64_t framesDone = 0;
    int64_t framesTotal = 0;
    qint64 bytesWritten = 0; // data bytes rendered so far (header excluded)
    QString stage;           // "Decoding media" | "Rendering" | "Finalizing"
};

struct ExportResult {
    bool ok = false;
    bool cancelled = false;
    QString destination;
    int64_t frames = 0;
    int sampleRate = 48000;
    ExportFormat format = ExportFormat::Wav;
    int bitDepth = 24;
    uint32_t ditherSeed = kDefaultDitherSeed;
    qint64 bytes = 0; // final file size when ok
    QString error;
};

// Pre-flight validation that creates no file: non-empty range, supported
// bit-depth/format combination, writable destination directory, and every
// audible clip overlapping the range resolving to an existing media file.
// Returns false with a human-readable reason in `error` when the export
// must not start.
bool validateExport(const core::Project& project, const ExportOptions& opts,
                    QString* error = nullptr);

// Synchronous export on the calling thread (worker thread from ExportWorker).
// Allocates freely; never touches the RT thread. `cancelled` is checked at
// every 256-frame block and between decodes. `onProgress` is throttled to
// 10 Hz plus stage changes. Returns a result whose `destination` is only a
// visible file when ok==true (atomic rename completed); otherwise the temp
// file is removed and any existing destination is untouched.
ExportResult runExport(const core::Project& project, const ExportOptions& opts,
                       std::atomic<bool>* cancelled = nullptr,
                       const std::function<void(const ExportProgress&)>& onProgress = {});

// Async worker for the UI: runs runExport on a private one-thread pool,
// marshals progress/finished to the GUI thread. Cancel is cooperative at
// the next block boundary; the destructor cancels and waits, so it never
// outlives its dialog. One ExportWorker per export.
class ExportWorker : public QObject {
    Q_OBJECT
public:
    ExportWorker(core::Project project, ExportOptions options, QObject* parent = nullptr);
    ~ExportWorker() override;

    void start();
    void cancel();

signals:
    void progress(const ExportProgress& p);
    void finished(const ExportResult& r);

private:
    struct Shared {
        core::Project project;
        ExportOptions options;
        std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
    };
    std::shared_ptr<Shared> shared_;
    QThreadPool pool_;
    bool started_ = false;
};

} // namespace ses::engine

Q_DECLARE_METATYPE(ses::engine::ExportProgress)
Q_DECLARE_METATYPE(ses::engine::ExportResult)
