// Sub-pixel cull of the live SDL scene: the fast (SSE2 when available) test
// must never drop a triangle whose box holds a pixel centre (that would change
// the image) and must drop every one that misses all centres even with twice
// the snapping margin (that is the whole speed-up).
#include "lab/PixelCull.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>

namespace {

using lab::ScreenPoint;

// Origin added in float like the SDL draw; the rest exact in double.
bool exact_covers(const ScreenPoint &a, const ScreenPoint &b,
                  const ScreenPoint &c, float ox, float oy, double margin) {
    const double xs[3] = {ox + a.x, ox + b.x, ox + c.x};
    const double ys[3] = {oy + a.y, oy + b.y, oy + c.y};
    const double lx = std::min({xs[0], xs[1], xs[2]}) - margin;
    const double hx = std::max({xs[0], xs[1], xs[2]}) + margin;
    const double ly = std::min({ys[0], ys[1], ys[2]}) - margin;
    const double hy = std::max({ys[0], ys[1], ys[2]}) + margin;
    return std::floor(hx - 0.5) >= std::ceil(lx - 0.5) &&
           std::floor(hy - 0.5) >= std::ceil(ly - 0.5);
}

TEST(LabPixelCull, ConservativeAndTightOnRandomTriangles) {
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> pos(-600.0f, 4600.0f);
    std::uniform_real_distribution<float> size(0.0f, 2.5f);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    std::uniform_real_distribution<float> origin(0.0f, 2000.0f);
    std::uniform_int_distribution<int> pixel(-600, 4600);
    // Corners near pixel centres hit the boundary cases.
    const float near_centre[] = {0.5f,          0.5f - 1e-4f, 0.5f + 1e-4f,
                                 0.5f - 0.015f, 0.5f + 0.015f, 0.0f, 0.49f};
    const double margin = lab::kPixelCullMargin;
    int kept = 0;
    constexpr int kCases = 2000000;
    for (int i = 0; i < kCases; ++i) {
        const float ox = (i & 4) ? origin(rng)
                                 : std::floor(origin(rng)) +
                                       ((i & 8) ? 0.5f : 0.0f);
        const float oy = 0.0f;
        ScreenPoint a;
        if (i & 1)
            a = {pos(rng), pos(rng)};
        else
            a = {static_cast<float>(pixel(rng)) + near_centre[rng() % 7] - ox,
                 static_cast<float>(pixel(rng)) + near_centre[rng() % 7]};
        const float s = size(rng);
        ScreenPoint b{a.x + s * (unit(rng) * 2 - 1),
                      a.y + s * (unit(rng) * 2 - 1)};
        const ScreenPoint c{a.x + s * (unit(rng) * 2 - 1),
                            a.y + s * (unit(rng) * 2 - 1)};
        if (i % 5 == 0)
            b.y = a.y;
        const bool covers = lab::triangle_covers_pixel_center(a, b, c, ox, oy);
        kept += covers;
        ASSERT_EQ(covers, lab::triangle_covers_pixel_center_scalar(a, b, c,
                                                                   ox, oy))
            << i;
        if (exact_covers(a, b, c, ox, oy, 0.0)) {
            ASSERT_TRUE(covers) << "would change the image, case " << i;
        }
        if (!exact_covers(a, b, c, ox, oy, 2.0 * margin)) {
            ASSERT_FALSE(covers) << "missed cull, case " << i;
        }
    }
    // Both outcomes must be exercised.
    EXPECT_GT(kept, kCases / 10);
    EXPECT_LT(kept, kCases - kCases / 10);
}

TEST(LabPixelCull, SpanMatchesExactFloorCeil) {
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> pos(-3000.0f, 5000.0f);
    std::uniform_real_distribution<float> width(0.0f, 3.0f);
    for (int i = 0; i < 1000000; ++i) {
        const float lo = pos(rng);
        const float hi = lo + width(rng);
        const bool expected = std::floor(static_cast<double>(hi) - 0.5) >=
                              std::ceil(static_cast<double>(lo) - 0.5);
        ASSERT_EQ(lab::span_covers_pixel_center(lo, hi), expected)
            << lo << ' ' << hi;
    }
    EXPECT_TRUE(lab::span_covers_pixel_center(0.5f, 0.5f));
    EXPECT_FALSE(lab::span_covers_pixel_center(0.51f, 1.49f));
    EXPECT_TRUE(lab::span_covers_pixel_center(1.49f, 1.5f));
}

TEST(LabPixelCull, ExtremeAndNonFiniteCoordinates) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    // A NaN corner keeps the triangle when the other axis holds a centre.
    EXPECT_TRUE(lab::triangle_covers_pixel_center({nan, 1.0f}, {1.0f, 0.2f},
                                                  {1.0f, 0.9f}, 0.0f, 0.0f));
    // Far off-screen sliver: culled; screen-spanning triangle: kept.
    EXPECT_FALSE(lab::triangle_covers_pixel_center(
        {3e20f, 1.0f}, {3e20f, 1.2f}, {3e20f, 1.1f}, 0.0f, 0.0f));
    EXPECT_TRUE(lab::triangle_covers_pixel_center(
        {-3e20f, -3e20f}, {3e20f, 3e20f}, {3e20f, -3e20f}, 0.0f, 0.0f));
    // y spans the centre 20.5 but x (10.6..11.4) falls between centres:
    // culled; shifted by a 0.4 px pane origin, x spans 11.5: kept.
    EXPECT_FALSE(lab::triangle_covers_pixel_center(
        {10.6f, 20.4f}, {11.4f, 20.6f}, {11.0f, 21.0f}, 0.0f, 0.0f));
    EXPECT_TRUE(lab::triangle_covers_pixel_center(
        {10.6f, 20.4f}, {11.4f, 20.6f}, {11.0f, 21.0f}, 0.4f, 0.0f));
}

} // namespace
