#include <vise/soft_raster.hpp>
#include <vise/game_ui_runtime.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>

namespace vise::core {
namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

void fnv_byte(uint64_t& hash, uint8_t byte) noexcept
{
    hash ^= byte;
    hash *= kFnvPrime;
}

void fnv_bytes(uint64_t& hash, const void* data, std::size_t size) noexcept
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (std::size_t i = 0u; i < size; ++i)
        fnv_byte(hash, bytes[i]);
}

void fnv_u32(uint64_t& hash, uint32_t value) noexcept
{
    fnv_bytes(hash, &value, sizeof(value));
}

struct Reader {
    const uint8_t* data = nullptr;
    std::size_t size = 0u;
    std::size_t at = 0u;

    bool take(void* out, std::size_t n) noexcept
    {
        if (n > size - at)
            return false;
        std::memcpy(out, data + at, n);
        at += n;
        return true;
    }

    bool u8(uint8_t& v) noexcept { return take(&v, 1u); }
    bool u16(uint16_t& v) noexcept { return take(&v, 2u); }
    bool f32(float& v) noexcept { return take(&v, 4u); }

    bool rgba(uint8_t out[4]) noexcept { return take(out, 4u); }
};

bool finite_pos(float v) noexcept
{
    return std::isfinite(v);
}

bool rect_ok(float x, float y, float w, float h) noexcept
{
    return finite_pos(x) && finite_pos(y) && finite_pos(w) && finite_pos(h) && w >= 0.f && h >= 0.f;
}

const SoftRasterImage* find_image(const SoftRasterRequest& request, uint16_t id) noexcept
{
    for (uint32_t i = 0u; i < request.image_count; ++i) {
        if (request.images && request.images[i].id == id)
            return &request.images[i];
    }
    return nullptr;
}

bool image_ok(const SoftRasterImage& image) noexcept
{
    if (!image.rgba || image.width == 0u || image.height == 0u)
        return false;
    if (image.width > picture_rgba_max_side || image.height > picture_rgba_max_side)
        return false;
    const uint64_t bytes = static_cast<uint64_t>(image.width) * image.height * 4u;
    if (bytes > static_cast<uint64_t>(kSoftRasterPhoneMaxWidth) * kSoftRasterPhoneMaxHeight * 4u)
        return false;
    return true;
}

bool walk(const SoftRasterRequest& request, uint64_t* hash_out, uint32_t* count_out) noexcept
{
    if (request.command_bytes > kSoftRasterMaxCommandBytes)
        return false;
    if (request.command_bytes > 0u && !request.commands)
        return false;
    if (request.image_count > 64u)
        return false;
    if (request.image_count > 0u && !request.images)
        return false;
    for (uint32_t i = 0u; i < request.image_count; ++i) {
        if (!image_ok(request.images[i]))
            return false;
    }

    uint64_t hash = kFnvOffset;
    Reader in{request.commands, request.command_bytes, 0u};
    uint32_t count = 0u;
    while (in.at < in.size) {
        if (count >= kSoftRasterMaxCommands)
            return false;
        uint8_t op = 0u;
        if (!in.u8(op))
            return false;
        fnv_byte(hash, op);
        ++count;
        auto take_f = [&](int n) {
            for (int i = 0; i < n; ++i) {
                float v = 0.f;
                if (!in.f32(v) || !finite_pos(v))
                    return false;
                uint32_t bits = 0u;
                std::memcpy(&bits, &v, 4u);
                fnv_u32(hash, bits);
            }
            return true;
        };
        auto take_rgba = [&]() {
            uint8_t c[4]{};
            if (!in.rgba(c))
                return false;
            fnv_bytes(hash, c, 4u);
            return true;
        };
        switch (op) {
        case 1:
            if (!take_f(5) || !take_rgba())
                return false;
            break;
        case 2:
            if (!take_f(6) || !take_rgba())
                return false;
            break;
        case 3:
            if (!take_f(5) || !take_rgba())
                return false;
            break;
        case 4: {
            if (!take_f(4) || !take_rgba() || !take_rgba())
                return false;
            uint8_t dir = 0u;
            if (!in.u8(dir) || dir > 1u)
                return false;
            fnv_byte(hash, dir);
            break;
        }
        case 5: {
            if (!take_f(4) || !take_rgba())
                return false;
            uint8_t align = 0u;
            uint8_t weight = 0u;
            uint16_t nbytes = 0u;
            if (!in.u8(align) || !in.u8(weight) || !in.u16(nbytes))
                return false;
            if (align > 2u || weight > 3u)
                return false;
            if (static_cast<std::size_t>(nbytes) > in.size - in.at)
                return false;
            fnv_byte(hash, align);
            fnv_byte(hash, weight);
            fnv_u32(hash, nbytes);
            fnv_bytes(hash, in.data + in.at, nbytes);
            in.at += nbytes;
            break;
        }
        case 6:
            if (!take_f(4))
                return false;
            break;
        case 7:
            break;
        case 8: {
            uint16_t id = 0u;
            if (!in.u16(id) || !take_f(4) || !take_rgba())
                return false;
            fnv_u32(hash, id);
            if (!find_image(request, id))
                return false;
            break;
        }
        default:
            return false;
        }
    }
    for (uint32_t i = 0u; i < request.image_count; ++i) {
        const SoftRasterImage& image = request.images[i];
        fnv_u32(hash, image.id);
        fnv_u32(hash, image.width);
        fnv_u32(hash, image.height);
        fnv_bytes(hash, image.rgba, static_cast<std::size_t>(image.width) * image.height * 4u);
    }
    if (hash_out)
        *hash_out = hash;
    if (count_out)
        *count_out = count;
    return true;
}

struct Clip {
    float x = 0.f;
    float y = 0.f;
    float w = 0.f;
    float h = 0.f;
};

int clamp_u8_int(int v) noexcept
{
    return std::max(0, std::min(255, v));
}

void blend(uint8_t* px, int r, int g, int b, int sa) noexcept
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

void blend_cov(uint8_t* px, const uint8_t c[4], float cov) noexcept
{
    if (!(cov > 0.f))
        return;
    const int sa = clamp_u8_int(static_cast<int>(std::lround(static_cast<float>(c[3]) * std::min(cov, 1.f))));
    blend(px, c[0], c[1], c[2], sa);
}

float sd_round(float px, float py, float x, float y, float w, float h, float radius) noexcept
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

float rect_coverage(float px, float py, float x, float y, float w, float h) noexcept
{
    const float x0 = px - 0.5f;
    const float y0 = py - 0.5f;
    const float ox = std::max(0.f, std::min(x0 + 1.f, x + w) - std::max(x0, x));
    const float oy = std::max(0.f, std::min(y0 + 1.f, y + h) - std::max(y0, y));
    return ox * oy;
}

float fill_coverage(float px, float py, float x, float y, float w, float h, float radius) noexcept
{
    if (radius < 0.5f)
        return rect_coverage(px, py, x, y, w, h);
    return std::clamp(0.5f - sd_round(px, py, x, y, w, h, radius), 0.f, 1.f);
}

float stroke_coverage(float px, float py, float x, float y, float w, float h, float radius,
                      float thickness) noexcept
{
    const float d = sd_round(px, py, x, y, w, h, std::max(radius, 0.f));
    const float t = std::max(thickness, 0.f);
    if (d > 0.f)
        return std::clamp(0.5f - d, 0.f, 1.f);
    if (d < -t)
        return std::clamp(0.5f - (-t - d), 0.f, 1.f);
    return 1.f;
}

float capsule_coverage(float px, float py, float x1, float y1, float x2, float y2,
                       float thickness) noexcept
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

bool clip_allows(const Clip& clip, float px, float py) noexcept
{
    return px >= clip.x && py >= clip.y && px < clip.x + clip.w && py < clip.y + clip.h;
}

void paint_span(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x,
                float y, float w, float h, const uint8_t c[4],
                float (*cov)(float, float, const void*), const void* user) noexcept
{
    if (w <= 0.f || h <= 0.f || c[3] == 0u)
        return;
    const int x0 = std::max(0, static_cast<int>(std::floor(std::max(x, clip.x))) - 1);
    const int y0 = std::max(0, static_cast<int>(std::floor(std::max(y, clip.y))) - 1);
    const int x1 = std::min(static_cast<int>(width),
                            static_cast<int>(std::ceil(std::min(x + w, clip.x + clip.w))) + 1);
    const int y1 = std::min(static_cast<int>(height),
                            static_cast<int>(std::ceil(std::min(y + h, clip.y + clip.h))) + 1);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            const float cy = static_cast<float>(py) + 0.5f;
            if (!clip_allows(clip, cx, cy))
                continue;
            const float coverage = cov(cx, cy, user);
            blend_cov(pixels + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                      c, coverage);
        }
    }
}

// Sharp rectangles (radius < 0.5): the interior rows are covered 1:1, so
// they are written with one store per pixel instead of a coverage callback
// per pixel (rect_coverage is the pixel square's overlap with the rectangle).
// The edge pixels keep the same coverage and blend as the callback path.
void paint_rect_fast(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x,
                     float y, float w, float h, const uint8_t c[4]) noexcept
{
    if (!(w > 0.f) || !(h > 0.f) || c[3] == 0u)
        return;
    const int px0 = std::max(0, static_cast<int>(std::floor(x - 0.5f)));
    const int py0 = std::max(0, static_cast<int>(std::floor(y - 0.5f)));
    const int px1 = std::min(static_cast<int>(width), static_cast<int>(std::ceil(x + w + 0.5f)));
    const int py1 = std::min(static_cast<int>(height), static_cast<int>(std::ceil(y + h + 0.5f)));
    // A pixel px covers [px, px + 1) in the centre convention above, so it is
    // fully inside when px >= x and px + 1 <= x + w (the old +0.5 bounds were
    // half a pixel off and made fractional edges look covered 1:1).
    const int ix0 = std::max(px0, static_cast<int>(std::ceil(x)));
    const int iy0 = std::max(py0, static_cast<int>(std::ceil(y)));
    const int ix1 = std::min(px1, static_cast<int>(std::floor(x + w - 1.f)) + 1);
    const int iy1 = std::min(py1, static_cast<int>(std::floor(y + h - 1.f)) + 1);
    const bool opaque = c[3] == 255u;
    for (int py = py0; py < py1; ++py) {
        const float cy = static_cast<float>(py) + 0.5f;
        uint8_t* const row = pixels + static_cast<std::size_t>(py) * width * 4u;
        const bool full_row = py >= iy0 && py < iy1;
        for (int px = px0; px < px1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            if (!clip_allows(clip, cx, cy))
                continue;
            uint8_t* const p = row + static_cast<std::size_t>(px) * 4u;
            if (full_row && px >= ix0 && px < ix1) {
                if (opaque) {
                    p[0] = c[0];
                    p[1] = c[1];
                    p[2] = c[2];
                    p[3] = 255u;
                } else {
                    blend_cov(p, c, 1.f);
                }
            } else {
                blend_cov(p, c, rect_coverage(cx, cy, x, y, w, h));
            }
        }
    }
}

struct FillUser {
    float x, y, w, h, radius;
};

float fill_cov_cb(float px, float py, const void* user) noexcept
{
    const auto* u = static_cast<const FillUser*>(user);
    return fill_coverage(px, py, u->x, u->y, u->w, u->h, u->radius);
}

struct StrokeUser {
    float x, y, w, h, radius, thickness;
};

float stroke_cov_cb(float px, float py, const void* user) noexcept
{
    const auto* u = static_cast<const StrokeUser*>(user);
    return stroke_coverage(px, py, u->x, u->y, u->w, u->h, u->radius, u->thickness);
}

struct LineUser {
    float x1, y1, x2, y2, thickness;
};

float line_cov_cb(float px, float py, const void* user) noexcept
{
    const auto* u = static_cast<const LineUser*>(user);
    return capsule_coverage(px, py, u->x1, u->y1, u->x2, u->y2, u->thickness);
}


// Pixel columns whose centres pass clip_allows() for the clip's x span.
struct PixelRange {
    int lo = 0;
    int hi = 0;
};

PixelRange clip_columns(const Clip& clip, uint32_t width) noexcept
{
    PixelRange range;
    range.lo = std::max(0, static_cast<int>(std::ceil(clip.x - 0.5f)));
    range.hi = std::min(static_cast<int>(width),
                        static_cast<int>(std::ceil(clip.x + clip.w - 0.5f)));
    if (range.hi < range.lo)
        range.hi = range.lo;
    return range;
}

inline bool row_in_clip(const Clip& clip, float cy) noexcept
{
    return cy >= clip.y && cy < clip.y + clip.h;
}

// Full-coverage source-over, the same arithmetic as blend() with alpha c[3].
inline void put_full(uint8_t* p, const uint8_t c[4]) noexcept
{
    if (c[3] >= 255u) {
        p[0] = c[0];
        p[1] = c[1];
        p[2] = c[2];
        p[3] = 255u;
        return;
    }
    if (c[3] == 0u)
        return;
    const int sa = c[3];
    const int inv = 255 - sa;
    p[0] = static_cast<uint8_t>((c[0] * sa + p[0] * inv + 127) / 255);
    p[1] = static_cast<uint8_t>((c[1] * sa + p[1] * inv + 127) / 255);
    p[2] = static_cast<uint8_t>((c[2] * sa + p[2] * inv + 127) / 255);
    p[3] = static_cast<uint8_t>(sa + (p[3] * inv + 127) / 255);
}

// Fills the pixel columns [x0, x1) of one row with full coverage. Opaque
// spans go out as one 32-bit store per pixel when the row is 4-byte aligned;
// translucent spans keep the integer blend.
void fill_span_full(uint8_t* row, int x0, int x1, const uint8_t c[4]) noexcept
{
    if (x1 <= x0)
        return;
    uint8_t* p = row + static_cast<std::size_t>(x0) * 4u;
    const int n = x1 - x0;
    if (c[3] >= 255u) {
        if ((reinterpret_cast<uintptr_t>(p) & 3u) == 0u) {
            const uint8_t bytes[4] = {c[0], c[1], c[2], 255u};
            uint32_t word = 0u;
            std::memcpy(&word, bytes, sizeof(word));
            uint32_t* words = reinterpret_cast<uint32_t*>(p);
            for (int i = 0; i < n; ++i)
                words[i] = word;
        } else {
            for (int i = 0; i < n; ++i) {
                p[0] = c[0];
                p[1] = c[1];
                p[2] = c[2];
                p[3] = 255u;
                p += 4;
            }
        }
        return;
    }
    for (int i = 0; i < n; ++i) {
        put_full(p, c);
        p += 4;
    }
}

// Rounded rectangle fill with radius >= 0.5 (fill_coverage's SDF path).
// Along a row the signed distance only depends on |x - cx| and is monotone:
// the row has one full-coverage span (or a constant-coverage middle band on
// the top/bottom cap rows) and a handful of partial pixels on each side.
// Those partial pixels still go through fill_coverage(), so the output is
// the same as the per-pixel callback; only the span between them is written
// directly.
void paint_round_fill(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x,
                      float y, float w, float h, float radius, const uint8_t c[4]) noexcept
{
    const auto slow = [&]() {
        FillUser user{x, y, w, h, radius};
        const float pad = std::max(radius, 1.f);
        paint_span(pixels, width, height, clip, x - pad, y - pad, w + pad * 2.f, h + pad * 2.f,
                   c, fill_cov_cb, &user);
    };
    if (!(w > 0.f) || !(h > 0.f)) {
        if (c[3] != 0u && !(w > 0.f) && !(h > 0.f) && radius >= 0.5f)
            slow();
        return;
    }
    if (c[3] == 0u)
        return;
    const float hw = w * 0.5f;
    const float hh = h * 0.5f;
    const float rad = std::min(radius, std::min(hw, hh));
    if (rad < 0.5f) {
        slow(); // thinner than its radius: keep the exact per-pixel path
        return;
    }
    const float cx = x + hw;
    const float cy = y + hh;
    const PixelRange columns = clip_columns(clip, width);
    if (columns.lo >= columns.hi)
        return;
    const int py_begin = std::max(0, static_cast<int>(std::floor(y)) - 1);
    const int py_end = std::min(static_cast<int>(height), static_cast<int>(std::ceil(y + h)) + 1);
    for (int py = py_begin; py < py_end; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        if (!row_in_clip(clip, fy))
            continue;
        const float dy = std::fabs(fy - cy);
        if (!(dy < hh + 0.5f))
            continue;
        const float qy = dy - (hh - rad);
        const float qy_pos = std::max(qy, 0.f);
        const float outer_sq = (rad + 0.5f) * (rad + 0.5f) - qy_pos * qy_pos;
        if (!(outer_sq > 0.f))
            continue;
        const float outer_u = (hw - rad) + std::sqrt(outer_sq);
        // Full coverage: d <= -0.5. The middle band (|x - cx| <= hw - rad)
        // is full when dy <= hh - 0.5; the corner arcs add the closed-form
        // sqrt((rad - 0.5)^2 - qy^2) on top of it.
        float full_u = -1.f;
        if (dy <= hh - 0.5f) {
            const float inner_sq = (rad - 0.5f) * (rad - 0.5f) - qy_pos * qy_pos;
            full_u = (hw - rad) + std::sqrt(std::max(inner_sq, 0.f));
        }
        const int sup_lo = std::max(columns.lo, static_cast<int>(std::floor(cx - outer_u - 0.5f)));
        const int sup_hi = std::min(columns.hi, static_cast<int>(std::ceil(cx + outer_u - 0.5f)));
        if (sup_lo >= sup_hi)
            continue;
        int full_lo = 0;
        int full_hi = 0;
        if (full_u >= 0.f) {
            // The 1e-3 px margin keeps classification away from float edges;
            // anything near the boundary is evaluated exactly below.
            full_lo = std::max(sup_lo, static_cast<int>(std::ceil(cx - full_u - 0.5f + 1e-3f)));
            full_hi = std::min(sup_hi, static_cast<int>(std::floor(cx + full_u - 0.5f - 1e-3f)) + 1);
        }
        uint8_t* const row = pixels + static_cast<std::size_t>(py) * width * 4u;
        if (full_lo < full_hi)
            fill_span_full(row, full_lo, full_hi, c);
        for (int px = sup_lo; px < sup_hi; ++px) {
            if (px >= full_lo && px < full_hi)
                continue;
            const float fx = static_cast<float>(px) + 0.5f;
            const float coverage = fill_coverage(fx, fy, x, y, w, h, radius);
            blend_cov(row + static_cast<std::size_t>(px) * 4u, c, coverage);
        }
    }
}

// Rounded rectangle stroke (stroke_coverage). On a row the signed distance
// is monotone in |x - cx|, so the ring is the band between u(0.5) (outside
// edge), u(0) (ring interior), u(-t) (inner edge) and u(-t - 0.5) (hole);
// each of those is solved in closed form. Only the partial pixels at the
// band edges call stroke_coverage().
void paint_stroke_rows(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x,
                       float y, float w, float h, float radius, float thick,
                       const uint8_t c[4]) noexcept
{
    const auto slow = [&]() {
        StrokeUser user{x, y, w, h, radius, thick};
        const float pad = std::max(radius, 1.f) + thick;
        paint_span(pixels, width, height, clip, x - pad, y - pad, w + pad * 2.f, h + pad * 2.f, c,
                   stroke_cov_cb, &user);
    };
    if (!(w > 0.f) || !(h > 0.f)) {
        if (c[3] != 0u && w == 0.f && h == 0.f && thick >= 0.f)
            slow();
        return;
    }
    if (c[3] == 0u)
        return;
    const float t = std::max(thick, 0.f);
    const float hw = w * 0.5f;
    const float hh = h * 0.5f;
    const float rad = std::min(std::max(radius, 0.f), std::min(hw, hh));
    const float cx = x + hw;
    const float cy = y + hh;
    const PixelRange columns = clip_columns(clip, width);
    if (columns.lo >= columns.hi)
        return;
    const int py_begin = std::max(0, static_cast<int>(std::floor(y)) - 1);
    const int py_end = std::min(static_cast<int>(height), static_cast<int>(std::ceil(y + h)) + 1);
    for (int py = py_begin; py < py_end; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        if (!row_in_clip(clip, fy))
            continue;
        const float dy = std::fabs(fy - cy);
        if (!(dy < hh + 0.5f))
            continue;
        // sd(u) with u = |x - cx|:
        //   u <= hw - rad: max(u - hw, dy - hh)
        //   u >  hw - rad: sqrt((u - (hw - rad))^2 + max(dy - hh + rad, 0)^2) - rad
        const float d0 = std::max(-hw, dy - hh);
        const float d1 = std::max(-rad, dy - hh);
        const float oy = std::max(dy - hh + rad, 0.f);
        const auto u_at = [&](float level) -> float {
            if (level <= d0)
                return 0.f;
            if (level <= d1)
                return hw + level;
            const float sq = (level + rad) * (level + rad) - oy * oy;
            return (hw - rad) + std::sqrt(std::max(sq, 0.f));
        };
        const float u_outer = u_at(0.5f);
        const float u_out = u_at(0.f);
        const float u_in = u_at(-t);
        const float u_hole = u_at(-t - 0.5f);
        if (!(u_outer > u_hole))
            continue;
        uint8_t* const row = pixels + static_cast<std::size_t>(py) * width * 4u;
        const int mid = static_cast<int>(std::ceil(cx - 0.5f)); // first centre >= cx
        const auto paint_band = [&](int lo, int hi) {
            lo = std::max(lo, columns.lo);
            hi = std::min(hi, columns.hi);
            for (int px = lo; px < hi; ++px) {
                const float fx = static_cast<float>(px) + 0.5f;
                const float u = std::fabs(fx - cx);
                if (u >= u_outer || u <= u_hole)
                    continue;
                uint8_t* const p = row + static_cast<std::size_t>(px) * 4u;
                if (u > u_in + 1e-3f && u < u_out - 1e-3f) {
                    put_full(p, c);
                } else {
                    blend_cov(p, c, stroke_coverage(fx, fy, x, y, w, h, radius, thick));
                }
            }
        };
        const int left_lo = static_cast<int>(std::floor(cx - u_outer - 0.5f));
        const int left_hi = static_cast<int>(std::ceil(cx - u_hole - 0.5f));
        const int right_lo = static_cast<int>(std::floor(cx + u_hole - 0.5f));
        const int right_hi = static_cast<int>(std::ceil(cx + u_outer - 0.5f));
        paint_band(left_lo, std::min(left_hi, mid));
        paint_band(std::max(right_lo, mid), right_hi);
    }
}

// Horizontal slice [lo, hi] of the stadium around the segment (radius r).
// It is the union of the perpendicular band over the segment's projection
// range and the two end-cap discs; the union is convex, so min/max is exact.
bool capsule_row_span(float x1, float y1, float x2, float y2, float dx, float dy, float len2,
                      float len, float cy, float r, float& lo, float& hi) noexcept
{
    bool any = false;
    const auto add = [&](float a, float b) {
        if (a > b) {
            const float swap = a;
            a = b;
            b = swap;
        }
        if (!any) {
            lo = a;
            hi = b;
            any = true;
        } else {
            lo = std::min(lo, a);
            hi = std::max(hi, b);
        }
    };
    if (len2 > 0.f) {
        if (std::fabs(dy) > 1e-6f) {
            const float base = x1 + dx * (cy - y1) / dy;
            const float half_x = r * len / std::fabs(dy);
            float a = base - half_x;
            float b = base + half_x;
            if (std::fabs(dx) > 1e-6f) {
                const float xa = x1 - (cy - y1) * dy / dx;
                const float xb = x1 + (len2 - (cy - y1) * dy) / dx;
                a = std::max(a, std::min(xa, xb));
                b = std::min(b, std::max(xa, xb));
            } else {
                const float s = (cy - y1) / dy;
                if (s < 0.f || s > 1.f) {
                    a = 1.f;
                    b = 0.f;
                }
            }
            if (b >= a)
                add(a, b);
        } else if (std::fabs(cy - y1) <= r) {
            add(std::min(x1, x2), std::max(x1, x2));
        }
    }
    const float ca = r * r - (cy - y1) * (cy - y1);
    if (ca >= 0.f) {
        const float s = std::sqrt(ca);
        add(x1 - s, x1 + s);
    }
    const float cb = r * r - (cy - y2) * (cy - y2);
    if (cb >= 0.f) {
        const float s = std::sqrt(cb);
        add(x2 - s, x2 + s);
    }
    return any;
}

// Capsule line (case 3). Every row gets its support interval and its
// full-coverage interval from capsule_row_span(); only the pixels between
// the two (the anti-aliased edge) call capsule_coverage().
void paint_line_rows(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x1,
                     float y1, float x2, float y2, float thick, const uint8_t c[4]) noexcept
{
    if (c[3] == 0u)
        return;
    if (thick < 0.f) {
        LineUser user{x1, y1, x2, y2, thick};
        const float minx = std::min(x1, x2) - thick;
        const float miny = std::min(y1, y2) - thick;
        const float maxx = std::max(x1, x2) + thick;
        const float maxy = std::max(y1, y2) + thick;
        paint_span(pixels, width, height, clip, minx, miny, maxx - minx, maxy - miny, c, line_cov_cb,
                   &user);
        return;
    }
    // The old bounding box was empty for a zero-thickness axis-aligned line.
    if (!(std::fabs(x2 - x1) + thick * 2.f > 0.f) || !(std::fabs(y2 - y1) + thick * 2.f > 0.f))
        return;
    const float half = thick * 0.5f;
    const float reach = half + 0.5f;
    const float dx = x2 - x1;
    const float dy = y2 - y1;
    const float len2 = dx * dx + dy * dy;
    const float len = std::sqrt(len2);
    const PixelRange columns = clip_columns(clip, width);
    if (columns.lo >= columns.hi)
        return;
    const float top = std::min(y1, y2) - reach;
    const float bottom = std::max(y1, y2) + reach;
    const int py_begin = std::max(0, static_cast<int>(std::floor(top - 0.5f)));
    const int py_end = std::min(static_cast<int>(height), static_cast<int>(std::ceil(bottom + 0.5f)) + 1);
    const bool can_full = half > 0.5f + 1e-3f;
    for (int py = py_begin; py < py_end; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        if (!row_in_clip(clip, fy))
            continue;
        float lo_s = 0.f;
        float hi_s = 0.f;
        if (!capsule_row_span(x1, y1, x2, y2, dx, dy, len2, len, fy, reach, lo_s, hi_s))
            continue;
        float lo_f = 0.f;
        float hi_f = 0.f;
        const bool has_full =
            can_full && capsule_row_span(x1, y1, x2, y2, dx, dy, len2, len, fy, half - 0.5f, lo_f, hi_f);
        const int lo = std::max(columns.lo, static_cast<int>(std::floor(lo_s - 0.5f)));
        const int hi = std::min(columns.hi, static_cast<int>(std::ceil(hi_s - 0.5f)));
        if (lo >= hi)
            continue;
        uint8_t* const row = pixels + static_cast<std::size_t>(py) * width * 4u;
        for (int px = lo; px < hi; ++px) {
            const float fx = static_cast<float>(px) + 0.5f;
            uint8_t* const p = row + static_cast<std::size_t>(px) * 4u;
            if (has_full && fx >= lo_f + 1e-3f && fx <= hi_f - 1e-3f) {
                put_full(p, c);
            } else {
                blend_cov(p, c, capsule_coverage(fx, fy, x1, y1, x2, y2, thick));
            }
        }
    }
}

// Axis-aligned gradient (case 4). Interior pixels are covered 1:1, so a
// vertical gradient fills each row with one span in the row colour and a
// horizontal one skips rect_coverage() and the coverage rounding; only the
// border pixels keep the exact per-pixel path.
void paint_gradient_rows(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip, float x,
                         float y, float w, float h, const uint8_t from[4], const uint8_t to[4],
                         uint8_t dir) noexcept
{
    if (!(w > 0.f) || !(h > 0.f))
        return;
    const PixelRange columns = clip_columns(clip, width);
    if (columns.lo >= columns.hi)
        return;
    const int px_begin = std::max(0, static_cast<int>(std::floor(x)));
    const int px_end = std::min(static_cast<int>(width), static_cast<int>(std::ceil(x + w)));
    const int py_begin = std::max(0, static_cast<int>(std::floor(y)));
    const int py_end = std::min(static_cast<int>(height), static_cast<int>(std::ceil(y + h)));
    const int lo_x = std::max(px_begin, columns.lo);
    const int hi_x = std::min(px_end, columns.hi);
    if (lo_x >= hi_x)
        return;
    // rect_coverage() spans the pixel square [px, px + 1), so a pixel is
    // covered 1:1 when px >= x and px + 1 <= x + w.
    const int ix0 = std::max(columns.lo, static_cast<int>(std::ceil(x)));
    const int ix1 = std::min(columns.hi, static_cast<int>(std::floor(x + w - 1.f)) + 1);
    const int iy0 = std::max(py_begin, static_cast<int>(std::ceil(y)));
    const int iy1 = std::min(py_end, static_cast<int>(std::floor(y + h - 1.f)) + 1);
    const bool vertical = dir != 0u;
    const auto lerp = [&](float t, uint8_t out[4]) {
        for (int i = 0; i < 4; ++i)
            out[i] = static_cast<uint8_t>(std::lround(static_cast<float>(from[i]) * (1.f - t) +
                                                      static_cast<float>(to[i]) * t));
    };
    for (int py = py_begin; py < py_end; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        if (!row_in_clip(clip, fy))
            continue;
        uint8_t* const row = pixels + static_cast<std::size_t>(py) * width * 4u;
        const bool interior_row = py >= iy0 && py < iy1 && ix0 < ix1;
        if (vertical && interior_row) {
            uint8_t col[4];
            lerp(std::clamp((fy - y) / h, 0.f, 1.f), col);
            fill_span_full(row, ix0, ix1, col);
        }
        for (int px = lo_x; px < hi_x; ++px) {
            if (vertical && interior_row && px >= ix0 && px < ix1)
                continue;
            const float fx = static_cast<float>(px) + 0.5f;
            const bool interior = interior_row && px >= ix0 && px < ix1;
            const float cov = interior ? 1.f : rect_coverage(fx, fy, x, y, w, h);
            if (!(cov > 0.f))
                continue;
            uint8_t col[4];
            lerp(vertical ? std::clamp((fy - y) / h, 0.f, 1.f) : std::clamp((fx - x) / w, 0.f, 1.f),
                 col);
            uint8_t* const p = row + static_cast<std::size_t>(px) * 4u;
            if (interior)
                put_full(p, col);
            else
                blend_cov(p, col, cov);
        }
    }
}

uint8_t sample_glyph(const SoftGlyph& glyph, float sx, float sy) noexcept
{
    if (!glyph.samples || glyph.src_w <= 0 || glyph.src_h <= 0)
        return 0u;
    if (sx < 0.f || sy < 0.f || sx >= static_cast<float>(glyph.src_w) ||
        sy >= static_cast<float>(glyph.src_h))
        return 0u;
    const int x0 = static_cast<int>(std::floor(sx));
    const int y0 = static_cast<int>(std::floor(sy));
    const int x1 = std::min(x0 + 1, glyph.src_w - 1);
    const int y1 = std::min(y0 + 1, glyph.src_h - 1);
    const float tx = sx - static_cast<float>(x0);
    const float ty = sy - static_cast<float>(y0);
    const int pitch = glyph.pitch > 0 ? glyph.pitch : glyph.src_w;
    const int ch = glyph.channels == 4 ? 4 : 1;
    const int shift = ch == 4 ? 3 : 0;
    auto at = [&](int x, int y) {
        return glyph.samples[(static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch) +
                              static_cast<std::size_t>(x)) *
                                 static_cast<std::size_t>(ch) +
                             static_cast<std::size_t>(shift)];
    };
    const float v = static_cast<float>(at(x0, y0)) * (1.f - tx) * (1.f - ty) +
                    static_cast<float>(at(x1, y0)) * tx * (1.f - ty) +
                    static_cast<float>(at(x0, y1)) * (1.f - tx) * ty +
                    static_cast<float>(at(x1, y1)) * tx * ty;
    return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
}

void paint_glyph(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip,
                 float x, float y, const SoftGlyph& glyph, const uint8_t tint[4]) noexcept
{
    if (glyph.w <= 0 || glyph.h <= 0 || tint[3] == 0u)
        return;
    const float dx = x + glyph.xoff;
    const int x0 = std::max(0, static_cast<int>(std::floor(dx)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y)));
    const int x1 = std::min(static_cast<int>(width), static_cast<int>(std::ceil(dx + static_cast<float>(glyph.w))));
    const int y1 = std::min(static_cast<int>(height), static_cast<int>(std::ceil(y + static_cast<float>(glyph.h))));
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            const float cy = static_cast<float>(py) + 0.5f;
            if (!clip_allows(clip, cx, cy))
                continue;
            const float su = glyph.src_w > 0
                                 ? (cx - dx) * static_cast<float>(glyph.src_w) / static_cast<float>(glyph.w)
                                 : 0.f;
            const float sv = glyph.src_h > 0
                                 ? (cy - y) * static_cast<float>(glyph.src_h) / static_cast<float>(glyph.h)
                                 : 0.f;
            const uint8_t a = sample_glyph(glyph, su, sv);
            if (a == 0u)
                continue;
            uint8_t c[4] = {
                static_cast<uint8_t>((tint[0] * a + 127) / 255),
                static_cast<uint8_t>((tint[1] * a + 127) / 255),
                static_cast<uint8_t>((tint[2] * a + 127) / 255),
                static_cast<uint8_t>((tint[3] * a + 127) / 255),
            };
            blend(pixels + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                  c[0], c[1], c[2], c[3]);
        }
    }
}

void paint_image(uint8_t* pixels, uint32_t width, uint32_t height, const Clip& clip,
                 const SoftRasterImage& image, float x, float y, float w, float h,
                 const uint8_t tint[4]) noexcept
{
    if (w <= 0.f || h <= 0.f)
        return;
    const int x0 = std::max(0, static_cast<int>(std::floor(std::max(x, clip.x))));
    const int y0 = std::max(0, static_cast<int>(std::floor(std::max(y, clip.y))));
    const int x1 = std::min(static_cast<int>(width),
                            static_cast<int>(std::ceil(std::min(x + w, clip.x + clip.w))));
    const int y1 = std::min(static_cast<int>(height),
                            static_cast<int>(std::ceil(std::min(y + h, clip.y + clip.h))));
    const bool one = image.width == 1u && image.height == 1u;
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float cx = static_cast<float>(px) + 0.5f;
            const float cy = static_cast<float>(py) + 0.5f;
            if (cx < x || cy < y || cx >= x + w || cy >= y + h || !clip_allows(clip, cx, cy))
                continue;
            float su = 0.f;
            float sv = 0.f;
            if (!one) {
                su = (cx - x) * static_cast<float>(image.width) / w - 0.5f;
                sv = (cy - y) * static_cast<float>(image.height) / h - 0.5f;
            }
            auto texel = [&](int ix, int iy) {
                ix = std::clamp(ix, 0, static_cast<int>(image.width) - 1);
                iy = std::clamp(iy, 0, static_cast<int>(image.height) - 1);
                const uint8_t* p = image.rgba + (static_cast<std::size_t>(iy) * image.width +
                                                 static_cast<std::size_t>(ix)) *
                                                    4u;
                return p;
            };
            uint8_t sample[4];
            if (one || (image.width == static_cast<uint32_t>(std::lround(w)) &&
                        image.height == static_cast<uint32_t>(std::lround(h)))) {
                const int ix = std::clamp(static_cast<int>(std::floor((cx - x) * static_cast<float>(image.width) / w)),
                                          0, static_cast<int>(image.width) - 1);
                const int iy = std::clamp(static_cast<int>(std::floor((cy - y) * static_cast<float>(image.height) / h)),
                                          0, static_cast<int>(image.height) - 1);
                std::memcpy(sample, texel(ix, iy), 4u);
            } else {
                const int x0s = static_cast<int>(std::floor(su));
                const int y0s = static_cast<int>(std::floor(sv));
                const float tx = su - static_cast<float>(x0s);
                const float ty = sv - static_cast<float>(y0s);
                const uint8_t* p00 = texel(x0s, y0s);
                const uint8_t* p10 = texel(x0s + 1, y0s);
                const uint8_t* p01 = texel(x0s, y0s + 1);
                const uint8_t* p11 = texel(x0s + 1, y0s + 1);
                for (int c = 0; c < 4; ++c) {
                    const float v = static_cast<float>(p00[c]) * (1.f - tx) * (1.f - ty) +
                                    static_cast<float>(p10[c]) * tx * (1.f - ty) +
                                    static_cast<float>(p01[c]) * (1.f - tx) * ty +
                                    static_cast<float>(p11[c]) * tx * ty;
                    sample[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
                }
            }
            uint8_t tinted[4] = {
                static_cast<uint8_t>((sample[0] * tint[0] + 127) / 255),
                static_cast<uint8_t>((sample[1] * tint[1] + 127) / 255),
                static_cast<uint8_t>((sample[2] * tint[2] + 127) / 255),
                static_cast<uint8_t>((sample[3] * tint[3] + 127) / 255),
            };
            blend(pixels + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4u,
                  tinted[0], tinted[1], tinted[2], tinted[3]);
        }
    }
}

const KitFont* find_face(const KitAtlas& atlas, const char* face) noexcept
{
    for (const KitFont& font : atlas.fonts) {
        if (font.face == face)
            return &font;
    }
    for (const KitFont& font : atlas.fonts) {
        if (font.face == "plain")
            return &font;
    }
    return atlas.fonts.empty() ? nullptr : &atlas.fonts.front();
}

const KitGlyph* find_code(const KitFont& font, uint32_t code) noexcept
{
    for (const KitGlyph& glyph : font.glyphs) {
        if (glyph.code == code)
            return &glyph;
    }
    return nullptr;
}

bool glyph_from_page(const SoftAtlasPage& page, const KitGlyph& glyph, const KitFont& font,
                     float size_px, SoftGlyph& out) noexcept
{
    const float font_size = font.size > 0u ? static_cast<float>(font.size) : size_px;
    const float scale = font_size > 0.f ? size_px / font_size : 1.f;
    out = {};
    out.w = std::max(0, static_cast<int32_t>(std::lround(static_cast<float>(glyph.w) * scale)));
    out.h = std::max(0, static_cast<int32_t>(std::lround(static_cast<float>(glyph.h) * scale)));
    out.xoff = static_cast<float>(glyph.xoff) * scale;
    out.advance = static_cast<float>(glyph.advance) * scale;
    out.src_w = static_cast<int32_t>(glyph.w);
    out.src_h = static_cast<int32_t>(glyph.h);
    const uint32_t aw = page.atlas && page.atlas->width ? page.atlas->width : page.width;
    const uint32_t ah = page.atlas && page.atlas->height ? page.atlas->height : page.height;
    if (page.atlas && !page.atlas->rgba.empty() &&
        page.atlas->rgba.size() >= static_cast<std::size_t>(aw) * ah * 4u &&
        static_cast<uint32_t>(glyph.x) + glyph.w <= aw &&
        static_cast<uint32_t>(glyph.y) + glyph.h <= ah) {
        out.samples = page.atlas->rgba.data() +
                      (static_cast<std::size_t>(glyph.y) * aw + glyph.x) * 4u;
        out.pitch = static_cast<int32_t>(aw);
        out.channels = 4;
        return true;
    }
    if (page.alpha && aw > 0u &&
        static_cast<uint32_t>(glyph.x) + glyph.w <= aw &&
        static_cast<uint32_t>(glyph.y) + glyph.h <= ah) {
        out.samples = page.alpha + static_cast<std::size_t>(glyph.y) * aw + glyph.x;
        out.pitch = static_cast<int32_t>(aw);
        out.channels = 1;
        return true;
    }
    out.samples = nullptr;
    return true;
}

struct DrawState {
    uint8_t* pixels = nullptr;
    uint32_t width = 0u;
    uint32_t height = 0u;
    Clip stack[16]{};
    int top = 0;
    const SoftGlyphSource* glyphs = nullptr;
    const SoftRasterRequest* request = nullptr;
    std::chrono::steady_clock::time_point started{};
    std::chrono::nanoseconds budget{};

    Clip& clip() noexcept { return stack[top]; }

    bool timed_out() const noexcept
    {
        return std::chrono::steady_clock::now() - started > budget;
    }
};

bool draw_text(DrawState& draw, float x, float y, float size_px, float max_width, const uint8_t tint[4],
               uint8_t align, uint8_t weight, std::string_view text) noexcept
{
    if (!draw.glyphs || !draw.glyphs->lookup || !(size_px > 0.f))
        return true;
    struct Run {
        uint32_t code;
        SoftGlyph glyph;
        bool draw;
    };
    Run runs[256]{};
    int count = 0;
    std::size_t index = 0u;
    while (index < text.size() && count < 256) {
        uint32_t code = 0u;
        if (!kit_utf8_next(text, index, code))
            break;
        SoftGlyph glyph{};
        const bool found = draw.glyphs->lookup(draw.glyphs->user, weight, code, size_px, glyph);
        if (!found)
            continue;
        runs[count++] = Run{code, glyph, code != 32u && code != 0xA0u && glyph.w > 0 && glyph.h > 0};
    }
    auto width_of = [](const Run* data, int n) {
        float w = 0.f;
        for (int i = 0; i < n; ++i)
            w += data[i].glyph.advance;
        return w;
    };
    int used = count;
    bool ellipsis = false;
    SoftGlyph dots{};
    if (max_width > 0.f && width_of(runs, count) > max_width) {
        const bool has_dots = draw.glyphs->lookup(draw.glyphs->user, weight, 0x2026u, size_px, dots) ||
                              draw.glyphs->lookup(draw.glyphs->user, weight, static_cast<uint32_t>('.'), size_px, dots);
        used = count;
        while (used > 0 && width_of(runs, used) > max_width)
            --used;
        // Dots follow the glyphs that already fit. A narrow budget still shows
        // the prefix even when the ellipsis itself hangs past max_width.
        ellipsis = has_dots && used < count;
    }
    float pen_w = width_of(runs, used) + (ellipsis ? dots.advance : 0.f);
    float pen = x;
    if (align == 1u)
        pen = x - pen_w * 0.5f;
    else if (align == 2u)
        pen = x - pen_w;
    for (int i = 0; i < used; ++i) {
        if (runs[i].draw)
            paint_glyph(draw.pixels, draw.width, draw.height, draw.clip(), pen, y, runs[i].glyph, tint);
        pen += runs[i].glyph.advance;
    }
    if (ellipsis && dots.w > 0 && dots.h > 0)
        paint_glyph(draw.pixels, draw.width, draw.height, draw.clip(), pen, y, dots, tint);
    return true;
}

vise_status_t execute(const SoftRasterRequest& request, uint8_t* pixels) noexcept
{
    DrawState draw;
    draw.pixels = pixels;
    draw.width = request.width;
    draw.height = request.height;
    draw.stack[0] = Clip{0.f, 0.f, static_cast<float>(request.width), static_cast<float>(request.height)};
    draw.glyphs = request.glyphs;
    draw.request = &request;
    draw.started = std::chrono::steady_clock::now();
    draw.budget = request.budget.count() < 0 ? std::chrono::nanoseconds::zero() : request.budget;

    Reader in{request.commands, request.command_bytes, 0u};
    while (in.at < in.size) {
        if (draw.timed_out())
            return VISE_ERR_UNAVAILABLE;
        uint8_t op = 0u;
        in.u8(op);
        switch (op) {
        case 1: {
            float x, y, w, h, radius;
            uint8_t c[4];
            in.f32(x); in.f32(y); in.f32(w); in.f32(h); in.f32(radius); in.rgba(c);
            if (!rect_ok(x, y, w, h))
                return VISE_ERR_INVALID_ARG;
            if (radius < 0.5f) {
                paint_rect_fast(pixels, request.width, request.height, draw.clip(), x, y, w, h, c);
            } else {
                paint_round_fill(pixels, request.width, request.height, draw.clip(), x, y, w, h,
                                 radius, c);
            }
            break;
        }
        case 2: {
            float x, y, w, h, radius, thick;
            uint8_t c[4];
            in.f32(x); in.f32(y); in.f32(w); in.f32(h); in.f32(radius); in.f32(thick); in.rgba(c);
            paint_stroke_rows(pixels, request.width, request.height, draw.clip(), x, y, w, h, radius,
                              thick, c);
            break;
        }
        case 3: {
            float x1, y1, x2, y2, thick;
            uint8_t c[4];
            in.f32(x1); in.f32(y1); in.f32(x2); in.f32(y2); in.f32(thick); in.rgba(c);
            paint_line_rows(pixels, request.width, request.height, draw.clip(), x1, y1, x2, y2,
                            thick, c);
            break;
        }
        case 4: {
            float x, y, w, h;
            uint8_t from[4], to[4], dir = 0u;
            in.f32(x); in.f32(y); in.f32(w); in.f32(h); in.rgba(from); in.rgba(to); in.u8(dir);
            paint_gradient_rows(pixels, request.width, request.height, draw.clip(), x, y, w, h,
                                from, to, dir);
            break;
        }
        case 5: {
            float x, y, size_px, max_width;
            uint8_t tint[4], align = 0u, weight = 0u;
            uint16_t nbytes = 0u;
            in.f32(x); in.f32(y); in.f32(size_px); in.f32(max_width); in.rgba(tint);
            in.u8(align); in.u8(weight); in.u16(nbytes);
            const auto text = std::string_view(reinterpret_cast<const char*>(in.data + in.at), nbytes);
            in.at += nbytes;
            draw_text(draw, x, y, size_px, max_width, tint, align, weight, text);
            break;
        }
        case 6: {
            float x, y, w, h;
            in.f32(x); in.f32(y); in.f32(w); in.f32(h);
            if (draw.top + 1 < 16) {
                const Clip& cur = draw.clip();
                const float x0 = std::max(cur.x, x);
                const float y0 = std::max(cur.y, y);
                const float x1 = std::min(cur.x + cur.w, x + w);
                const float y1 = std::min(cur.y + cur.h, y + h);
                Clip next{x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
                draw.stack[++draw.top] = next;
            }
            break;
        }
        case 7:
            if (draw.top > 0)
                --draw.top;
            break;
        case 8: {
            uint16_t id = 0u;
            float x, y, w, h;
            uint8_t tint[4];
            in.u16(id); in.f32(x); in.f32(y); in.f32(w); in.f32(h); in.rgba(tint);
            const SoftRasterImage* image = find_image(request, id);
            if (!image)
                return VISE_ERR_INVALID_ARG;
            paint_image(pixels, request.width, request.height, draw.clip(), *image, x, y, w, h, tint);
            break;
        }
        default:
            return VISE_ERR_INVALID_ARG;
        }
    }
    return VISE_OK;
}

} // namespace

bool soft_raster_hash(const SoftRasterRequest& request, uint64_t& out_hash) noexcept
{
    if (!valid_picture_rgba(request.width, request.height,
                            static_cast<std::size_t>(request.width) * request.height * 4u))
        return false;
    return walk(request, &out_hash, nullptr);
}

vise_status_t soft_raster_render(const SoftRasterRequest& request, uint8_t* pixels,
                                 uint64_t* out_hash) noexcept
{
    if (!pixels || !out_hash)
        return VISE_ERR_INVALID_ARG;
    *out_hash = 0u;
    const std::size_t bytes = static_cast<std::size_t>(request.width) * request.height * 4u;
    if (!valid_picture_rgba(request.width, request.height, bytes))
        return VISE_ERR_INVALID_ARG;
    uint64_t hash = 0u;
    if (!walk(request, &hash, nullptr))
        return VISE_ERR_INVALID_ARG;
    // Opaque black in one pass (R=G=B=0, A=255). `bytes` is width*height*4.
    const uint8_t black[4] = {0u, 0u, 0u, 255u};
    uint32_t word = 0u;
    std::memcpy(&word, black, sizeof(word));
    if ((reinterpret_cast<uintptr_t>(pixels) & 3u) == 0u) {
        uint32_t* words = reinterpret_cast<uint32_t*>(pixels);
        const std::size_t count = bytes / 4u;
        for (std::size_t i = 0u; i < count; ++i)
            words[i] = word;
    } else {
        for (std::size_t i = 0u; i < bytes; i += 4u)
            std::memcpy(pixels + i, black, 4u);
    }
    const vise_status_t status = execute(request, pixels);
    if (status != VISE_OK)
        return status;
    *out_hash = hash;
    return VISE_OK;
}

vise_status_t soft_raster_render_cached(SoftRasterCache& cache, const SoftRasterRequest& request,
                                        uint8_t* pixels, int32_t* out_skipped) noexcept
{
    if (out_skipped)
        *out_skipped = 0;
    uint64_t hash = 0u;
    if (!soft_raster_hash(request, hash))
        return VISE_ERR_INVALID_ARG;
    if (cache.has_frame && cache.hash == hash && cache.width == request.width &&
        cache.height == request.height) {
        if (out_skipped)
            *out_skipped = 1;
        return VISE_OK;
    }
    const vise_status_t status = soft_raster_render(request, pixels, &hash);
    if (status != VISE_OK)
        return status;
    cache.hash = hash;
    cache.width = request.width;
    cache.height = request.height;
    cache.has_frame = true;
    return VISE_OK;
}

void soft_atlas_copy_alpha(const KitAtlas& atlas, std::vector<uint8_t>& out) noexcept
{
    const std::size_t n = static_cast<std::size_t>(atlas.width) * atlas.height;
    if (atlas.width == 0u || atlas.height == 0u || atlas.rgba.size() < n * 4u)
        return;
    try {
        out.resize(n);
    } catch (...) {
        out.clear();
        return;
    }
    for (std::size_t i = 0u; i < n; ++i)
        out[i] = atlas.rgba[i * 4u + 3u];
}

bool soft_lookup_kit_glyph(const SoftAtlasPage& page, const SoftAtlasPage* extra, uint8_t weight,
                           uint32_t code, float size_px, SoftGlyph& out) noexcept
{
    const char* face = "plain";
    if (weight == 1u)
        face = "bold";
    else if (weight == 2u)
        face = "condensed";
    else if (weight == 3u)
        face = "heavy";
    const SoftAtlasPage* pages[2] = {&page, extra};
    for (const SoftAtlasPage* candidate : pages) {
        if (!candidate || !candidate->atlas)
            continue;
        const KitFont* font = find_face(*candidate->atlas, face);
        if (!font)
            continue;
        const KitGlyph* glyph = find_code(*font, code);
        if (!glyph && code != static_cast<uint32_t>('?'))
            glyph = find_code(*font, static_cast<uint32_t>('?'));
        if (!glyph)
            continue;
        return glyph_from_page(*candidate, *glyph, *font, size_px, out);
    }
    return false;
}

} // namespace vise::core
