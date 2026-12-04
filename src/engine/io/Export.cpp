// Export implementation (ROADMAP P4, DESIGN §4.7). Worker-side only: this code
// runs on the export thread, never on the RT callback (DESIGN §2). It decodes
// into private buffers, builds a private plan, renders through PlanMixer, and
// writes via libsndfile to a temp file that is atomically renamed over the
// destination. All allocation and blocking I/O happens here off-RT.

#include "engine/io/Export.h"

#include "core/media/AudioBuffer.h"
#include "core/media/MediaCache.h"
#include "core/persistence/AtomicFile.h"
#include "core/render/RenderPlanBuilder.h"
#include "engine/io/Decode.h"
#include "engine/rt/PlanMixer.h"

#include <sndfile.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace ses::engine {

namespace {

constexpr std::size_t kExportBlockFrames = 256; // matches renderOffline

// Visible-clips predicate shared by validation and decode collection. Mirrors
// RenderPlanBuilder's audible resolution so only clips that actually render
// are required: muted tracks, non-solo tracks under a solo, and muted clips
// are not required media.
bool trackAudible(const core::Track& t, bool anySolo)
{
    if (t.mute)
        return false;
    return !anySolo || t.solo;
}

bool clipOverlapsRange(const core::Clip& c, int64_t start, int64_t frames)
{
    if (c.muted || c.length <= 0)
        return false;
    const int64_t end = start + frames;
    return c.timelineStart < end && c.end() > start;
}

// Collects distinct media paths required by `project` for [start, start+frames).
// `error` receives a human-readable reason when a required clip has no
// MediaItem. Returns false on that structural failure.
bool collectRequiredPaths(const core::Project& project, int64_t start, int64_t frames,
                          QSet<QString>* paths, QString* error)
{
    const bool anySolo = std::any_of(project.tracks.begin(), project.tracks.end(),
                                     [](const core::Track& t) { return t.solo; });
    for (const core::Track& track : project.tracks) {
        if (!trackAudible(track, anySolo))
            continue;
        for (const core::Clip& clip : track.clips) {
            if (!clipOverlapsRange(clip, start, frames))
                continue;
            const core::MediaItem* media = project.mediaById(clip.mediaId);
            if (!media) {
                if (error)
                    *error = QStringLiteral("clip \"%1\" references unknown media").arg(clip.name);
                return false;
            }
            paths->insert(media->path);
        }
    }
    return true;
}

int sndfileFormat(ExportFormat format, int bitDepth)
{
    int base = format == ExportFormat::Wav ? SF_FORMAT_WAV : SF_FORMAT_FLAC;
    if (bitDepth == 32 && format == ExportFormat::Wav)
        return base | SF_FORMAT_FLOAT;
    if (bitDepth == 32)
        return base | SF_FORMAT_PCM_32;
    if (bitDepth == 16)
        return base | SF_FORMAT_PCM_16;
    return base | SF_FORMAT_PCM_24;
}

int bytesPerSample(ExportFormat format, int bitDepth)
{
    if (bitDepth == 32 && format == ExportFormat::Wav)
        return 4; // float
    return bitDepth / 8;
}

// Deterministic splitmix64 RNG: portable and identical on every run for a
// fixed seed (std::uniform_real_distribution is implementation-defined).
class DitherRng {
public:
    explicit DitherRng(uint32_t seed)
        : state_(uint64_t(seed) + 0x9E3779B97F4A7C15ULL)
    {
        if (state_ == 0)
            state_ = 0x123456789ABCDEFULL;
    }
    // Uniform in [0,1).
    double nextUnit()
    {
        uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        return double(z >> 11) * (1.0 / 9007199254740992.0); // 53-bit
    }
    // TPDF dither in LSB units: triangular, [-1,1].
    double nextTpdf()
    {
        return nextUnit() + nextUnit() - 1.0;
    }

private:
    uint64_t state_;
};

int32_t quantizeSample(float v, int bits, DitherRng& rng)
{
    const double scale = double(int64_t(1) << (bits - 1)); // 2^(bits-1)
    double x = std::isfinite(v) ? double(v) : 0.0;
    x = std::clamp(x, -1.0, 1.0);
    const double dither = rng.nextTpdf();
    long long q = std::lround(x * scale + dither);
    const long long lo = -int64_t(scale);
    const long long hi = int64_t(scale) - 1;
    q = std::clamp<long long>(q, lo, hi);
    return int32_t(q);
}

QString renderSndfileError()
{
    const char* msg = sf_strerror(nullptr);
    return msg ? QString::fromUtf8(msg) : QStringLiteral("sndfile error");
}

bool fsyncFile(const QString& path, QString* error)
{
#ifdef Q_OS_UNIX
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR);
    if (fd < 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    const int rc = ::fsync(fd);
    const int saved = errno;
    ::close(fd);
    if (rc != 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(saved));
        return false;
    }
    return true;
#else
    Q_UNUSED(path);
    Q_UNUSED(error);
    return true;
#endif
}

bool renameReplace(const QString& from, const QString& to, QString* error)
{
#ifdef Q_OS_UNIX
    if (::rename(QFile::encodeName(from).constData(),
                 QFile::encodeName(to).constData())
        != 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    return true;
#else
    QFile::remove(to);
    if (::rename(QFile::encodeName(from).constData(),
                 QFile::encodeName(to).constData())
        != 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    return true;
#endif
}

std::atomic<uint64_t> s_tempCounter{0};

QString tempPathFor(const QString& destination)
{
    const QFileInfo fi(destination);
    const QString dir = fi.absolutePath();
#ifdef Q_OS_UNIX
    const long pid = long(::getpid());
#else
    const long pid = 0;
#endif
    const uint64_t n = s_tempCounter.fetch_add(1, std::memory_order_relaxed);
    return dir + QStringLiteral("/.ses_export_%1_%2.tmp").arg(pid).arg(n);
}

} // namespace

bool validateExport(const core::Project& project, const ExportOptions& opts, QString* error)
{
    const auto fail = [error](const QString& msg) {
        if (error)
            *error = msg;
        return false;
    };
    if (opts.destination.isEmpty())
        return fail(QStringLiteral("no destination file chosen"));
    if (opts.frames <= 0)
        return fail(QStringLiteral("empty export range (0 frames)"));
    if (opts.startSample < 0)
        return fail(QStringLiteral("invalid export start"));
    if (opts.startSample + opts.frames < opts.startSample)
        return fail(QStringLiteral("invalid export range (overflow)"));
    if (opts.bitDepth != 16 && opts.bitDepth != 24 && opts.bitDepth != 32)
        return fail(QStringLiteral("unsupported bit depth %1 (16, 24 or 32 supported)")
                        .arg(opts.bitDepth));
    {
        SF_INFO probe{};
        probe.samplerate = project.sampleRate > 0 ? project.sampleRate : 48000;
        probe.channels = 2;
        probe.format = sndfileFormat(opts.format, opts.bitDepth);
        if (sf_format_check(&probe) == 0)
            return fail(QStringLiteral("format/bit-depth combination is not supported by libsndfile"));
    }
    const QFileInfo destInfo(opts.destination);
    if (destInfo.isDir())
        return fail(QStringLiteral("destination is a directory"));
    const QString parent = destInfo.absolutePath();
    const QDir parentDir(parent);
    if (!parentDir.exists())
        return fail(QStringLiteral("destination directory does not exist: %1").arg(parent));
    if (!QFileInfo(parent).isWritable())
        return fail(QStringLiteral("destination directory is not writable: %1").arg(parent));

    QSet<QString> required;
    QString collectError;
    if (!collectRequiredPaths(project, opts.startSample, opts.frames, &required, &collectError))
        return fail(collectError);
    for (const QString& path : required) {
        if (path.isEmpty())
            return fail(QStringLiteral("required media has no file path"));
        const QFileInfo mediaInfo(path);
        const bool exists = mediaInfo.isAbsolute() ? mediaInfo.exists()
                                                   : QFileInfo(path).exists();
        if (!exists)
            return fail(QStringLiteral("required media is missing: %1").arg(path));
    }
    return true;
}

ExportResult runExport(const core::Project& project, const ExportOptions& opts,
                       std::atomic<bool>* cancelled,
                       const std::function<void(const ExportProgress&)>& onProgress)
{
    ExportResult result;
    result.destination = opts.destination;
    result.frames = opts.frames;
    result.sampleRate = project.sampleRate > 0 ? project.sampleRate : 48000;
    result.format = opts.format;
    result.bitDepth = opts.bitDepth;
    result.ditherSeed = opts.ditherSeed;

    const auto isCancelled = [cancelled] { return cancelled && cancelled->load(std::memory_order_acquire); };

    auto lastEmit = std::chrono::steady_clock::now() - std::chrono::milliseconds(1000);
    QString lastStage;
    const auto emitProgress = [&](int64_t framesDone, qint64 bytesWritten, const QString& stage,
                                  bool force) {
        const auto now = std::chrono::steady_clock::now();
        if (!force && stage == lastStage
            && now - lastEmit < std::chrono::milliseconds(100))
            return; // 10 Hz throttle (plus forced stage changes)
        lastEmit = now;
        lastStage = stage;
        if (onProgress) {
            ExportProgress p;
            p.framesDone = framesDone;
            p.framesTotal = opts.frames;
            p.bytesWritten = bytesWritten;
            p.stage = stage;
            onProgress(p);
        }
    };

    QString validationError;
    if (!validateExport(project, opts, &validationError)) {
        result.error = validationError;
        return result;
    }
    if (isCancelled()) {
        result.cancelled = true;
        result.error = QStringLiteral("export cancelled");
        return result;
    }

    emitProgress(0, 0, QStringLiteral("Decoding media"), true);

    // Private decoded arenas (independent cursors, never the live rings).
    QSet<QString> required;
    QString collectError;
    if (!collectRequiredPaths(project, opts.startSample, opts.frames, &required, &collectError)) {
        result.error = collectError;
        return result;
    }
    core::MediaCache privateCache;
    for (const QString& path : required) {
        if (isCancelled()) {
            result.cancelled = true;
            result.error = QStringLiteral("export cancelled");
            return result;
        }
        DecodedAudio decoded;
        if (!decodeFile(path, decoded, result.sampleRate)) {
            result.error = QStringLiteral("%1: %2")
                               .arg(QFileInfo(path).fileName(),
                                    decoded.error.isEmpty()
                                        ? QStringLiteral("decode failed")
                                        : decoded.error);
            return result;
        }
        auto buffer = std::make_shared<core::AudioBuffer>();
        buffer->pcm = std::move(decoded.pcm);
        buffer->sampleRate = decoded.sampleRate;
        buffer->channels = decoded.channels;
        buffer->frames = decoded.frames;
        buffer->peaks = std::move(decoded.peaks);
        privateCache.insert(path, std::move(buffer));
    }

    // Private plan over the private arenas. The builder is deterministic and
    // Qt6::Core-only; a worker owns its cache, so building here is race-free.
    core::RenderPlanBuilder builder(&privateCache, nullptr);
    bool planOk = true;
    core::RenderPlan plan = builder.build(project, &planOk);
    if (!planOk) {
        result.error = QStringLiteral("project has an invalid FX chain and cannot be exported");
        return result;
    }

    PlanMixer mixer;
    mixer.snapAb(float(project.ab.fader), project.ab.mode == QLatin1String("split")
                                           ? PlanMixer::AbMode::Split
                                           : PlanMixer::AbMode::Crossfade);

    const QString temp = tempPathFor(opts.destination);
    SF_INFO info{};
    info.samplerate = result.sampleRate;
    info.channels = 2;
    info.format = sndfileFormat(opts.format, opts.bitDepth);
    SNDFILE* file = sf_open(QFile::encodeName(temp).constData(), SFM_WRITE, &info);
    if (!file) {
        result.error = QStringLiteral("cannot create export file: %1").arg(renderSndfileError());
        return result;
    }
    const auto removeTemp = [&] {
        sf_close(file);
        QFile::remove(temp);
    };

    emitProgress(0, 0, QStringLiteral("Rendering"), true);
    const int bps = bytesPerSample(opts.format, opts.bitDepth);
    const bool isFloat = opts.bitDepth == 32 && opts.format == ExportFormat::Wav;

    std::vector<float> block(kExportBlockFrames * 2, 0.0f);
    std::vector<int> intBlock(kExportBlockFrames * 2, 0);
    DitherRng rng(opts.ditherSeed);
    int64_t framesDone = 0;
    qint64 bytesWritten = 0;

    while (framesDone < opts.frames) {
        if (isCancelled()) {
            removeTemp();
            result.cancelled = true;
            result.error = QStringLiteral("export cancelled");
            return result;
        }
        const std::size_t chunk = std::size_t(
            std::min<int64_t>(int64_t(kExportBlockFrames), opts.frames - framesDone));
        mixer.render(plan, opts.startSample + framesDone, chunk, block.data());
        sf_count_t written = 0;
        if (isFloat) {
            for (float& v : block)
                if (!std::isfinite(v))
                    v = 0.0f;
            written = sf_writef_float(file, block.data(), sf_count_t(chunk));
        } else {
            for (std::size_t i = 0; i < chunk * 2; ++i)
                intBlock[i] = quantizeSample(block[i], opts.bitDepth, rng);
            written = sf_writef_int(file, intBlock.data(), sf_count_t(chunk));
        }
        if (written != sf_count_t(chunk)) {
            removeTemp();
            result.error = QStringLiteral("write failed: %1").arg(renderSndfileError());
            return result;
        }
        framesDone += int64_t(chunk);
        bytesWritten += qint64(chunk) * 2 * bps;
        emitProgress(framesDone, bytesWritten, QStringLiteral("Rendering"), false);
    }

    emitProgress(framesDone, bytesWritten, QStringLiteral("Finalizing"), true);
    if (sf_close(file) != 0) {
        QFile::remove(temp);
        result.error = QStringLiteral("header finalization failed: %1").arg(renderSndfileError());
        return result;
    }
    file = nullptr;

    QString syncError;
    if (!fsyncFile(temp, &syncError)) {
        QFile::remove(temp);
        result.error = QStringLiteral("finalize failed: %1").arg(syncError);
        return result;
    }
    QString renameError;
    if (!renameReplace(temp, opts.destination, &renameError)) {
        QFile::remove(temp);
        result.error = QStringLiteral("publish failed: %1").arg(renameError);
        return result;
    }
    // Directory durability is best-effort: the file is already the new
    // complete state (same rule as AtomicFile).
    core::syncDirectory(QFileInfo(opts.destination).absolutePath());

    result.ok = true;
    result.bytes = QFileInfo(opts.destination).size();
    emitProgress(framesDone, bytesWritten, QStringLiteral("Finalizing"), true);
    return result;
}

ExportWorker::ExportWorker(core::Project project, ExportOptions options, QObject* parent)
    : QObject(parent)
{
    qRegisterMetaType<ExportProgress>();
    qRegisterMetaType<ExportResult>();
    shared_ = std::make_shared<Shared>();
    shared_->project = std::move(project);
    shared_->options = std::move(options);
    pool_.setMaxThreadCount(1);
}

ExportWorker::~ExportWorker()
{
    if (shared_ && shared_->cancelled)
        shared_->cancelled->store(true, std::memory_order_release);
    pool_.waitForDone();
}

void ExportWorker::start()
{
    if (started_)
        return;
    started_ = true;
    auto shared = shared_;
    pool_.start([this, shared] {
        ExportResult r = runExport(
            shared->project, shared->options, shared->cancelled.get(),
            [this](const ExportProgress& p) {
                QMetaObject::invokeMethod(this, [this, p] { emit progress(p); },
                                          Qt::QueuedConnection);
            });
        QMetaObject::invokeMethod(this, [this, r] { emit finished(r); },
                                  Qt::QueuedConnection);
    });
}

void ExportWorker::cancel()
{
    if (shared_ && shared_->cancelled)
        shared_->cancelled->store(true, std::memory_order_release);
}

} // namespace ses::engine
