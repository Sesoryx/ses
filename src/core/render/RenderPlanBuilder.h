#pragma once
// ses::core — RenderPlanBuilder (DESIGN.md §4.2/§4.3, ROADMAP P2).
//
// GUI thread only. Turns a core::Project into an immutable core::RenderPlan:
// per-track mute/solo resolution, the P4 mix graph (track FX buses, A/B
// routing and bus chains, master gain + limiter), fade windows, and raw
// pointers into MediaCache arenas.
//
// The builder takes the decoded arenas it references (shared_ptr) so the plan
// keeps them alive while published. It never decodes and never touches the
// audio thread.
//
// Qt6::Core only — the same code path renders offline bounces (DESIGN §4.7).

#include "core/media/MediaCache.h"
#include "core/media/StreamingCache.h"
#include "core/model/Project.h"
#include "core/render/RenderPlan.h"

#include <QVector>

#include <memory>

namespace ses::core {

class RenderPlanBuilder {
public:
    // cache: decoded arenas keyed by media path (may be nullptr — a missing
    // arena is an honest silence for that clip, not a build failure).
    // streamingCache: long-file prefetch rings keyed by media path (may be
    // nullptr). A fully decoded arena wins over a ring when both exist.
    // bus: which dual-bus output the plan renders (P4 crossfades A/B; v1 both
    // routes through the single mix, matching the AbRouting "both" default).
    explicit RenderPlanBuilder(MediaCache* cache = nullptr,
                               StreamingCache* streamingCache = nullptr)
        : cache_(cache)
        , streamingCache_(streamingCache)
    {
    }

    // `ok` (optional) reports whether every FX chain and the master limiter
    // built into valid coefficients. On failure the returned plan carries
    // mix.valid == false and MUST NOT be published: the last valid plan stays
    // audible (ROADMAP §5.1). Clip routing and geometry are still filled in,
    // so callers can inspect the plan, but no partially valid chain is ever
    // applied to sound.
    RenderPlan build(const Project& project, bool* ok = nullptr);

private:
    MediaCache* cache_;
    StreamingCache* streamingCache_;
};

} // namespace ses::core
