#include <vise/native_registry.hpp>
#include <vise/soft_raster.hpp>
#include <vise/sprite_budget.hpp>

#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_warns = 0;
int g_overs = 0;

void budget_log(uint32_t, int over) noexcept
{
    if (over)
        ++g_overs;
    else
        ++g_warns;
}

void fail(const char* expr, int line)
{
    std::fprintf(stderr, "FAIL soft_raster_tests.cpp:%d: %s\n", line, expr);
    ++g_failures;
}

#define CHECK(expr)                 \
    do {                            \
        if (!(expr))                \
            fail(#expr, __LINE__);  \
    } while (0)

using vise::core::SoftGlyph;
using vise::core::SoftGlyphSource;
using vise::core::SoftRasterCache;
using vise::core::SoftRasterImage;
using vise::core::SoftRasterRequest;

void add_u8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }

void add_u16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void add_f32(std::vector<uint8_t>& out, float v)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, 4u);
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xffu));
}

void add_rgba(std::vector<uint8_t>& out, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    out.push_back(r);
    out.push_back(g);
    out.push_back(b);
    out.push_back(a);
}

const uint8_t* px(const std::vector<uint8_t>& img, int x, int y, int w)
{
    return img.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u;
}

bool nearly(const uint8_t* p, int r, int g, int b, int a, int slop)
{
    return std::abs(p[0] - r) <= slop && std::abs(p[1] - g) <= slop && std::abs(p[2] - b) <= slop &&
           std::abs(p[3] - a) <= slop;
}

struct GlyphUser {
    uint8_t alpha[16]{};
};

bool lookup_glyph(void*, uint8_t, uint32_t code, float, SoftGlyph& out) noexcept
{
    static uint8_t block[16];
    static uint8_t dots[16];
    std::memset(block, 255, sizeof(block));
    std::memset(dots, 255, sizeof(dots));
    out = {};
    if (code == 32u) {
        out.advance = 4.f;
        return true;
    }
    if (code == 0x2026u) {
        out.w = 4;
        out.h = 4;
        out.advance = 4.f;
        out.src_w = 4;
        out.src_h = 4;
        out.samples = dots;
        out.channels = 1;
        return true;
    }
    if (code == static_cast<uint32_t>('A')) {
        out.w = 4;
        out.h = 4;
        out.advance = 4.f;
        out.src_w = 4;
        out.src_h = 4;
        out.samples = block;
        out.channels = 1;
        return true;
    }
    return false;
}

vise_status_t draw(const std::vector<uint8_t>& cmds, std::vector<uint8_t>& img, int w, int h,
                   const SoftGlyphSource* glyphs = nullptr, const SoftRasterImage* images = nullptr,
                   uint32_t image_count = 0u, uint64_t* hash = nullptr)
{
    img.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 7u);
    SoftRasterRequest request{};
    request.width = static_cast<uint32_t>(w);
    request.height = static_cast<uint32_t>(h);
    request.commands = cmds.data();
    request.command_bytes = cmds.size();
    request.images = images;
    request.image_count = image_count;
    request.glyphs = glyphs;
    uint64_t local = 0u;
    const auto status = vise::core::soft_raster_render(request, img.data(), hash ? hash : &local);
    return status;
}

vise_status_t noop(void*, vise::core::NativeCallContext&) noexcept
{
    return VISE_OK;
}


// ---- Reference per-pixel compositor ----
// The formulas the row-span fast paths must reproduce exactly: every pixel
// is covered by the signed-distance / area coverage callbacks and blended
// one by one.
struct RefClip {
    float x, y, w, h;
};

int ref_clamp_u8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

void ref_blend(uint8_t* px, int r, int g, int b, int sa)
{
    if (sa <= 0)
        return;
    if (sa >= 255) {
        px[0] = static_cast<uint8_t>(r);
        px[1] = static_cast<uint8_t>(g);
        px[2] = static_cast<uint8_t>(b);
        px[3] = 255u;
        return;
    }
    const int inv = 255 - sa;
    px[0] = static_cast<uint8_t>((r * sa + px[0] * inv + 127) / 255);
    px[1] = static_cast<uint8_t>((g * sa + px[1] * inv + 127) / 255);
    px[2] = static_cast<uint8_t>((b * sa + px[2] * inv + 127) / 255);
    px[3] = static_cast<uint8_t>(sa + (px[3] * inv + 127) / 255);
}

void ref_blend_cov(uint8_t* px, const uint8_t c[4], float cov)
{
    if (!(cov > 0.f))
        return;
    const int sa = ref_clamp_u8(static_cast<int>(std::lround(static_cast<float>(c[3]) * std::min(cov, 1.f))));
    ref_blend(px, c[0], c[1], c[2], sa);
}

float ref_sd_round(float px, float py, float x, float y, float w, float h, float radius)
{
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hw = std::max(0.f, w * 0.5f);
    const float hh = std::max(0.f, h * 0.5f);
    const float rad = std::min(radius, std::min(hw, hh));
    const float qx = std::fabs(px - cx) - hw + rad;
    const float qy = std::fabs(py - cy) - hh + rad;
    const float ox = std::max(qx, 0.f);
    const float oy = std::max(qy, 0.f);
    return std::min(std::max(qx, qy), 0.f) + std::sqrt(ox * ox + oy * oy) - rad;
}

float ref_rect_coverage(float px, float py, float x, float y, float w, float h)
{
    const float x0 = px - 0.5f;
    const float y0 = py - 0.5f;
    const float ox = std::max(0.f, std::min(x0 + 1.f, x + w) - std::max(x0, x));
    const float oy = std::max(0.f, std::min(y0 + 1.f, y + h) - std::max(y0, y));
    return ox * oy;
}

float ref_fill_coverage(float px, float py, float x, float y, float w, float h, float radius)
{
    if (radius < 0.5f)
        return ref_rect_coverage(px, py, x, y, w, h);
    return std::clamp(0.5f - ref_sd_round(px, py, x, y, w, h, radius), 0.f, 1.f);
}

float ref_stroke_coverage(float px, float py, float x, float y, float w, float h, float radius,
                          float thickness)
{
    const float d = ref_sd_round(px, py, x, y, w, h, std::max(radius, 0.f));
    const float t = std::max(thickness, 0.f);
    if (d > 0.f)
        return std::clamp(0.5f - d, 0.f, 1.f);
    if (d < -t)
        return std::clamp(0.5f - (-t - d), 0.f, 1.f);
    return 1.f;
}

float ref_capsule_coverage(float px, float py, float x1, float y1, float x2, float y2,
                           float thickness)
{
    const float vx = x2 - x1;
    const float vy = y2 - y1;
    const float len2 = vx * vx + vy * vy;
    float t = 0.f;
    if (len2 > 0.f)
        t = std::clamp(((px - x1) * vx + (py - y1) * vy) / len2, 0.f, 1.f);
    const float dx = px - (x1 + vx * t);
    const float dy = py - (y1 + vy * t);
    const float dist = std::sqrt(dx * dx + dy * dy) - thickness * 0.5f;
    return std::clamp(0.5f - dist, 0.f, 1.f);
}

bool ref_clip_allows(const RefClip& clip, float px, float py)
{
    return px >= clip.x && py >= clip.y && px < clip.x + clip.w && py < clip.y + clip.h;
}

template <typename Cov>
void ref_paint_span(std::vector<uint8_t>& img, int width, int height, const RefClip& clip, float x,
                    float y, float w, float h, const uint8_t c[4], Cov cov)
{
    if (w <= 0.f || h <= 0.f || c[3] == 0u)
        return;
    const int x0 = std::max(0, static_cast<int>(std::floor(std::max(x, clip.x))) - 1);
    const int y0 = std::max(0, static_cast<int>(std::floor(std::max(y, clip.y))) - 1);
    const int x1 = std::min(width, static_cast<int>(std::ceil(std::min(x + w, clip.x + clip.w))) + 1);
    const int y1 = std::min(height, static_cast<int>(std::ceil(std::min(y + h, clip.y + clip.h))) + 1);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            const float cy = static_cast<float>(py) + 0.5f;
            if (!ref_clip_allows(clip, cx, cy))
                continue;
            ref_blend_cov(img.data() + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                          c, cov(cx, cy));
        }
    }
}

void ref_clear(std::vector<uint8_t>& img, int width, int height)
{
    img.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u, 0u);
    for (std::size_t i = 3u; i < img.size(); i += 4u)
        img[i] = 255u;
}

void ref_fill(std::vector<uint8_t>& img, int width, int height, const RefClip& clip, float x, float y,
              float w, float h, float radius, const uint8_t c[4])
{
    if (radius < 0.5f) {
        const int px0 = std::max(0, static_cast<int>(std::floor(x - 0.5f)));
        const int py0 = std::max(0, static_cast<int>(std::floor(y - 0.5f)));
        const int px1 = std::min(width, static_cast<int>(std::ceil(x + w + 0.5f)));
        const int py1 = std::min(height, static_cast<int>(std::ceil(y + h + 0.5f)));
        for (int py = py0; py < py1; ++py) {
            for (int px = px0; px < px1; ++px) {
                const float cx = static_cast<float>(px) + 0.5f;
                const float cy = static_cast<float>(py) + 0.5f;
                if (!ref_clip_allows(clip, cx, cy))
                    continue;
                ref_blend_cov(img.data() + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                              c, ref_rect_coverage(cx, cy, x, y, w, h));
            }
        }
        return;
    }
    const float pad = std::max(radius, 1.f);
    ref_paint_span(img, width, height, clip, x - pad, y - pad, w + pad * 2.f, h + pad * 2.f, c,
                   [&](float cx, float cy) { return ref_fill_coverage(cx, cy, x, y, w, h, radius); });
}

void ref_stroke(std::vector<uint8_t>& img, int width, int height, const RefClip& clip, float x,
                float y, float w, float h, float radius, float thick, const uint8_t c[4])
{
    const float pad = std::max(radius, 1.f) + thick;
    ref_paint_span(img, width, height, clip, x - pad, y - pad, w + pad * 2.f, h + pad * 2.f, c,
                   [&](float cx, float cy) { return ref_stroke_coverage(cx, cy, x, y, w, h, radius, thick); });
}

void ref_line(std::vector<uint8_t>& img, int width, int height, const RefClip& clip, float x1, float y1,
              float x2, float y2, float thick, const uint8_t c[4])
{
    const float minx = std::min(x1, x2) - thick;
    const float miny = std::min(y1, y2) - thick;
    const float maxx = std::max(x1, x2) + thick;
    const float maxy = std::max(y1, y2) + thick;
    ref_paint_span(img, width, height, clip, minx, miny, maxx - minx, maxy - miny, c,
                   [&](float cx, float cy) { return ref_capsule_coverage(cx, cy, x1, y1, x2, y2, thick); });
}

void ref_gradient(std::vector<uint8_t>& img, int width, int height, const RefClip& clip, float x,
                  float y, float w, float h, const uint8_t from[4], const uint8_t to[4], uint8_t dir)
{
    const int x0 = std::max(0, static_cast<int>(std::floor(x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y)));
    const int x1 = std::min(width, static_cast<int>(std::ceil(x + w)));
    const int y1 = std::min(height, static_cast<int>(std::ceil(y + h)));
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            const float cy = static_cast<float>(py) + 0.5f;
            if (!ref_clip_allows(clip, cx, cy))
                continue;
            const float cov = ref_rect_coverage(cx, cy, x, y, w, h);
            if (!(cov > 0.f))
                continue;
            const float t = dir == 0u ? (w > 0.f ? std::clamp((cx - x) / w, 0.f, 1.f) : 0.f)
                                      : (h > 0.f ? std::clamp((cy - y) / h, 0.f, 1.f) : 0.f);
            uint8_t c[4];
            for (int i = 0; i < 4; ++i)
                c[i] = static_cast<uint8_t>(std::lround(static_cast<float>(from[i]) * (1.f - t) +
                                                       static_cast<float>(to[i]) * t));
            ref_blend_cov(img.data() + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                          c, cov);
        }
    }
}

struct TestRng {
    uint32_t state = 1u;
    float next()
    {
        state = state * 1664525u + 1013904223u;
        return static_cast<float>(state >> 8) / 16777216.f;
    }
    float range(float a, float b) { return a + (b - a) * next(); }
    int range_i(int a, int b) { return a + static_cast<int>(next() * static_cast<float>(b - a + 1)); }
};

// The row-span fast paths must be pixel-identical to the per-pixel reference
// (same coverage callbacks, same blend) for every shape, colour and clip.
void test_row_span_equivalence()
{
    constexpr int kWidth = 48;
    constexpr int kHeight = 40;
    TestRng rng{0xC0FFEEu};
    int mismatches = 0;
    int cases = 0;
    auto report = [&](const char* what, const std::vector<uint8_t>& got, const std::vector<uint8_t>& want) {
        ++cases;
        if (got == want)
            return;
        ++mismatches;
        if (mismatches <= 8) {
            for (std::size_t i = 0; i < got.size(); ++i) {
                if (got[i] != want[i]) {
                    std::fprintf(stderr,
                                 "MISMATCH %s: pixel (%zu,%zu) channel %zu: got %u want %u\n", what,
                                 (i / 4u) % kWidth, (i / 4u) / kWidth, i % 4u, got[i], want[i]);
                    break;
                }
            }
        }
    };
    const auto make_clip = [&](std::vector<uint8_t>& cmds, RefClip& clip) -> bool {
        if (rng.next() >= 0.6f) {
            clip = RefClip{0.f, 0.f, static_cast<float>(kWidth), static_cast<float>(kHeight)};
            return false;
        }
        const float cx = rng.range(-4.f, static_cast<float>(kWidth) - 2.f);
        const float cy = rng.range(-4.f, static_cast<float>(kHeight) - 2.f);
        const float cw = rng.range(1.f, static_cast<float>(kWidth));
        const float ch = rng.range(1.f, static_cast<float>(kHeight));
        add_u8(cmds, 6);
        add_f32(cmds, cx);
        add_f32(cmds, cy);
        add_f32(cmds, cw);
        add_f32(cmds, ch);
        const float x0 = std::max(0.f, cx);
        const float y0 = std::max(0.f, cy);
        const float x1 = std::min(static_cast<float>(kWidth), cx + cw);
        const float y1 = std::min(static_cast<float>(kHeight), cy + ch);
        clip = RefClip{x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
        return true;
    };
    const auto end_clip = [&](std::vector<uint8_t>& cmds, bool clipped) {
        if (clipped)
            add_u8(cmds, 7);
    };
    const auto random_color = [&](uint8_t c[4]) {
        c[0] = static_cast<uint8_t>(rng.range_i(0, 255));
        c[1] = static_cast<uint8_t>(rng.range_i(0, 255));
        c[2] = static_cast<uint8_t>(rng.range_i(0, 255));
        const int alphas[5] = {255, 255, 200, 128, 40};
        c[3] = static_cast<uint8_t>(alphas[rng.range_i(0, 4)]);
    };

    // Rounded / sharp fills.
    for (int i = 0; i < 400; ++i) {
        std::vector<uint8_t> cmds;
        RefClip clip;
        const bool clipped = make_clip(cmds, clip);
        const float x = rng.range(-8.f, static_cast<float>(kWidth) - 2.f);
        const float y = rng.range(-8.f, static_cast<float>(kHeight) - 2.f);
        const float w = rng.range(1.f, static_cast<float>(kWidth));
        const float h = rng.range(1.f, static_cast<float>(kHeight));
        const float radius = rng.next() < 0.2f ? rng.range(0.f, 0.49f)
                                                : rng.range(0.5f, std::min(w, h) * 0.75f + 3.f);
        uint8_t c[4];
        random_color(c);
        add_u8(cmds, 1);
        add_f32(cmds, x); add_f32(cmds, y); add_f32(cmds, w); add_f32(cmds, h); add_f32(cmds, radius);
        for (int k = 0; k < 4; ++k) add_u8(cmds, c[k]);
        end_clip(cmds, clipped);
        std::vector<uint8_t> got;
        CHECK(draw(cmds, got, kWidth, kHeight) == VISE_OK);
        std::vector<uint8_t> want;
        ref_clear(want, kWidth, kHeight);
        ref_fill(want, kWidth, kHeight, clip, x, y, w, h, radius, c);
        { char d[256]; std::snprintf(d, sizeof(d), "fill x=%.4f y=%.4f w=%.4f h=%.4f r=%.4f a=%d clip=(%.2f,%.2f,%.2f,%.2f)", x, y, w, h, radius, (int)c[3], clip.x, clip.y, clip.w, clip.h); report(d, got, want); }
    }

    // Strokes.
    for (int i = 0; i < 400; ++i) {
        std::vector<uint8_t> cmds;
        RefClip clip;
        const bool clipped = make_clip(cmds, clip);
        const float x = rng.range(-8.f, static_cast<float>(kWidth) - 2.f);
        const float y = rng.range(-8.f, static_cast<float>(kHeight) - 2.f);
        const float w = rng.range(1.f, static_cast<float>(kWidth));
        const float h = rng.range(1.f, static_cast<float>(kHeight));
        const float radius = rng.next() < 0.2f ? 0.f : rng.range(0.5f, std::min(w, h) * 0.75f + 3.f);
        const float thick = rng.next() < 0.15f ? 0.f : rng.range(0.5f, 9.f);
        uint8_t c[4];
        random_color(c);
        add_u8(cmds, 2);
        add_f32(cmds, x); add_f32(cmds, y); add_f32(cmds, w); add_f32(cmds, h); add_f32(cmds, radius);
        add_f32(cmds, thick);
        for (int k = 0; k < 4; ++k) add_u8(cmds, c[k]);
        end_clip(cmds, clipped);
        std::vector<uint8_t> got;
        CHECK(draw(cmds, got, kWidth, kHeight) == VISE_OK);
        std::vector<uint8_t> want;
        ref_clear(want, kWidth, kHeight);
        ref_stroke(want, kWidth, kHeight, clip, x, y, w, h, radius, thick, c);
        report("stroke", got, want);
    }

    // Capsule lines, including axis-aligned and degenerate ones.
    for (int i = 0; i < 400; ++i) {
        std::vector<uint8_t> cmds;
        RefClip clip;
        const bool clipped = make_clip(cmds, clip);
        float x1 = rng.range(-6.f, static_cast<float>(kWidth) + 6.f);
        float y1 = rng.range(-6.f, static_cast<float>(kHeight) + 6.f);
        float x2 = rng.range(-6.f, static_cast<float>(kWidth) + 6.f);
        float y2 = rng.range(-6.f, static_cast<float>(kHeight) + 6.f);
        const int kind = rng.range_i(0, 5);
        if (kind == 0) y2 = y1;                       // horizontal
        else if (kind == 1) x2 = x1;                  // vertical
        else if (kind == 2) { x2 = x1; y2 = y1; }     // zero length
        else if (kind == 3) { x2 = x1 + 20.f; y2 = y1 + 20.f; } // 45 degrees
        const float thick = rng.range(0.f, 7.f);
        uint8_t c[4];
        random_color(c);
        add_u8(cmds, 3);
        add_f32(cmds, x1); add_f32(cmds, y1); add_f32(cmds, x2); add_f32(cmds, y2); add_f32(cmds, thick);
        for (int k = 0; k < 4; ++k) add_u8(cmds, c[k]);
        end_clip(cmds, clipped);
        std::vector<uint8_t> got;
        CHECK(draw(cmds, got, kWidth, kHeight) == VISE_OK);
        std::vector<uint8_t> want;
        ref_clear(want, kWidth, kHeight);
        ref_line(want, kWidth, kHeight, clip, x1, y1, x2, y2, thick, c);
        report("line", got, want);
    }

    // Gradients, both directions.
    for (int i = 0; i < 200; ++i) {
        std::vector<uint8_t> cmds;
        RefClip clip;
        const bool clipped = make_clip(cmds, clip);
        const float x = rng.range(-4.f, static_cast<float>(kWidth) - 2.f);
        const float y = rng.range(-4.f, static_cast<float>(kHeight) - 2.f);
        const float w = rng.range(1.f, static_cast<float>(kWidth));
        const float h = rng.range(1.f, static_cast<float>(kHeight));
        uint8_t from[4], to[4];
        random_color(from);
        random_color(to);
        const uint8_t dir = static_cast<uint8_t>(rng.range_i(0, 1));
        add_u8(cmds, 4);
        add_f32(cmds, x); add_f32(cmds, y); add_f32(cmds, w); add_f32(cmds, h);
        for (int k = 0; k < 4; ++k) add_u8(cmds, from[k]);
        for (int k = 0; k < 4; ++k) add_u8(cmds, to[k]);
        add_u8(cmds, dir);
        end_clip(cmds, clipped);
        std::vector<uint8_t> got;
        CHECK(draw(cmds, got, kWidth, kHeight) == VISE_OK);
        std::vector<uint8_t> want;
        ref_clear(want, kWidth, kHeight);
        ref_gradient(want, kWidth, kHeight, clip, x, y, w, h, from, to, dir);
        report("gradient", got, want);
    }

    CHECK(cases == 1400);
    CHECK(mismatches == 0);

    // Clear: an unaligned buffer is filled completely, and a cached skip
    // leaves the buffer alone.
    {
        std::vector<uint8_t> storage(10u * 6u * 4u + 1u, 0x5Au);
        SoftRasterRequest request{};
        request.width = 10u;
        request.height = 6u;
        uint64_t hash = 0u;
        CHECK(vise::core::soft_raster_render(request, storage.data() + 1u, &hash) == VISE_OK);
        for (std::size_t i = 1u; i < storage.size(); ++i) {
            const std::size_t ch = (i - 1u) % 4u;
            CHECK(storage[i] == (ch == 3u ? 255u : 0u));
        }
        CHECK(storage[0] == 0x5Au);
    }
}

} // namespace

int main()
{
    std::vector<uint8_t> img;
    std::vector<uint8_t> cmds;
    CHECK(draw(cmds, img, 4, 3) == VISE_OK);
    CHECK(img.size() == 4u * 3u * 4u);
    for (std::size_t i = 0; i < img.size(); i += 4u)
        CHECK(img[i] == 0 && img[i + 1] == 0 && img[i + 2] == 0 && img[i + 3] == 255);

    cmds.clear();
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 16.f); add_f32(cmds, 16.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 10, 20, 30, 255);
    CHECK(draw(cmds, img, 16, 16) == VISE_OK);
    CHECK(nearly(px(img, 8, 8, 16), 10, 20, 30, 255, 0));
    const uint8_t* edge = px(img, 0, 8, 16);
    CHECK(edge[0] == 10);

    std::vector<uint8_t> sharp = cmds;
    std::vector<uint8_t> round = cmds;
    round[1 + 16] = 0; // radius float starts after op + 4 floats; set radius to a sub-0.5 value below
    // Rebuild radius 0.25 explicitly.
    round.clear();
    add_u8(round, 1);
    add_f32(round, 0.f); add_f32(round, 0.f); add_f32(round, 16.f); add_f32(round, 16.f); add_f32(round, 0.25f);
    add_rgba(round, 10, 20, 30, 255);
    std::vector<uint8_t> img_r;
    CHECK(draw(sharp, img, 16, 16) == VISE_OK);
    CHECK(draw(round, img_r, 16, 16) == VISE_OK);
    CHECK(std::memcmp(img.data(), img_r.data(), img.size()) == 0);

    cmds.clear();
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 32.f); add_f32(cmds, 32.f); add_f32(cmds, 12.f);
    add_rgba(cmds, 255, 255, 255, 255);
    CHECK(draw(cmds, img, 32, 32) == VISE_OK);
    const int center = px(img, 16, 16, 32)[0];
    const int corner = px(img, 0, 0, 32)[0];
    CHECK(corner < center);

    cmds.clear();
    add_u8(cmds, 2);
    add_f32(cmds, 2.f); add_f32(cmds, 2.f); add_f32(cmds, 28.f); add_f32(cmds, 28.f);
    add_f32(cmds, 4.f); add_f32(cmds, 2.f);
    add_rgba(cmds, 0, 255, 0, 255);
    CHECK(draw(cmds, img, 32, 32) == VISE_OK);
    CHECK(nearly(px(img, 16, 16, 32), 0, 0, 0, 255, 0));
    CHECK(px(img, 2, 16, 32)[1] > 0);

    cmds.clear();
    add_u8(cmds, 4);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 32.f); add_f32(cmds, 8.f);
    add_rgba(cmds, 0, 0, 0, 255);
    add_rgba(cmds, 255, 0, 0, 255);
    add_u8(cmds, 0);
    CHECK(draw(cmds, img, 32, 8) == VISE_OK);
    CHECK(px(img, 0, 4, 32)[0] < 40);
    CHECK(px(img, 31, 4, 32)[0] > 200);

    cmds.clear();
    add_u8(cmds, 6);
    add_f32(cmds, 4.f); add_f32(cmds, 4.f); add_f32(cmds, 4.f); add_f32(cmds, 4.f);
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 16.f); add_f32(cmds, 16.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 255, 0, 0, 255);
    add_u8(cmds, 7);
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 16.f); add_f32(cmds, 16.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 0, 0, 255, 255);
    CHECK(draw(cmds, img, 16, 16) == VISE_OK);
    CHECK(nearly(px(img, 1, 1, 16), 0, 0, 255, 255, 0));
    CHECK(nearly(px(img, 5, 5, 16), 0, 0, 255, 255, 0));

    SoftGlyphSource glyphs{nullptr, &lookup_glyph};
    cmds.clear();
    add_u8(cmds, 5);
    add_f32(cmds, 1.f); add_f32(cmds, 1.f); add_f32(cmds, 4.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 0, 0, 255, 255);
    add_u8(cmds, 0); add_u8(cmds, 0); add_u16(cmds, 1); add_u8(cmds, 'A');
    CHECK(draw(cmds, img, 12, 8, &glyphs) == VISE_OK);
    CHECK(px(img, 2, 2, 12)[2] > 200);
    CHECK(nearly(px(img, 8, 2, 12), 0, 0, 0, 255, 0));

    cmds.clear();
    add_u8(cmds, 5);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 4.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 255, 255, 255, 255);
    add_u8(cmds, 0); add_u8(cmds, 0); add_u16(cmds, 1); add_u8(cmds, ' ');
    CHECK(draw(cmds, img, 8, 8, &glyphs) == VISE_OK);
    CHECK(nearly(px(img, 1, 1, 8), 0, 0, 0, 255, 0));

    cmds.clear();
    add_u8(cmds, 5);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 4.f); add_f32(cmds, 6.f);
    add_rgba(cmds, 255, 0, 0, 255);
    add_u8(cmds, 0); add_u8(cmds, 0); add_u16(cmds, 3);
    add_u8(cmds, 'A'); add_u8(cmds, 'A'); add_u8(cmds, 'A');
    CHECK(draw(cmds, img, 16, 8, &glyphs) == VISE_OK);
    CHECK(px(img, 1, 1, 16)[0] > 200);
    CHECK(px(img, 5, 1, 16)[0] > 200);

    uint8_t image_px[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 128};
    SoftRasterImage image{7u, 2u, 2u, image_px};
    cmds.clear();
    add_u8(cmds, 8);
    add_u16(cmds, 7);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 2.f); add_f32(cmds, 2.f);
    add_rgba(cmds, 255, 0, 0, 255);
    CHECK(draw(cmds, img, 2, 2, nullptr, &image, 1u) == VISE_OK);
    CHECK(img[0] > 200 && img[1] == 0 && img[2] == 0);

    uint64_t hash_a = 0u;
    uint64_t hash_b = 0u;
    cmds.clear();
    add_u8(cmds, 1);
    add_f32(cmds, 1.f); add_f32(cmds, 1.f); add_f32(cmds, 4.f); add_f32(cmds, 4.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 1, 2, 3, 255);
    CHECK(draw(cmds, img, 8, 8, nullptr, nullptr, 0u, &hash_a) == VISE_OK);
    auto flipped = cmds;
    flipped.back() ^= 0x1u;
    CHECK(draw(flipped, img, 8, 8, nullptr, nullptr, 0u, &hash_b) == VISE_OK);
    CHECK(hash_a != 0u && hash_a != hash_b);

    SoftRasterCache cache{};
    SoftRasterRequest request{};
    request.width = 8;
    request.height = 8;
    request.commands = cmds.data();
    request.command_bytes = cmds.size();
    img.assign(8u * 8u * 4u, 9u);
    int32_t skipped = 0;
    CHECK(vise::core::soft_raster_render_cached(cache, request, img.data(), &skipped) == VISE_OK);
    CHECK(skipped == 0);
    img[0] = 123;
    CHECK(vise::core::soft_raster_render_cached(cache, request, img.data(), &skipped) == VISE_OK);
    CHECK(skipped == 1);
    CHECK(img[0] == 123);

    uint8_t tiny[4]{};
    uint64_t ignored = 0u;
    request.width = 0;
    request.height = 1;
    request.commands = nullptr;
    request.command_bytes = 0;
    CHECK(vise::core::soft_raster_render(request, tiny, &ignored) == VISE_ERR_INVALID_ARG);
    request.width = 4097;
    request.height = 1;
    CHECK(vise::core::soft_raster_render(request, tiny, &ignored) == VISE_ERR_INVALID_ARG);
    request.width = 4;
    request.height = 4;
    uint8_t short_cmd[3] = {1, 0, 0};
    request.commands = short_cmd;
    request.command_bytes = 3;
    CHECK(vise::core::soft_raster_render(request, tiny, &ignored) == VISE_ERR_INVALID_ARG);

    cmds.clear();
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 4.f); add_f32(cmds, 4.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 255, 0, 0, 255);
    add_u8(cmds, 1);
    add_f32(cmds, 0.f); add_f32(cmds, 0.f); add_f32(cmds, 4.f); add_f32(cmds, 4.f); add_f32(cmds, 0.f);
    add_rgba(cmds, 255, 255, 255, 128);
    CHECK(draw(cmds, img, 4, 4) == VISE_OK);
    CHECK(nearly(px(img, 2, 2, 4), 255, 128, 128, 255, 1));

    test_row_span_equivalence();

    vise::core::sprite_budget_reset_for_tests();
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(vise::core::kScriptSpriteUvHash, &noop) == VISE_OK);
    CHECK(registry.register_native(vise::core::kDrawSpriteUvHash, &noop) == VISE_OK);
    vise::core::NativeCallContext ctx{};
    for (int i = 0; i < 401; ++i)
        CHECK(registry.invoke(vise::core::kScriptSpriteUvHash, ctx) == VISE_OK);
    CHECK(registry.invoke(vise::core::kDrawSpriteUvHash, ctx) == VISE_OK);
    auto view = vise::core::sprite_budget_view();
    CHECK(view.current == 401u);
    CHECK(view.other == 1u);

    vise::core::sprite_budget_reset_for_tests();
    vise::core::sprite_budget_set_log(&budget_log);
    for (int i = 0; i < 360; ++i)
        CHECK(registry.invoke(vise::core::kScriptSpriteUvHash, ctx) == VISE_OK);
    vise::core::sprite_budget_roll(1u);
    CHECK(g_warns == 1 && g_overs == 0);
    vise::core::sprite_budget_roll(1u);
    CHECK(g_warns == 1 && g_overs == 0);
    CHECK(vise::core::sprite_budget_view().current == 0u);
    CHECK(vise::core::sprite_budget_view().peak == 360u);

    for (int i = 0; i < 400; ++i)
        CHECK(registry.invoke(vise::core::kScriptSpriteUvHash, ctx) == VISE_OK);
    vise::core::sprite_budget_roll(2u);
    vise::core::sprite_budget_roll(2u);
    CHECK(g_overs == 1);
    CHECK(vise::core::sprite_budget_view().peak == 400u);
    vise::core::sprite_budget_reset_for_tests();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    return 0;
}
