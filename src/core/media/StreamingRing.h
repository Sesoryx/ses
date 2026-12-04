#pragma once
// ses::core — per-clip SPSC streaming prefetch ring (DESIGN.md §4.3, ROADMAP P2 task 4).
//
// A long file is not held as a whole MediaCache arena: a decode worker
// (engine/io/StreamingDecode) fills this ring ahead of the playhead while
// the RT mixer (engine/rt/PlanMixer) reads it contiguously. The ring is
// addressed by absolute source frames at the project rate, so the mixer
// derives the needed frame from the playhead — no RT cursor lookup, no
// allocation, no locks on the read side.
//
// Contract (DESIGN §2/§4 RT rules):
//   * single producer (decode worker) → writeFrames()/resetTo()
//   * single consumer (RT mixer)      → readFrames()/setWant()
//   * storage is allocated once in the constructor (off-RT); read/write
//     never allocate, never block, and are `noexcept`.
//   * a read of a frame the producer has not written (or has overwritten)
//     yields silence and counts toward the returned shortfall — the mixer
//     turns that into an underrun and never blocks.
//
// Frames are interleaved stereo f32 at the project rate, matching the
// MediaCache arena layout. Qt-free and std-only so both core/render
// (RenderPlan) and engine/rt (PlanMixer) can include it.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace ses::core {

class StreamingRing {
public:
    // 2 s at 48 kHz: enough prefetch headroom for block jitter without
    // pinning megabytes per streaming clip.
    static constexpr int64_t kDefaultCapacityFrames = 96000;

    explicit StreamingRing(int64_t capacityFrames = kDefaultCapacityFrames)
        : capacityFrames_(capacityFrames > 0 ? capacityFrames : kDefaultCapacityFrames)
        , data_(static_cast<std::size_t>(capacityFrames_) * 2, 0.0f)
    {
    }

    ~StreamingRing() = default;
    StreamingRing(const StreamingRing&) = delete;
    StreamingRing& operator=(const StreamingRing&) = delete;
    StreamingRing(StreamingRing&&) = delete;
    StreamingRing& operator=(StreamingRing&&) = delete;

    int64_t capacity() const noexcept { return capacityFrames_; }

    // Total file length in project-rate output frames. Set off-RT (GUI or
    // worker) before/within the first plan that references the ring; read
    // on RT only for bounds checks. 0/negative = unknown (decode to EOF).
    void setTotalFrames(int64_t total) { totalFrames_.store(total, std::memory_order_release); }
    int64_t totalFrames() const noexcept { return totalFrames_.load(std::memory_order_relaxed); }

    // Absolute source frame of the next frame the producer will write.
    int64_t writePos() const noexcept { return writeAbs_.load(std::memory_order_acquire); }
    // Absolute source frame the consumer most recently asked for. The
    // producer reads this to pace itself (never overwrite unread data).
    int64_t wantPos() const noexcept { return wantAbs_.load(std::memory_order_acquire); }

    // Consumer (RT): record the source frame it is about to read.
    void setWant(int64_t absStart) const noexcept
    {
        wantAbs_.store(absStart < 0 ? 0 : absStart, std::memory_order_release);
    }

    // Producer: discard everything and start writing at absStart. The old
    // samples stay in storage but become unreadable: the valid window after
    // the reset is [absStart, absStart + written) only.
    void resetTo(int64_t absStart) noexcept
    {
        const int64_t a = absStart < 0 ? 0 : absStart;
        validFrom_.store(a, std::memory_order_release);
        writeAbs_.store(a, std::memory_order_release);
    }

    // Producer: frames that can be written without overwriting unread data.
    std::size_t freeFrames() const noexcept
    {
        const int64_t write = writeAbs_.load(std::memory_order_acquire);
        const int64_t want = wantAbs_.load(std::memory_order_acquire);
        int64_t ahead = write - want;
        if (ahead < 0)
            ahead = 0; // consumer jumped ahead: pump must resetTo(want) first
        if (ahead >= capacityFrames_)
            return 0;
        return static_cast<std::size_t>(capacityFrames_ - ahead);
    }

    // Producer: write interleaved stereo frames at writePos. Returns the
    // frames actually written (<= frameCount, limited by free space).
    std::size_t writeFrames(const float* interleaved, std::size_t frameCount) noexcept
    {
        if (!interleaved || frameCount == 0)
            return 0;
        const std::size_t room = freeFrames();
        const std::size_t n = frameCount < room ? frameCount : room;
        if (n == 0)
            return 0;
        const int64_t base = writeAbs_.load(std::memory_order_relaxed);
        if (base > std::numeric_limits<int64_t>::max() - static_cast<int64_t>(n))
            return 0; // the address space is exhausted: never wrap the counter
        const std::size_t slot = static_cast<std::size_t>(base % capacityFrames_);
        // Copy in at most two contiguous runs (ring wrap).
        const std::size_t first = n < static_cast<std::size_t>(capacityFrames_) - slot
                                      ? n
                                      : static_cast<std::size_t>(capacityFrames_) - slot;
        std::memcpy(data_.data() + slot * 2, interleaved,
                    first * 2 * sizeof(float));
        if (n > first) {
            const std::size_t rest = n - first;
            std::memcpy(data_.data(), interleaved + first * 2,
                        rest * 2 * sizeof(float));
        }
        // Publish: consumers that acquire writePos see the samples above.
        writeAbs_.store(base + static_cast<int64_t>(n), std::memory_order_release);
        return n;
    }

    // Consumer: copy `frameCount` interleaved stereo frames starting at
    // absStart into out. Missing frames contribute silence (0). Returns the
    // number of frames actually available (== frameCount when fully
    // prefetched). Never throws, never allocates.
    std::size_t readFrames(int64_t absStart, float* out, std::size_t frameCount) const noexcept
    {
        if (!out || frameCount == 0)
            return 0;
        if (absStart < 0) {
            std::fill_n(out, frameCount * 2, 0.0f);
            return 0;
        }
        const int64_t write = writeAbs_.load(std::memory_order_acquire);
        const int64_t validFrom = validFrom_.load(std::memory_order_acquire);
        // Oldest frame still in the ring (frames before it were overwritten
        // or discarded by resetTo).
        int64_t oldest = write - capacityFrames_;
        if (oldest < validFrom)
            oldest = validFrom;
        if (oldest < 0)
            oldest = 0;

        std::size_t got = 0;
        std::size_t firstValid = frameCount;
        std::size_t lastValid = 0;
        if (capacityFrames_ > 0 && frameCount > 0) {
            const int64_t last = satAdd(absStart, frameCountI64(frameCount) - 1);
            if (last >= oldest && absStart < write) {
                const int64_t lo = absStart > oldest ? absStart : oldest;
                const int64_t hi = last < write - 1 ? last : write - 1;
                if (lo <= hi) {
                    firstValid = static_cast<std::size_t>(lo - absStart);
                    lastValid = static_cast<std::size_t>(hi - absStart);
                    got = lastValid - firstValid + 1;
                }
            }
        }
        if (got == 0) {
            std::fill_n(out, frameCount * 2, 0.0f);
            return 0;
        }
        std::fill_n(out, firstValid * 2, 0.0f);
        std::size_t slot = static_cast<std::size_t>(
            (absStart + static_cast<int64_t>(firstValid)) % capacityFrames_);
        std::size_t remaining = got;
        float* dst = out + firstValid * 2;
        while (remaining > 0) {
            const std::size_t run = std::min(
                remaining, static_cast<std::size_t>(capacityFrames_) - slot);
            std::memcpy(dst, data_.data() + slot * 2, run * 2 * sizeof(float));
            dst += run * 2;
            remaining -= run;
            slot = 0;
        }
        const std::size_t tail = frameCount - (lastValid + 1);
        if (tail > 0)
            std::fill_n(out + (lastValid + 1) * 2, tail * 2, 0.0f);
        return got;
    }

    // Consumer: true when every frame in [absStart, absStart+count) is
    // already prefetched (for silentAt / gate checks without copying).
    bool hasFrames(int64_t absStart, std::size_t count) const noexcept
    {
        if (count == 0)
            return true;
        if (absStart < 0)
            return false;
        const int64_t write = writeAbs_.load(std::memory_order_acquire);
        const int64_t validFrom = validFrom_.load(std::memory_order_acquire);
        int64_t oldest = write - capacityFrames_;
        if (oldest < validFrom)
            oldest = validFrom;
        if (oldest < 0)
            oldest = 0;
        return absStart >= oldest && satAdd(absStart, frameCountI64(count)) <= write;
    }

private:
    static int64_t satAdd(int64_t a, int64_t b) noexcept
    {
        if (b > 0 && a > std::numeric_limits<int64_t>::max() - b)
            return std::numeric_limits<int64_t>::max();
        if (b < 0 && a < std::numeric_limits<int64_t>::min() - b)
            return std::numeric_limits<int64_t>::min();
        return a + b;
    }

    static int64_t frameCountI64(std::size_t n) noexcept
    {
        return n > std::size_t(std::numeric_limits<int64_t>::max())
                   ? std::numeric_limits<int64_t>::max()
                   : static_cast<int64_t>(n);
    }

    const int64_t capacityFrames_;
    std::vector<float> data_; // capacityFrames_ * 2 floats, RT-owned after ctor
    mutable std::atomic<int64_t> writeAbs_{0};
    mutable std::atomic<int64_t> validFrom_{0};
    mutable std::atomic<int64_t> wantAbs_{0};
    mutable std::atomic<int64_t> totalFrames_{0};
};

} // namespace ses::core
