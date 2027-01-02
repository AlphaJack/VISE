#pragma once

#include <vise/core_runtime.h>
#include <vise/frame_gen_compat.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vise::core {

// Routing state for VISE's 2D HUD fallback when the in-process DX12 Present
// hook is skipped or unavailable (e.g. frame_gen_compat = safe or auto under
// NVIDIA Streamline / DLSS-G / FSR3 Frame Generation).
enum class ExternalHudMode : std::uint8_t {
    disabled = 0,        // enable_overlay = false, session stopped, or fatal error
    standby = 1,         // waiting for DX12 installer boot settle / decision
    dx12_active = 2,     // in-process DX12 overlay owns HUD (external HUD suppressed)
    external_active = 3, // DX12 Present hook skipped/inactive -> external D3D11 overlay renders HUD
};

// Pure decision helper mapping a DX12 install result to the external HUD mode.
[[nodiscard]] constexpr ExternalHudMode external_hud_mode_for_dx12_install(
    bool overlay_enabled,
    bool dx12_succeeded,
    std::uint32_t dx12_hr,
    bool stack_overflow) noexcept
{
    if (!overlay_enabled || stack_overflow)
        return ExternalHudMode::disabled;
    if (dx12_succeeded)
        return ExternalHudMode::dx12_active;
    if (is_frame_gen_safe_skip(dx12_hr))
        return ExternalHudMode::external_active;
    return ExternalHudMode::external_active;
}

// Effective external HUD activity check, including late-loaded frame-gen slot
// restoration when auto mode initially hooked shared vtables and later restored them.
[[nodiscard]] constexpr bool external_hud_should_serve(ExternalHudMode mode,
                                                       bool dx12_slots_restored) noexcept
{
    if (mode == ExternalHudMode::external_active)
        return true;
    if (mode == ExternalHudMode::dx12_active && dx12_slots_restored)
        return true;
    return false;
}

// How many external polls with no present serviced by the DX12 hook mean the
// in-process hook is not the picture on screen (LMB 0.9.1 binds the Luau HUD
// bridge, then presents the menu on a different swap chain).
inline constexpr std::uint32_t kExternalHudIdlePolls = 30u;

// `presents_serviced` is Dx12ImGuiStats::presents_serviced: presents the overlay
// drew into, or could have drawn into and had nothing to draw for. Frames drawn
// would not do, because a healthy hook with an idle HUD draws none. `idle_polls`
// is how many polls have seen the same count.
// A DX12 hook that never services a present gives the menu overlay the HUD.
// Once that hook does service one, it owns the HUD again. The count also reads
// 0 after the hook's output window was destroyed, so that hook hands over too.
// A hook that stops servicing presents on a live window keeps the HUD.
// Frame-gen external mode (no DX12 hook) stays external.
[[nodiscard]] constexpr ExternalHudMode external_hud_mode_after_present_sample(
    ExternalHudMode mode,
    std::uint64_t presents_serviced,
    std::uint32_t idle_polls,
    bool promoted_because_idle) noexcept
{
    if (mode == ExternalHudMode::dx12_active && presents_serviced == 0u &&
        idle_polls >= kExternalHudIdlePolls)
        return ExternalHudMode::external_active;
    if (mode == ExternalHudMode::external_active && promoted_because_idle && presents_serviced > 0u)
        return ExternalHudMode::dx12_active;
    return mode;
}

// What the external polls remember about the in-process hook. Takes one sample
// of its serviced-present count per poll and returns the mode to be in.
struct ExternalHudPresentWatch {
    std::uint64_t seen = 0u;
    std::uint32_t idle_polls = 0u;
    bool promoted_because_idle = false;

    [[nodiscard]] constexpr ExternalHudMode sample(ExternalHudMode mode,
                                                   std::uint64_t presents_serviced) noexcept
    {
        if (presents_serviced != seen) {
            seen = presents_serviced;
            idle_polls = 0u;
        } else if (idle_polls < kExternalHudIdlePolls) {
            ++idle_polls;
        }
        const ExternalHudMode next = external_hud_mode_after_present_sample(
            mode, presents_serviced, idle_polls, promoted_because_idle);
        if (next != mode)
            promoted_because_idle = next == ExternalHudMode::external_active;
        return next;
    }
};

class ExternalHudBuffer;

// Mouse pointer snapshot in game client pixels for interactive widgets rendered
// through the external HUD capture path (vise.ui.window / button / checkbox /
// slider when the in-process DX12 overlay is inactive).
struct ExternalHudPointerState {
    float x = 0.0f;
    float y = 0.0f;
    bool left_down = false;
    bool left_pressed = false;
    bool left_released = false;
    bool valid = false;
};

// Keyboard edge event synthesized by ExternalHudKeyPoller when the in-process
// DX12 overlay WndProc hook is not installed (#724).
struct ExternalHudKeyEvent {
    std::uint32_t vk = 0u;
    bool down = false;
    std::uint32_t modifiers = 0u;
};

// Pure state-machine edge tracker for delivering host->register_key callbacks
// while running in external HUD mode (without hooking WndProc or DX12).
class ExternalHudKeyPoller {
public:
    void reset() noexcept
    {
        was_foreground_ = false;
        was_down_.fill(0u);
    }

    template <typename Fn>
    void poll(bool foreground, const std::array<std::uint8_t, 256>& key_down, Fn&& on_event) noexcept
    {
        if (!foreground) {
            was_foreground_ = false;
            was_down_.fill(0u);
            return;
        }
        if (!was_foreground_) {
            // Seed current key state on focus gain so keys already held do not
            // emit spurious press edges.
            was_foreground_ = true;
            was_down_ = key_down;
            return;
        }

        std::uint32_t mods = VISE_KEY_MOD_NONE;
        if (key_down[0x10u] != 0u || key_down[0xA0u] != 0u || key_down[0xA1u] != 0u)
            mods |= VISE_KEY_MOD_SHIFT;
        if (key_down[0x11u] != 0u || key_down[0xA2u] != 0u || key_down[0xA3u] != 0u)
            mods |= VISE_KEY_MOD_CTRL;
        if (key_down[0x12u] != 0u || key_down[0xA4u] != 0u || key_down[0xA5u] != 0u)
            mods |= VISE_KEY_MOD_ALT;

        for (std::uint32_t vk = 0x08u; vk <= 0xFEu; ++vk) {
            const std::uint8_t now = key_down[vk] != 0u ? 1u : 0u;
            if (now == was_down_[vk])
                continue;
            was_down_[vk] = now;
            on_event(ExternalHudKeyEvent{vk, now != 0u, mods});
        }
    }

private:
    bool was_foreground_ = false;
    std::array<std::uint8_t, 256> was_down_{};
};

// Virtual font-size handles used when vise.ui.load_font() is called without an
// active DX12 overlay so scripts get valid non-zero handles and preserve their
// requested pixel size in external HUD mode (#724).
inline constexpr std::uint32_t kExternalFontIdBit = 0x40000000u;
std::uint32_t external_hud_load_font(const char* path, float size_px) noexcept;
float external_hud_font_size(std::uint32_t font_id) noexcept;

// Active per-frame recording context bound on the capture thread while HUD
// callbacks (vise.ui.on_hud / host->register_hud) execute.
class ExternalHudCaptureContext {
public:
    static constexpr std::uint32_t kMaxCommands = 8192u;
    static constexpr std::uint32_t kMaxTextBytes = 256u * 1024u;
    static constexpr std::uint32_t kMaxSingleTextBytes = 4096u;
    static constexpr int kMaxClipDepth = 32;
    static constexpr float kDefaultFontPx = 16.0f;

    void reset(float viewport_w, float viewport_h,
               vise_external_hud_measure_text_fn measure_fn = nullptr,
               void* measure_ctx = nullptr,
               ExternalHudPointerState pointer = {}) noexcept;

    [[nodiscard]] float viewport_w() const noexcept { return viewport_w_; }
    [[nodiscard]] float viewport_h() const noexcept { return viewport_h_; }

    bool record_image(uint32_t image_id, float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1,
                      float r, float g, float b, float a) noexcept;
    void record_rect(float x, float y, float w, float h,
                     float r, float g, float b, float a,
                     float rounding) noexcept;
    void record_rect_outline(float x, float y, float w, float h,
                             float r, float g, float b, float a,
                             float rounding, float thickness) noexcept;
    void record_rect_gradient(float x, float y, float w, float h,
                              float r0, float g0, float b0, float a0,
                              float r1, float g1, float b1, float a1,
                              std::int32_t direction) noexcept;
    void record_line(float x1, float y1, float x2, float y2,
                     float r, float g, float b, float a,
                     float thickness) noexcept;
    void record_text_view(float x, float y, const char* text, std::size_t len,
                          float size_px, float font_scale, std::int32_t weight,
                          float r, float g, float b, float a,
                          std::int32_t align) noexcept;
    void record_text(float x, float y, const char* text,
                     float size_px, float font_scale, std::int32_t weight,
                     float r, float g, float b, float a,
                     std::int32_t align) noexcept;
    void record_push_clip_rect(float x, float y, float w, float h) noexcept;
    void record_pop_clip_rect() noexcept;

    // Immediate-mode window & widget capture for mods calling vise.ui.window()
    // inside vise.ui.on_hud() while running in external HUD fallback (#724).
    int begin_window(const char* title, float x, float y, float w, float h,
                     std::uint32_t flags) noexcept;
    void end_window() noexcept;
    void widget_text(const char* text) noexcept;
    int widget_button(const char* label) noexcept;
    int widget_checkbox(const char* label, int* in_out_checked) noexcept;
    int widget_slider_float(const char* label, float* in_out_val,
                            float min_v, float max_v) noexcept;
    int widget_slider_int(const char* label, int* in_out_val,
                          int min_v, int max_v) noexcept;
    void widget_separator() noexcept;
    void widget_same_line() noexcept;
    void push_style_color(std::uint32_t target, float r, float g, float b, float a) noexcept;
    void pop_style_color(int count) noexcept;
    bool push_font(std::uint32_t font_id) noexcept;
    void pop_font() noexcept;
    [[nodiscard]] float current_font_size_px(std::uint32_t explicit_font_id = 0u) const noexcept;

    void measure_text_view(const char* text, std::size_t len,
                           float size_px, float font_scale, std::int32_t weight,
                           float* out_w, float* out_h) const noexcept;
    void measure_text(const char* text,
                      float size_px, float font_scale, std::int32_t weight,
                      float* out_w, float* out_h) const noexcept;

    [[nodiscard]] std::size_t save_clip_depth() const noexcept { return clip_push_stack_.size(); }
    void restore_clip_depth(std::size_t saved_depth) noexcept;
    void finish_frame() noexcept;

    [[nodiscard]] bool has_drawable_commands() const noexcept { return drawable_count_ > 0u; }
    [[nodiscard]] const std::vector<vise_external_hud_cmd_v1_t>& commands() const noexcept { return cmds_; }
    [[nodiscard]] const std::string& text_pool() const noexcept { return text_; }

private:
    struct Rgba {
        float r = 1.0f;
        float g = 1.0f;
        float b = 1.0f;
        float a = 1.0f;
    };
    struct StyleColorEntry {
        std::uint32_t target = 0u;
        Rgba color{};
    };
    struct WindowState {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        bool auto_height = false;
        float content_left = 0.0f;
        float content_right = 0.0f;
        float cursor_x = 0.0f;
        float cursor_y = 0.0f;
        float prev_item_right = 0.0f;
        float prev_item_y = 0.0f;
        float row_height = 0.0f;
        float max_y = 0.0f;
        bool same_line_next = false;
        std::size_t bg_cmd_index = static_cast<std::size_t>(-1);
        std::size_t border_cmd_index = static_cast<std::size_t>(-1);
        std::size_t clip_cmd_index = static_cast<std::size_t>(-1);
        std::uint64_t id_hash = 0u;
        std::uint32_t widget_ordinal = 0u;
    };

    void push_cmd(const vise_external_hud_cmd_v1_t& cmd, bool drawable) noexcept;
    [[nodiscard]] Rgba resolve_style_color(std::uint32_t target, Rgba fallback) const noexcept;
    [[nodiscard]] bool pointer_in_rect(float x, float y, float w, float h) const noexcept;
    void place_widget(float w, float h, float& out_x, float& out_y) noexcept;
    void advance_widget(float x, float y, float w, float h) noexcept;

    float viewport_w_ = 0.0f;
    float viewport_h_ = 0.0f;
    vise_external_hud_measure_text_fn measure_fn_ = nullptr;
    void* measure_ctx_ = nullptr;
    ExternalHudPointerState pointer_{};

    std::vector<vise_external_hud_cmd_v1_t> cmds_{};
    std::string text_{};
    std::vector<std::uint8_t> clip_push_stack_{};
    int clip_push_depth_ = 0;
    std::uint32_t drawable_count_ = 0u;

    std::vector<WindowState> window_stack_{};
    std::vector<StyleColorEntry> style_colors_{};
    std::vector<float> font_size_stack_{};
    std::uint64_t active_slider_id_ = 0u;
};

// Thread-safe double-buffered HUD snapshot store shared between HUD producers
// (capture passes) and the external D3D11 overlay consumer.
class ExternalHudBuffer {
public:
    struct Frame {
        float viewport_w = 0.0f;
        float viewport_h = 0.0f;
        std::uint64_t generation = 0u;
        std::vector<vise_external_hud_cmd_v1_t> cmds;
        std::string text;
    };

    void set_mode(ExternalHudMode mode) noexcept;
    [[nodiscard]] ExternalHudMode mode() const noexcept
    {
        return static_cast<ExternalHudMode>(mode_.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool is_external_active(bool dx12_slots_restored = false) const noexcept
    {
        return external_hud_should_serve(mode(), dx12_slots_restored);
    }

    void set_viewport_size(float w, float h) noexcept;
    void get_viewport_size(float* out_w, float* out_h) const noexcept;

    [[nodiscard]] bool has_published_commands() const noexcept
    {
        return published_non_empty_.load(std::memory_order_acquire);
    }

    // Publishes a completed capture into the front buffer. If the buffer is not
    // in an active external mode (or capture has zero drawable commands), the
    // front buffer becomes empty so stale frames can never linger.
    void publish(ExternalHudCaptureContext& capture, bool dx12_slots_restored = false) noexcept;

    // Clears the published front buffer and bumps generation if it was non-empty.
    void clear_published() noexcept;

    // Copies the latest published frame into a C-ABI poll struct.
    // Always returns 1 for a valid struct, 0 on null/invalid size.
    int read_snapshot(vise_external_hud_poll_v1_t* io_poll,
                      bool dx12_slots_restored = false) const noexcept;

private:
    std::atomic<std::uint8_t> mode_{static_cast<std::uint8_t>(ExternalHudMode::disabled)};
    std::atomic<bool> published_non_empty_{false};
    std::atomic<float> viewport_w_{0.0f};
    std::atomic<float> viewport_h_{0.0f};

    mutable std::mutex mutex_{};
    Frame published_{};
    Frame staging_{};
    std::uint64_t next_generation_ = 1u;
};

// Process-wide external HUD buffer owned by vise_core.
ExternalHudBuffer& external_hud_buffer() noexcept;

// Thread-local active capture context (non-null strictly during an external HUD
// capture pass on the calling thread; always null on DX12 Present frames).
ExternalHudCaptureContext* current_external_hud_capture() noexcept;

// RAII binder for thread-local external HUD capture.
class ScopedExternalHudCapture {
public:
    explicit ScopedExternalHudCapture(ExternalHudCaptureContext* ctx) noexcept;
    ~ScopedExternalHudCapture() noexcept;

    ScopedExternalHudCapture(const ScopedExternalHudCapture&) = delete;
    ScopedExternalHudCapture& operator=(const ScopedExternalHudCapture&) = delete;

private:
    ExternalHudCaptureContext* previous_ = nullptr;
};

// Utility to emit the bottom-right "Outdated VISE" watermark into an external
// HUD capture when the DX12 overlay is inactive.
void record_external_outdated_watermark(ExternalHudCaptureContext& capture,
                                        const char* title,
                                        std::size_t title_len,
                                        const char* update_line,
                                        std::size_t update_line_len) noexcept;

} // namespace vise::core
