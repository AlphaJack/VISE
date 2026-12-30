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
    // Native Windows next to frame generation: only if vise_core keeps its own
    // hook there. Then the D3D11 window protects nothing, and it costs the game
    // its frame pacing. Otherwise the menu goes to that window.
    follow_core,
};

[[nodiscard]] constexpr bool dx12_overlay_required(Dx12HookPolicy policy) noexcept {
    return policy != Dx12HookPolicy::automatic;
}

// vise_core can keep its hook next to frame generation only in auto mode, so
// every other native host starts the D3D11 window without waiting for it.
[[nodiscard]] constexpr bool menu_follows_core_hook(vise::core::FrameGenSignals signals) noexcept {
    return signals.mode == vise::core::FrameGenCompatMode::automatic &&
           vise::core::frame_gen_stack_detected(signals);
}

// What vise_core said through vise_menu_core_keeps_dx12_hook. It decides after
// all plugins are loaded, so the answer comes after the overlay started.
enum class CoreHookAnswer : std::uint8_t { unknown = 0, no, yes };

enum class FollowCoreStep : std::uint8_t { wait = 0, install, use_window };

// An older vise_core never answers, and its own overlay waits for this one.
inline constexpr std::uint64_t core_hook_answer_limit_ms = 3000u;

[[nodiscard]] constexpr FollowCoreStep decide_core_hook(CoreHookAnswer answer, bool boot_settled,
                                                        bool graphics_ready,
                                                        std::uint64_t ms_since_settled) noexcept {
    // The window has its own boot gate: start it as early as on any other host.
    if (answer == CoreHookAnswer::no) {
        return FollowCoreStep::use_window;
    }
    if (!boot_settled) {
        return FollowCoreStep::wait;
    }
    if (answer == CoreHookAnswer::yes && graphics_ready) {
        return FollowCoreStep::install;
    }
    return ms_since_settled < core_hook_answer_limit_ms ? FollowCoreStep::wait : FollowCoreStep::use_window;
}

enum class InProcessProof : std::uint8_t { pending = 0, proven, failed };

// Some hosts never present through the hooked functions (#574). The menu would
// be invisible there, so the hook has to service a present or go.
inline constexpr std::uint64_t in_process_proof_limit_ms = 5000u;

[[nodiscard]] constexpr InProcessProof decide_in_process_proof(std::uint64_t presents_serviced,
                                                               std::uint64_t ms_since_install) noexcept {
    if (presents_serviced > 0u) {
        return InProcessProof::proven;
    }
    return ms_since_install < in_process_proof_limit_ms ? InProcessProof::pending : InProcessProof::failed;
}

// How the installer thread ended. Only `in_process` leaves a hook behind.
enum class Dx12StartOutcome : std::uint8_t {
    install_failed = 0,
    in_process,
    core_keeps_no_hook,
    core_did_not_answer,
    no_present_serviced,
};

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
