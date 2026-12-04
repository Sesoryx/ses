#pragma once
// Automation breakpoint evaluation (DESIGN §4.6/§5.5) — pure math shared by
// the RT mixer, the offline bounce, the timeline overlay, and golden tests,
// the same way FadeCurve.h is shared. Header-only and allocation-free: it
// only reads the lane's point array, so the audio callback can call it
// directly (ROADMAP P2 task 5).

#include "core/model/Project.h"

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
inline double automationSegmentValue(const AutomationPoint& a, const AutomationPoint& b, int64_t t)
{
    if (b.t == a.t)
        return b.value;
    const double frac = double(t - a.t) / double(b.t - a.t);
    switch (automationCurveFromString(a.curve)) {
    case AutomationCurve::Step:
        return a.value;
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

} // namespace ses::core
