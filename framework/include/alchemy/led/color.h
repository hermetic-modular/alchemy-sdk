/**
 * @file color.h
 * @brief Compile-time RGB and HSV color types and derivation helpers.
 *
 * Provides `alchemy::Rgb` (aliased as `alchemy::LedPanel::Rgb`) and
 * `alchemy::Hsv` so firmwares can define a small set of core palette hues
 * and derive accent colors via `constexpr` HSV transforms with zero runtime
 * overhead:
 *
 *   constexpr auto kCoreRnd = alchemy::Hsv::Deg(5.f, 0.99f, 0.91f);
 *   constexpr auto kRndHalo = kCoreRnd.WithV(0.85f).ToRgb();
 *   constexpr auto kSpark   = kCoreRnd.Shift(+24.f, -0.27f, +0.09f).ToRgb();
 */

#pragma once

#include <cstdint>

namespace alchemy {

/** Single 8-bit RGB triplet. */
struct Rgb
{
    uint8_t r, g, b;
};

namespace detail {

constexpr float Clamp01(float x)
{
    return (x < 0.0f) ? 0.0f : ((x > 1.0f) ? 1.0f : x);
}

constexpr float Wrap01(float x)
{
    const int k = static_cast<int>(x);
    float     f = x - static_cast<float>(k);
    if (f < 0.0f)  f += 1.0f;
    if (f >= 1.0f) f  = 0.0f;
    return f;
}

constexpr float WrapDeg(float deg)
{
    if (deg >= 0.0f && deg < 360.0f) return deg;
    return Wrap01(deg / 360.0f) * 360.0f;
}

constexpr uint8_t ToU8(float x)
{
    return static_cast<uint8_t>(Clamp01(x) * 255.0f + 0.5f);
}

constexpr Rgb HsvUnitToRgb(float h01, float sat, float val)
{
    const float h = Wrap01(h01) * 6.0f;
    const float s = Clamp01(sat);
    const float v = Clamp01(val);

    int   sector = static_cast<int>(h);
    float f      = h - static_cast<float>(sector);
    if (sector >= 6)
    {
        sector = 0;
        f      = 0.0f;
    }

    const float p = v * (1.0f - s);
    const float q = v * (1.0f - s * f);
    const float t = v * (1.0f - s * (1.0f - f));

    float r = 0.0f, g = 0.0f, b = 0.0f;
    switch (sector)
    {
        case 0:  r = v; g = t; b = p; break;
        case 1:  r = q; g = v; b = p; break;
        case 2:  r = p; g = v; b = t; break;
        case 3:  r = p; g = q; b = v; break;
        case 4:  r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    return { ToU8(r), ToU8(g), ToU8(b) };
}

} // namespace detail

/**
 * Compile-time HSV color for palette authoring and accent derivation.
 *
 * Hue is stored in degrees (0..360, wrapping); saturation and value are
 * clamped to 0..1. Construct explicitly via Hsv::Deg() (degrees) or
 * Hsv::Norm() (0..1 hue).
 */
struct Hsv
{
    float h = 0.0f; ///< Hue in degrees (0..360, wraps).
    float s = 0.0f; ///< Saturation (0..1, clamped).
    float v = 0.0f; ///< Value / brightness (0..1, clamped).

    /** Construct from hue in degrees (0..360, wraps) and S/V (0..1). */
    static constexpr Hsv Deg(float h_deg, float sat, float val)
    {
        return { detail::WrapDeg(h_deg),
                 detail::Clamp01(sat),
                 detail::Clamp01(val) };
    }

    /** Construct from normalized hue (0..1, wraps) and S/V (0..1). */
    static constexpr Hsv Norm(float h01, float sat, float val)
    {
        return { detail::Wrap01(h01) * 360.0f,
                 detail::Clamp01(sat),
                 detail::Clamp01(val) };
    }

    /** Return a copy shifted by @p dh_deg degrees, @p ds sat, @p dv val. */
    constexpr Hsv Shift(float dh_deg, float ds = 0.0f, float dv = 0.0f) const
    {
        return Deg(h + dh_deg, s + ds, v + dv);
    }

    /** Return a copy with hue replaced (in degrees, wraps). */
    constexpr Hsv WithH(float h_deg) const { return Deg(h_deg, s, v); }

    /** Return a copy with saturation replaced (0..1, clamped). */
    constexpr Hsv WithS(float sat) const { return Deg(h, sat, v); }

    /** Return a copy with value replaced (0..1, clamped). */
    constexpr Hsv WithV(float val) const { return Deg(h, s, val); }

    /** Return a copy with saturation and value replaced (0..1, clamped). */
    constexpr Hsv WithSV(float sat, float val) const
    {
        return Deg(h, sat, val);
    }

    /** Return a copy with value multiplied by @p k (clamped to 0..1). */
    constexpr Hsv ScaleV(float k) const
    {
        return Deg(h, s, v * (k < 0.0f ? 0.0f : k));
    }

    /** Convert to 8-bit RGB. */
    constexpr Rgb ToRgb() const
    {
        return detail::HsvUnitToRgb(h / 360.0f, s, v);
    }
};

} // namespace alchemy
