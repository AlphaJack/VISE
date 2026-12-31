// Which overlay backend VISE Menu ends up on when frame generation is in play.
// The build names this program vodka-*.exe: the frame generation check counts
// the VODKA runner as a frame generation host, so nothing has to be installed.

#include "../src/menu_overlay.hpp"
#include "../src/menu_ui.hpp"

#include <vise.hpp>
#include <vise/dx12_hook_discovery.hpp>
#include <vise/frame_gen_compat.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "FAIL (line %d): %s\n", __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

// Collects what the menu logs. Workers log too, so it is locked.
struct LogHost {
    struct Line {
        vise_log_level_t level;
        std::string text;
    };

    LogHost() {
        api.size = static_cast<std::uint32_t>(sizeof(api));
        api.abi_major = VISE_ABI_MAJOR;
        api.abi_minor = VISE_ABI_MINOR;
        api.ctx = this;
        api.log = [](void* ctx, vise_log_level_t level, vise_str_view_t message) {
            auto* self = static_cast<LogHost*>(ctx);
            std::lock_guard<std::mutex> lock(self->mutex);
            self->lines.push_back({level, std::string(message.data, message.len)});
        };
    }

    std::size_t count(vise_log_level_t level) {
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t found = 0u;
        for (const Line& line : lines)
            found += line.level == level ? 1u : 0u;
        return found;
    }

    vise_host_api_v1 api{};
    std::mutex mutex;
    std::vector<Line> lines;
};

// A visible window whose WARP swap chain this thread presents, like a game.
struct Game {
    static constexpr UINT kWidth = 320u;
    static constexpr UINT kHeight = 180u;

    HWND hwnd = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap_chain;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_value = 0u;

    ~Game() {
        if (queue && fence)
            wait_for_gpu();
        swap_chain.Reset();
        if (hwnd != nullptr)
            DestroyWindow(hwnd);
    }

    bool create() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ViseMenuBackendTestWindow";
        if (RegisterClassExW(&wc) == 0u)
            return false;
        // The D3D11 overlay looks for a plain top-level window.
        hwnd = CreateWindowExW(0u, wc.lpszClassName, L"VISE menu backend test", WS_POPUP, 0, 0,
                               static_cast<int>(kWidth), static_cast<int>(kHeight), nullptr, nullptr,
                               wc.hInstance, nullptr);
        if (hwnd == nullptr)
            return false;
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);

        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> warp;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return false;
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))))
            return false;

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2u;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> chain;
        return SUCCEEDED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &desc, nullptr, nullptr, &chain)) &&
               SUCCEEDED(chain.As(&swap_chain)) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(list->Close()) &&
               SUCCEEDED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }

    void wait_for_gpu() {
        const UINT64 target = ++fence_value;
        if (SUCCEEDED(queue->Signal(fence.Get(), target)) && fence->GetCompletedValue() < target)
            (void)fence->SetEventOnCompletion(target, nullptr); // a null event blocks until the fence is there
    }

    void pump_messages() {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    void frame() {
        pump_messages();
        wait_for_gpu();
        if (SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)) &&
            SUCCEEDED(list->Close())) {
            ID3D12CommandList* lists[] = {list.Get()};
            queue->ExecuteCommandLists(1u, lists);
        }
        (void)swap_chain->Present(0u, 0u);
    }

    // What the game's next Present call runs: the hook, or dxgi.dll itself.
    void* present_entry() const {
        return (*reinterpret_cast<void***>(swap_chain.Get()))[vise::core::Dx12VtableDiscovery::swapchain_present_slot];
    }
};

template <typename Step, typename Ready>
bool wait_for(std::chrono::milliseconds limit, Step&& step, Ready&& ready) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        step();
        if (ready())
            return true;
        Sleep(10);
    }
    return false;
}

struct Menu {
    vise_menu::MenuUi ui;
    LogHost log;
    std::atomic<int> exits{0};
    std::atomic<int> drawn_in_process{0};
    std::atomic<int> polled_by_window{0};
    // Declared last: its worker threads use everything above.
    vise_menu::MenuOverlay overlay;

    bool start() {
        const DWORD present_thread = GetCurrentThreadId();
        return overlay.start(
            &ui,
            [this, present_thread] {
                (GetCurrentThreadId() == present_thread ? drawn_in_process : polled_by_window).fetch_add(1);
                return vise_menu::HudState{};
            },
            {}, [this] { exits.fetch_add(1); }, &log.api);
    }

    std::string_view backend() const { return overlay.backend(); }
};

void test_hook_policies() {
    using vise::core::FrameGenCompatMode;
    using vise::core::FrameGenInstallDecision;
    using vise_menu::Dx12HookPolicy;
    const auto decide = [](FrameGenCompatMode mode, Dx12HookPolicy policy) {
        vise::core::FrameGenSignals signals{};
        signals.mode = mode;
        signals.module_loaded = true;
        signals.in_process_overlay_required = vise_menu::dx12_overlay_required(policy);
        return vise::core::decide_frame_gen_install(signals);
    };
    constexpr auto hook = FrameGenInstallDecision::hook_shared_vtable;
    constexpr auto skip = FrameGenInstallDecision::skip_shared_vtable;
    CHECK(decide(FrameGenCompatMode::automatic, Dx12HookPolicy::automatic) == skip);
    CHECK(decide(FrameGenCompatMode::automatic, Dx12HookPolicy::required) == hook);
    CHECK(decide(FrameGenCompatMode::automatic, Dx12HookPolicy::follow_core) == hook);
    CHECK(decide(FrameGenCompatMode::safe, Dx12HookPolicy::required) == skip);
    CHECK(decide(FrameGenCompatMode::safe, Dx12HookPolicy::follow_core) == skip);
    CHECK(decide(FrameGenCompatMode::off, Dx12HookPolicy::automatic) == hook);

    // A skip is a setting at work: its text says so and does not call it a failure.
    const std::string skipped = vise_menu::dx12_install_failure_text(vise::core::frame_gen_safe_skip_hr);
    CHECK(skipped.find("frame_gen_compat") != std::string::npos);
    CHECK(skipped.find("failed") == std::string::npos);
    CHECK(vise_menu::dx12_install_failure_text(0x887A0004u) ==
          "vise-menu: deferred DX12 overlay failed to start (hr=0x887A0004)");
}

// Only auto next to frame generation leaves the choice to vise_core. Every other
// native host starts the D3D11 window at once.
void test_which_hosts_follow_core() {
    using vise::core::FrameGenCompatMode;
    vise::core::FrameGenSignals signals{};
    CHECK(!vise_menu::menu_follows_core_hook(signals));
    signals.module_beside_host = true;
    CHECK(vise_menu::menu_follows_core_hook(signals));
    signals.mode = FrameGenCompatMode::safe;
    CHECK(!vise_menu::menu_follows_core_hook(signals));
    signals.mode = FrameGenCompatMode::off;
    CHECK(!vise_menu::menu_follows_core_hook(signals));
}

void test_core_hook_decision() {
    using vise_menu::CoreHookAnswer;
    using vise_menu::core_hook_answer_limit_ms;
    using vise_menu::decide_core_hook;
    using vise_menu::FollowCoreStep;

    // "No" needs no device and no game window, so it does not wait for either.
    CHECK(decide_core_hook(CoreHookAnswer::no, false, false, 0u) == FollowCoreStep::use_window);
    CHECK(decide_core_hook(CoreHookAnswer::no, true, true, 0u) == FollowCoreStep::use_window);

    // "Yes" installs, but never before the boot settled and the game window is up.
    CHECK(decide_core_hook(CoreHookAnswer::yes, false, false, 0u) == FollowCoreStep::wait);
    CHECK(decide_core_hook(CoreHookAnswer::yes, true, true, 0u) == FollowCoreStep::install);
    CHECK(decide_core_hook(CoreHookAnswer::yes, true, true, core_hook_answer_limit_ms) == FollowCoreStep::install);
    CHECK(decide_core_hook(CoreHookAnswer::yes, true, false, core_hook_answer_limit_ms - 1u) == FollowCoreStep::wait);
    CHECK(decide_core_hook(CoreHookAnswer::yes, true, false, core_hook_answer_limit_ms) == FollowCoreStep::use_window);

    // An older vise_core never answers. The limit starts when the boot has settled.
    CHECK(decide_core_hook(CoreHookAnswer::unknown, false, false, 0u) == FollowCoreStep::wait);
    CHECK(decide_core_hook(CoreHookAnswer::unknown, true, true, 0u) == FollowCoreStep::wait);
    CHECK(decide_core_hook(CoreHookAnswer::unknown, true, true, core_hook_answer_limit_ms - 1u) ==
          FollowCoreStep::wait);
    CHECK(decide_core_hook(CoreHookAnswer::unknown, true, true, core_hook_answer_limit_ms) ==
          FollowCoreStep::use_window);
    static_assert(core_hook_answer_limit_ms == 3000u);
}

void test_in_process_proof() {
    using vise_menu::decide_in_process_proof;
    using vise_menu::in_process_proof_limit_ms;
    using vise_menu::InProcessProof;
    CHECK(decide_in_process_proof(0u, 0u) == InProcessProof::pending);
    CHECK(decide_in_process_proof(0u, in_process_proof_limit_ms - 1u) == InProcessProof::pending);
    CHECK(decide_in_process_proof(0u, in_process_proof_limit_ms) == InProcessProof::failed);
    CHECK(decide_in_process_proof(1u, 0u) == InProcessProof::proven);
    CHECK(decide_in_process_proof(1u, in_process_proof_limit_ms) == InProcessProof::proven);
    static_assert(in_process_proof_limit_ms == 5000u);
}

void test_automatic_policy_stays_off_next_to_frame_generation(Game& game) {
    void* const unhooked = game.present_entry();
    vise_menu::MenuUi ui;
    std::atomic<int> exits{0};
    std::atomic<std::uint32_t> failure{0u};
    vise_menu::OverlayDx12 overlay;
    CHECK(overlay.start(&ui, vise_menu::Dx12HookPolicy::automatic, [] { return vise_menu::HudState{}; }, {},
                        [&exits] { exits.fetch_add(1); },
                        [&failure](vise_menu::Dx12StartOutcome outcome, std::uint32_t hr) {
                            if (outcome == vise_menu::Dx12StartOutcome::install_failed)
                                failure.store(hr);
                        }));
    CHECK(wait_for(20s, [&] { game.frame(); }, [&] { return failure.load() != 0u; }));
    CHECK(vise::core::is_frame_gen_safe_skip(failure.load()));
    CHECK(!overlay.is_running());
    CHECK(!overlay.install_pending());
    CHECK(game.present_entry() == unhooked);
    overlay.stop();
    CHECK(exits.load() == 0);
}

void test_override_draws_in_process_next_to_frame_generation(Game& game) {
    void* const unhooked = game.present_entry();
    SetEnvironmentVariableA("VISE_MENU_OVERLAY", "dx12");
    Menu menu;
    CHECK(!menu.overlay.dx12_required());
    CHECK(menu.start());
    // vise_core reads this before the hook is in, and keeps its own hook for the plugin HUD.
    CHECK(menu.overlay.dx12_required());
    // The hook can draw before the installer thread is back from the install, so wait for both.
    CHECK(wait_for(20s, [&] { game.frame(); }, [&] {
        return (menu.drawn_in_process.load() > 0 && !menu.overlay.dx12_install_pending()) ||
               menu.backend() != "DX12";
    }));
    CHECK(menu.backend() == "DX12");
    CHECK(menu.overlay.is_running());
    CHECK(!menu.overlay.dx12_install_pending());
    CHECK(menu.drawn_in_process.load() > 0);
    CHECK(menu.log.count(VISE_LOG_WARN) == 0u);
    CHECK(game.present_entry() != unhooked);

    menu.overlay.stop();
    CHECK(menu.exits.load() == 1);
    CHECK(!menu.overlay.dx12_required());
    CHECK(game.present_entry() == unhooked);
    SetEnvironmentVariableA("VISE_MENU_OVERLAY", nullptr);
}

void check_undecided(const Menu& menu) {
    // This menu takes its answer from vise_core. If it also asked for the hook, both would
    // wait on each other's yes and every frame generation host would end up hooked.
    CHECK(!menu.overlay.dx12_required());
    CHECK(menu.backend() == "DX12 or D3D11");
    CHECK(!menu.overlay.is_running());
    CHECK(menu.overlay.dx12_install_pending());
}

void test_follows_core_into_the_frame(Game& game) {
    void* const unhooked = game.present_entry();
    Menu menu;
    CHECK(menu.start());
    check_undecided(menu);
    menu.overlay.note_core_dx12_hook(true);
    CHECK(wait_for(20s, [&] { game.frame(); }, [&] { return !menu.overlay.dx12_install_pending(); }));
    CHECK(menu.backend() == "DX12");
    CHECK(menu.overlay.is_running());
    CHECK(menu.drawn_in_process.load() > 0);
    CHECK(menu.polled_by_window.load() == 0);
    CHECK(game.present_entry() != unhooked);
    CHECK(wait_for(5s, [] {}, [&] { return menu.log.count(VISE_LOG_INFO) == 1u; }));
    CHECK(menu.log.count(VISE_LOG_WARN) == 0u);

    menu.overlay.stop();
    CHECK(menu.exits.load() == 1);
    CHECK(game.present_entry() == unhooked);
    CHECK(!menu.overlay.dx12_install_pending());
}

void check_window(Game& game, Menu& menu, void* unhooked) {
    CHECK(menu.backend() == "D3D11");
    CHECK(menu.overlay.is_running());
    CHECK(!menu.overlay.dx12_install_pending());
    CHECK(game.present_entry() == unhooked);
    CHECK(wait_for(10s, [&] { game.frame(); }, [&] { return menu.polled_by_window.load() > 0; }));
    CHECK(menu.drawn_in_process.load() == 0);
    CHECK(wait_for(5s, [] {}, [&] { return menu.log.count(VISE_LOG_INFO) == 1u; }));
}

void test_opens_the_window_when_core_keeps_no_hook(Game& game) {
    void* const unhooked = game.present_entry();
    Menu menu;
    CHECK(menu.start());
    check_undecided(menu);
    menu.overlay.note_core_dx12_hook(false);
    // Well before the limit for a vise_core that does not answer.
    CHECK(wait_for(2s, [&] { game.frame(); }, [&] { return menu.backend() == "D3D11"; }));
    check_window(game, menu, unhooked);
    CHECK(menu.log.count(VISE_LOG_WARN) == 0u);
    CHECK(menu.exits.load() == 0);
    menu.overlay.stop();
    CHECK(menu.exits.load() == 1);
}

void test_opens_the_window_when_core_does_not_answer(Game& game) {
    void* const unhooked = game.present_entry();
    Menu menu;
    CHECK(menu.start());
    CHECK(!wait_for(1s, [&] { game.frame(); }, [&] { return !menu.overlay.dx12_install_pending(); }));
    check_undecided(menu);
    CHECK(wait_for(10s, [&] { game.frame(); }, [&] { return menu.backend() == "D3D11"; }));
    check_window(game, menu, unhooked);
    CHECK(menu.log.count(VISE_LOG_WARN) == 0u);
    menu.overlay.stop();
    CHECK(menu.exits.load() == 1);
}

// The game never presents through the hook: it has to come off again before
// vise_core may install its own, and the window takes over.
void test_removes_a_hook_that_services_no_present(Game& game) {
    void* const unhooked = game.present_entry();
    Menu menu;
    CHECK(menu.start());
    menu.overlay.note_core_dx12_hook(true);
    CHECK(wait_for(20s, [&] { game.pump_messages(); }, [&] { return game.present_entry() != unhooked; }));
    check_undecided(menu);
    CHECK(wait_for(20s, [&] { game.pump_messages(); }, [&] { return !menu.overlay.dx12_install_pending(); }));
    CHECK(game.present_entry() == unhooked);
    CHECK(wait_for(5s, [&] { game.pump_messages(); }, [&] { return menu.backend() == "D3D11"; }));
    check_window(game, menu, unhooked);
    CHECK(menu.log.count(VISE_LOG_WARN) == 1u);
    // The window took over: the worker did not end, and whoever listens (the
    // control pipe) must not shut down.
    CHECK(menu.exits.load() == 0);
    menu.overlay.stop();
    CHECK(menu.exits.load() == 1);
}

void test_stop_before_the_backend_is_decided(Game& game) {
    void* const unhooked = game.present_entry();
    {
        Menu menu;
        CHECK(menu.start());
        menu.overlay.stop();
        CHECK(!menu.overlay.dx12_install_pending());
        CHECK(menu.exits.load() == 0);
        CHECK(menu.log.count(VISE_LOG_INFO) + menu.log.count(VISE_LOG_WARN) == 0u);
    }
    {
        Menu menu;
        CHECK(menu.start());
        menu.overlay.note_core_dx12_hook(true);
        CHECK(wait_for(20s, [&] { game.pump_messages(); }, [&] { return game.present_entry() != unhooked; }));
        menu.overlay.stop();
        CHECK(game.present_entry() == unhooked);
        CHECK(!menu.overlay.dx12_install_pending());
        CHECK(!menu.overlay.is_running());
        CHECK(menu.exits.load() == 1);
        CHECK(menu.log.count(VISE_LOG_INFO) + menu.log.count(VISE_LOG_WARN) == 0u);

        // vise_core has its own hook in by now, so its old answer no longer counts.
        CHECK(menu.start());
        CHECK(!wait_for(1s, [&] { game.frame(); }, [&] { return game.present_entry() != unhooked; }));
        check_undecided(menu);
        menu.overlay.stop();
    }
}

} // namespace

int main() {
    using vise::core::FrameGenCompatMode;
    CHECK(vise::core::frame_gen_stack_detected(vise::core::query_frame_gen_signals(FrameGenCompatMode::automatic)));

    Game game;
    if (!game.create()) {
        std::fprintf(stderr, "vise_menu_overlay_backend_tests: no window with a WARP swap chain\n");
        return 1;
    }
    SetEnvironmentVariableA("VISE_MENU_OVERLAY", nullptr);
    test_hook_policies();
    test_which_hosts_follow_core();
    test_core_hook_decision();
    test_in_process_proof();
    test_automatic_policy_stays_off_next_to_frame_generation(game);
    test_override_draws_in_process_next_to_frame_generation(game);
    test_follows_core_into_the_frame(game);
    test_opens_the_window_when_core_keeps_no_hook(game);
    test_opens_the_window_when_core_does_not_answer(game);
    test_removes_a_hook_that_services_no_present(game);
    test_stop_before_the_backend_is_decided(game);

    if (g_failures > 0) {
        std::fprintf(stderr, "vise_menu_overlay_backend_tests FAILED (%d failure(s))\n", g_failures);
        return 1;
    }
    std::puts("vise_menu_overlay_backend_tests PASS");
    return 0;
}
