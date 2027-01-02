#include <vise/external_hud.hpp>
#include <vise/overlay_asset_validation.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace vise::core {
namespace {

thread_local ExternalHudCaptureContext* g_tls_external_hud_capture = nullptr;

bool finite_f(float v) noexcept
{
    return std::isfinite(v);
}

float clamp01(float v) noexcept
{
    if (!std::isfinite(v) || v <= 0.0f)
        return 0.0f;
    if (v >= 1.0f)
        return 1.0f;
    return v;
}

std::size_t bounded_cstr_len(const char* text, std::size_t max_len) noexcept
{
    if (text == nullptr)
        return 0u;
    std::size_t len = 0u;
    while (len < max_len && text[len] != '\0')
        ++len;
    return len;
}

// Fallback UTF-8 text extent estimate used only if the external overlay has not
// yet initialized its ImGui font atlas (e.g. first wake-up probe frame).
void estimate_utf8_text_size(const char* text, std::size_t len, float font_size,
                             float* out_w, float* out_h) noexcept
{
    float w = 0.0f;
    float h = 0.0f;
    if (text != nullptr && len > 0u && std::isfinite(font_size) && font_size > 0.0f) {
        std::size_t lines = 1u;
        std::size_t cur_cols = 0u;
        std::size_t max_cols = 0u;
        for (std::size_t i = 0u; i < len; ++i) {
            const auto ch = static_cast<unsigned char>(text[i]);
            if (ch == '\n') {
                if (cur_cols > max_cols)
                    max_cols = cur_cols;
                cur_cols = 0u;
                ++lines;
            } else if ((ch & 0xC0u) != 0x80u) {
                // Count UTF-8 leading bytes as one character; CJK codepoints are wider.
                cur_cols += (ch >= 0xE0u) ? 2u : 1u;
            }
        }
        if (cur_cols > max_cols)
            max_cols = cur_cols;
        w = static_cast<float>(max_cols) * font_size * 0.52f;
        h = static_cast<float>(lines) * font_size * 1.15f;
    }
    if (out_w != nullptr)
        *out_w = w;
    if (out_h != nullptr)
        *out_h = h;
}

struct ExternalFontEntry {
    std::string key;
    float size_px = ExternalHudCaptureContext::kDefaultFontPx;
};

struct ExternalFontStore {
    std::mutex mutex;
    std::vector<ExternalFontEntry> entries;
};

ExternalFontStore& external_font_store() noexcept
{
    static auto* store = new ExternalFontStore();
    return *store;
}

std::uint64_t fnv1a_64(const char* text, std::uint64_t seed = 14695981039346656037ull) noexcept
{
    std::uint64_t h = seed;
    if (text == nullptr)
        return h;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != 0u; ++p) {
        h ^= static_cast<std::uint64_t>(*p);
        h *= 1099511628211ull;
    }
    return h;
}

// Strips Dear ImGui's "##id" suffix for display while keeping the full string for hashing.
std::size_t visible_label_len(const char* label) noexcept
{
    if (label == nullptr)
        return 0u;
    std::size_t len = 0u;
    while (len < ExternalHudCaptureContext::kMaxSingleTextBytes && label[len] != '\0') {
        if (label[len] == '#' && label[len + 1u] == '#')
            break;
        ++len;
    }
    return len;
}

} // namespace

std::uint32_t external_hud_load_font(const char* path, float size_px) noexcept
{
    if (path == nullptr || path[0] == '\0' || !std::isfinite(size_px) ||
        size_px < 6.0f || size_px > 128.0f) {
        return 0u;
    }
    const std::string_view sv(path);
    if (sv.find("..") != std::string_view::npos)
        return 0u;
    const auto dot = sv.find_last_of('.');
    if (dot == std::string_view::npos)
        return 0u;
    const std::string_view ext = sv.substr(dot);
    auto ieq = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0u; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
            if (ca != cb)
                return false;
        }
        return true;
    };
    if (!ieq(ext, ".ttf") && !ieq(ext, ".otf"))
        return 0u;

    try {
        auto& store = external_font_store();
        std::lock_guard<std::mutex> lock(store.mutex);
        for (std::size_t i = 0u; i < store.entries.size(); ++i) {
            if (store.entries[i].key == sv &&
                std::fabs(store.entries[i].size_px - size_px) < 0.05f) {
                return kExternalFontIdBit | static_cast<std::uint32_t>(i + 1u);
            }
        }
        if (store.entries.size() >= 32u)
            return 0u;
        store.entries.push_back(ExternalFontEntry{std::string(sv), size_px});
        return kExternalFontIdBit | static_cast<std::uint32_t>(store.entries.size());
    } catch (...) {
        return 0u;
    }
}

float external_hud_font_size(std::uint32_t font_id) noexcept
{
    if ((font_id & kExternalFontIdBit) == 0u)
        return 0.0f;
    const std::uint32_t idx = font_id & ~kExternalFontIdBit;
    if (idx == 0u)
        return 0.0f;
    auto& store = external_font_store();
    std::lock_guard<std::mutex> lock(store.mutex);
    if (idx > store.entries.size())
        return 0.0f;
    return store.entries[idx - 1u].size_px;
}

void ExternalHudCaptureContext::reset(float viewport_w, float viewport_h,
                                      vise_external_hud_measure_text_fn measure_fn,
                                      void* measure_ctx,
                                      ExternalHudPointerState pointer) noexcept
{
    viewport_w_ = (std::isfinite(viewport_w) && viewport_w > 0.0f) ? viewport_w : 0.0f;
    viewport_h_ = (std::isfinite(viewport_h) && viewport_h > 0.0f) ? viewport_h : 0.0f;
    measure_fn_ = measure_fn;
    measure_ctx_ = measure_ctx;
    pointer_ = pointer;
    if (!pointer_.valid || !pointer_.left_down)
        active_slider_id_ = 0u;
    cmds_.clear();
    text_.clear();
    clip_push_stack_.clear();
    clip_push_depth_ = 0;
    drawable_count_ = 0u;
    window_stack_.clear();
    style_colors_.clear();
    font_size_stack_.clear();
}

void ExternalHudCaptureContext::push_cmd(const vise_external_hud_cmd_v1_t& cmd, bool drawable) noexcept
{
    if (cmds_.size() >= kMaxCommands)
        return;
    try {
        cmds_.push_back(cmd);
        if (drawable)
            ++drawable_count_;
    } catch (...) {
    }
}

bool ExternalHudCaptureContext::record_image(uint32_t image_id,
    float x, float y, float w, float h, float u0, float v0, float u1, float v1,
    float r, float g, float b, float a) noexcept
{
    if (!image_id || cmds_.size() >= kMaxCommands ||
        !are_finite_floats({x,y,w,h,u0,v0,u1,v1,r,g,b,a}) ||
        w <= 0 || h <= 0 || a <= 0) return false;
    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = VISE_EXT_HUD_CMD_IMAGE;
    cmd.reserved = image_id;
    cmd.x = x; cmd.y = y; cmd.w = w; cmd.h = h;
    cmd.r = clamp01(r); cmd.g = clamp01(g); cmd.b = clamp01(b); cmd.a = clamp01(a);
    cmd.r1 = u0; cmd.g1 = v0; cmd.b1 = u1; cmd.a1 = v1;
    const auto before = cmds_.size();
    push_cmd(cmd, true);
    return cmds_.size() != before;
}

void ExternalHudCaptureContext::record_rect(float x, float y, float w, float h,
                                            float r, float g, float b, float a,
                                            float rounding) noexcept
{
    if (!finite_f(x) || !finite_f(y) || !finite_f(w) || !finite_f(h) ||
        !finite_f(r) || !finite_f(g) || !finite_f(b) || !finite_f(a) || !finite_f(rounding)) {
        return;
    }
    if (w <= 0.0f || h <= 0.0f)
        return;
    const float alpha = clamp01(a);
    if (alpha <= 0.0f)
        return;

    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_RECT);
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.r = clamp01(r);
    cmd.g = clamp01(g);
    cmd.b = clamp01(b);
    cmd.a = alpha;
    cmd.param0 = rounding < 0.0f ? 0.0f : rounding;
    push_cmd(cmd, true);
}

void ExternalHudCaptureContext::record_rect_outline(float x, float y, float w, float h,
                                                    float r, float g, float b, float a,
                                                    float rounding, float thickness) noexcept
{
    if (!finite_f(x) || !finite_f(y) || !finite_f(w) || !finite_f(h) ||
        !finite_f(r) || !finite_f(g) || !finite_f(b) || !finite_f(a) ||
        !finite_f(rounding) || !finite_f(thickness)) {
        return;
    }
    if (w <= 0.0f || h <= 0.0f)
        return;
    const float alpha = clamp01(a);
    if (alpha <= 0.0f)
        return;

    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_RECT_OUTLINE);
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.r = clamp01(r);
    cmd.g = clamp01(g);
    cmd.b = clamp01(b);
    cmd.a = alpha;
    cmd.param0 = rounding < 0.0f ? 0.0f : rounding;
    cmd.param1 = thickness <= 0.0f ? 1.0f : thickness;
    push_cmd(cmd, true);
}

void ExternalHudCaptureContext::record_rect_gradient(float x, float y, float w, float h,
                                                     float r0, float g0, float b0, float a0,
                                                     float r1, float g1, float b1, float a1,
                                                     std::int32_t direction) noexcept
{
    if (!finite_f(x) || !finite_f(y) || !finite_f(w) || !finite_f(h) ||
        !finite_f(r0) || !finite_f(g0) || !finite_f(b0) || !finite_f(a0) ||
        !finite_f(r1) || !finite_f(g1) || !finite_f(b1) || !finite_f(a1)) {
        return;
    }
    if (w <= 0.0f || h <= 0.0f || !finite_f(x + w) || !finite_f(y + h))
        return;
    const float alpha0 = clamp01(a0);
    const float alpha1 = clamp01(a1);
    if (alpha0 <= 0.0f && alpha1 <= 0.0f)
        return;

    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_RECT_GRADIENT);
    cmd.flags = (direction == VISE_GRADIENT_VERTICAL) ? VISE_GRADIENT_VERTICAL : VISE_GRADIENT_HORIZONTAL;
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.r = clamp01(r0);
    cmd.g = clamp01(g0);
    cmd.b = clamp01(b0);
    cmd.a = alpha0;
    cmd.r1 = clamp01(r1);
    cmd.g1 = clamp01(g1);
    cmd.b1 = clamp01(b1);
    cmd.a1 = alpha1;
    push_cmd(cmd, true);
}

void ExternalHudCaptureContext::record_line(float x1, float y1, float x2, float y2,
                                            float r, float g, float b, float a,
                                            float thickness) noexcept
{
    if (!finite_f(x1) || !finite_f(y1) || !finite_f(x2) || !finite_f(y2) ||
        !finite_f(r) || !finite_f(g) || !finite_f(b) || !finite_f(a) || !finite_f(thickness)) {
        return;
    }
    const float alpha = clamp01(a);
    if (alpha <= 0.0f)
        return;

    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_LINE);
    cmd.x = x1;
    cmd.y = y1;
    cmd.w = x2;
    cmd.h = y2;
    cmd.r = clamp01(r);
    cmd.g = clamp01(g);
    cmd.b = clamp01(b);
    cmd.a = alpha;
    cmd.param0 = thickness <= 0.0f ? 1.0f : thickness;
    push_cmd(cmd, true);
}

void ExternalHudCaptureContext::record_text_view(float x, float y, const char* text, std::size_t len,
                                                 float size_px, float font_scale, std::int32_t weight,
                                                 float r, float g, float b, float a,
                                                 std::int32_t align) noexcept
{
    if (text == nullptr || len == 0u)
        return;
    if (!finite_f(x) || !finite_f(y) || !finite_f(size_px) || !finite_f(font_scale) ||
        !finite_f(r) || !finite_f(g) || !finite_f(b) || !finite_f(a)) {
        return;
    }
    if (size_px < 0.0f)
        return;
    const float alpha = clamp01(a);
    if (alpha <= 0.0f)
        return;
    if (cmds_.size() >= kMaxCommands)
        return;

    const std::size_t capped_len = std::min<std::size_t>(len, kMaxSingleTextBytes);
    if (capped_len == 0u || text_.size() >= kMaxTextBytes ||
        capped_len > static_cast<std::size_t>(kMaxTextBytes) - text_.size()) {
        return;
    }

    const auto offset = static_cast<std::uint32_t>(text_.size());
    try {
        text_.append(text, capped_len);
    } catch (...) {
        return;
    }

    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_TEXT);
    cmd.flags = (align == VISE_TEXT_ALIGN_CENTER || align == VISE_TEXT_ALIGN_RIGHT)
                    ? align
                    : VISE_TEXT_ALIGN_LEFT;
    cmd.weight = (weight == VISE_TEXT_WEIGHT_SEMIBOLD || weight == VISE_TEXT_WEIGHT_BOLD)
                     ? weight
                     : VISE_TEXT_WEIGHT_REGULAR;
    cmd.text_offset = offset;
    cmd.text_len = static_cast<std::uint32_t>(capped_len);
    cmd.x = x;
    cmd.y = y;
    cmd.r = clamp01(r);
    cmd.g = clamp01(g);
    cmd.b = clamp01(b);
    cmd.a = alpha;
    cmd.param0 = size_px;
    cmd.param1 = (font_scale > 0.0f) ? font_scale : 1.0f;
    push_cmd(cmd, true);
}

void ExternalHudCaptureContext::record_text(float x, float y, const char* text,
                                            float size_px, float font_scale, std::int32_t weight,
                                            float r, float g, float b, float a,
                                            std::int32_t align) noexcept
{
    const std::size_t len = bounded_cstr_len(text, kMaxSingleTextBytes);
    record_text_view(x, y, text, len, size_px, font_scale, weight, r, g, b, a, align);
}

void ExternalHudCaptureContext::record_push_clip_rect(float x, float y, float w, float h) noexcept
{
    if (!finite_f(x) || !finite_f(y) || !finite_f(w) || !finite_f(h) ||
        w < 0.0f || h < 0.0f || clip_push_depth_ >= kMaxClipDepth ||
        cmds_.size() >= kMaxCommands) {
        try {
            clip_push_stack_.push_back(0u);
        } catch (...) {
        }
        return;
    }
    try {
        clip_push_stack_.push_back(1u);
    } catch (...) {
        return;
    }
    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_PUSH_CLIP);
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    push_cmd(cmd, false);
    ++clip_push_depth_;
}

void ExternalHudCaptureContext::record_pop_clip_rect() noexcept
{
    if (clip_push_stack_.empty())
        return;
    const std::uint8_t accepted = clip_push_stack_.back();
    clip_push_stack_.pop_back();
    if (accepted == 0u || clip_push_depth_ <= 0)
        return;

    --clip_push_depth_;
    vise_external_hud_cmd_v1_t cmd{};
    cmd.kind = static_cast<std::uint32_t>(VISE_EXT_HUD_CMD_POP_CLIP);
    // Always balance an already-recorded push even if kMaxCommands was reached
    // on draw commands, so consumers never receive an unclosed clip stack.
    try {
        cmds_.push_back(cmd);
    } catch (...) {
    }
}

void ExternalHudCaptureContext::restore_clip_depth(std::size_t saved_depth) noexcept
{
    while (clip_push_stack_.size() > saved_depth)
        record_pop_clip_rect();
}

void ExternalHudCaptureContext::finish_frame() noexcept
{
    while (!window_stack_.empty())
        end_window();
    style_colors_.clear();
    font_size_stack_.clear();
    restore_clip_depth(0u);
    if (drawable_count_ == 0u) {
        cmds_.clear();
        text_.clear();
    }
}

ExternalHudCaptureContext::Rgba ExternalHudCaptureContext::resolve_style_color(
    std::uint32_t target, Rgba fallback) const noexcept
{
    for (auto it = style_colors_.rbegin(); it != style_colors_.rend(); ++it) {
        if (it->target == target)
            return it->color;
    }
    return fallback;
}

bool ExternalHudCaptureContext::pointer_in_rect(float x, float y, float w, float h) const noexcept
{
    return pointer_.valid && w > 0.0f && h > 0.0f &&
           pointer_.x >= x && pointer_.x <= (x + w) &&
           pointer_.y >= y && pointer_.y <= (y + h);
}

void ExternalHudCaptureContext::place_widget(float w, float h, float& out_x, float& out_y) noexcept
{
    if (window_stack_.empty()) {
        out_x = 0.0f;
        out_y = 0.0f;
        return;
    }
    auto& win = window_stack_.back();
    constexpr float kItemSpacingX = 8.0f;
    if (win.same_line_next) {
        out_x = win.prev_item_right + kItemSpacingX;
        out_y = win.prev_item_y;
        win.same_line_next = false;
    } else {
        out_x = win.content_left;
        out_y = win.cursor_y;
    }
    (void)w;
    (void)h;
}

void ExternalHudCaptureContext::advance_widget(float x, float y, float w, float h) noexcept
{
    if (window_stack_.empty())
        return;
    auto& win = window_stack_.back();
    constexpr float kItemSpacingY = 6.0f;
    win.prev_item_right = x + w;
    win.prev_item_y = y;
    const float bottom = y + h;
    if (bottom > win.max_y)
        win.max_y = bottom;
    if (bottom + kItemSpacingY > win.cursor_y)
        win.cursor_y = bottom + kItemSpacingY;
    win.cursor_x = win.content_left;
    win.row_height = h;
}

int ExternalHudCaptureContext::begin_window(const char* title, float x, float y,
                                            float w, float h, std::uint32_t flags) noexcept
{
    if (window_stack_.size() >= 8u)
        return 0;

    constexpr float kDefaultX = 32.0f;
    constexpr float kDefaultY = 32.0f;
    constexpr float kDefaultW = 360.0f;
    constexpr float kDefaultH = 240.0f;
    constexpr float kPadX = 12.0f;
    constexpr float kPadY = 10.0f;
    constexpr float kTitleBarH = 28.0f;

    const bool no_title = (flags & 0x01u) != 0u;
    const bool no_bg = (flags & 0x08u) != 0u;
    const bool auto_resize = (flags & 0x10u) != 0u;

    const float wx = (finite_f(x) && x >= 0.0f) ? x : (kDefaultX + static_cast<float>(window_stack_.size()) * 24.0f);
    const float wy = (finite_f(y) && y >= 0.0f) ? y : (kDefaultY + static_cast<float>(window_stack_.size()) * 24.0f);
    const float ww = (finite_f(w) && w > 0.0f) ? w : kDefaultW;
    const bool auto_h = auto_resize || !finite_f(h) || h <= 0.0f;
    const float wh = (finite_f(h) && h > 0.0f) ? h : kDefaultH;

    WindowState win{};
    win.x = wx;
    win.y = wy;
    win.w = ww;
    win.h = wh;
    win.auto_height = auto_h;
    win.content_left = wx + kPadX;
    win.content_right = std::max(win.content_left + 16.0f, wx + ww - kPadX);
    win.cursor_x = win.content_left;
    win.cursor_y = wy + (no_title ? kPadY : (kTitleBarH + kPadY));
    win.prev_item_right = win.content_left;
    win.prev_item_y = win.cursor_y;
    win.max_y = win.cursor_y;
    win.id_hash = fnv1a_64(title != nullptr ? title : "VISE");

    if (!no_bg) {
        const Rgba bg = resolve_style_color(0u, {0.08f, 0.09f, 0.12f, 0.94f});
        const Rgba border = resolve_style_color(4u, {0.22f, 0.27f, 0.36f, 0.72f});
        win.bg_cmd_index = cmds_.size();
        record_rect(wx, wy, ww, wh, bg.r, bg.g, bg.b, bg.a, 6.0f);
        win.border_cmd_index = cmds_.size();
        record_rect_outline(wx, wy, ww, wh, border.r, border.g, border.b, border.a, 6.0f, 1.0f);
    }

    if (!no_title) {
        const Rgba title_bg = resolve_style_color(5u, {0.11f, 0.15f, 0.22f, 1.0f});
        const Rgba text_col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
        record_rect(wx, wy, ww, kTitleBarH, title_bg.r, title_bg.g, title_bg.b, title_bg.a, 6.0f);
        const char* safe_title = (title != nullptr && title[0] != '\0') ? title : "VISE";
        const std::size_t vis_len = visible_label_len(safe_title);
        if (vis_len > 0u) {
            record_text_view(wx + kPadX, wy + 6.0f, safe_title, vis_len,
                             15.0f, 1.0f, VISE_TEXT_WEIGHT_SEMIBOLD,
                             text_col.r, text_col.g, text_col.b, text_col.a,
                             VISE_TEXT_ALIGN_LEFT);
        }
    }

    win.clip_cmd_index = cmds_.size();
    const float clip_top = no_title ? wy : (wy + kTitleBarH);
    const float clip_h = std::max(0.0f, wh - (clip_top - wy));
    record_push_clip_rect(wx, clip_top, ww, clip_h);

    try {
        window_stack_.push_back(win);
    } catch (...) {
        record_pop_clip_rect();
        return 0;
    }
    return 1;
}

void ExternalHudCaptureContext::end_window() noexcept
{
    if (window_stack_.empty())
        return;
    const WindowState win = window_stack_.back();
    window_stack_.pop_back();

    constexpr float kPadY = 10.0f;
    if (win.auto_height) {
        const float fitted_h = std::max(44.0f, (win.max_y - win.y) + kPadY);
        if (win.bg_cmd_index < cmds_.size() &&
            cmds_[win.bg_cmd_index].kind == VISE_EXT_HUD_CMD_RECT) {
            cmds_[win.bg_cmd_index].h = fitted_h;
        }
        if (win.border_cmd_index < cmds_.size() &&
            cmds_[win.border_cmd_index].kind == VISE_EXT_HUD_CMD_RECT_OUTLINE) {
            cmds_[win.border_cmd_index].h = fitted_h;
        }
        if (win.clip_cmd_index < cmds_.size() &&
            cmds_[win.clip_cmd_index].kind == VISE_EXT_HUD_CMD_PUSH_CLIP) {
            const float clip_top = cmds_[win.clip_cmd_index].y;
            cmds_[win.clip_cmd_index].h = std::max(0.0f, (win.y + fitted_h) - clip_top);
        }
    }

    record_pop_clip_rect();
}

void ExternalHudCaptureContext::widget_text(const char* text) noexcept
{
    if (window_stack_.empty() || text == nullptr)
        return;
    const std::size_t len = bounded_cstr_len(text, kMaxSingleTextBytes);
    if (len == 0u)
        return;
    const float font_px = current_font_size_px(0u);
    float tw = 0.0f;
    float th = 0.0f;
    measure_text_view(text, len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &tw, &th);
    if (th <= 0.0f)
        th = font_px * 1.15f;
    float x = 0.0f;
    float y = 0.0f;
    place_widget(tw, th, x, y);
    const Rgba col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
    record_text_view(x, y, text, len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR,
                     col.r, col.g, col.b, col.a, VISE_TEXT_ALIGN_LEFT);
    advance_widget(x, y, tw, th);
}

int ExternalHudCaptureContext::widget_button(const char* label) noexcept
{
    if (window_stack_.empty())
        return 0;
    const char* safe = label != nullptr ? label : "";
    const std::size_t vis_len = visible_label_len(safe);
    const float font_px = current_font_size_px(0u);
    float tw = 0.0f;
    float th = 0.0f;
    if (vis_len > 0u)
        measure_text_view(safe, vis_len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &tw, &th);
    if (th <= 0.0f)
        th = font_px * 1.15f;
    constexpr float kPadX = 10.0f;
    constexpr float kPadY = 4.0f;
    const float bw = std::max(40.0f, tw + kPadX * 2.0f);
    const float bh = th + kPadY * 2.0f;
    float x = 0.0f;
    float y = 0.0f;
    place_widget(bw, bh, x, y);

    const bool hovered = pointer_in_rect(x, y, bw, bh);
    const bool clicked = hovered && pointer_.left_pressed;
    const Rgba bg = hovered
                        ? resolve_style_color(3u, {0.25f, 0.42f, 0.68f, 1.0f})
                        : resolve_style_color(2u, {0.18f, 0.28f, 0.44f, 0.90f});
    const Rgba text_col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
    record_rect(x, y, bw, bh, bg.r, bg.g, bg.b, bg.a, 4.0f);
    if (vis_len > 0u) {
        record_text_view(x + kPadX, y + kPadY, safe, vis_len, font_px, 1.0f,
                         VISE_TEXT_WEIGHT_REGULAR, text_col.r, text_col.g, text_col.b, text_col.a,
                         VISE_TEXT_ALIGN_LEFT);
    }
    advance_widget(x, y, bw, bh);
    return clicked ? 1 : 0;
}

int ExternalHudCaptureContext::widget_checkbox(const char* label, int* in_out_checked) noexcept
{
    if (window_stack_.empty() || in_out_checked == nullptr)
        return 0;
    const char* safe = label != nullptr ? label : "";
    const std::size_t vis_len = visible_label_len(safe);
    const float font_px = current_font_size_px(0u);
    float tw = 0.0f;
    float th = 0.0f;
    if (vis_len > 0u)
        measure_text_view(safe, vis_len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &tw, &th);
    if (th <= 0.0f)
        th = font_px * 1.15f;
    const float box = std::max(16.0f, th);
    const float total_w = box + (vis_len > 0u ? (8.0f + tw) : 0.0f);
    const float total_h = std::max(box, th);
    float x = 0.0f;
    float y = 0.0f;
    place_widget(total_w, total_h, x, y);

    const bool hovered = pointer_in_rect(x, y, total_w, total_h);
    bool changed = false;
    if (hovered && pointer_.left_pressed) {
        *in_out_checked = (*in_out_checked != 0) ? 0 : 1;
        changed = true;
    }

    const Rgba box_bg = hovered ? Rgba{0.20f, 0.25f, 0.34f, 1.0f} : Rgba{0.14f, 0.17f, 0.23f, 1.0f};
    record_rect(x, y, box, box, box_bg.r, box_bg.g, box_bg.b, box_bg.a, 3.0f);
    record_rect_outline(x, y, box, box, 0.28f, 0.36f, 0.48f, 0.9f, 3.0f, 1.0f);
    if (*in_out_checked != 0) {
        const float inset = 4.0f;
        record_rect(x + inset, y + inset, box - inset * 2.0f, box - inset * 2.0f,
                    0.38f, 0.68f, 1.0f, 1.0f, 2.0f);
    }
    if (vis_len > 0u) {
        const Rgba text_col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
        record_text_view(x + box + 8.0f, y + (total_h - th) * 0.5f, safe, vis_len,
                         font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR,
                         text_col.r, text_col.g, text_col.b, text_col.a,
                         VISE_TEXT_ALIGN_LEFT);
    }
    advance_widget(x, y, total_w, total_h);
    return changed ? 1 : 0;
}

int ExternalHudCaptureContext::widget_slider_float(const char* label, float* in_out_val,
                                                   float min_v, float max_v) noexcept
{
    if (window_stack_.empty() || in_out_val == nullptr ||
        !finite_f(min_v) || !finite_f(max_v) || !(max_v > min_v)) {
        return 0;
    }
    auto& win = window_stack_.back();
    const char* safe = label != nullptr ? label : "";
    const std::size_t vis_len = visible_label_len(safe);
    const std::uint64_t widget_id =
        fnv1a_64(safe, win.id_hash ^ (static_cast<std::uint64_t>(++win.widget_ordinal) * 2654435761ull));

    const float font_px = current_font_size_px(0u);
    const float avail_w = std::max(120.0f, win.content_right - win.content_left);
    const float bar_w = std::max(100.0f, avail_w * 0.62f);
    const float bar_h = std::max(20.0f, font_px + 6.0f);
    float lw = 0.0f;
    float lh = 0.0f;
    if (vis_len > 0u)
        measure_text_view(safe, vis_len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &lw, &lh);
    if (lh <= 0.0f)
        lh = font_px * 1.15f;
    const float total_w = bar_w + (vis_len > 0u ? (8.0f + lw) : 0.0f);

    float x = 0.0f;
    float y = 0.0f;
    place_widget(total_w, bar_h, x, y);

    float val = finite_f(*in_out_val) ? *in_out_val : min_v;
    val = std::clamp(val, min_v, max_v);

    const bool hovered = pointer_in_rect(x, y, bar_w, bar_h);
    if (hovered && pointer_.left_pressed)
        active_slider_id_ = widget_id;
    bool changed = false;
    if (active_slider_id_ == widget_id && pointer_.valid && pointer_.left_down) {
        const float t = std::clamp((pointer_.x - x) / bar_w, 0.0f, 1.0f);
        const float next_val = min_v + t * (max_v - min_v);
        if (std::fabs(next_val - *in_out_val) > 1.0e-5f) {
            *in_out_val = next_val;
            val = next_val;
            changed = true;
        }
    }

    const float frac = std::clamp((val - min_v) / (max_v - min_v), 0.0f, 1.0f);
    const Rgba track = hovered ? Rgba{0.20f, 0.25f, 0.34f, 1.0f} : Rgba{0.14f, 0.17f, 0.23f, 1.0f};
    record_rect(x, y, bar_w, bar_h, track.r, track.g, track.b, track.a, 4.0f);
    if (frac > 0.0f) {
        record_rect(x + 2.0f, y + 2.0f, std::max(4.0f, (bar_w - 4.0f) * frac), bar_h - 4.0f,
                    0.32f, 0.56f, 0.90f, 0.95f, 3.0f);
    }
    char val_buf[48]{};
    (void)std::snprintf(val_buf, sizeof(val_buf), "%.2f", static_cast<double>(val));
    const Rgba text_col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
    record_text(x + bar_w * 0.5f, y + (bar_h - lh) * 0.5f, val_buf, font_px, 1.0f,
                VISE_TEXT_WEIGHT_REGULAR, text_col.r, text_col.g, text_col.b, text_col.a,
                VISE_TEXT_ALIGN_CENTER);
    if (vis_len > 0u) {
        record_text_view(x + bar_w + 8.0f, y + (bar_h - lh) * 0.5f, safe, vis_len, font_px, 1.0f,
                         VISE_TEXT_WEIGHT_REGULAR, text_col.r, text_col.g, text_col.b, text_col.a,
                         VISE_TEXT_ALIGN_LEFT);
    }
    advance_widget(x, y, total_w, bar_h);
    return changed ? 1 : 0;
}

int ExternalHudCaptureContext::widget_slider_int(const char* label, int* in_out_val,
                                                 int min_v, int max_v) noexcept
{
    if (window_stack_.empty() || in_out_val == nullptr || max_v <= min_v)
        return 0;
    auto& win = window_stack_.back();
    const char* safe = label != nullptr ? label : "";
    const std::size_t vis_len = visible_label_len(safe);
    const std::uint64_t widget_id =
        fnv1a_64(safe, win.id_hash ^ (static_cast<std::uint64_t>(++win.widget_ordinal) * 2654435761ull));

    const float font_px = current_font_size_px(0u);
    const float avail_w = std::max(120.0f, win.content_right - win.content_left);
    const float bar_w = std::max(100.0f, avail_w * 0.62f);
    const float bar_h = std::max(20.0f, font_px + 6.0f);
    float lw = 0.0f;
    float lh = 0.0f;
    if (vis_len > 0u)
        measure_text_view(safe, vis_len, font_px, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &lw, &lh);
    if (lh <= 0.0f)
        lh = font_px * 1.15f;
    const float total_w = bar_w + (vis_len > 0u ? (8.0f + lw) : 0.0f);

    float x = 0.0f;
    float y = 0.0f;
    place_widget(total_w, bar_h, x, y);

    int val = std::clamp(*in_out_val, min_v, max_v);
    const bool hovered = pointer_in_rect(x, y, bar_w, bar_h);
    if (hovered && pointer_.left_pressed)
        active_slider_id_ = widget_id;
    bool changed = false;
    if (active_slider_id_ == widget_id && pointer_.valid && pointer_.left_down) {
        const float t = std::clamp((pointer_.x - x) / bar_w, 0.0f, 1.0f);
        const int next_val = min_v + static_cast<int>(std::lround(t * static_cast<float>(max_v - min_v)));
        const int clamped = std::clamp(next_val, min_v, max_v);
        if (clamped != *in_out_val) {
            *in_out_val = clamped;
            val = clamped;
            changed = true;
        }
    }

    const float frac = static_cast<float>(val - min_v) / static_cast<float>(max_v - min_v);
    const Rgba track = hovered ? Rgba{0.20f, 0.25f, 0.34f, 1.0f} : Rgba{0.14f, 0.17f, 0.23f, 1.0f};
    record_rect(x, y, bar_w, bar_h, track.r, track.g, track.b, track.a, 4.0f);
    if (frac > 0.0f) {
        record_rect(x + 2.0f, y + 2.0f, std::max(4.0f, (bar_w - 4.0f) * frac), bar_h - 4.0f,
                    0.32f, 0.56f, 0.90f, 0.95f, 3.0f);
    }
    char val_buf[32]{};
    (void)std::snprintf(val_buf, sizeof(val_buf), "%d", val);
    const Rgba text_col = resolve_style_color(1u, {0.93f, 0.95f, 0.98f, 1.0f});
    record_text(x + bar_w * 0.5f, y + (bar_h - lh) * 0.5f, val_buf, font_px, 1.0f,
                VISE_TEXT_WEIGHT_REGULAR, text_col.r, text_col.g, text_col.b, text_col.a,
                VISE_TEXT_ALIGN_CENTER);
    if (vis_len > 0u) {
        record_text_view(x + bar_w + 8.0f, y + (bar_h - lh) * 0.5f, safe, vis_len, font_px, 1.0f,
                         VISE_TEXT_WEIGHT_REGULAR, text_col.r, text_col.g, text_col.b, text_col.a,
                         VISE_TEXT_ALIGN_LEFT);
    }
    advance_widget(x, y, total_w, bar_h);
    return changed ? 1 : 0;
}

void ExternalHudCaptureContext::widget_separator() noexcept
{
    if (window_stack_.empty())
        return;
    auto& win = window_stack_.back();
    win.same_line_next = false;
    const float y = win.cursor_y + 2.0f;
    const Rgba col = resolve_style_color(4u, {0.22f, 0.27f, 0.36f, 0.65f});
    record_line(win.content_left, y, win.content_right, y, col.r, col.g, col.b, col.a, 1.0f);
    advance_widget(win.content_left, win.cursor_y, win.content_right - win.content_left, 5.0f);
}

void ExternalHudCaptureContext::widget_same_line() noexcept
{
    if (!window_stack_.empty())
        window_stack_.back().same_line_next = true;
}

void ExternalHudCaptureContext::push_style_color(std::uint32_t target,
                                                 float r, float g, float b, float a) noexcept
{
    if (style_colors_.size() >= 64u)
        return;
    try {
        style_colors_.push_back(StyleColorEntry{target, {clamp01(r), clamp01(g), clamp01(b), clamp01(a)}});
    } catch (...) {
    }
}

void ExternalHudCaptureContext::pop_style_color(int count) noexcept
{
    if (count <= 0)
        return;
    while (count > 0 && !style_colors_.empty()) {
        style_colors_.pop_back();
        --count;
    }
}

bool ExternalHudCaptureContext::push_font(std::uint32_t font_id) noexcept
{
    const float size_px = external_hud_font_size(font_id);
    if (!(size_px > 0.0f) || font_size_stack_.size() >= 32u)
        return false;
    try {
        font_size_stack_.push_back(size_px);
        return true;
    } catch (...) {
        return false;
    }
}

void ExternalHudCaptureContext::pop_font() noexcept
{
    if (!font_size_stack_.empty())
        font_size_stack_.pop_back();
}

float ExternalHudCaptureContext::current_font_size_px(std::uint32_t explicit_font_id) const noexcept
{
    if (explicit_font_id != 0u) {
        const float explicit_px = external_hud_font_size(explicit_font_id);
        if (explicit_px > 0.0f)
            return explicit_px;
    }
    if (!font_size_stack_.empty())
        return font_size_stack_.back();
    return kDefaultFontPx;
}

void ExternalHudCaptureContext::measure_text_view(const char* text, std::size_t len,
                                                  float size_px, float font_scale,
                                                  std::int32_t weight,
                                                  float* out_w, float* out_h) const noexcept
{
    float w = 0.0f;
    float h = 0.0f;
    if (text != nullptr && len > 0u && finite_f(size_px) && finite_f(font_scale)) {
        const std::size_t capped_len = std::min<std::size_t>(len, kMaxSingleTextBytes);
        float eff_size = 0.0f;
        if (size_px > 0.0f) {
            eff_size = size_px;
        } else if (size_px == 0.0f) {
            const float scale = (font_scale > 0.0f) ? font_scale : 1.0f;
            eff_size = kDefaultFontPx * scale;
        }
        if (eff_size > 0.0f) {
            if (measure_fn_ != nullptr) {
                const std::int32_t norm_weight =
                    (weight == VISE_TEXT_WEIGHT_SEMIBOLD || weight == VISE_TEXT_WEIGHT_BOLD)
                        ? weight
                        : VISE_TEXT_WEIGHT_REGULAR;
                measure_fn_(measure_ctx_, text, static_cast<std::uint32_t>(capped_len),
                            eff_size, norm_weight, &w, &h);
                if (!finite_f(w) || w < 0.0f)
                    w = 0.0f;
                if (!finite_f(h) || h < 0.0f)
                    h = 0.0f;
            } else {
                estimate_utf8_text_size(text, capped_len, eff_size, &w, &h);
            }
        }
    }
    if (out_w != nullptr)
        *out_w = w;
    if (out_h != nullptr)
        *out_h = h;
}

void ExternalHudCaptureContext::measure_text(const char* text,
                                             float size_px, float font_scale, std::int32_t weight,
                                             float* out_w, float* out_h) const noexcept
{
    const std::size_t len = bounded_cstr_len(text, kMaxSingleTextBytes);
    measure_text_view(text, len, size_px, font_scale, weight, out_w, out_h);
}

void ExternalHudBuffer::set_mode(ExternalHudMode mode) noexcept
{
    mode_.store(static_cast<std::uint8_t>(mode), std::memory_order_release);
    if (mode != ExternalHudMode::external_active)
        clear_published();
}

void ExternalHudBuffer::set_viewport_size(float w, float h) noexcept
{
    if (!finite_f(w) || !finite_f(h) || w <= 0.0f || h <= 0.0f)
        return;
    viewport_w_.store(w, std::memory_order_relaxed);
    viewport_h_.store(h, std::memory_order_relaxed);
}

void ExternalHudBuffer::get_viewport_size(float* out_w, float* out_h) const noexcept
{
    if (out_w != nullptr)
        *out_w = viewport_w_.load(std::memory_order_relaxed);
    if (out_h != nullptr)
        *out_h = viewport_h_.load(std::memory_order_relaxed);
}

void ExternalHudBuffer::publish(ExternalHudCaptureContext& capture,
                                bool dx12_slots_restored) noexcept
{
    capture.finish_frame();
    if (!is_external_active(dx12_slots_restored)) {
        clear_published();
        return;
    }

    const bool non_empty = capture.has_drawable_commands();
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!is_external_active(dx12_slots_restored)) {
            published_.cmds.clear();
            published_.text.clear();
            published_non_empty_.store(false, std::memory_order_release);
            return;
        }
        staging_.viewport_w = capture.viewport_w();
        staging_.viewport_h = capture.viewport_h();
        staging_.generation = next_generation_++;
        if (non_empty) {
            staging_.cmds = capture.commands();
            staging_.text = capture.text_pool();
        } else {
            staging_.cmds.clear();
            staging_.text.clear();
        }
        std::swap(published_, staging_);
        published_non_empty_.store(!published_.cmds.empty(), std::memory_order_release);
    } catch (...) {
        clear_published();
    }
}

void ExternalHudBuffer::clear_published() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!published_.cmds.empty() || !published_.text.empty()) {
        published_.cmds.clear();
        published_.text.clear();
        published_.generation = next_generation_++;
    }
    published_non_empty_.store(false, std::memory_order_release);
}

int ExternalHudBuffer::read_snapshot(vise_external_hud_poll_v1_t* io_poll,
                                     bool dx12_slots_restored) const noexcept
{
    if (io_poll == nullptr || io_poll->size < sizeof(vise_external_hud_poll_v1_t))
        return 0;

    io_poll->out_cmd_count = 0u;
    io_poll->out_text_bytes = 0u;
    io_poll->out_viewport_width = 0.0f;
    io_poll->out_viewport_height = 0.0f;
    io_poll->out_generation = 0u;
    io_poll->out_truncated = 0;

    if (!is_external_active(dx12_slots_restored)) {
        io_poll->out_active = 0;
        return 1;
    }

    io_poll->out_active = 1;
    if (!published_non_empty_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        io_poll->out_viewport_width = published_.viewport_w;
        io_poll->out_viewport_height = published_.viewport_h;
        io_poll->out_generation = published_.generation;
        return 1;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_external_active(dx12_slots_restored)) {
        io_poll->out_active = 0;
        return 1;
    }

    const auto total_cmds = static_cast<std::uint32_t>(published_.cmds.size());
    const auto total_text = static_cast<std::uint32_t>(published_.text.size());
    io_poll->out_cmd_count = total_cmds;
    io_poll->out_text_bytes = total_text;
    io_poll->out_viewport_width = published_.viewport_w;
    io_poll->out_viewport_height = published_.viewport_h;
    io_poll->out_generation = published_.generation;

    const bool cmds_fit = (total_cmds == 0u) ||
                          (io_poll->out_cmds != nullptr && io_poll->cmd_capacity >= total_cmds);
    const bool text_fit = (total_text == 0u) ||
                          (io_poll->out_text != nullptr && io_poll->text_capacity >= total_text);
    if (!cmds_fit || !text_fit) {
        io_poll->out_truncated = 1;
        return 1;
    }

    if (total_cmds > 0u) {
        std::memcpy(io_poll->out_cmds, published_.cmds.data(),
                    static_cast<std::size_t>(total_cmds) * sizeof(vise_external_hud_cmd_v1_t));
    }
    if (total_text > 0u) {
        std::memcpy(io_poll->out_text, published_.text.data(),
                    static_cast<std::size_t>(total_text));
    }
    return 1;
}

ExternalHudBuffer& external_hud_buffer() noexcept
{
    static ExternalHudBuffer* instance = new ExternalHudBuffer();
    return *instance;
}

ExternalHudCaptureContext* current_external_hud_capture() noexcept
{
    return g_tls_external_hud_capture;
}

ScopedExternalHudCapture::ScopedExternalHudCapture(ExternalHudCaptureContext* ctx) noexcept
    : previous_(g_tls_external_hud_capture)
{
    g_tls_external_hud_capture = ctx;
}

ScopedExternalHudCapture::~ScopedExternalHudCapture() noexcept
{
    g_tls_external_hud_capture = previous_;
}

void record_external_outdated_watermark(ExternalHudCaptureContext& capture,
                                        const char* title,
                                        std::size_t title_len,
                                        const char* update_line,
                                        std::size_t update_line_len) noexcept
{
    if (title == nullptr || title_len == 0u || update_line == nullptr || update_line_len == 0u)
        return;
    const float vw = capture.viewport_w();
    const float vh = capture.viewport_h();
    if (!finite_f(vw) || !finite_f(vh) || vw <= 0.0f || vh <= 0.0f)
        return;

    constexpr float kMargin = 24.0f;
    constexpr float kGap = 2.0f;
    constexpr float kGray = 210.0f / 255.0f;
    constexpr float kAlpha = 110.0f / 255.0f;

    float title_w = 0.0f;
    float title_h = 0.0f;
    float line_w = 0.0f;
    float line_h = 0.0f;
    capture.measure_text_view(title, title_len, 0.0f, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &title_w, &title_h);
    capture.measure_text_view(update_line, update_line_len, 0.0f, 1.0f, VISE_TEXT_WEIGHT_REGULAR, &line_w, &line_h);
    if (title_h <= 0.0f)
        title_h = ExternalHudCaptureContext::kDefaultFontPx;
    if (line_h <= 0.0f)
        line_h = ExternalHudCaptureContext::kDefaultFontPx;

    const float right_x = vw - kMargin;
    const float line_y = vh - kMargin - line_h;
    const float title_y = line_y - kGap - title_h;

    capture.record_text_view(right_x, title_y, title, title_len, 0.0f, 1.0f,
                             VISE_TEXT_WEIGHT_REGULAR, kGray, kGray, kGray, kAlpha,
                             VISE_TEXT_ALIGN_RIGHT);
    capture.record_text_view(right_x, line_y, update_line, update_line_len, 0.0f, 1.0f,
                             VISE_TEXT_WEIGHT_REGULAR, kGray, kGray, kGray, kAlpha,
                             VISE_TEXT_ALIGN_RIGHT);
}

} // namespace vise::core
