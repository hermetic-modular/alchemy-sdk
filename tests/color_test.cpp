/**
 * @file color_test.cpp
 * @brief Host and compile-time tests for alchemy::Hsv, alchemy::Rgb, and
 *        constexpr LedPanel color helpers.
 */

#include "alchemy/led/color.h"
#include "alchemy/led/panel.h"

#include <cstdio>
#include <type_traits>

namespace {

int failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond))                                                        \
        {                                                                   \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);     \
            ++failures;                                                     \
        }                                                                   \
    } while (0)

constexpr bool Eq(alchemy::Rgb a, alchemy::Rgb b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

bool NearRgb(alchemy::Rgb got, alchemy::Rgb want, int tol = 1)
{
    auto near = [tol](uint8_t a, uint8_t b) {
        const int d = static_cast<int>(a) - static_cast<int>(b);
        return d >= -tol && d <= tol;
    };
    return near(got.r, want.r) && near(got.g, want.g) && near(got.b, want.b);
}

/* ── Compile-time static_assert checks ──────────────────────────────────── */

static_assert(std::is_same_v<alchemy::Rgb, alchemy::LedPanel::Rgb>,
              "LedPanel::Rgb must alias alchemy::Rgb");

/* Primary and secondary corners across all 6 HSV sectors. */
static_assert(Eq(alchemy::Hsv::Deg(  0.f, 1.f, 1.f).ToRgb(), {255,   0,   0}));
static_assert(Eq(alchemy::Hsv::Deg( 60.f, 1.f, 1.f).ToRgb(), {255, 255,   0}));
static_assert(Eq(alchemy::Hsv::Deg(120.f, 1.f, 1.f).ToRgb(), {  0, 255,   0}));
static_assert(Eq(alchemy::Hsv::Deg(180.f, 1.f, 1.f).ToRgb(), {  0, 255, 255}));
static_assert(Eq(alchemy::Hsv::Deg(240.f, 1.f, 1.f).ToRgb(), {  0,   0, 255}));
static_assert(Eq(alchemy::Hsv::Deg(300.f, 1.f, 1.f).ToRgb(), {255,   0, 255}));
static_assert(Eq(alchemy::Hsv::Deg(360.f, 1.f, 1.f).ToRgb(), {255,   0,   0}));

/* Hue wrapping (negative and multi-turn) and S/V clamping. */
static_assert(Eq(alchemy::Hsv::Deg( -60.f, 1.f, 1.f).ToRgb(), {255,   0, 255}));
static_assert(Eq(alchemy::Hsv::Deg(-360.f, 1.f, 1.f).ToRgb(), {255,   0,   0}));
static_assert(Eq(alchemy::Hsv::Deg( 780.f, 1.f, 1.f).ToRgb(), {255, 255,   0}));
static_assert(Eq(alchemy::Hsv::Deg( 120.f, 2.f, 2.f).ToRgb(), {  0, 255,   0}));
static_assert(Eq(alchemy::Hsv::Deg( 120.f, -1.f, 0.5f).ToRgb(), {128, 128, 128}));
static_assert(Eq(alchemy::Hsv::Deg( 120.f, 1.f, -0.5f).ToRgb(), {  0,   0,   0}));

/* LedPanel::Hsv / Scale / Mix work in constexpr contexts. */
static_assert(Eq(alchemy::LedPanel::Hsv(0.0f, 1.f, 1.f), {255,   0,   0}));
static_assert(Eq(alchemy::LedPanel::Hsv(0.5f, 1.f, 1.f), {  0, 255, 255}));
static_assert(Eq(alchemy::LedPanel::Hsv(-0.25f, 1.f, 1.f),
                 alchemy::Hsv::Deg(270.f, 1.f, 1.f).ToRgb()));
static_assert(Eq(alchemy::LedPanel::Scale({200, 100, 50}, 0.5f), {100, 50, 25}));
static_assert(Eq(alchemy::LedPanel::Scale({200, 100, 50}, -1.f), {  0,  0,  0}));
static_assert(Eq(alchemy::LedPanel::Scale({200, 100, 50},  2.f), {200, 100, 50}));
static_assert(Eq(alchemy::LedPanel::Mix({0, 100, 200}, {200, 0, 100}, 0.5f),
                 {100, 50, 150}));
static_assert(Eq(alchemy::LedPanel::Mix({10, 20, 30}, {40, 50, 60}, 0.0f),
                 {10, 20, 30}));
static_assert(Eq(alchemy::LedPanel::Mix({10, 20, 30}, {40, 50, 60}, 1.0f),
                 {40, 50, 60}));

/* Fluent accent helpers work at compile time (including RGB -> HSV -> RGB). */
constexpr alchemy::Rgb kCoreRnd = {0xE8, 0x16, 0x02};
constexpr auto kRndHalo = alchemy::Hsv::FromRgb(kCoreRnd).WithV(0.85f).ToRgb();
constexpr auto kSpark =
    alchemy::Hsv::FromRgb(kCoreRnd).Shift(+24.f, -0.27f, +0.09f).ToRgb();
static_assert(Eq(alchemy::Hsv::FromRgb(kCoreRnd).ToRgb(), kCoreRnd));
static_assert(Eq(alchemy::Hsv::FromRgb({0x00, 0x74, 0x98}).ToRgb(),
                 {0x00, 0x74, 0x98}));
static_assert(Eq(alchemy::Hsv::FromRgb({0x88, 0x20, 0xFF}).ToRgb(),
                 {0x88, 0x20, 0xFF}));
static_assert(Eq(alchemy::Hsv::FromRgb({0x00, 0x00, 0x00}).ToRgb(),
                 {0x00, 0x00, 0x00}));
static_assert(Eq(alchemy::Hsv::FromRgb({0xFF, 0xFF, 0xFF}).ToRgb(),
                 {0xFF, 0xFF, 0xFF}));
static_assert(kRndHalo.r < kCoreRnd.r);
static_assert(kSpark.r == 255 && kSpark.g > kRndHalo.g && kSpark.b > kRndHalo.b);

/* ── Runtime checks ─────────────────────────────────────────────────────── */

void TestHsvDegAndNormEquivalence()
{
    for (int deg = -720; deg <= 720; deg += 15)
    {
        const float d   = static_cast<float>(deg);
        const auto  a   = alchemy::Hsv::Deg(d, 0.8f, 0.9f).ToRgb();
        const auto  b   = alchemy::Hsv::Norm(d / 360.f, 0.8f, 0.9f).ToRgb();
        const auto  c   = alchemy::LedPanel::Hsv(d / 360.f, 0.8f, 0.9f);
        CHECK(NearRgb(a, b, 1));
        CHECK(Eq(b, c));
    }
}

void TestFluentDerivers()
{
    const auto base = alchemy::Hsv::Deg(268.f, 0.88f, 1.0f);

    CHECK(Eq(base.WithH(120.f).WithSV(1.f, 1.f).ToRgb(), {0, 255, 0}));
    CHECK(Eq(base.WithS(0.f).WithV(0.5f).ToRgb(), {128, 128, 128}));
    CHECK(Eq(base.ScaleV(0.5f).ToRgb(), base.WithV(0.5f).ToRgb()));
    CHECK(Eq(base.ScaleV(-2.f).ToRgb(), {0, 0, 0}));
    CHECK(Eq(base.ScaleV(3.f).ToRgb(), base.WithV(1.f).ToRgb()));

    /* Hue wrap across 0°/360° boundary in Shift(). */
    const auto wrapped = alchemy::Hsv::Deg(350.f, 1.f, 1.f).Shift(+20.f);
    CHECK(NearRgb(wrapped.ToRgb(),
                  alchemy::Hsv::Deg(10.f, 1.f, 1.f).ToRgb(), 0));
    const auto wrapped_neg = alchemy::Hsv::Deg(10.f, 1.f, 1.f).Shift(-20.f);
    CHECK(NearRgb(wrapped_neg.ToRgb(),
                  alchemy::Hsv::Deg(350.f, 1.f, 1.f).ToRgb(), 0));
}

void TestEdgeRounding()
{
    /* Tiny negative hue must wrap cleanly to 0 rather than producing sector 6. */
    CHECK(Eq(alchemy::LedPanel::Hsv(-1e-9f, 1.f, 1.f), {255, 0, 0}));
    CHECK(Eq(alchemy::Hsv::Deg(-1e-7f, 1.f, 1.f).ToRgb(), {255, 0, 0}));
    CHECK(Eq(alchemy::LedPanel::Hsv(0.99999994f, 1.f, 1.f), {255, 0, 0}));
}

void TestRgbRoundTrip()
{
    /* Sampled grid across full 8-bit RGB cube must round-trip bit-exact. */
    for (int r = 0; r <= 255; r += 17)
    {
        for (int g = 0; g <= 255; g += 17)
        {
            for (int b = 0; b <= 255; b += 17)
            {
                const alchemy::Rgb in{ static_cast<uint8_t>(r),
                                       static_cast<uint8_t>(g),
                                       static_cast<uint8_t>(b) };
                const alchemy::Rgb out = alchemy::Hsv::FromRgb(in).ToRgb();
                CHECK(Eq(out, in));
            }
        }
    }
}

} // namespace

int main()
{
    TestHsvDegAndNormEquivalence();
    TestFluentDerivers();
    TestEdgeRounding();
    TestRgbRoundTrip();

    if (failures > 0)
    {
        std::printf("color_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("color_test: ok\n");
    return 0;
}
