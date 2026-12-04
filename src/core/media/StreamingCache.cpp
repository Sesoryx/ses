#include "core/media/StreamingCache.h"

namespace ses::core {

std::shared_ptr<StreamingMedia> StreamingCache::insert(const QString& key,
                                                       std::shared_ptr<StreamingMedia> media)
{
    Entry entry;
    entry.media = std::move(media);
    entry.lastUse = Clock::now();
    // Keep the pin state of an existing entry when replacing its source.
    const auto it = entries_.constFind(key);
    if (it != entries_.constEnd())
        entry.pinned = it->pinned;
    entries_.insert(key, std::move(entry));
    return entries_[key].media;
}

std::shared_ptr<StreamingMedia> StreamingCache::find(const QString& key)
{
    const auto it = entries_.find(key);
    if (it == entries_.end())
        return {};
    it->lastUse = Clock::now();
    return it->media;
}

void StreamingCache::setPeaks(const QString& key, PeakPyramid peaks)
{
    const auto it = entries_.find(key);
    if (it == entries_.end() || !it->media)
        return;
    it->media->peaks = std::move(peaks);
    it->media->peaksReady = true;
    it->lastUse = Clock::now();
}

void StreamingCache::pin(const QString& key)
{
    const auto it = entries_.find(key);
    if (it != entries_.end())
        it->pinned = true;
}

void StreamingCache::unpin(const QString& key)
{
    const auto it = entries_.find(key);
    if (it != entries_.end())
        it->pinned = false;
}

void StreamingCache::pinAll()
{
    for (auto& entry : entries_)
        entry.pinned = true;
}

void StreamingCache::unpinAll()
{
    for (auto& entry : entries_)
        entry.pinned = false;
}

int StreamingCache::pinnedCount() const
{
    int n = 0;
    for (const auto& entry : entries_)
        n += entry.pinned ? 1 : 0;
    return n;
}

int StreamingCache::evict(std::chrono::milliseconds grace, Clock::time_point now)
{
    int evicted = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        // (a) the cache (plus the worker pump, which holds its own copy of
        // the media) holds the only references — no live plan — and (b) the
        // reclaim grace has passed since the last use. In-flight pumps keep
        // use_count() above 1, so an active stream is never evicted early.
        const bool unreferenced = it->media.use_count() == 1;
        const bool idle = now - it->lastUse >= grace;
        if (!it->pinned && unreferenced && idle) {
            it = entries_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    return evicted;
}

} // namespace ses::core
