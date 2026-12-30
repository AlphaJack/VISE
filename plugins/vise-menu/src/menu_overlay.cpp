#include "menu_overlay.hpp"

#include <vise.hpp>
#include <vise/dx12_hook_discovery.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

namespace vise_menu {
namespace {

bool running_under_wine() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

bool module_exports_reshade(HMODULE mod) noexcept {
    if (!mod) {
        return false;
    }
    return GetProcAddress(mod, "ReShadeRegisterAddon") != nullptr ||
           GetProcAddress(mod, "ReShadeRegisterEvent") != nullptr ||
           GetProcAddress(mod, "ReShadeLogMessage") != nullptr;
}

bool detect_reshade() noexcept {
    constexpr const wchar_t* kDirectModules[] = {
        L"ReShade64.dll",
        L"ReShade.dll",
        L"ReShade64_Addon.dll",
    };
    for (const wchar_t* name : kDirectModules) {
        if (GetModuleHandleW(name) != nullptr) {
            return true;
        }
    }

    constexpr const wchar_t* kProxyModules[] = {
        L"dxgi.dll",
        L"d3d12.dll",
        L"d3d11.dll",
    };
    for (const wchar_t* name : kProxyModules) {
        if (module_exports_reshade(GetModuleHandleW(name))) {
            return true;
        }
    }

    // Also catch ReShade installed beside the runner executable when its proxy
    // DLL (e.g. d3d12.dll) has not been loaded yet at plugin-init time.
    wchar_t exe_buf[MAX_PATH]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(MAX_PATH));
    if (exe_len > 0u && exe_len < MAX_PATH) {
        std::error_code ec;
        const std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
        const bool has_reshade_marker =
            std::filesystem::is_regular_file(exe_dir / L"ReShade.ini", ec) ||
            std::filesystem::is_regular_file(exe_dir / L"ReShade.log", ec) ||
            std::filesystem::is_regular_file(exe_dir / L"ReShadePreset.ini", ec);
        if (has_reshade_marker) {
            for (const wchar_t* proxy : kProxyModules) {
                if (std::filesystem::is_regular_file(exe_dir / proxy, ec)) {
                    return true;
                }
            }
        }
    }
    return false;
}

enum class OverlayPreference { Auto, ForceDx12, ForceD3D11 };

OverlayPreference read_overlay_preference() noexcept {
    char buf[32]{};
    const DWORD len = GetEnvironmentVariableA("VISE_MENU_OVERLAY", buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 0u || len >= sizeof(buf)) {
        return OverlayPreference::Auto;
    }
    if (_stricmp(buf, "dx12") == 0 || _stricmp(buf, "d3d12") == 0) {
        return OverlayPreference::ForceDx12;
    }
    if (_stricmp(buf, "d3d11") == 0 || _stricmp(buf, "dx11") == 0) {
        return OverlayPreference::ForceD3D11;
    }
    return OverlayPreference::Auto;
}

bool frame_gen_host_follows_core() noexcept {
    // vise.ini wins over the mode given here, as it does for the overlay itself.
    const auto mode = vise::core::resolve_frame_gen_mode(vise::core::FrameGenCompatMode::automatic);
    return menu_follows_core_hook(vise::core::query_frame_gen_signals(mode));
}

const char* window_reason(Dx12StartOutcome outcome) noexcept {
    switch (outcome) {
    case Dx12StartOutcome::core_keeps_no_hook:
        return "vise_core keeps no DX12 hook next to frame generation";
    case Dx12StartOutcome::core_did_not_answer:
        return "vise_core did not say whether it keeps its DX12 hook";
    default:
        return "DX12 fallback";
    }
}

} // namespace

bool MenuOverlay::start(MenuUi* ui,
                        std::function<HudState()> hud_provider,
                        std::function<void()> on_quick_waypoint,
                        std::function<void()> on_worker_exit,
                        const vise_host_api_v1* host) {
    if (started_) {
        return false;
    }

    const OverlayPreference pref = read_overlay_preference();
    const bool wine = running_under_wine();
    const bool reshade = !wine && detect_reshade();

    bool prefer_dx12 = false;
    Dx12HookPolicy dx12_policy = Dx12HookPolicy::automatic;
    const char* primary_reason = nullptr;
    if (pref == OverlayPreference::ForceDx12) {
        prefer_dx12 = true;
        dx12_policy = Dx12HookPolicy::required;
        primary_reason = "VISE_MENU_OVERLAY=dx12";
    } else if (pref == OverlayPreference::ForceD3D11) {
        prefer_dx12 = false;
        primary_reason = "VISE_MENU_OVERLAY=d3d11";
    } else if (wine) {
        prefer_dx12 = true;
        primary_reason = "Wine/Proton";
    } else if (reshade) {
        prefer_dx12 = true;
        primary_reason = "ReShade detected";
    } else if (frame_gen_host_follows_core()) {
        prefer_dx12 = true;
        dx12_policy = Dx12HookPolicy::follow_core;
        primary_reason = "frame generation host; vise_core's DX12 hook decides";
    }

    const auto start_dx12 = [&](const char* reason,
                                std::function<void(Dx12StartOutcome, std::uint32_t)> on_outcome) {
        if (!dx12_.start(ui, dx12_policy, hud_provider, on_quick_waypoint, on_worker_exit,
                         std::move(on_outcome))) {
            return false;
        }
        using_dx12_ = true;
        // Not follow_core: that menu takes its answer from vise_core, not the other way round.
        dx12_required_ = dx12_policy == Dx12HookPolicy::required;
        follows_core_ = dx12_policy == Dx12HookPolicy::follow_core;
        backend_reason_ = reason;
        return true;
    };
    auto start_d3d11 = [&](const char* reason) {
        if (!d3d11_.start(ui, hud_provider, on_quick_waypoint, on_worker_exit, host)) {
            return false;
        }
        using_dx12_ = false;
        follows_core_ = false;
        backend_reason_ = reason;
        return true;
    };

    // Both run on the DX12 installer thread.
    const auto report_dx12_failure = [host](Dx12StartOutcome outcome, std::uint32_t hr) {
        if (outcome == Dx12StartOutcome::install_failed) {
            vise::Host(host).log(VISE_LOG_WARN, dx12_install_failure_text(hr));
        } else if (outcome == Dx12StartOutcome::no_present_serviced) {
            vise::Host(host).log(VISE_LOG_WARN,
                                 "vise-menu: DX12 overlay removed; its hook serviced no present in time");
        }
    };
    const auto settle_backend = [this, ui, hud_provider, on_quick_waypoint, on_worker_exit, host,
                                 follows_core = dx12_policy == Dx12HookPolicy::follow_core,
                                 report_dx12_failure](Dx12StartOutcome outcome, std::uint32_t hr) {
        const vise::Host api(host);
        if (outcome == Dx12StartOutcome::in_process) {
            if (follows_core) {
                api.log(VISE_LOG_INFO,
                        "vise-menu: drawing in process (DX12); vise_core keeps its DX12 hook next to "
                        "frame generation");
            }
            return;
        }
        report_dx12_failure(outcome, hr);
        if (!d3d11_.start(ui, hud_provider, on_quick_waypoint, on_worker_exit, host)) {
            api.log(VISE_LOG_WARN, "vise-menu: D3D11 overlay fallback failed to start");
            // The removed hook may have drawn, and nothing takes over from it.
            if (outcome == Dx12StartOutcome::no_present_serviced && on_worker_exit) {
                on_worker_exit();
            }
            return;
        }
        const char* const reason = window_reason(outcome);
        fallback_reason_.store(reason, std::memory_order_release);
        if (outcome == Dx12StartOutcome::core_keeps_no_hook || outcome == Dx12StartOutcome::core_did_not_answer) {
            api.log(VISE_LOG_INFO, std::string("vise-menu: drawing in the D3D11 window; ") + reason);
        } else {
            api.log(VISE_LOG_INFO, "vise-menu: started D3D11 overlay fallback");
        }
    };
    const bool ok = prefer_dx12
                        ? (start_dx12(primary_reason, settle_backend) || start_d3d11("DX12 fallback"))
                        : (start_d3d11(primary_reason) || start_dx12("D3D11 fallback", report_dx12_failure));
    started_ = ok;
    return ok;
}

void MenuOverlay::stop() {
    if (!started_) {
        return;
    }
    dx12_.stop();
    d3d11_.stop();
    fallback_reason_.store(nullptr, std::memory_order_release);
    dx12_required_ = false;
    backend_reason_ = nullptr;
    started_ = false;
}

} // namespace vise_menu
