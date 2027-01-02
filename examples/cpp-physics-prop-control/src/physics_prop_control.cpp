/*
 * Minimal VISE C++20 single-player physics observation & exclusive prop control
 * example (GTA VI 1.0.2.1, issue #734).
 *
 * Demonstrates:
 *  - Read-only per-tick PhysicsSnapshot observation (ok / absent / no_physics_body / unreadable)
 *  - Exclusive PropControlLease acquisition, TTL renewal, and automatic expiry recovery
 *  - Clean state restoration and verified prop deletion on release or plugin unload
 */

#include <vise_game.hpp>

#include <cstdint>
#include <cstdio>

namespace {

constexpr uint64_t kOwnerToken = 0x50524F504354524CULL; // "PROPCTRL"
constexpr uint64_t kLeaseTtlMs = 2000u;

struct PluginState {
    vise::Host host{nullptr};
    vise_handle_t tick_handle{};
    vise::game::PropControlLease lease{};
    uint64_t tick_seq = 0u;
    uint64_t elapsed_ms = 0u;
    bool launched_demo = false;

    void on_tick(double dt_seconds) noexcept
    {
        ++tick_seq;
        if (dt_seconds > 0.0)
            elapsed_ms += static_cast<uint64_t>(dt_seconds * 1000.0);

        if (!host.has_natives())
            return;

        // Watchdog: releases & restores automatically if TTL expired or prop disappeared.
        if (const auto auto_report = lease.tick(elapsed_ms); auto_report.has_value()) {
            log_release("auto-release", *auto_report);
            return;
        }

        if (!lease.active())
            return;

        const vise::game::Physics physics(host);
        const vise::game::PhysicsSnapshot snap = lease.observe(tick_seq);
        if (snap.is_absent()) {
            const auto report = lease.release(/*delete_prop=*/false);
            log_release("prop-absent", report);
            return;
        }
        if (snap.is_unreadable() || !snap.ok())
            return;

        // Renew exclusive control while actively driving the prop.
        vise::game::PropLeaseError err = vise::game::PropLeaseError::none;
        if (!lease.renew(kOwnerToken, lease.lease_id(), elapsed_ms, kLeaseTtlMs, &err))
            return;

        if (!launched_demo) {
            lease.begin_work();
            (void)physics.apply_force_center_of_mass(
                lease.entity(), vise::game::PhysicsForceType::MaxForceRot,
                {0.0f, 0.0f, 12.0f});
            lease.finish_work();
            launched_demo = true;
        }
    }

    void log_release(const char* reason, const vise::game::PropReleaseReport& report) const noexcept
    {
        char buf[192]{};
        std::snprintf(buf, sizeof(buf),
                      "physics-prop-control: %s released=%d restored=%d removed=%d absent=%d",
                      reason,
                      report.released ? 1 : 0,
                      report.state_restored ? 1 : 0,
                      report.prop_removed ? 1 : 0,
                      report.verified_absent ? 1 : 0);
        host.log(VISE_LOG_INFO, buf);
    }

    void shutdown() noexcept
    {
        if (vise_handle_valid(tick_handle)) {
            (void)host.unregister_tick(tick_handle);
            tick_handle = vise_handle_t{};
        }
        if (lease.active()) {
            const auto report = lease.release(/*delete_prop=*/true);
            log_release("shutdown", report);
        }
        host = vise::Host{nullptr};
    }
};

PluginState g_state{};

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* raw_host, vise_plugin_info_v1* info)
{
    if (!vise_host_compatible(raw_host) || !info)
        return VISE_ERR_ABI_MISMATCH;

    info->size = sizeof(*info);
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = VISE_ABI_MINOR;
    info->name = vise::view("cpp-physics-prop-control");
    info->version = vise::view("1.4.0");
    info->author = vise::view("VISE");

    g_state.host = vise::Host(raw_host);
    const vise_status_t st = g_state.host.register_tick(
        [](void* user, double dt) noexcept {
            static_cast<PluginState*>(user)->on_tick(dt);
        },
        &g_state,
        &g_state.tick_handle);
    if (st != VISE_OK)
        return st;

    g_state.host.log(VISE_LOG_INFO, "cpp-physics-prop-control initialized (1.0.2.1 SDK physics & lease example)");
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* /*raw_host*/)
{
    g_state.shutdown();
}
