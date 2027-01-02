#ifndef VISE_VEHICLE_AUDIO_H
#define VISE_VEHICLE_AUDIO_H

/*
 * VISE Vehicle Boot Storage & Engine Audio public C ABI (GTA VI 1.0.2.1).
 *
 * Optional pull export from vise_core.dll / libvise_core.so:
 *   int vise_core_get_vehicle_audio_api_v1(void *out_api, uint32_t api_size);
 *
 * Independent of vise_host_api_v1 so older plugins stay compatible and native
 * plugins can resolve it dynamically via GetProcAddress / dlsym.
 *
 * Covers three integrated vehicle subsystems:
 *  1. Add-on boot (trunk) storage (#783): toggles the entity lock-record
 *     loadout/storage flags and populates CVehicleModelInfo::bootLayout when
 *     zero on vehicles that have a boot door (entry index 9).
 *  2. Add-on engine sound aliasing (#774): cooperatively hooks the vehicle
 *     audio game-object lookup once in vise_core so multiple packages and
 *     scripts can alias add-on vehicle models to stock engine sounds without
 *     shipping conflicting game_common.dat581.rel overrides or overwriting
 *     non-zero engine-swap ids already present at audio+0x62C.
 *  3. Per-vehicle stock engine mute (#793): owner-refcounted muting of one
 *     vehicle's stock engine/exhaust/induction voice slots at runtime (no game
 *     restart required) while preserving tire, wind, collision, door, horn,
 *     siren, radio, and live RPM telemetry for custom engine_bind audio mods.
 */

#include <vise.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VISE_VEHICLE_AUDIO_API_VERSION   1u
#define VISE_BOOT_STORAGE_DEFAULT_LAYOUT 0x92FF53C0u

/* Capability and live-hook bitflags reported in vise_vehicle_audio_stats_v1. */
enum {
    VISE_VEH_AUDIO_CAP_NONE         = 0u,
    VISE_VEH_AUDIO_CAP_BOOT_STORAGE = 1u << 0u,
    VISE_VEH_AUDIO_CAP_ENGINE_ALIAS = 1u << 1u,
    VISE_VEH_AUDIO_CAP_ENGINE_MUTE  = 1u << 2u
};

enum {
    VISE_VEH_AUDIO_HOOK_NONE         = 0u,
    VISE_VEH_AUDIO_HOOK_ENGINE_ALIAS = 1u << 0u,
    VISE_VEH_AUDIO_HOOK_ENGINE_MUTE  = 1u << 1u
};

typedef struct vise_vehicle_audio_stats_v1 {
    uint32_t size;                 /* Caller sets sizeof(vise_vehicle_audio_stats_v1) */
    uint32_t caps_mask;            /* VISE_VEH_AUDIO_CAP_* verified for the current image */
    uint32_t hooks_mask;           /* VISE_VEH_AUDIO_HOOK_* currently installed */
    uint32_t boot_storage_rules;   /* Merged package + runtime per-model boot rules */
    uint32_t engine_aliases;       /* Merged package + runtime engine sound aliases */
    uint32_t muted_vehicles;       /* Distinct vehicles currently stock-engine muted */
    uint64_t alias_hits;           /* Spawns matched by an engine sound alias */
    uint64_t alias_preserved;      /* Spawns left untouched because audio+0x62C != 0 */
    uint64_t muted_calls;          /* Stock engine voice updates silenced by mute hook */
    uint64_t boot_storage_applied; /* Successful boot storage mutations */
    uint64_t faults;               /* Guarded exceptions caught inside vehicle audio ops */
} vise_vehicle_audio_stats_v1;

typedef struct vise_vehicle_audio_api_v1 {
    uint32_t size;    /* Size written by host (sizeof(vise_vehicle_audio_api_v1)) */
    uint32_t version; /* VISE_VEHICLE_AUDIO_API_VERSION */
    void *ctx;

    /* Returns 1 when at least one capability is verified, 0 otherwise. */
    int32_t (VISE_CALL *is_available)(void *ctx);

    /* Returns VISE_VEH_AUDIO_CAP_* bitmask of verified capabilities. */
    uint32_t (VISE_CALL *capabilities)(void *ctx);

    /* Enable (enabled != 0) or disable (enabled == 0) boot storage on a live
     * vehicle handle (16-byte GUID). When enabled != 0, the vehicle has a boot
     * door (entry index 9), and CVehicleModelInfo+0x36C is 0, writes
     * layout_hash (or VISE_BOOT_STORAGE_DEFAULT_LAYOUT when layout_hash == 0).
     * Script thread only. */
    vise_status_t (VISE_CALL *set_boot_storage)(
        void *ctx,
        uint64_t guid_lo,
        uint64_t guid_hi,
        int32_t enabled,
        uint32_t layout_hash);

    /* Queries current boot storage lock-record state and model layout hash.
     * out_enabled and out_layout_hash are optional. Script thread only. */
    vise_status_t (VISE_CALL *get_boot_storage)(
        void *ctx,
        uint64_t guid_lo,
        uint64_t guid_hi,
        int32_t *out_enabled,
        uint32_t *out_layout_hash);

    /* Register or update a per-model declarative boot storage rule applied
     * automatically to newly spawned vehicles matching model_hash64 (Murmur3
     * low64). Safe from any thread; cleared on clear_owner(owner_tag). */
    vise_status_t (VISE_CALL *set_model_boot_storage)(
        void *ctx,
        uint64_t owner_tag,
        uint64_t model_hash64,
        int32_t enabled,
        uint32_t layout_hash);

    /* Remove a runtime per-model boot storage rule owned by owner_tag. */
    vise_status_t (VISE_CALL *clear_model_boot_storage)(
        void *ctx,
        uint64_t owner_tag,
        uint64_t model_hash64);

    /* Alias an add-on vehicle model (model_hash64, case-insensitive
     * MurmurHash3_x64_128 low64) to a stock engine sound object
     * (stock_sound_joaat32, 32-bit lowercase JOAAT of the stock vehicle name).
     * Arms the engine alias CallHook lazily on first use. Safe from any thread. */
    vise_status_t (VISE_CALL *set_engine_sound_alias)(
        void *ctx,
        uint64_t owner_tag,
        uint64_t addon_model_hash64,
        uint32_t stock_sound_joaat32);

    /* Clear a runtime engine sound alias owned by owner_tag. Any package-level
     * alias for the same model becomes active again. */
    vise_status_t (VISE_CALL *clear_engine_sound_alias)(
        void *ctx,
        uint64_t owner_tag,
        uint64_t addon_model_hash64);

    /* Look up the effective engine sound alias (runtime overrides package).
     * Returns VISE_OK and writes *out_stock_sound_joaat32, or VISE_ERR_NOT_FOUND. */
    vise_status_t (VISE_CALL *get_engine_sound_alias)(
        void *ctx,
        uint64_t addon_model_hash64,
        uint32_t *out_stock_sound_joaat32);

    /* Mute (muted != 0) or unmute (muted == 0) the stock engine/exhaust audio
     * on one live vehicle without affecting tires, wind, collisions, radio, or
     * live RPM. Owner-refcounted: the vehicle stays muted until every owner
     * unmutes it or calls clear_owner(owner_tag). Arms the mute JumpHook lazily
     * on first mute. Script thread only. */
    vise_status_t (VISE_CALL *set_stock_engine_muted)(
        void *ctx,
        uint64_t owner_tag,
        uint64_t guid_lo,
        uint64_t guid_hi,
        int32_t muted);

    /* Sets *out_muted to 1 when the vehicle is currently stock-engine muted by
     * any owner, 0 otherwise. Script thread only. */
    vise_status_t (VISE_CALL *is_stock_engine_muted)(
        void *ctx,
        uint64_t guid_lo,
        uint64_t guid_hi,
        int32_t *out_muted);

    /* Release every runtime alias, boot-storage rule, and stock-engine mute
     * held by owner_tag. Returns the total number of records removed. */
    uint32_t (VISE_CALL *clear_owner)(
        void *ctx,
        uint64_t owner_tag);

    /* Fill *out with current capabilities, hook status, and telemetry counters. */
    vise_status_t (VISE_CALL *stats)(
        void *ctx,
        vise_vehicle_audio_stats_v1 *out);
} vise_vehicle_audio_api_v1;

typedef int (VISE_CALL *vise_get_vehicle_audio_api_v1_fn)(void *out_api, uint32_t api_size);

#ifdef __cplusplus
}
#endif

#endif /* VISE_VEHICLE_AUDIO_H */
