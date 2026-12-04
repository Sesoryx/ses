#pragma once
// Automation breakpoint evaluation (DESIGN §4.6/§5.5) — pure math shared by
// the RT mixer, the offline bounce, the timeline overlay, and golden tests,
// the same way FadeCurve.h is shared. Header-only and allocation-free: it
// only reads the lane's point array, so the audio callback can call it
// directly (ROADMAP P2 task 5).
//
// P4 automation slice: this header also owns the declared target vocabulary
// (DESIGN §5.5 ParamPath), the per-target value domains, and the gate
// semantics of track.mute — so UI preview, the live mix and the bounce agree
// by construction. The DSP-unit conversion of FX values lives once in
// core/render/Fx.h beside makeFxSpec.

#include "core/model/Project.h"
#include "core/render/Fx.h"

#include <algorithm>
#include <cmath>

namespace ses::core {

// Segment curve as declared on the LEFT point of a segment (the editor's
// convention, matching the timeline overlay): "step" holds the left value
// until the right point, "exp" ramps exponentially, everything else
// ("linear" or unknown) interpolates linearly.
enum class AutomationCurve { Linear, Exp, Step };

inline AutomationCurve automationCurveFromString(const QString& s)
{
    if (s == QLatin1String("step"))
        return AutomationCurve::Step;
    if (s == QLatin1String("exp"))
        return AutomationCurve::Exp;
    return AutomationCurve::Linear;
}

// Value of one segment [a, b] (a.t <= t <= b.t, points sorted by t) by a's
// curve. Zero-width segments return b's value (the overlay's convention).
//
// Every point's value lands on its exact sample: a step segment holds a's
// value on [a.t, b.t) and the change to b's value is heard at sample b.t
// itself ("step lands on exact samples", ROADMAP P4). Linear and exp end on
// b's value at b.t for the same reason.
inline double automationSegmentValue(const AutomationPoint& a, const AutomationPoint& b, int64_t t)
{
    // Landing rule: at (or past) the right point the value IS b.value,
    // exactly — every point's value lands on its exact sample, whatever the
    // curve. Zero-width segments are covered by the same branch.
    if (t >= b.t)
        return b.value;
    const double frac = double(t - a.t) / double(b.t - a.t);
    switch (automationCurveFromString(a.curve)) {
    case AutomationCurve::Step:
        return a.value; // held on [a.t, b.t); the change lands at sample b.t
    case AutomationCurve::Exp:
        // Log-domain ramp when both endpoints are strictly positive (the
        // audio meaning of an exponential gain ramp); any non-positive
        // endpoint falls back to linear, which is always defined.
        if (a.value > 0.0 && b.value > 0.0)
            return a.value * std::pow(b.value / a.value, frac);
        return a.value + frac * (b.value - a.value);
    case AutomationCurve::Linear:
        break;
    }
    return a.value + frac * (b.value - a.value);
}

// Effective value of a lane at absolute timeline sample t. Held flat outside
// the first/last point (the overlay draws the same); an empty lane reads its
// defaultValue. Points must be sorted by t (ProjectModel keeps them so; the
// plan builder sorts its copy).
inline double automationValueAt(const QVector<AutomationPoint>& points, double defaultValue, int64_t t)
{
    if (points.isEmpty())
        return defaultValue;
    if (t <= points.first().t)
        return points.first().value;
    if (t >= points.last().t)
        return points.last().value;
    // Linear scan; lanes carry a handful of points, so the scan is cheap
    // even per sample on the RT path.
    for (int i = 0; i + 1 < points.size(); ++i) {
        const AutomationPoint& a = points[i];
        const AutomationPoint& b = points[i + 1];
        if (a.t <= t && t <= b.t)
            return automationSegmentValue(a, b, t);
    }
    return defaultValue; // unreachable for sorted points and t inside the span
}

// ---- declared targets (DESIGN §5.5, ROADMAP P4 automation) --------------------------
//
// ParamPath vocabulary: "track.gain", "track.pan", "track.mute" (gate),
// "fx.<id>.<param>", "ab.fader", "master.gain". Parsing is build-time only:
// the plan builder resolves lanes once, so the RT path never touches strings
// beyond the curve names. Unknown paths stay preserved in the project JSON
// but are never resolved into a plan (DESIGN §11.2).

enum class AutomationTargetKind : uint8_t {
    Unknown,
    TrackGain,  // "track.gain"
    TrackPan,   // "track.pan"
    TrackMute,  // "track.mute" — gate, value >= 0.5 mutes
    Fx,         // "fx.<id>.<param>"
    AbFader,    // "ab.fader" — 0 = A only, 1 = B only
    MasterGain, // "master.gain"
};

struct AutomationTarget {
    AutomationTargetKind kind = AutomationTargetKind::Unknown;
    QString entityId; // Fx only: the FxInstance id
    QString param;    // Fx only: the parameter name as written in the path

    bool known() const { return kind != AutomationTargetKind::Unknown; }
};

inline AutomationTarget parseAutomationTarget(const QString& path)
{
    AutomationTarget target;
    if (path == QLatin1String("track.gain")) {
        target.kind = AutomationTargetKind::TrackGain;
    } else if (path == QLatin1String("track.pan")) {
        target.kind = AutomationTargetKind::TrackPan;
    } else if (path == QLatin1String("track.mute")) {
        target.kind = AutomationTargetKind::TrackMute;
    } else if (path == QLatin1String("ab.fader")) {
        target.kind = AutomationTargetKind::AbFader;
    } else if (path == QLatin1String("master.gain")) {
        target.kind = AutomationTargetKind::MasterGain;
    } else if (path.startsWith(QLatin1String("fx."))) {
        // "fx.<id>.<param>": exactly one dot separates id and param, and
        // neither side may be empty (ids and param names carry no dots).
        const QString rest = path.mid(3);
        const int dot = rest.indexOf(QLatin1Char('.'));
        if (dot > 0 && dot == rest.lastIndexOf(QLatin1Char('.'))
            && dot + 1 < rest.size()) {
            target.kind = AutomationTargetKind::Fx;
            target.entityId = rest.left(dot);
            target.param = rest.mid(dot + 1);
        }
    }
    return target;
}

// The declared automatable FX parameters (v1): the gain-law parameters
// processFx consumes exactly per sample. eq3 coefficients are structural
// (see Fx.h) and resolve to false — such a lane is preserved but never
// resolved into a plan.
inline bool resolveFxParam(const QString& type, const QString& name, FxParam& out)
{
    if (type == QLatin1String("gain")) {
        if (name == QLatin1String("gain")) {
            out = FxParam::Gain;
            return true;
        }
    } else if (type == QLatin1String("comp")) {
        if (name == QLatin1String("thresholdDb"))
            out = FxParam::CompThreshold;
        else if (name == QLatin1String("ratio"))
            out = FxParam::CompRatio;
        else if (name == QLatin1String("attackMs"))
            out = FxParam::CompAttack;
        else if (name == QLatin1String("releaseMs"))
            out = FxParam::CompRelease;
        else if (name == QLatin1String("makeupDb"))
            out = FxParam::CompMakeup;
        else
            return false;
        return true;
    } else if (type == QLatin1String("limiter")) {
        if (name == QLatin1String("ceilingDb"))
            out = FxParam::LimCeiling;
        else if (name == QLatin1String("releaseMs"))
            out = FxParam::LimRelease;
        else
            return false;
        return true;
    }
    return false;
}

// Value domain of a declared target, in lane units. Automated values are
// clamped into the same ranges makeFxSpec validates for static FX params (a
// subset where the static side is unbounded), so an automated plan can never
// carry a value the DSP would call unbuildable or non-finite. Gains follow
// the project's validated gain range [0, 4]; pan and the A/B fader follow
// their natural laws; track.mute is a 0..1 gate.
inline void automationTargetDomain(AutomationTargetKind kind, FxParam param,
                                   double& min, double& max)
{
    if (kind == AutomationTargetKind::Fx) {
        switch (param) {
        case FxParam::Gain:
            min = 0.0, max = 16.0;
            return;
        case FxParam::CompThreshold:
        case FxParam::LimCeiling:
            min = -120.0, max = 0.0;
            return;
        case FxParam::CompRatio:
            min = 1.0, max = 100.0;
            return;
        case FxParam::CompAttack:
        case FxParam::CompRelease:
        case FxParam::LimRelease:
            min = 1e-3, max = 1e6; // ms: finite and strictly positive
            return;
        case FxParam::CompMakeup:
            min = -120.0, max = 120.0;
            return;
        default:
            break;
        }
        min = 0.0, max = 0.0;
        return;
    }
    switch (kind) {
    case AutomationTargetKind::TrackPan:
        min = -1.0, max = 1.0;
        return;
    case AutomationTargetKind::TrackMute:
    case AutomationTargetKind::AbFader:
        min = 0.0, max = 1.0;
        return;
    case AutomationTargetKind::TrackGain:
    case AutomationTargetKind::MasterGain:
        min = 0.0, max = 4.0;
        return;
    default:
        break;
    }
    min = 0.0, max = 0.0;
}

// Clamps one evaluated lane value into the target's domain. A non-finite
// value falls back to 0 (clamped), matching the mixer's long-standing rule
// for non-finite automation.
inline double clampAutomationValue(AutomationTargetKind kind, FxParam param, double raw)
{
    double min = 0.0, max = 0.0;
    automationTargetDomain(kind, param, min, max);
    const double v = std::isfinite(raw) ? raw : 0.0;
    return std::clamp(v, min, max);
}

// track.mute is a gate: the lane value mutes at >= 0.5 (the editor draws it
// as a step, but any declared curve is evaluated by the shared math above).
// An empty lane reads 0 — audible — matching the static fallback.
inline bool automationMutedAt(const QVector<AutomationPoint>& points, int64_t t)
{
    return automationValueAt(points, 0.0, t) >= 0.5;
}

} // namespace ses::core
