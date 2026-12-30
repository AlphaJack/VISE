#pragma once

#include "menu_ui.hpp"
#include "overlay_d3d11.hpp"
#include "overlay_dx12.hpp"

#include <atomic>
#include <functional>

namespace vise_menu {

// Picks the renderer for the runner it finds itself in:
//   * Wine / Proton on a D3D12-only runner: the DX12 overlay (a layered D3D11
//     window plus a flip-model swap chain is not possible under DXVK, so the
//     D3D11 overlay draws nothing there).
//   * ReShade present on Windows: the in-process DX12 overlay, so VISE Menu
//     never spins up a separate D3D11 device/swapchain/HWND for ReShade's
//     dxgi/d3d11 proxy to intercept or occlude.
//   * Native Windows next to a frame generation stack, frame_gen_compat = auto:
//     the DX12 overlay if vise_core keeps its own DX12 hook there and the menu's
//     hook services a present, else the D3D11 overlay. The D3D11 window covers
//     the game, which costs DLSS-G its frame pacing (#701).
//   * Native Windows otherwise: the trusted D3D11 overlay, as before.
//   * VISE_MENU_OVERLAY=dx12 or d3d11 overrides the automatic choice.
// Each is the other's fallback if it fails to start.
class MenuOverlay {
public:
    MenuOverlay() = default;
    ~MenuOverlay() { stop(); }

    bool start(MenuUi* ui,
               std::function<HudState()> hud_provider,
               std::function<void()> on_quick_waypoint = {},
               std::function<void()> on_worker_exit = {},
               const vise_host_api_v1* host = nullptr);
    void stop();

    [[nodiscard]] bool is_running() const noexcept {
        return using_dx12() ? dx12_.is_running() : d3d11_.is_running();
    }
    [[nodiscard]] bool dx12_install_pending() const noexcept { return dx12_.install_pending(); }
    // True when the user put the menu on the shared DX12 functions (VISE_MENU_OVERLAY=dx12).
    // vise_core then keeps its own hook next to frame generation: this backend does not
    // draw the external HUD, so plugin HUDs would have no place to go.
    [[nodiscard]] bool dx12_required() const noexcept { return using_dx12() && dx12_required_; }
    // Whether vise_core keeps its own DX12 hook next to frame generation.
    void note_core_dx12_hook(bool keeps) noexcept { dx12_.note_core_hook(keeps); }
    [[nodiscard]] const char* backend() const noexcept {
        if (!using_dx12()) {
            return "D3D11";
        }
        return follows_core_ && !dx12_.is_running() ? "DX12 or D3D11" : "DX12";
    }
    [[nodiscard]] const char* backend_reason() const noexcept {
        const char* const fallback = fallback_reason_.load(std::memory_order_acquire);
        return fallback != nullptr ? fallback : backend_reason_;
    }

private:
    [[nodiscard]] bool using_dx12() const noexcept {
        return using_dx12_ && fallback_reason_.load(std::memory_order_acquire) == nullptr;
    }

    OverlayDx12 dx12_;
    OverlayD3D11 d3d11_;
    // Set by the DX12 installer thread once the D3D11 overlay has taken over.
    std::atomic<const char*> fallback_reason_{nullptr};
    // Written by start() and stop() only, on the plugin's init and shutdown thread.
    const char* backend_reason_ = nullptr;
    bool using_dx12_ = false;
    bool dx12_required_ = false;
    bool follows_core_ = false;
    bool started_ = false;
};

} // namespace vise_menu
