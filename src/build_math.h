// The arithmetic behind the AE build, with no AE SDK in sight.
//
// These two calculations decide what the built comp actually looks
// like, and both have caused production bugs:
//
//  * frame -> A_Time conversion silently lost subframe precision, which
//    collapsed every corner of a wrapped envelope onto the same integer
//    frame and destroyed the chase shape;
//  * the builder and the preview each had their own copy of the
//    envelope, and they drifted — one wrapped on an integer period, the
//    other on a fractional one, so the preview showed a phantom cycle
//    near the loop point that the comp did not have.
//
// So they live here, in plain types, with the builder and the preview
// both delegating to them and the tests able to reach them.

#pragma once

#include <cmath>

namespace build_math {

// Mirrors AE's A_Ratio / A_Time without dragging in the SDK.
struct TimeRatio { long  num = 30; unsigned long den = 1; };
struct TimeValue { long  value = 0; unsigned long scale = 1; };

// Subframe resolution multiplier. A_Time is an exact rational
// value/scale, so "frames at fps" is frames*den / num — but `value` is
// an integer, and at fps = {30,1} that rounds every fractional frame to
// a whole one. Scaling BOTH value and scale by 1000 keeps ~1ms of
// resolution at 30fps while staying far inside A_long's range for any
// realistic comp length. NTSC rates ({30000,1001}) were always fine;
// the plain integer rates were not.
inline constexpr long kSubframeScale = 1000;

inline TimeValue FramesToTime(double frames, TimeRatio fps)
{
    TimeValue t;
    if (fps.num <= 0) {
        t.value = 0;
        t.scale = 1;
        return t;
    }
    t.value = static_cast<long>(frames * fps.den * kSubframeScale + 0.5);
    t.scale = static_cast<unsigned long>(fps.num) * kSubframeScale;
    return t;
}

// A floating fps -> an exact rational, preserving the NTSC rates.
inline TimeRatio RatioFromFps(double fps)
{
    if (fps <= 0.01)                    return TimeRatio{ 24, 1 };
    if (std::fabs(fps - 23.976) < 0.01) return TimeRatio{ 24000, 1001 };
    if (std::fabs(fps - 29.97)  < 0.01) return TimeRatio{ 30000, 1001 };
    if (std::fabs(fps - 59.94)  < 0.01) return TimeRatio{ 60000, 1001 };
    return TimeRatio{ static_cast<long>(fps + 0.5), 1 };
}

// The ease on a hit's PEAK keyframe, as Noah's Light Hit presets set
// it: speed 0, influence 0..1 into (in) and out of (out) the peak. The
// start and end keys are linear. Zero influence = a plain linear key.
struct HitEase {
    double in_inf  = 0.0;
    double out_inf = 0.0;
};

namespace detail {

// One AE temporal-bezier segment from (x0,0|1) to (x3,1|0): solve the
// cubic's x for `x`, return its y. Control points are given directly.
inline double BezierY(double x, double x0, double y0, double x1, double y1,
                      double x2, double y2, double x3, double y3)
{
    double lo = 0.0, hi = 1.0, s = 0.5;
    for (int i = 0; i < 40; ++i) {            // x(s) is monotone here
        s = 0.5 * (lo + hi);
        const double u = 1.0 - s;
        const double xs = u*u*u*x0 + 3*u*u*s*x1 + 3*u*s*s*x2 + s*s*s*x3;
        if (xs < x) lo = s; else hi = s;
    }
    const double u = 1.0 - s;
    return u*u*u*y0 + 3*u*u*s*y1 + 3*u*s*s*y2 + s*s*s*y3;
}

} // namespace detail

// One hit, 0..1, at `local` frames after it fires: rise over `attack`,
// hold at the peak for `hold`, fall over `duration - attack`, zero
// outside. With an ease, the peak is approached and left at speed 0 —
// the curve AE plays for the preset's keys. The LINEAR side of the
// mixed segment is the stored ease AE puts on a linear key: speed =
// the chord's slope, influence 16.67 %, so its handle sits a SIXTH of
// the way along the chord. Checked against AE's own valueAtTime by
// PostPost's ease_check (max error 3e-12 over 136,800 samples); the old
// "a third along the chord" guess put the preview up to 3.5 % off.
// The comp is exact regardless (AE draws it from the baked keys); only
// the panel preview leans on this.
inline constexpr double kLinearKeyInfluence = 1.0 / 6.0;
inline double HitValue(double local, double attack, double duration,
                       double hold, HitEase ease = {})
{
    const double held  = (hold > 0.0) ? hold : 0.0;
    const double total = duration + held;
    if (total <= 0.0 || local < 0.0 || local >= total) return 0.0;

    double att = attack;
    if (att < 0.001)            att = 0.001;
    if (att > duration - 0.001) att = duration - 0.001;
    if (att < 0.001)            att = 0.001;
    const double fall = (duration - att > 0.001) ? duration - att : 0.001;

    if (local < att) {                                       // rising
        if (ease.in_inf <= 0.0) return local / att;
        return detail::BezierY(local, 0.0, 0.0,
                               att * kLinearKeyInfluence, kLinearKeyInfluence,
                               att * (1.0 - ease.in_inf), 1.0, att, 1.0);
    }
    if (local < att + held) return 1.0;                      // holding
    const double f0 = att + held;                            // falling
    if (ease.out_inf <= 0.0) return (total - local) / fall;
    return detail::BezierY(local, f0, 1.0, f0 + fall * ease.out_inf, 1.0,
                           f0 + fall * (1.0 - kLinearKeyInfluence),
                           kLinearKeyInfluence, total, 0.0);
}

// A light firing every `period` frames from `phase`: each firing plays
// the WHOLE hit, and where a firing starts before the previous one has
// finished the two overlap — the brighter wins, exactly as stacked
// copies of the preset combine under Lighten. Nothing is ever cut
// short. (This used to wrap a single hit on the period, which threw
// away the end of any hit longer than the gap: the light snapped off.)
//
// Seamlessness comes from this periodicity alone — frame period-1 and
// frame 0 are ordinary neighbours in continuous time. Do NOT "help" by
// pinning the last frame to the first: that plays two identical frames
// back to back, which is a visible freeze every loop.
//
// `period` must be the SAME fractional value the caller uses elsewhere
// (loop_frames / cycles, not an integer division of it).
inline double WrappedEnvelope(double phase, double t, double period,
                              double attack, double duration, double hold,
                              HitEase ease = {})
{
    if (period <= 0.0) return 0.0;
    const double total = duration + ((hold > 0.0) ? hold : 0.0);
    if (total <= 0.0) return 0.0;

    double local = std::fmod(t - phase, period);
    if (local < 0.0) local += period;
    double best = 0.0;
    for (; local < total; local += period) {     // this firing + earlier ones
        const double v = HitValue(local, attack, duration, hold, ease);
        if (v > best) best = v;
    }
    return best;
}

} // namespace build_math
