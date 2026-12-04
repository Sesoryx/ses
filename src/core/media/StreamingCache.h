#pragma once
// ses::core — StreamingCache: the GUI-side registry of long-file streaming
// sources (DESIGN.md §4.3, ROADMAP P2 task 4, §2.7).
//
// The counterpart to MediaCache: short files live there as whole decoded
// arenas; long files (over the threshold in engine/io/StreamingDecode.h)
// live here as a per-clip StreamingRing fed by the prefetch decode pool.
// Buffers follow the same lifetime rule as MediaCache arenas: pinned while
// the project is open; evictable only when (a) no live/retired RenderPlan
// references the ring and (b) the reclaim grace has passed. The published
// RenderPlan holds shared_ptrs to the rings (streamRefs), exactly like
// bufferRefs for arenas.
//
// Peaks: the prefetch worker scans the file once and the completed
// PeakPyramid is published here on the GUI thread (streamingPool peaksReady
// → setPeaks), so the timeline draws real waveforms for streaming clips.
// The ring itself is shared with the RT mixer and is lock-free (see
// StreamingRing.h). GUI thread only for everything in this class.

#include "core/media/AudioBuffer.h"
#include "core/media/StreamingRing.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <chrono>
#include <memory>

namespace ses::core {

struct StreamingMedia {
    std::shared_ptr<StreamingRing> ring;
    PeakPyramid peaks; // completed by the worker's scan, published on GUI
    bool peaksReady = false;
    int sampleRate = 48000; // project (target) rate
    int64_t totalFrames = 0; // project-rate output frames
};

class StreamingCache {
public:
    using Clock = std::chrono::steady_clock;

    std::shared_ptr<StreamingMedia> insert(const QString& key,
                                           std::shared_ptr<StreamingMedia> media);

    // Returns the entry and marks it used; nullptr when absent.
    std::shared_ptr<StreamingMedia> find(const QString& key);

    // Publishes the worker-scanned peaks for a streaming path. Ignored when
    // the path is absent (evicted mid-scan) — the next request re-scans.
    void setPeaks(const QString& key, PeakPyramid peaks);

    bool contains(const QString& key) const { return entries_.contains(key); }
    int size() const { return entries_.size(); }
    QStringList keys() const { return entries_.keys(); }

    // Pinned entries are never evicted (the project-open default).
    void pin(const QString& key);
    void unpin(const QString& key);
    void pinAll();
    void unpinAll();
    int pinnedCount() const;

    // Evicts entries that are (a) unpinned and referenced by nobody but the
    // cache and (b) idle for at least grace. Returns the number evicted.
    int evict(std::chrono::milliseconds grace, Clock::time_point now = Clock::now());

    // Drops every entry (project close).
    void clear() { entries_.clear(); }

private:
    struct Entry {
        std::shared_ptr<StreamingMedia> media;
        bool pinned = false;
        Clock::time_point lastUse;
    };

    QHash<QString, Entry> entries_;
};

} // namespace ses::core
