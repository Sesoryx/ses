#pragma once
// ses::core — FX insert DSP (ROADMAP P4 slice 1, DESIGN §4.2/§4.5).
//
// The v1 insert set is gain, a three-band biquad EQ, a zero-lookahead
// compressor, and a soft master limiter. Coefficient construction, filter
// math and the A/B gain curves exist exactly once, here, and are called
// identically by the RT mixer (engine/rt/PlanMixer), the offline bounce, the
// plan builder and any UI preview — the same rule as FadeCurve.h and
// Automation.h (DESIGN §1.4: one pure core implementation).
//
// Everything in this header is allocation-free and noexcept in its processing
// entry points, so the audio callback may call it directly (DESIGN §2). The
// immutable coefficients live in the plan (FxSpec); filter history and
// envelopes live in FxState outside the plan (DESIGN §4.2: "plans carry
// immutable coefficients and routing; RT state carries envelopes and filter
// history").
//
// Qt6::Core only for the FxInstance parameter parsing; the DSP itself is
// plain C++ and Qt-free.

#include "core/model/Project.h"

#include <QString>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ses::core {

// ---- coefficients -------------------------------------------------------------------

// One RBJ-cookbook biquad, normalized (a0 == 1).
struct BiquadCoeffs {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
};

namespace detail {

inline bool finite(double v) { return std::isfinite(v); }

// Reads a numeric param, applying `def` when the key is absent. Fails when
// the key is present but not a finite number — that is an invalid
// coefficient, not a default.
inline bool numParam(const QJsonObject& o, const char* key, double def, double& out)
{
    const auto it = o.constFind(QLatin1String(key));
    if (it == o.constEnd() || it->isUndefined() || it->isNull()) {
        out = def;
        return true;
    }
    if (!it->isDouble())
        return false;
    const double v = it->toDouble();
    if (!finite(v))
        return false;
    out = v;
    return true;
}

inline BiquadCoeffs normalize(double b0, double b1, double b2, double a0, double a1, double a2)
{
    BiquadCoeffs c;
    c.b0 = float(b0 / a0);
    c.b1 = float(b1 / a0);
    c.b2 = float(b2 / a0);
    c.a1 = float(a1 / a0);
    c.a2 = float(a2 / a0);
    return c;
}

} // namespace detail

// RBJ Audio EQ Cookbook, low-shelf with slope S = 1.
inline BiquadCoeffs biquadLowShelf(double sampleRate, double freq, double gainDb)
{
    const double a = std::pow(10.0, gainDb / 40.0);
    const double w0 = 2.0 * M_PI * freq / sampleRate;
    const double cw = std::cos(w0);
    const double alpha = std::sin(w0) / 2.0 * std::sqrt(2.0);
    const double sa = 2.0 * std::sqrt(a) * alpha;
    return detail::normalize(a * ((a + 1.0) - (a - 1.0) * cw + sa),
                             2.0 * a * ((a - 1.0) - (a + 1.0) * cw),
                             a * ((a + 1.0) - (a - 1.0) * cw - sa),
                             (a + 1.0) + (a - 1.0) * cw + sa,
                             -2.0 * ((a - 1.0) + (a + 1.0) * cw),
                             (a + 1.0) + (a - 1.0) * cw - sa);
}

// RBJ Audio EQ Cookbook, high-shelf with slope S = 1.
inline BiquadCoeffs biquadHighShelf(double sampleRate, double freq, double gainDb)
{
    const double a = std::pow(10.0, gainDb / 40.0);
    const double w0 = 2.0 * M_PI * freq / sampleRate;
    const double cw = std::cos(w0);
    const double alpha = std::sin(w0) / 2.0 * std::sqrt(2.0);
    const double sa = 2.0 * std::sqrt(a) * alpha;
    return detail::normalize(a * ((a + 1.0) + (a - 1.0) * cw + sa),
                             -2.0 * a * ((a - 1.0) + (a + 1.0) * cw),
                             a * ((a + 1.0) + (a - 1.0) * cw - sa),
                             (a + 1.0) - (a - 1.0) * cw + sa,
                             2.0 * ((a - 1.0) - (a + 1.0) * cw),
                             (a + 1.0) - (a - 1.0) * cw - sa);
}

// RBJ Audio EQ Cookbook, peaking EQ.
inline BiquadCoeffs biquadPeaking(double sampleRate, double freq, double gainDb, double q)
{
    const double a = std::pow(10.0, gainDb / 40.0);
    const double w0 = 2.0 * M_PI * freq / sampleRate;
    const double alpha = std::sin(w0) / (2.0 * q);
    const double cw = std::cos(w0);
    return detail::normalize(1.0 + alpha * a, -2.0 * cw, 1.0 - alpha * a,
                             1.0 + alpha / a, -2.0 * cw, 1.0 - alpha / a);
}

// ---- declared parameter ids (DESIGN §5.5, ROADMAP P4 automation) --------------------

// One id per FxSpec field an automation lane may drive. `fx.<id>.<param>`
// targets resolve to these at plan-build time (core/render/Automation.h holds
// the declared table); the DSP-unit conversion below is the same math
// makeFxSpec applies to static params, so an automated value and an equal
// static value produce bit-identical coefficients.
//
// Declared automatable (v1): the gain-law parameters processFx consumes
// exactly per sample. eq3 coefficients (band gains, frequencies, Q) are
// structural in v1: biquad coefficients cannot morph per sample without
// instability, and a block-rate morph would not land on exact samples.
enum class FxParam : uint8_t {
    None = 0,
    Gain,          // "gain" insert: gain (linear)
    CompThreshold, // "comp": thresholdDb (lane in dB)
    CompRatio,     //       ratio
    CompAttack,    //       attackMs
    CompRelease,   //       releaseMs
    CompMakeup,    //       makeupDb (lane in dB)
    LimCeiling,    // "limiter": ceilingDb (lane in dB)
    LimRelease,    //          releaseMs
    LimKnee,       // derived from ceilingDb — never a lane target
    Count
};

constexpr int kFxParams = int(FxParam::Count) - 1;

// Lane-unit -> DSP-unit conversion for one declared parameter. `v` arrives
// clamped to the parameter's declared domain (Automation.h). The formulas
// are exactly what makeFxSpec computes for static params.
inline float fxParamDspValue(FxParam p, double v, double sampleRate) noexcept
{
    switch (p) {
    case FxParam::CompThreshold:
    case FxParam::CompMakeup:
    case FxParam::LimCeiling:
        return float(std::pow(10.0, v / 20.0));
    case FxParam::LimKnee:
        return float(std::pow(10.0, (v - 2.0) / 20.0));
    case FxParam::CompRatio:
        return float(1.0 / v - 1.0);
    case FxParam::CompAttack:
    case FxParam::CompRelease:
    case FxParam::LimRelease:
        return float(std::exp(-1.0 / (v * 0.001 * sampleRate)));
    case FxParam::Gain:
    case FxParam::None:
    case FxParam::Count:
        break;
    }
    return float(v);
}

// ---- immutable spec -----------------------------------------------------------------

// Coefficients for one insert, built off the RT thread by makeFxSpec() and
// frozen into the RenderPlan. Trivially copyable, no heap, no Qt.
struct FxSpec {
    enum class Kind : uint8_t { None, Gain, Eq3, Comp, Limiter };

    Kind kind = Kind::None;

    // Gain
    float gain = 1.0f;

    // Eq3: low shelf, peaking mid, high shelf (applied in series).
    BiquadCoeffs eq[3];

    // Comp (zero-lookahead feed-forward; thresholds/limits are linear).
    float compThreshold = 0.17783f; // -15 dBFS
    float compSlope = -0.75f;       // 1/ratio - 1 (ratio 4)
    float compAtkCoef = 0.0f;       // one-pole coefficients, precomputed
    float compRelCoef = 0.0f;
    float compMakeup = 1.0f;

    // Limiter (soft knee 2 dB below the ceiling, instant attack, released
    // envelope; "soft" = quadratic blend across the knee).
    float limCeiling = 0.96605f; // -0.3 dBFS
    float limKnee = 0.76724f;    // ceiling x 10^(-2/20)
    float limRelCoef = 0.0f;
};

// Mutable DSP state — filter history plus detector envelopes. Lives in the
// RT mixer (sized at construction), never in the plan. One instance per
// insert slot.
struct FxState {
    // Biquad history, 3 bands x 2 channels (index = band*2 + channel).
    float x1[6] = { 0, 0, 0, 0, 0, 0 };
    float x2[6] = { 0, 0, 0, 0, 0, 0 };
    float y1[6] = { 0, 0, 0, 0, 0, 0 };
    float y2[6] = { 0, 0, 0, 0, 0, 0 };
    float env = 0.0f; // comp/limiter detector envelope (linear)

    void reset() noexcept
    {
        for (int i = 0; i < 6; ++i) {
            x1[i] = x2[i] = y1[i] = y2[i] = 0.0f;
        }
        env = 0.0f;
    }
};

namespace detail {

// One-pole smoothing coefficient for a time constant in milliseconds.
inline bool poleCoef(double ms, double sampleRate, double& out)
{
    if (!(ms > 0.0) || !finite(ms))
        return false;
    out = std::exp(-1.0 / (ms * 0.001 * sampleRate));
    return out >= 0.0 && out < 1.0;
}

} // namespace detail

// Builds the immutable spec for one FxInstance at `sampleRate`. Returns false
// for an unbuildable insert: unknown enabled type, non-numeric or non-finite
// parameters, or parameters outside their documented range. A disabled insert
// always builds as Kind::None (it is not in the audio path), whatever its
// type. No partial spec is produced: `out` is only assigned on success, so a
// rejected chain can never half-mutate sound (ROADMAP §5.1).
inline bool makeFxSpec(const FxInstance& fx, int sampleRate, FxSpec& out)
{
    if (sampleRate <= 0)
        return false;
    if (!fx.enabled) {
        out = FxSpec{};
        return true;
    }

    FxSpec spec;
    const QJsonObject p = fx.params;
    double v = 0.0;

    if (fx.type == QLatin1String("gain")) {
        spec.kind = FxSpec::Kind::Gain;
        if (!detail::numParam(p, "gain", 1.0, v) || v < 0.0 || v > 16.0)
            return false;
        spec.gain = fxParamDspValue(FxParam::Gain, v, double(sampleRate));
    } else if (fx.type == QLatin1String("eq3")) {
        spec.kind = FxSpec::Kind::Eq3;
        double lowDb = 0.0, midDb = 0.0, highDb = 0.0;
        double lowHz = 200.0, midHz = 1000.0, highHz = 4000.0, q = 0.9;
        if (!detail::numParam(p, "lowGainDb", 0.0, lowDb)
            || !detail::numParam(p, "midGainDb", 0.0, midDb)
            || !detail::numParam(p, "highGainDb", 0.0, highDb)
            || !detail::numParam(p, "lowFreq", lowHz, lowHz)
            || !detail::numParam(p, "midFreq", midHz, midHz)
            || !detail::numParam(p, "highFreq", highHz, highHz)
            || !detail::numParam(p, "midQ", q, q))
            return false;
        const double nyquist = double(sampleRate) / 2.0;
        const auto freqOk = [nyquist](double f) { return f > 0.0 && f < nyquist; };
        if (!freqOk(lowHz) || !freqOk(midHz) || !freqOk(highHz))
            return false;
        if (!(q > 0.05) || !(q <= 20.0))
            return false;
        spec.eq[0] = biquadLowShelf(double(sampleRate), lowHz, lowDb);
        spec.eq[1] = biquadPeaking(double(sampleRate), midHz, midDb, q);
        spec.eq[2] = biquadHighShelf(double(sampleRate), highHz, highDb);
    } else if (fx.type == QLatin1String("comp")) {
        spec.kind = FxSpec::Kind::Comp;
        double thrDb = -18.0, ratio = 4.0, atkMs = 10.0, relMs = 100.0, makeupDb = 0.0;
        if (!detail::numParam(p, "thresholdDb", thrDb, thrDb)
            || !detail::numParam(p, "ratio", ratio, ratio)
            || !detail::numParam(p, "attackMs", atkMs, atkMs)
            || !detail::numParam(p, "releaseMs", relMs, relMs)
            || !detail::numParam(p, "makeupDb", makeupDb, makeupDb))
            return false;
        if (thrDb < -120.0 || thrDb > 0.0)
            return false;
        if (ratio < 1.0 || ratio > 100.0)
            return false;
        double atk = 0.0, rel = 0.0;
        if (!detail::poleCoef(atkMs, double(sampleRate), atk)
            || !detail::poleCoef(relMs, double(sampleRate), rel))
            return false;
        spec.compThreshold = fxParamDspValue(FxParam::CompThreshold, thrDb, double(sampleRate));
        spec.compSlope = fxParamDspValue(FxParam::CompRatio, ratio, double(sampleRate));
        spec.compAtkCoef = fxParamDspValue(FxParam::CompAttack, atkMs, double(sampleRate));
        spec.compRelCoef = fxParamDspValue(FxParam::CompRelease, relMs, double(sampleRate));
        spec.compMakeup = fxParamDspValue(FxParam::CompMakeup, makeupDb, double(sampleRate));
    } else if (fx.type == QLatin1String("limiter")) {
        spec.kind = FxSpec::Kind::Limiter;
        double ceilDb = -0.3, relMs = 50.0;
        if (!detail::numParam(p, "ceilingDb", ceilDb, ceilDb)
            || !detail::numParam(p, "releaseMs", relMs, relMs))
            return false;
        if (ceilDb > 0.0 || ceilDb < -120.0)
            return false;
        double rel = 0.0;
        if (!detail::poleCoef(relMs, double(sampleRate), rel))
            return false;
        spec.limCeiling = fxParamDspValue(FxParam::LimCeiling, ceilDb, double(sampleRate));
        spec.limKnee = fxParamDspValue(FxParam::LimKnee, ceilDb, double(sampleRate));
        spec.limRelCoef = fxParamDspValue(FxParam::LimRelease, relMs, double(sampleRate));
    } else {
        return false; // unknown enabled insert type: unbuildable chain
    }

    out = spec;
    return true;
}

// ---- processing ---------------------------------------------------------------------

// Per-sample parameter overlay (ROADMAP P4 automation). Each slot is either
// nullptr ("use the static FxSpec field") or a pointer to `frames` DSP-unit
// values, one per sample frame. The arrays live in the caller's preallocated
// RT scratch and are filled from the shared automation evaluator right
// before the insert runs — never allocated here (DESIGN §2).
struct FxMod {
    const float* slot[kFxParams] = {};

    const float* get(FxParam p) const noexcept
    {
        const int i = int(p) - 1;
        return (i >= 0 && i < kFxParams) ? slot[i] : nullptr;
    }
    void set(FxParam p, const float* values) noexcept
    {
        const int i = int(p) - 1;
        if (i >= 0 && i < kFxParams)
            slot[i] = values;
    }
    bool empty() const noexcept
    {
        for (int i = 0; i < kFxParams; ++i)
            if (slot[i])
                return false;
        return true;
    }
};

// Runs one insert over an interleaved stereo block, in place. Allocation-free,
// no locks, noexcept: safe on the audio thread. `st` must be one slot's state
// and is kept across blocks (reset() on topology change). `mod` (optional)
// overlays declared parameters per sample; nullptr keeps the exact static
// path (bit-identical to pre-automation output).
inline void processFx(const FxSpec& spec, FxState& st, float* interleaved,
                      std::size_t frames, const FxMod* mod = nullptr) noexcept
{
    switch (spec.kind) {
    case FxSpec::Kind::None:
        return;
    case FxSpec::Kind::Gain: {
        const float* gm = mod ? mod->get(FxParam::Gain) : nullptr;
        const float g = spec.gain;
        if (!gm && g == 1.0f)
            return; // identity insert: keep the bits untouched
        for (std::size_t i = 0; i < frames; ++i) {
            const float gv = gm ? gm[i] : g;
            interleaved[i * 2] *= gv;
            interleaved[i * 2 + 1] *= gv;
        }
        return;
    }
    case FxSpec::Kind::Eq3: {
        for (int band = 0; band < 3; ++band) {
            const BiquadCoeffs& c = spec.eq[band];
            // An exactly identity band (b == a, e.g. a 0 dB shelf) is a
            // mathematical no-op — skip it instead of paying its rounding.
            if (c.b0 == 1.0f && c.b1 == c.a1 && c.b2 == c.a2)
                continue;
            for (int ch = 0; ch < 2; ++ch) {
                const int s = band * 2 + ch;
                float x1 = st.x1[s], x2 = st.x2[s], y1 = st.y1[s], y2 = st.y2[s];
                float* p = interleaved + ch;
                for (std::size_t i = 0; i < frames; ++i) {
                    const float x = *p;
                    const float y = c.b0 * x + c.b1 * x1 + c.b2 * x2 - c.a1 * y1 - c.a2 * y2;
                    x2 = x1;
                    x1 = x;
                    y2 = y1;
                    y1 = y;
                    *p = y;
                    p += 2;
                }
                st.x1[s] = x1;
                st.x2[s] = x2;
                st.y1[s] = y1;
                st.y2[s] = y2;
            }
        }
        return;
    }
    case FxSpec::Kind::Comp: {
        // Zero-lookahead feed-forward: the detector envelope (attack/release
        // one-pole) *is* the gain smoother, so the applied gain never steps.
        // Automated threshold/ratio/timing/makeup are consumed per sample, so
        // a step lands on its exact sample (ROADMAP P4).
        const float* thrM = mod ? mod->get(FxParam::CompThreshold) : nullptr;
        const float* slopeM = mod ? mod->get(FxParam::CompRatio) : nullptr;
        const float* atkM = mod ? mod->get(FxParam::CompAttack) : nullptr;
        const float* relM = mod ? mod->get(FxParam::CompRelease) : nullptr;
        const float* makeupM = mod ? mod->get(FxParam::CompMakeup) : nullptr;
        float env = st.env;
        const float thr = spec.compThreshold;
        float* p = interleaved;
        for (std::size_t i = 0; i < frames; ++i) {
            const float l = p[0];
            const float r = p[1];
            const float d = std::max(std::fabs(l), std::fabs(r));
            const float coef = d > env ? (atkM ? atkM[i] : spec.compAtkCoef)
                                       : (relM ? relM[i] : spec.compRelCoef);
            env = d + (env - d) * coef;
            const float thrI = thrM ? thrM[i] : thr;
            float g = makeupM ? makeupM[i] : spec.compMakeup;
            if (env > thrI)
                g *= std::pow(env / thrI, slopeM ? slopeM[i] : spec.compSlope);
            p[0] = l * g;
            p[1] = r * g;
            p += 2;
        }
        st.env = env;
        return;
    }
    case FxSpec::Kind::Limiter: {
        // Soft-knee peak limiter: instant attack on the released envelope,
        // quadratic blend from unity across the 2 dB knee to ceiling/level.
        // The knee always tracks the same sample's ceiling (both arrays are
        // filled from one lane value), so automation cannot cross the law.
        const float* ceilM = mod ? mod->get(FxParam::LimCeiling) : nullptr;
        const float* kneeM = mod ? mod->get(FxParam::LimKnee) : nullptr;
        const float* relM = mod ? mod->get(FxParam::LimRelease) : nullptr;
        float env = st.env;
        const float ceil = spec.limCeiling;
        const float knee = spec.limKnee;
        float* p = interleaved;
        for (std::size_t i = 0; i < frames; ++i) {
            const float l = p[0];
            const float r = p[1];
            const float d = std::max(std::fabs(l), std::fabs(r));
            env = d > env ? d : d + (env - d) * (relM ? relM[i] : spec.limRelCoef);
            const float ceilI = ceilM ? ceilM[i] : ceil;
            const float kneeI = kneeM ? kneeM[i] : knee;
            if (env > kneeI) {
                float g = 1.0f;
                if (env >= ceilI) {
                    g = ceilI / env;
                } else {
                    const float u = (env - kneeI) / (ceilI - kneeI);
                    g = 1.0f + u * u * (ceilI / env - 1.0f);
                }
                p[0] = l * g;
                p[1] = r * g;
            }
            p += 2;
        }
        st.env = env;
        return;
    }
    }
}

// ---- A/B gain curves (DESIGN §4.5) --------------------------------------------------

// Equal-power crossfade gains at smoothed fader position x in [0, 1]:
// gA = cos(x·π/2), gB = sin(x·π/2). Endpoints snap exactly so A-only and
// B-only are bit-precise (the A/B null test). Constant power:
// gA² + gB² == 1.
inline void abCrossfadeGains(float x, float& gA, float& gB) noexcept
{
    if (x <= 0.0f) {
        gA = 1.0f;
        gB = 0.0f;
        return;
    }
    if (x >= 1.0f) {
        gA = 0.0f;
        gB = 1.0f;
        return;
    }
    const float t = x * 1.5707963267948966f;
    gA = std::cos(t);
    gB = std::sin(t);
}

// Split-mode balance (DESIGN §4.5: "at center both are full-level in their own
// ear"): A fills the left ear, B the right, each fading out over the outer
// half of the fader travel. Returns mono gains; the caller folds each bus.
inline void abSplitGains(float x, float& gL, float& gR) noexcept
{
    const float t = std::clamp(x, 0.0f, 1.0f);
    gL = std::min(1.0f, 2.0f * (1.0f - t));
    gR = std::min(1.0f, 2.0f * t);
}

} // namespace ses::core