#pragma once

#include <vise/frame_gen_compat.hpp>

#include <cstdint>
#include <cstdio>
#include <string>

namespace vise_menu {

// Whether the in-process menu counts as an overlay that frame_gen_compat = auto
// has to keep next to frame generation.
enum class Dx12HookPolicy : std::uint8_t {
    // Wine/Proton and ReShade: no. The hook stays off next to frame generation.
    automatic = 0,
    // VISE_MENU_OVERLAY=dx12: yes, the user asked for it. safe still wins.
    required,
};

[[nodiscard]] constexpr bool dx12_overlay_required(Dx12HookPolicy policy) noexcept {
    return policy == Dx12HookPolicy::required;
}

// The skip is a setting at work, not a failure, so the log must not call it one.
[[nodiscard]] inline std::string dx12_install_failure_text(std::uint32_t hr) {
    if (vise::core::is_frame_gen_safe_skip(hr)) {
        return "vise-menu: DX12 overlay not installed; frame_gen_compat keeps VISE off the shared "
               "dxgi.dll/d3d12.dll functions";
    }
    char text[96]{};
    std::snprintf(text, sizeof(text), "vise-menu: deferred DX12 overlay failed to start (hr=0x%08X)",
                  static_cast<unsigned>(hr));
    return text;
}

} // namespace vise_menu
