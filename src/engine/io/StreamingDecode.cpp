// Streaming prefetch pool implementation (ROADMAP §2.7, P2 task 4). Worker
// side only: the incremental decoder reuses the same ma_decoder / libsndfile
// routes and soxr VHQ import conversion as the whole-file decode (Decode.cpp)
// but delivers a bounded chunk at a time so a pump can feed a StreamingRing
// without ever holding the file's PCM. Allocation and blocking are fine
// here; nothing runs on the RT thread.

#include "engine/io/StreamingDecode.h"

#include "engine/dsp/Resampler.h"

#include <miniaudio.h>
#include <sndfile.h>

#include <QCoreApplication>
#include <QEvent>
#include <QFileInfo>
#include <QMetaObject>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <thread>
#include <vector>

namespace ses::engine {

namespace {

constexpr std::size_t kChunkFrames = 4096;
constexpr std::size_t kPumpFrames = 8192;

float cleanSample(float v)
{
    return std::isfinite(v) ? v : 0.0f;
}

bool isSndfileRoute(const QString& path)
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QLatin1String("ogg") || suffix == QLatin1String("oga");
}

std::size_t scratchFrames(int nativeRate, int targetRate)
{
    const double ratio = double(targetRate) / double(nativeRate);
    return std::size_t(std::ceil(double(kChunkFrames) * ratio)) + 256;
}

int64_t toOutputFrames(int64_t nativeFrames, int nativeRate, int targetRate)
{
    if (nativeFrames <= 0 || nativeRate <= 0 || targetRate <= 0)
        return -1;
    const long double out = static_cast<long double>(nativeFrames) * static_cast<long double>(targetRate)
        / static_cast<long double>(nativeRate);
    return static_cast<int64_t>(std::ceil(out));
}

} // namespace

struct StreamingDecoder::Impl {
    enum class Backend { None, Ma, Sndfile };
    Backend backend = Backend::None;
    ma_decoder ma{};
    SNDFILE* sf = nullptr;
    SF_INFO info{};
    int sfChannels = 0;
    Resampler rs;
    std::vector<float> native; // ma stereo chunk or sndfile native chunk
    std::vector<float> convScratch;
    std::vector<float> stereoScratch;
    std::vector<float> staging; // converted output waiting to be delivered
    std::size_t stagingOff = 0;
    bool flushing = false; // native EOF reached, resampler tail being drained
    bool nativeEof = false;
    QString path;
    bool hasNativeTotal = false;
    int64_t nativeTotal = 0;
};

StreamingDecoder::StreamingDecoder() = default;

StreamingDecoder::~StreamingDecoder()
{
    close();
}

void StreamingDecoder::close()
{
    if (!impl_)
        return;
    if (impl_->backend == StreamingDecoder::Impl::Backend::Ma)
        ma_decoder_uninit(&impl_->ma); // returns ma_result (§2.10)
    else if (impl_->backend == StreamingDecoder::Impl::Backend::Sndfile && impl_->sf)
        sf_close(impl_->sf);
    impl_->backend = StreamingDecoder::Impl::Backend::None;
    impl_->sf = nullptr;
    nativeRate_ = 0;
    totalFrames_ = -1;
    nextFrame_ = 0;
    eof_ = false;
}

bool StreamingDecoder::open(const QString& path, int targetRate)
{
    close();
    if (targetRate <= 0)
        return false;
    targetRate_ = targetRate;

    impl_ = std::make_unique<Impl>();
    impl_->path = path;

    const bool sndFirst = isSndfileRoute(path);
    auto tryMa = [&]() -> bool {
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 2, 0); // native rate
        ma_decoder dec;
        const QByteArray utf8 = path.toUtf8();
        if (ma_decoder_init_file(utf8.constData(), &cfg, &dec) != MA_SUCCESS)
            return false;
        const int rate = static_cast<int>(dec.outputSampleRate);
        if (rate <= 0) {
            ma_decoder_uninit(&dec);
            return false;
        }
        impl_->ma = dec;
        impl_->backend = Impl::Backend::Ma;
        nativeRate_ = rate;
        ma_uint64 total = 0;
        ma_decoder_get_length_in_pcm_frames(&dec, &total);
        if (total > 0) {
            impl_->hasNativeTotal = true;
            impl_->nativeTotal = static_cast<int64_t>(total);
            totalFrames_ = toOutputFrames(static_cast<int64_t>(total), rate, targetRate);
        } else {
            totalFrames_ = -1; // Vorbis: stb_vorbis reports 0 (§2.10)
        }
        impl_->native.assign(kChunkFrames * 2, 0.0f);
        return true;
    };
    auto trySndfile = [&]() -> bool {
        SF_INFO info{};
        const QByteArray utf8 = path.toUtf8();
        SNDFILE* file = sf_open(utf8.constData(), SFM_READ, &info);
        if (!file)
            return false;
        if (info.channels <= 0 || info.samplerate <= 0) {
            sf_close(file);
            return false;
        }
        impl_->sf = file;
        impl_->info = info;
        impl_->sfChannels = info.channels;
        impl_->backend = Impl::Backend::Sndfile;
        nativeRate_ = info.samplerate;
        if (info.frames > 0) {
            impl_->hasNativeTotal = true;
            impl_->nativeTotal = static_cast<sf_count_t>(info.frames);
            totalFrames_ = toOutputFrames(static_cast<int64_t>(info.frames),
                                          nativeRate_, targetRate);
        } else {
            totalFrames_ = -1;
        }
        impl_->native.assign(std::size_t(kChunkFrames) * std::size_t(info.channels), 0.0f);
        return true;
    };

    const bool ok = sndFirst ? (trySndfile() || tryMa()) : (tryMa() || trySndfile());
    if (!ok) {
        close();
        return false;
    }
    if (!impl_->rs.init(nativeRate_, targetRate_, 2, Resampler::Quality::Offline)) {
        close();
        return false;
    }
    impl_->convScratch.assign(scratchFrames(nativeRate_, targetRate_) * 2, 0.0f);
    impl_->staging.reserve(scratchFrames(nativeRate_, targetRate_) * 2);
    impl_->stagingOff = 0;
    impl_->flushing = false;
    impl_->nativeEof = false;
    nextFrame_ = 0;
    eof_ = false;
    return true;
}

bool StreamingDecoder::seekToOutputFrame(int64_t outputFrame)
{
    if (!impl_ || impl_->backend == Impl::Backend::None)
        return false;
    if (outputFrame < 0)
        outputFrame = 0;
    if (totalFrames_ >= 0 && outputFrame > totalFrames_)
        outputFrame = totalFrames_;

    const int64_t nativeFrame = static_cast<int64_t>(
        std::llround(double(outputFrame) * double(nativeRate_) / double(targetRate_)));
    bool seeked = false;
    if (impl_->backend == Impl::Backend::Ma) {
        seeked = ma_decoder_seek_to_pcm_frame(&impl_->ma, static_cast<ma_uint64>(nativeFrame))
            == MA_SUCCESS;
    } else if (impl_->backend == Impl::Backend::Sndfile && impl_->sf) {
        seeked = sf_seek(impl_->sf, static_cast<sf_count_t>(nativeFrame), SEEK_SET) >= 0;
    }
    if (!seeked) {
        // The container cannot seek (rare streams): reopen and decode
        // forward to the target, discarding output. Costly but correct.
        const QString path = impl_->path;
        const int rate = targetRate_;
        if (!open(path, rate))
            return false;
        std::vector<float> drop(kChunkFrames * 2);
        int64_t done = 0;
        while (done < outputFrame) {
            const std::size_t want = std::min<std::size_t>(
                kChunkFrames, static_cast<std::size_t>(outputFrame - done));
            const std::size_t got = readFrames(drop.data(), want);
            if (got == 0)
                break;
            done += static_cast<int64_t>(got);
        }
        return done >= outputFrame;
    }
    impl_->rs.reset();
    impl_->staging.clear();
    impl_->stagingOff = 0;
    impl_->flushing = false;
    impl_->nativeEof = false;
    nextFrame_ = outputFrame;
    eof_ = false;
    return true;
}

namespace {

// Converts one native stereo chunk into appended staging samples (the
// convertPush half of Decode.cpp, targeting a float vector instead of the
// whole-file DecodedAudio). False when the resampler stalls.
bool convertInto(Resampler& rs, const float* stereo, std::size_t frames,
                 std::vector<float>& scratch, std::vector<float>& staging)
{
    std::size_t done = 0;
    int guard = 0;
    while (done < frames && guard++ < 1024) {
        std::size_t consumed = 0;
        const std::size_t made = rs.process(stereo + done * 2, frames - done,
                                            scratch.data(), scratch.size() / 2, consumed);
        if (made > 0) {
            const std::size_t base = staging.size();
            staging.resize(base + made * 2);
            std::copy_n(scratch.data(), made * 2, staging.data() + base);
        }
        done += consumed;
        if (consumed == 0 && made == 0)
            return false;
    }
    return done == frames;
}

bool flushInto(Resampler& rs, std::vector<float>& scratch, std::vector<float>& staging)
{
    for (int guard = 0; guard < 1024; ++guard) {
        std::size_t consumed = 0;
        const std::size_t made = rs.process(nullptr, 0, scratch.data(),
                                            scratch.size() / 2, consumed);
        if (made == 0)
            return true;
        const std::size_t base = staging.size();
        staging.resize(base + made * 2);
        std::copy_n(scratch.data(), made * 2, staging.data() + base);
    }
    return false;
}

} // namespace

std::size_t StreamingDecoder::readFrames(float* out, std::size_t maxFrames)
{
    if (!impl_ || !out || maxFrames == 0)
        return 0;
    if (eof_)
        return 0;
    Impl& im = *impl_;

    std::size_t produced = 0;
    while (produced < maxFrames) {
        // Deliver staged output first.
        const std::size_t staged = (im.staging.size() / 2) - im.stagingOff;
        if (staged > 0) {
            const std::size_t n = std::min(staged, maxFrames - produced);
            std::copy_n(im.staging.data() + im.stagingOff * 2, n * 2,
                        out + produced * 2);
            im.stagingOff += n;
            produced += n;
            if (im.stagingOff * 2 >= im.staging.size()) {
                im.staging.clear();
                im.stagingOff = 0;
            }
            continue;
        }
        if (im.nativeEof) {
            eof_ = true;
            break;
        }

        // Refill: one native chunk → soxr → staging.
        if (im.backend == Impl::Backend::Ma) {
            ma_uint64 read = 0;
            const ma_result rc = ma_decoder_read_pcm_frames(&im.ma, im.native.data(),
                                                            kChunkFrames, &read);
            if (rc != MA_SUCCESS || read == 0) {
                im.nativeEof = true;
                im.flushing = true;
                if (!flushInto(im.rs, im.convScratch, im.staging)) {
                    eof_ = true;
                    break;
                }
                continue;
            }
            for (ma_uint64 i = 0; i < read * 2; ++i)
                im.native[i] = cleanSample(im.native[i]);
            if (!convertInto(im.rs, im.native.data(), static_cast<std::size_t>(read),
                             im.convScratch, im.staging)) {
                eof_ = true; // resampler stalled: honest EOF for this open
                break;
            }
        } else if (im.backend == Impl::Backend::Sndfile && im.sf) {
            const sf_count_t got =
                sf_readf_float(im.sf, im.native.data(), sf_count_t(kChunkFrames));
            if (got <= 0) {
                im.nativeEof = true;
                im.flushing = true;
                if (!flushInto(im.rs, im.convScratch, im.staging)) {
                    eof_ = true;
                    break;
                }
                continue;
            }
            std::vector<float>& stereo = im.stereoScratch;
            stereo.resize(std::size_t(got) * 2);
            const int ch = im.sfChannels;
            for (sf_count_t i = 0; i < got; ++i) {
                const float left = ch == 1 ? im.native[std::size_t(i)]
                                           : im.native[std::size_t(i) * ch];
                const float right = ch == 1 ? im.native[std::size_t(i)]
                                            : im.native[std::size_t(i) * ch + 1];
                stereo[std::size_t(i) * 2] = cleanSample(left);
                stereo[std::size_t(i) * 2 + 1] = cleanSample(right);
            }
            if (!convertInto(im.rs, stereo.data(), static_cast<std::size_t>(got),
                             im.convScratch, im.staging)) {
                eof_ = true;
                break;
            }
        } else {
            eof_ = true;
            break;
        }
    }

    nextFrame_ += static_cast<int64_t>(produced);
    if (produced == 0 && im.nativeEof && im.stagingOff * 2 >= im.staging.size())
        eof_ = true;
    return produced;
}

StreamingPrefetchPool::StreamingPrefetchPool(core::StreamingCache* cache,
                                             int targetRate, QObject* parent,
                                             QThreadPool* sharedPool)
    : QObject(parent)
    , cache_(cache)
    , targetRate_(targetRate > 0 ? targetRate : 48000)
{
    if (sharedPool) {
        pool_ = sharedPool;
    } else {
        ownedPool_ = std::make_unique<QThreadPool>();
        ownedPool_->setMaxThreadCount(2); // DESIGN §3: decode workers, two threads
        pool_ = ownedPool_.get();
    }
}

StreamingPrefetchPool::~StreamingPrefetchPool()
{
    active_.store(false, std::memory_order_release);
    if (pool_)
        pool_->waitForDone();
}

void StreamingPrefetchPool::request(const QString& path, int64_t totalFrames, int /*sampleRate*/)
{
    if (cache_ && cache_->contains(path)) {
        emit ready(path);
        return;
    }
    if (inFlight_.contains(path))
        return;
    inFlight_.insert(path);

    auto media = std::make_shared<core::StreamingMedia>();
    media->ring = std::make_shared<core::StreamingRing>();
    media->sampleRate = targetRate_;
    media->totalFrames = totalFrames;
    media->ring->setTotalFrames(totalFrames);
    if (cache_)
        cache_->insert(path, media);

    const auto ring = media->ring;
    pool_->start([this, path, ring] {
        StreamingDecoder dec;
        QString openError;
        if (!dec.open(path, targetRate_)) {
            QMetaObject::invokeMethod(this, [this, path, openError] {
                finishFailed(path, openError.isEmpty()
                                       ? QStringLiteral("unrecognized or corrupt audio")
                                       : openError);
            }, Qt::QueuedConnection);
            return;
        }
        // Phase 1: peak-only scan of the whole file (no PCM retained) so the
        // timeline waveform appears without waiting for playback to reach
        // the tail. Discards audio; phase 2 re-reads for the ring.
        core::PeakBuilder peaks;
        {
            std::vector<float> chunk(kChunkFrames * 2);
            while (active_.load(std::memory_order_acquire)) {
                const std::size_t got = dec.readFrames(chunk.data(), kChunkFrames);
                if (got == 0)
                    break;
                for (std::size_t i = 0; i < got; ++i)
                    peaks.pushFrame(chunk[i * 2], chunk[i * 2 + 1]);
            }
        }
        const core::PeakPyramid pyramid = peaks.finish();
        QMetaObject::invokeMethod(
            this, [this, path, pyramid] { finishPeaks(path, pyramid); },
            Qt::QueuedConnection);
        if (!active_.load(std::memory_order_acquire))
            return;

        // Phase 2: prefetch pump. Rewinds and fills the ring ahead of the
        // mixer. Playhead jumps arrive only as want changes (DESIGN §4.4):
        // forward beyond the written position or backward beyond the
        // retained window re-seeks the decoder.
        if (!dec.seekToOutputFrame(0))
            return;
        ring->resetTo(0);
        ring->setWant(0);
        std::vector<float> buf(kPumpFrames * 2);
        while (active_.load(std::memory_order_acquire)) {
            const int64_t want = ring->wantPos();
            const int64_t write = ring->writePos();
            if (want > write) {
                if (!dec.seekToOutputFrame(want))
                    break;
                ring->resetTo(want);
            } else if (write - want > ring->capacity()) {
                if (!dec.seekToOutputFrame(want))
                    break;
                ring->resetTo(want);
            }
            const std::size_t free = ring->freeFrames();
            if (free == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            if (dec.atEof()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            const std::size_t maxChunk = std::min(free, kPumpFrames);
            const std::size_t made = dec.readFrames(buf.data(), maxChunk);
            if (made == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            ring->writeFrames(buf.data(), made);
        }
    });
    emit ready(path);
}

void StreamingPrefetchPool::waitForDone()
{
    active_.store(false, std::memory_order_release);
    if (pool_)
        pool_->waitForDone();
    inFlight_.clear();
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
}

void StreamingPrefetchPool::finishPeaks(const QString& path, const core::PeakPyramid& peaks)
{
    inFlight_.remove(path);
    if (cache_)
        cache_->setPeaks(path, peaks);
    emit peaksReady(path, peaks);
}

void StreamingPrefetchPool::finishFailed(const QString& path, const QString& error)
{
    inFlight_.remove(path);
    emit failed(path, error);
}

} // namespace ses::engine
