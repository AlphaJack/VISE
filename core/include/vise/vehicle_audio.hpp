#pragma once

/*
 * VISE Core Vehicle Boot Storage & Engine Audio Runtime (GTA VI 1.0.2.1).
 *
 * Implements:
 *  1. Add-on vehicle boot (trunk) storage (#783):
 *     - Live vehicle lock-record flags (+0x14 bit 0x20000, +0x18 bits 0x2000|0x8,
 *       clear +0x18 bit 0x20) + CVehicleModelInfo+0x36C sedan layout fallback
 *       (0x92FF53C0) when the vehicle has a boot door (entry index 9 >= 0).
 *     - Declarative package support: `packages/<id>/vehicle/boot_storage.json`
 *       (schema `vise.boot_storage.v1`), merged in `(load_order, id)` order and
 *       auto-applied on the script thread when matching vehicles spawn.
 *  2. Add-on engine sound aliasing (#774):
 *     - Declarative package support: `packages/<id>/audio/engine_aliases.json`
 *       (schema `vise.engine_aliases.v1`), merged in `(load_order, id)` order
 *       (first package wins per model; shadowed duplicates are logged).
 *     - Runtime overrides via C ABI, built-in native, and Luau.
 *     - Single CallHook at 1.0.2.1 RVA 0x00DEF2C3 (verified against the 47-byte
 *       prologue window at 0x00DEF295) chaining to 0x00DEF480 (`lookup(audio, spare)`).
 *       Only writes `audio + 0x62C` when currently 0 so engine-swap mods keep working.
 *  3. Per-vehicle stock engine mute (#793):
 *     - Owner-refcounted muting of one live vehicle's stock engine/exhaust/induction
 *       voice slots via a lazy JumpHook on `audVehicleEngineAudioComponent::
 *       UpdateEngineSoundSlot` (1.0.2.1 RVA 0x051E3290, 12-byte non-RIP-relative
 *       prologue move). Passes `target_gain = 0.0f` and zeroes `voice_slot + 0x40`
 *       so the game's own shutdown path cleanly stops active engine voices on the
 *       next audio tick while leaving tires, wind, collisions, doors, horn, radio,
 *       sirens, and live engine RPM untouched.
 *
 * Verified 1.0.2.1 binary RVAs & struct offsets (game_scarlett_master.exe):
 *   - ResolveVehicle(handle16*) -> CVehicle*         : RVA 0x00D35050 (IsVehicle 0xF820AAA9)
 *   - GetLockRecord(u32 entity_id) -> LockRecord*    : RVA 0x04EB3780 (entity+0x9C)
 *   - GetDoorEntryIndex(CVehicle*, i32 idx) -> i32   : RVA 0x04ED5A70 (idx=9 for boot door)
 *   - CVehicle::m_modelInfo                          : +0x20 (ptr -> CVehicleModelInfo*)
 *   - CVehicle::m_ecsHandle / entity_id              : +0x9C (u32)
 *   - CVehicleModelInfo::m_nameHash64                : +0x60 (u64 MurmurHash3_x64_128 low64)
 *   - CVehicleModelInfo::m_bootLayoutHash            : +0x36C (u32; sedan = 0x92FF53C0)
 *   - LockRecord::m_loadoutFlags                     : +0x14 (u32; bit 0x20000)
 *   - LockRecord::m_storageFlags                     : +0x18 (u32; enable 0x2000|0x8, block 0x20)
 *   - Engine audio setup pattern                     : RVA 0x00DEF295 (47 bytes ending in E8)
 *   - Engine audio lookup call site                  : RVA 0x00DEF2C3 (E8 B8 01 00 00 -> 0x00DEF480)
 *   - audVehicleAudioEntity::m_vehicle               : +0xB0 (CVehicle*)
 *   - audVehicleAudioEntity::m_engineSoundOverrideId : +0x62C (u32 JOAAT32; cleared after read)
 *   - audVehicleEngineAudioComponent::UpdateSoundSlot: RVA 0x051E3290
 *   - audVehicleEngineAudioComponent::m_audioEntity  : +0x40 (audVehicleAudioEntity*)
 *   - EngineVoiceSlot::m_currentGain                 : +0x40 (f32)
 */

#include <vise_vehicle_audio.h>

#include <vise/atomic_shared_ptr.hpp>
#include <vise/call_hook.hpp>
#include <vise/fault_guard.hpp>
#include <vise/jump_hook.hpp>
#include <vise/native_registry.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vise::core {

// Built-in native hashes & canonical names (matched in sdk/include/vise_builtins.hpp).
inline constexpr uint64_t vehicle_boot_storage_native_hash = 0x56495345424F4F54ull; // "VISEBOOT"
inline constexpr const char* vehicle_boot_storage_native_name = "VISE::_SET_VEHICLE_BOOT_STORAGE";
inline constexpr uint32_t vehicle_boot_storage_native_min_args = 3u; // veh (2 cells), enabled [, layout]

inline constexpr uint64_t vehicle_engine_mute_native_hash = 0x56495345454D5554ull;  // "VISEEMUT"
inline constexpr const char* vehicle_engine_mute_native_name = "VISE::_SET_VEHICLE_STOCK_ENGINE_MUTED";
inline constexpr uint32_t vehicle_engine_mute_native_args = 3u; // veh (2 cells), muted

inline constexpr uint64_t vehicle_engine_alias_native_hash = 0x5649534545414C53ull; // "VISEEALS"
inline constexpr const char* vehicle_engine_alias_native_name = "VISE::_SET_VEHICLE_ENGINE_SOUND_ALIAS";
inline constexpr uint32_t vehicle_engine_alias_native_args = 2u; // model_hash64, stock_joaat32

// Verified GTA VI 1.0.2.1 image identity and RVAs.
inline constexpr uint32_t kVehicleAudioExpectedTimestamp = 0x69AA7A22u;
inline constexpr uint64_t kVehicleAudioMinImageSize = 0x06000000ull;

inline constexpr uintptr_t kVehAudioResolveVehicleRva = 0x00D35050u;
inline constexpr uintptr_t kVehAudioGetLockRecordRva = 0x04EB3780u;
inline constexpr uintptr_t kVehAudioGetDoorEntryIndexRva = 0x04ED5A70u;

inline constexpr uintptr_t kVehAudioSetupPatternRva = 0x00DEF295u;
inline constexpr uintptr_t kVehAudioLookupCallRva = 0x00DEF2C3u;
inline constexpr uintptr_t kVehAudioLookupTargetRva = 0x00DEF480u;

inline constexpr uintptr_t kVehAudioUpdateEngineSlotRva = 0x051E3290u;
inline constexpr std::size_t kVehAudioUpdateEngineSlotMoveLen = 12u;

// Verified 1.0.2.1 struct offsets.
inline constexpr std::size_t kVehModelInfoOffset = 0x20u;
inline constexpr std::size_t kVehEntityIdOffset = 0x9Cu;
inline constexpr std::size_t kModelInfoHash64Offset = 0x60u;
inline constexpr std::size_t kModelInfoBootLayoutOffset = 0x36Cu;

inline constexpr std::size_t kLockRecordLoadoutOffset = 0x14u;
inline constexpr std::size_t kLockRecordStorageOffset = 0x18u;
inline constexpr uint32_t kLockRecordLoadoutBit = 0x20000u;
inline constexpr uint32_t kLockRecordStorageEnableBits = 0x2000u | 0x8u;
inline constexpr uint32_t kLockRecordNoStorageBit = 0x20u;
inline constexpr int32_t kBootDoorEntryIndex = 9;
inline constexpr uint32_t kDefaultSedanBootLayout = VISE_BOOT_STORAGE_DEFAULT_LAYOUT;

inline constexpr std::size_t kAudVehicleEntityOffset = 0xB0u;
inline constexpr std::size_t kAudVehicleOverrideSoundIdOffset = 0x62Cu;

inline constexpr std::size_t kEngineCompAudioEntityOffset = 0x40u;
inline constexpr std::size_t kEngineVoiceSlotCurrentGainOffset = 0x40u;

// Verified 1.0.2.1 byte signatures.
inline constexpr std::array<uint8_t, 16> kResolveVehiclePrologue = {
    0x56u, 0x48u, 0x83u, 0xECu, 0x20u, 0xE8u, 0x76u, 0x22u,
    0x70u, 0xFFu, 0x48u, 0x85u, 0xC0u, 0x74u, 0x1Eu, 0x48u,
};
inline constexpr std::array<uint8_t, 16> kGetLockRecordPrologue = {
    0xB8u, 0x11u, 0x05u, 0x00u, 0x00u, 0x48u, 0x8Du, 0x15u,
    0x24u, 0xBCu, 0xD0u, 0x05u, 0xC4u, 0xE2u, 0x78u, 0xF7u,
};
inline constexpr std::array<uint8_t, 16> kGetDoorEntryIndexPrologue = {
    0x41u, 0x56u, 0x56u, 0x57u, 0x55u, 0x53u, 0x48u, 0x83u,
    0xECu, 0x20u, 0x89u, 0xD7u, 0x48u, 0x89u, 0xCBu, 0xE8u,
};
inline constexpr std::array<uint8_t, 47> kEngineAudioSetupPattern = {
    0x48u, 0x8Bu, 0x81u, 0xB0u, 0x00u, 0x00u, 0x00u, 0x48u,
    0x89u, 0xCEu, 0x41u, 0xB8u, 0xB8u, 0xA6u, 0xEAu, 0x5Du,
    0xBAu, 0xCBu, 0x76u, 0x75u, 0xFBu, 0x8Au, 0x80u, 0xFAu,
    0x00u, 0x00u, 0x00u, 0x8Du, 0x48u, 0xF9u, 0x80u, 0xF9u,
    0x02u, 0x48u, 0x89u, 0xF1u, 0x41u, 0x0Fu, 0x42u, 0xD0u,
    0x3Cu, 0x02u, 0x41u, 0x0Fu, 0x44u, 0xD0u, 0xE8u,
};
inline constexpr std::array<uint8_t, 5> kEngineAudioLookupCallBytes = {
    0xE8u, 0xB8u, 0x01u, 0x00u, 0x00u,
};
inline constexpr std::array<uint8_t, 19> kUpdateEngineSlotPrologue = {
    0x41u, 0x57u, 0x41u, 0x56u, 0x41u, 0x55u, 0x41u, 0x54u,
    0x56u, 0x57u, 0x55u, 0x53u, 0x48u, 0x81u, 0xECu, 0xE8u,
    0x04u, 0x00u, 0x00u,
};

// Package manifest schemas and limits.
inline constexpr std::string_view kEngineAliasesSchemaV1 = "vise.engine_aliases.v1";
inline constexpr std::string_view kBootStorageSchemaV1 = "vise.boot_storage.v1";
inline constexpr std::size_t kVehicleAudioMaxManifestBytes = 256u * 1024u;
inline constexpr std::size_t kVehicleAudioMaxAliases = 2048u;
inline constexpr std::size_t kVehicleAudioMaxBootRules = 2048u;
inline constexpr std::size_t kVehicleAudioMaxMutedVehicles = 512u;

// Case-insensitive MurmurHash3_x64_128 low64 (matches CModelInfo+0x60).
[[nodiscard]] uint64_t vehicle_model_hash64(std::string_view text) noexcept;
// Case-insensitive JOAAT32 (matches audVehicleAudioEntity+0x62C).
[[nodiscard]] uint32_t vehicle_sound_joaat32(std::string_view text) noexcept;

// Parses a model identifier: accepts 0x... hex hash or model name -> Murmur3 low64.
[[nodiscard]] bool parse_model_key64(std::string_view text, uint64_t& out_hash) noexcept;
// Parses a 32-bit sound/layout identifier: accepts 0x... hex or string -> JOAAT32.
[[nodiscard]] bool parse_sound_key32(std::string_view text, uint32_t& out_hash) noexcept;

// Game function table (populated by attach_game_image or by unit tests).
struct VehicleAudioGame {
    void* (*resolve_vehicle)(const void* handle16) = nullptr;
    void* (*get_lock_record)(uint32_t entity_id) = nullptr;
    int32_t (*get_door_entry_index)(void* entity, int32_t entry_index) = nullptr;
    void* alias_call_site = nullptr;
    void* mute_entry_site = nullptr;
};

using VehicleAudioFaultFn = void (*)(const char* step, const void* target,
                                     const FaultReport& report) noexcept;

struct VehicleAudioScanIssue {
    std::string source;
    std::string reason;
    bool is_conflict = false;
};

struct VehicleAudioScanResult {
    std::size_t loaded_aliases = 0u;
    std::size_t duplicate_aliases = 0u;
    std::size_t loaded_boot_rules = 0u;
    std::size_t duplicate_boot_rules = 0u;
    std::vector<VehicleAudioScanIssue> issues;
};

struct BootStorageRule {
    uint64_t model_hash64 = 0u;
    uint32_t layout_hash = 0u; // 0 = kDefaultSedanBootLayout
    bool enabled = true;
};

// Pure-logic boot storage mutation on a resolved CVehicle* (portable, unit-testable).
[[nodiscard]] vise_status_t apply_boot_storage_entity(const VehicleAudioGame& game,
                                                      void* vehicle_entity,
                                                      bool enabled,
                                                      uint32_t layout_hash) noexcept;

// Pure-logic boot storage query on a resolved CVehicle* (portable, unit-testable).
[[nodiscard]] vise_status_t query_boot_storage_entity(const VehicleAudioGame& game,
                                                      void* vehicle_entity,
                                                      bool& out_enabled,
                                                      uint32_t& out_layout_hash) noexcept;

class VehicleAudioManager {
public:
    VehicleAudioManager() noexcept;
    ~VehicleAudioManager() noexcept;

    VehicleAudioManager(const VehicleAudioManager&) = delete;
    VehicleAudioManager& operator=(const VehicleAudioManager&) = delete;

    // Verifies 1.0.2.1 sites independently. Returns true if at least one
    // capability matched (gracefully degrades if a build differs).
    bool attach_game_image(uintptr_t image_base, std::size_t image_size,
                           uint32_t coff_timestamp,
                           bool (*thread_ready)() noexcept = nullptr,
                           VehicleAudioFaultFn on_fault = nullptr,
                           std::string* out_summary = nullptr);

    // Test-only binding with fake callbacks and capability bitmask (no real hooks).
    void attach_test_game(const VehicleAudioGame& game, uint32_t caps_mask,
                          bool (*thread_ready)() noexcept = nullptr,
                          VehicleAudioFaultFn on_fault = nullptr) noexcept;

    // Scans active packages (`packages/<id>/audio/engine_aliases.json` and
    // `packages/<id>/vehicle/boot_storage.json`, in `(load_order, id)` order)
    // plus optional loose `mods/audio/engine_aliases.json` and
    // `mods/vehicle/boot_storage.json` fallbacks.
    VehicleAudioScanResult scan_and_load(const std::filesystem::path& runner_root,
                                         const std::filesystem::path& packages_dir);

    // Explicitly arm the engine alias CallHook if aliases or declarative boot rules
    // are active. Safe to call repeatedly; idempotent.
    bool ensure_alias_hook(std::string* out_error = nullptr);
    // Explicitly arm the per-vehicle stock engine mute JumpHook. Idempotent.
    bool ensure_mute_hook(std::string* out_error = nullptr);

    // Drains pending declarative boot-storage vehicle spawns on the script thread.
    void on_script_tick() noexcept;

    // Uninstalls live hooks and resets game pointers (safe on core shutdown).
    void detach() noexcept;

    // Reset all state (used by tests).
    void reset_for_tests() noexcept;

    // Capability and hook inspection.
    [[nodiscard]] uint32_t capabilities() const noexcept;
    [[nodiscard]] uint32_t hooks_mask() const noexcept;
    [[nodiscard]] bool is_available() const noexcept { return capabilities() != 0u; }

    // Core operations backing the C ABI and built-in natives.
    [[nodiscard]] vise_status_t set_boot_storage(uint64_t guid_lo, uint64_t guid_hi,
                                                 bool enabled, uint32_t layout_hash) noexcept;
    [[nodiscard]] vise_status_t get_boot_storage(uint64_t guid_lo, uint64_t guid_hi,
                                                 int32_t* out_enabled,
                                                 uint32_t* out_layout_hash) noexcept;
    [[nodiscard]] vise_status_t set_model_boot_storage(uint64_t owner_tag, uint64_t model_hash64,
                                                       bool enabled, uint32_t layout_hash);
    [[nodiscard]] vise_status_t clear_model_boot_storage(uint64_t owner_tag,
                                                         uint64_t model_hash64);

    [[nodiscard]] vise_status_t set_engine_sound_alias(uint64_t owner_tag,
                                                       uint64_t addon_model_hash64,
                                                       uint32_t stock_sound_joaat32);
    [[nodiscard]] vise_status_t clear_engine_sound_alias(uint64_t owner_tag,
                                                         uint64_t addon_model_hash64);
    [[nodiscard]] vise_status_t get_engine_sound_alias(uint64_t addon_model_hash64,
                                                       uint32_t* out_stock_sound_joaat32) const noexcept;

    [[nodiscard]] vise_status_t set_stock_engine_muted(uint64_t owner_tag,
                                                       uint64_t guid_lo, uint64_t guid_hi,
                                                       bool muted);
    [[nodiscard]] vise_status_t is_stock_engine_muted(uint64_t guid_lo, uint64_t guid_hi,
                                                      int32_t* out_muted) const noexcept;

    uint32_t clear_owner(uint64_t owner_tag);
    [[nodiscard]] vise_status_t fill_stats(vise_vehicle_audio_stats_v1* out) const noexcept;

    // Size-tagged C ABI pull helper (`vise_core_get_vehicle_audio_api_v1`).
    int copy_api(void* out_api, uint32_t api_size) noexcept;

    // Pure-logic detour cores (called by the Win64 trampolines AND directly by unit tests).
    void process_engine_audio_lookup(void* audio) noexcept;
    bool should_mute_engine_slot(void* engine_comp, void* voice_slot,
                                 float& io_target_gain) noexcept;

    // Built-in native entrypoints (VISE::_SET_VEHICLE_*).
    static vise_status_t boot_storage_native(void* user, NativeCallContext& ctx) noexcept;
    static vise_status_t engine_mute_native(void* user, NativeCallContext& ctx) noexcept;
    static vise_status_t engine_alias_native(void* user, NativeCallContext& ctx) noexcept;

private:
    struct AliasEntry {
        uint64_t model_hash64 = 0u;
        uint32_t sound_joaat32 = 0u;
        uint64_t owner_tag = 0u; // 0 = package/declarative
    };
    struct BootRuleEntry {
        uint64_t model_hash64 = 0u;
        uint32_t layout_hash = 0u;
        bool enabled = true;
        uint64_t owner_tag = 0u; // 0 = package/declarative
    };
    struct MuteEntry {
        uint32_t entity_id = 0u;
        uint64_t owner_tag = 0u;
    };
    struct PendingBootSpawn {
        uint32_t entity_id = 0u;
        uint32_t layout_hash = 0u;
        bool enabled = true;
    };

    struct LookupSnapshot {
        // Sorted by model_hash64 for O(log n) lock-free lookup on the audio thread.
        std::vector<std::pair<uint64_t, uint32_t>> aliases;
        std::vector<BootStorageRule> boot_rules;
    };
    struct MuteSnapshot {
        // Sorted unique entity_ids currently muted.
        std::vector<uint32_t> muted_entity_ids;
    };

    void rebuild_lookup_snapshot_locked();
    void rebuild_mute_snapshot_locked();
    void enqueue_pending_boot_spawn(uint32_t entity_id, bool enabled, uint32_t layout_hash) noexcept;
    [[nodiscard]] bool resolve_entity_id(uint64_t guid_lo, uint64_t guid_hi,
                                         uint32_t& out_entity_id,
                                         void** out_entity = nullptr) const noexcept;
    void record_fault(const char* step, const void* target, const FaultReport& report) noexcept;

    mutable std::mutex mutex_{};
    VehicleAudioGame game_{};
    bool (*thread_ready_)() noexcept = nullptr;
    VehicleAudioFaultFn on_fault_ = nullptr;
    bool test_mode_ = false;

    std::atomic<uint32_t> caps_mask_{0u};
    std::atomic<uint32_t> hooks_mask_{0u};
    std::atomic<bool> alias_faulted_{false};
    std::atomic<bool> mute_faulted_{false};
    std::atomic<bool> boot_faulted_{false};
    std::atomic<uint32_t> muted_count_{0u};

    std::vector<AliasEntry> package_aliases_{};
    std::vector<AliasEntry> runtime_aliases_{};
    std::vector<BootRuleEntry> package_boot_rules_{};
    std::vector<BootRuleEntry> runtime_boot_rules_{};
    std::vector<MuteEntry> mutes_{};

    AtomicSharedPtr<const LookupSnapshot> lookup_snapshot_{};
    AtomicSharedPtr<const MuteSnapshot> mute_snapshot_{};

    // Tiny mutex-free ring buffer for audio-thread -> script-thread declarative boot spawns.
    static constexpr std::size_t kPendingBootRingSize = 64u;
    std::array<PendingBootSpawn, kPendingBootRingSize> pending_boot_ring_{};
    std::atomic<uint32_t> pending_boot_head_{0u};
    std::atomic<uint32_t> pending_boot_tail_{0u};

    std::atomic<uint64_t> alias_hits_{0u};
    std::atomic<uint64_t> alias_preserved_{0u};
    std::atomic<uint64_t> muted_calls_{0u};
    std::atomic<uint64_t> boot_storage_applied_{0u};
    std::atomic<uint64_t> faults_{0u};

    CallHook alias_hook_{};
    JumpHook mute_hook_{};
    vise_vehicle_audio_api_v1 api_{};
};

// Process-global singleton used by vise_core.dll and C ABI pull export.
[[nodiscard]] VehicleAudioManager& vehicle_audio() noexcept;

} // namespace vise::core
