#include <vise/core_config.hpp>
#include <vise/frame_gen_compat.hpp>

#include <cstdio>
#include <cstdlib>

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_config_parsing()
{
    {
        const auto res = vise::core::parse_core_config("");
        CHECK(res.ok);
        CHECK(res.config.frame_gen_compat == vise::core::FrameGenCompatMode::automatic);
    }
    {
        const auto res = vise::core::parse_core_config("[vise]\nframe_gen_compat = safe\n");
        CHECK(res.ok);
        CHECK(res.config.frame_gen_compat == vise::core::FrameGenCompatMode::safe);
    }
    {
        const auto res = vise::core::parse_core_config("[vise]\nframe_gen_compat = off\n");
        CHECK(res.ok);
        CHECK(res.config.frame_gen_compat == vise::core::FrameGenCompatMode::off);
    }
    {
        const auto res = vise::core::parse_core_config("[vise]\nframe_gen_compat = automatic\n");
        CHECK(res.ok);
        CHECK(res.config.frame_gen_compat == vise::core::FrameGenCompatMode::automatic);
    }
    {
        const auto res = vise::core::parse_core_config("[vise]\nframe_gen_compat = bogus\n");
        CHECK(!res.ok);
    }
}

void test_install_decisions()
{
    using namespace vise::core;

    // The distributed bridge is preloaded on a clean install. Its forwarding
    // callback alone must not override auto's no-probe decision on VODKA 0.8.1.
    FrameGenSignals standby{};
    standby.host_is_vodka_runner = true;
    standby.in_process_overlay_required = frame_gen_overlay_required(false, 1u, 1u, 0u);
    CHECK(!standby.in_process_overlay_required);
    CHECK(decide_frame_gen_install(standby) == FrameGenInstallDecision::skip_shared_vtable);
    CHECK(!frame_gen_overlay_required(false, 0u, 0u, 0u));
    CHECK(frame_gen_overlay_required(true, 1u, 1u, 0u));
    CHECK(frame_gen_overlay_required(false, 2u, 1u, 0u));
    CHECK(frame_gen_overlay_required(false, 1u, 1u, 1u));
    CHECK(!frame_gen_pause_overlay_required(1u, true));
    CHECK(!frame_gen_pause_overlay_required(0u, false));
    CHECK(frame_gen_pause_overlay_required(1u, false));

    // Pure VISE + VISE Menu on VODKA (no ViceHook/HUD consumer): skip raw vtable so Frame Gen works.
    {
        FrameGenSignals s{};
        s.mode = FrameGenCompatMode::automatic;
        s.host_is_vodka_runner = true;
        s.in_process_overlay_required = false;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::skip_shared_vtable);
    }
    // VODKA / Bogdy WITH Kerosene (ViceHook attached): auto keeps DX12 hook so Kerosene stays visible.
    {
        FrameGenSignals s{};
        s.mode = FrameGenCompatMode::automatic;
        s.module_beside_host = true;
        s.in_process_overlay_required = true;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::hook_shared_vtable);
    }
    // Streamline can remain loaded even with frame generation disabled in the game.
    {
        FrameGenSignals s{};
        s.module_loaded = true;
        s.in_process_overlay_required = frame_gen_overlay_required(true, 1u, 1u, 0u);
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::hook_shared_vtable);
        s.mode = FrameGenCompatMode::safe;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::skip_shared_vtable);
    }
    // Explicit safe mode skips shared vtable even when ViceHook is loaded.
    {
        FrameGenSignals s{};
        s.mode = FrameGenCompatMode::safe;
        s.in_process_overlay_required = true;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::skip_shared_vtable);
    }
    // Explicit off mode always hooks shared vtable.
    {
        FrameGenSignals s{};
        s.mode = FrameGenCompatMode::off;
        s.host_is_vodka_runner = true;
        s.module_loaded = true;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::hook_shared_vtable);
    }
    // Hustler AMD + Luau mod (no ViceHook/native HUD required): auto skips shared vtable
    // so Intel XeSS-FG / FSR3 swapchain recreation does not fail with E_ACCESSDENIED (#724).
    {
        FrameGenSignals s{};
        s.mode = FrameGenCompatMode::automatic;
        s.host_is_hustler_runner = true;
        s.in_process_overlay_required = false;
        CHECK(frame_gen_stack_detected(s));
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::skip_shared_vtable);
        s.in_process_overlay_required = true;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::hook_shared_vtable);
        s.mode = FrameGenCompatMode::safe;
        CHECK(decide_frame_gen_install(s) == FrameGenInstallDecision::skip_shared_vtable);
    }
}

// The case vise_core logs as "keeping DX12 overlay enabled", and the only one in
// which VISE Menu may follow it into the frame.
void test_overlay_keeps_hook()
{
    using namespace vise::core;

    FrameGenSignals kept{};
    kept.mode = FrameGenCompatMode::automatic;
    kept.host_is_vodka_runner = true;
    kept.in_process_overlay_required = true;
    CHECK(frame_gen_overlay_keeps_hook(kept));

    // Any of the three signs of frame generation counts.
    FrameGenSignals other_sign = kept;
    other_sign.host_is_vodka_runner = false;
    CHECK(!frame_gen_overlay_keeps_hook(other_sign));
    other_sign.module_loaded = true;
    CHECK(frame_gen_overlay_keeps_hook(other_sign));
    other_sign.module_loaded = false;
    other_sign.module_beside_host = true;
    CHECK(frame_gen_overlay_keeps_hook(other_sign));

    // Nothing draws in process, so auto leaves the shared functions alone.
    FrameGenSignals unused = kept;
    unused.in_process_overlay_required = false;
    CHECK(!frame_gen_overlay_keeps_hook(unused));

    // safe never hooks them. off hooks them whether or not frame generation is there.
    FrameGenSignals other_mode = kept;
    other_mode.mode = FrameGenCompatMode::safe;
    CHECK(!frame_gen_overlay_keeps_hook(other_mode));
    other_mode.mode = FrameGenCompatMode::off;
    CHECK(!frame_gen_overlay_keeps_hook(other_mode));
}

void test_module_and_slot_classification()
{
    using namespace vise::core;

    CHECK(frame_gen_module_kind("C:\\game\\sl.interposer.dll") ==
          FrameGenModuleKind::streamline_interposer);
    CHECK(frame_gen_module_kind("sl.dlss_g.dll") == FrameGenModuleKind::dlss_frame_gen);
    CHECK(frame_gen_module_kind("nvngx_dlssg.dll") == FrameGenModuleKind::dlss_frame_gen);
    CHECK(frame_gen_module_kind("nvngx_dlss.dll") == FrameGenModuleKind::none);
    CHECK(frame_gen_module_kind("amd_fidelityfx_dx12.dll") == FrameGenModuleKind::fsr_frame_gen);
    CHECK(frame_gen_module_kind("amd_fidelityfx_loader_dx12.dll") == FrameGenModuleKind::fsr_frame_gen);
    CHECK(frame_gen_module_kind("libxess_fg.dll") == FrameGenModuleKind::xess_frame_gen);
    CHECK(frame_gen_module_kind("xefg_swapchain_dx12.dll") == FrameGenModuleKind::xess_frame_gen);

    CHECK(frame_gen_host_is_vodka_runner("C:\\runners\\vodka.exe"));
    CHECK(frame_gen_host_is_vodka_runner("vodka-0.7.7.exe"));
    CHECK(!frame_gen_host_is_vodka_runner("vodka-launcher.exe"));
    // Tequila is a VODKA fork and gets the same treatment.
    CHECK(frame_gen_host_is_vodka_runner("C:\\runners\\tequila-win64\\tequila.exe"));
    CHECK(frame_gen_host_is_vodka_runner("Tequila-0.7.1.exe"));
    CHECK(!frame_gen_host_is_vodka_runner("tequila-launcher.exe"));
    CHECK(!frame_gen_host_is_vodka_runner("tequila-setup.exe"));
    CHECK(!frame_gen_host_is_vodka_runner("tequila.dll"));
    CHECK(!frame_gen_host_is_vodka_runner("victory-amd.exe"));

    // Hustler AMD / native runners (#724) ship FSR3 / XeSS-FG; Clancy stays unaffected.
    CHECK(frame_gen_host_is_hustler_runner("D:\\Hustler\\amd\\hustler.exe"));
    CHECK(frame_gen_host_is_hustler_runner("Hustler-AMD.exe"));
    CHECK(frame_gen_host_is_hustler_runner("hustler_game.dll"));
    CHECK(!frame_gen_host_is_hustler_runner("hustler-launcher.exe"));
    CHECK(!frame_gen_host_is_hustler_runner("hustler_setup.exe"));
    CHECK(!frame_gen_host_is_hustler_runner("clancy.exe"));
    CHECK(!frame_gen_host_is_hustler_runner("clancy-game.exe"));

    // In safe-skip mode, raw dxgi/d3d12 slots are refused while Streamline proxy slots are allowed.
    CHECK(!frame_gen_may_patch_slot(FrameGenInstallDecision::skip_shared_vtable,
                                    FrameGenSlotId::present, Dx12CodeModule::dxgi,
                                    Dx12CodeModule::dxgi));
    CHECK(frame_gen_may_patch_slot(FrameGenInstallDecision::skip_shared_vtable,
                                   FrameGenSlotId::present, Dx12CodeModule::streamline_proxy,
                                   Dx12CodeModule::streamline_proxy));
    CHECK(!frame_gen_may_patch_slot(FrameGenInstallDecision::skip_shared_vtable,
                                    FrameGenSlotId::execute, Dx12CodeModule::d3d12,
                                    Dx12CodeModule::d3d12));
}

} // namespace

int main()
{
    test_config_parsing();
    test_install_decisions();
    test_overlay_keeps_hook();
    test_module_and_slot_classification();
    if (g_failures != 0) {
        std::fprintf(stderr, "frame_gen_compat_tests: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("frame_gen_compat_tests: PASS\n");
    return EXIT_SUCCESS;
}
