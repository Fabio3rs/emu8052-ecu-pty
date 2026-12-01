#pragma once

// Sub-pixel triangle cull for the live SDL scene.
//
// On a 1:1 pixel grid (no logical presentation, unit render scale) a GPU
// rasterizer only shades pixels whose centre (k + 0.5) a triangle covers. A
// triangle whose bounding box holds no pixel centre on some axis covers no
// sample, so dropping it leaves the image bit-identical. ~80% of the donor
// scene's triangles fall in this class at typical pane sizes.
//
// The box is widened by kPixelCullMargin: the GPU snaps vertices to 1/256 px
// (D3D11/12 8-bit subpixel) after SDL's float projection, which can move an
// edge onto a centre the unsnapped box just missed (seen as one differing
// pixel without the margin). The margin also absorbs the float rounding of
// the SSE2 path (< 2^-10 px for |coordinates| < 8192).
//
// Both paths are branch-free: the outcome is data dependent (~80/20), and a
// mispredicted branch per triangle cost more than the test itself. Without
// /arch, std::floor is a CRT call, so floor is built from a truncating
// conversion plus a compare mask. NaN coordinates keep the triangle.

#include <algorithm>

#if defined(_M_X64) || defined(__SSE2__) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define LAB_PIXEL_CULL_SSE2 1
#else
#define LAB_PIXEL_CULL_SSE2 0
#endif

// MSVC ignores plain inline for these helpers (and this project defines
// __forceinline=inline), so ask explicitly.
#if defined(_MSC_VER) && !defined(__clang__)
#define LAB_PIXEL_CULL_INLINE [[msvc::forceinline]] inline
#elif defined(__GNUC__) || defined(__clang__)
#define LAB_PIXEL_CULL_INLINE [[gnu::always_inline]] inline
#else
#define LAB_PIXEL_CULL_INLINE inline
#endif

namespace lab {

struct ScreenPoint {
    float x;
    float y;
};

inline constexpr float kPixelCullMargin = 1.0f / 64.0f;

// Scalar reference: [lo, hi] holds a pixel centre k + 0.5, i.e.
// floor(hi - 0.5) >= ceil(lo - 0.5), i.e. floor(hi - 0.5) >= lo - 0.5.
// Exact in double; the clamp keeps the cast defined.
LAB_PIXEL_CULL_INLINE bool span_covers_pixel_center(float lo, float hi) {
    const double h = static_cast<double>(hi) - 0.5;
    const double clamped = std::min(1.0e15, std::max(-1.0e15, h));
    const double t = static_cast<double>(static_cast<long long>(clamped));
    const double k = t - static_cast<double>(t > clamped);
    return !(k < static_cast<double>(lo) - 0.5) | (h != h);
}

LAB_PIXEL_CULL_INLINE bool
triangle_covers_pixel_center_scalar(const ScreenPoint &a, const ScreenPoint &b,
                                    const ScreenPoint &c, float origin_x,
                                    float origin_y) {
    const float x0 = origin_x + a.x, x1 = origin_x + b.x, x2 = origin_x + c.x;
    const float y0 = origin_y + a.y, y1 = origin_y + b.y, y2 = origin_y + c.y;
    const float min_x = std::min(x0, std::min(x1, x2));
    const float max_x = std::max(x0, std::max(x1, x2));
    const float min_y = std::min(y0, std::min(y1, y2));
    const float max_y = std::max(y0, std::max(y1, y2));
    // '&', not '&&': no short-circuit branch.
    return span_covers_pixel_center(min_x - kPixelCullMargin,
                                    max_x + kPixelCullMargin) &
           span_covers_pixel_center(min_y - kPixelCullMargin,
                                    max_y + kPixelCullMargin);
}

// True when the triangle, drawn at (origin_x + x, origin_y + y), may cover a
// pixel centre. The origin is added in float exactly as the SDL draw does.
LAB_PIXEL_CULL_INLINE bool
triangle_covers_pixel_center(const ScreenPoint &a, const ScreenPoint &b,
                             const ScreenPoint &c, float origin_x,
                             float origin_y) {
#if LAB_PIXEL_CULL_SSE2
    // Lanes: (x, y, -x, -y), so one max chain yields
    // (max_x, max_y, -min_x, -min_y).
    const __m128 origin = _mm_setr_ps(origin_x, origin_y, origin_x, origin_y);
    const __m128 negate_hi = _mm_setr_ps(0.0f, 0.0f, -0.0f, -0.0f);
    const __m128 pa =
        _mm_add_ps(_mm_setr_ps(a.x, a.y, a.x, a.y), origin);
    const __m128 pb =
        _mm_add_ps(_mm_setr_ps(b.x, b.y, b.x, b.y), origin);
    const __m128 pc =
        _mm_add_ps(_mm_setr_ps(c.x, c.y, c.x, c.y), origin);
    const __m128 nan = _mm_or_ps(_mm_cmpunord_ps(pa, pb),
                                 _mm_cmpunord_ps(pc, pc));
    const __m128 box = _mm_max_ps(
        _mm_xor_ps(pa, negate_hi),
        _mm_max_ps(_mm_xor_ps(pb, negate_hi), _mm_xor_ps(pc, negate_hi)));
    // Lanes 0,1: H = max + margin - 0.5.
    // Lanes 2,3: -min + margin + 0.5 = -L, with L = min - margin - 0.5.
    constexpr float m = kPixelCullMargin;
    const __m128 w =
        _mm_add_ps(box, _mm_setr_ps(m - 0.5f, m - 0.5f, m + 0.5f, m + 0.5f));
    // floor(H): clamp into int32 range (|H| >= 2^24 is integral already, and
    // a clamped far box stays off-screen), truncate, step down if above.
    const __m128 limit = _mm_set1_ps(1.0e9f);
    const __m128 h = _mm_min_ps(
        _mm_max_ps(w, _mm_xor_ps(limit, _mm_set1_ps(-0.0f))), limit);
    const __m128 t = _mm_cvtepi32_ps(_mm_cvttps_epi32(h));
    const __m128 floor_h =
        _mm_sub_ps(t, _mm_and_ps(_mm_cmpgt_ps(t, h), _mm_set1_ps(1.0f)));
    const __m128 low = _mm_xor_ps(_mm_movehl_ps(w, w), _mm_set1_ps(-0.0f));
    // floor(H) >= L on x and y (not-less-than: NaN compares keep).
    const __m128 covers = _mm_or_ps(_mm_cmpnlt_ps(floor_h, low), nan);
    return (_mm_movemask_ps(covers) & 3) == 3;
#else
    return triangle_covers_pixel_center_scalar(a, b, c, origin_x, origin_y);
#endif
}

} // namespace lab
