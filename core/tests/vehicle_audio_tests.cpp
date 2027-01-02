#include <vise/vehicle_audio.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void fail(const char* expr, int line)
{
    std::fprintf(stderr, "FAIL vehicle_audio_tests.cpp:%d: %s\n", line, expr);
    ++g_failures;
}

#define CHECK(expr)                \
    do {                           \
        if (!(expr))               \
            fail(#expr, __LINE__); \
    } while (0)

struct FakeModelInfo {
    std::array<uint8_t, 0x400> bytes{};

    void set_hash64(uint64_t h) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kModelInfoHash64Offset, &h, sizeof(h));
    }
    void set_boot_layout(uint32_t h) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kModelInfoBootLayoutOffset, &h, sizeof(h));
    }
    [[nodiscard]] uint32_t boot_layout() const noexcept
    {
        uint32_t v = 0u;
        std::memcpy(&v, bytes.data() + vise::core::kModelInfoBootLayoutOffset, sizeof(v));
        return v;
    }
};

struct FakeLockRecord {
    std::array<uint8_t, 0x40> bytes{};

    uint32_t loadout() const noexcept
    {
        uint32_t v = 0u;
        std::memcpy(&v, bytes.data() + vise::core::kLockRecordLoadoutOffset, sizeof(v));
        return v;
    }
    uint32_t storage() const noexcept
    {
        uint32_t v = 0u;
        std::memcpy(&v, bytes.data() + vise::core::kLockRecordStorageOffset, sizeof(v));
        return v;
    }
    void set_loadout(uint32_t v) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kLockRecordLoadoutOffset, &v, sizeof(v));
    }
    void set_storage(uint32_t v) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kLockRecordStorageOffset, &v, sizeof(v));
    }
};

struct FakeVehicle {
    std::array<uint8_t, 0x100> bytes{};
    FakeLockRecord lock{};
    FakeModelInfo model_info{};
    int32_t boot_door_index = 9;
    bool has_lock = true;

    void init(uint32_t entity_id, uint64_t model_hash64, uint32_t initial_layout = 0u) noexcept
    {
        bytes.fill(0u);
        void* mi_ptr = model_info.bytes.data();
        std::memcpy(bytes.data() + vise::core::kVehModelInfoOffset, &mi_ptr, sizeof(mi_ptr));
        std::memcpy(bytes.data() + vise::core::kVehEntityIdOffset, &entity_id, sizeof(entity_id));
        model_info.set_hash64(model_hash64);
        model_info.set_boot_layout(initial_layout);
        lock.set_loadout(0u);
        lock.set_storage(vise::core::kLockRecordNoStorageBit);
    }
};

struct FakeAudVehicleEntity {
    std::array<uint8_t, 0x700> bytes{};

    void set_vehicle(FakeVehicle* veh) noexcept
    {
        void* ptr = veh ? veh->bytes.data() : nullptr;
        std::memcpy(bytes.data() + vise::core::kAudVehicleEntityOffset, &ptr, sizeof(ptr));
    }
    void set_sound_override(uint32_t id) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kAudVehicleOverrideSoundIdOffset, &id, sizeof(id));
    }
    [[nodiscard]] uint32_t sound_override() const noexcept
    {
        uint32_t v = 0u;
        std::memcpy(&v, bytes.data() + vise::core::kAudVehicleOverrideSoundIdOffset, sizeof(v));
        return v;
    }
};

struct FakeEngineComp {
    std::array<uint8_t, 0x80> bytes{};
    void set_audio_entity(FakeAudVehicleEntity* aud) noexcept
    {
        void* ptr = aud ? aud->bytes.data() : nullptr;
        std::memcpy(bytes.data() + vise::core::kEngineCompAudioEntityOffset, &ptr, sizeof(ptr));
    }
};

struct FakeVoiceSlot {
    std::array<uint8_t, 0x80> bytes{};
    void set_current_gain(float g) noexcept
    {
        std::memcpy(bytes.data() + vise::core::kEngineVoiceSlotCurrentGainOffset, &g, sizeof(g));
    }
    [[nodiscard]] float current_gain() const noexcept
    {
        float g = 0.0f;
        std::memcpy(&g, bytes.data() + vise::core::kEngineVoiceSlotCurrentGainOffset, sizeof(g));
        return g;
    }
};

// Fake game registry for callbacks.
FakeVehicle* g_veh_table[4]{};
uint64_t g_veh_guids[4]{};
bool g_thread_ready = true;

void* fake_resolve_vehicle(const void* handle16)
{
    uint64_t lo = 0u;
    std::memcpy(&lo, handle16, sizeof(lo));
    for (int i = 0; i < 4; ++i) {
        if (g_veh_table[i] != nullptr && g_veh_guids[i] == lo)
            return g_veh_table[i]->bytes.data();
    }
    return nullptr;
}

void* fake_get_lock_record(uint32_t entity_id)
{
    for (int i = 0; i < 4; ++i) {
        if (g_veh_table[i] == nullptr)
            continue;
        uint32_t id = 0u;
        std::memcpy(&id, g_veh_table[i]->bytes.data() + vise::core::kVehEntityIdOffset, sizeof(id));
        if (id == entity_id)
            return g_veh_table[i]->has_lock ? g_veh_table[i]->lock.bytes.data() : nullptr;
    }
    return nullptr;
}

int32_t fake_get_door_entry_index(void* entity, int32_t entry_index)
{
    if (entry_index != vise::core::kBootDoorEntryIndex)
        return -1;
    for (int i = 0; i < 4; ++i) {
        if (g_veh_table[i] != nullptr && g_veh_table[i]->bytes.data() == entity)
            return g_veh_table[i]->boot_door_index;
    }
    return -1;
}

bool fake_thread_ready() noexcept
{
    return g_thread_ready;
}

void write_text(const std::filesystem::path& path, const std::string& content)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void test_hashing_and_parsing()
{
    CHECK(vise::core::vehicle_model_hash64("forge_kestrel") == 0xb9b296cd940e3afeULL);
    CHECK(vise::core::vehicle_model_hash64("FORGE_KESTREL") == 0xb9b296cd940e3afeULL);
    CHECK(vise::core::vehicle_sound_joaat32("sultanrs") ==
          vise::core::vehicle_sound_joaat32("SULTANRS"));
    CHECK(vise::core::vehicle_sound_joaat32("sultanrs") != 0u);

    uint64_t h64 = 0u;
    CHECK(vise::core::parse_model_key64("forge_kestrel", h64) && h64 == 0xb9b296cd940e3afeULL);
    CHECK(vise::core::parse_model_key64("0xB9B296CD940E3AFE", h64) && h64 == 0xb9b296cd940e3afeULL);
    CHECK(!vise::core::parse_model_key64("", h64));
    CHECK(!vise::core::parse_model_key64("0x0", h64));
    CHECK(!vise::core::parse_model_key64("0xGGGG", h64));

    uint32_t h32 = 0u;
    CHECK(vise::core::parse_sound_key32("0x92FF53C0", h32) && h32 == 0x92FF53C0u);
    CHECK(vise::core::parse_sound_key32("comet2", h32) &&
          h32 == vise::core::vehicle_sound_joaat32("comet2"));
    CHECK(!vise::core::parse_sound_key32("", h32));
    CHECK(!vise::core::parse_sound_key32("0x100000000", h32));
}

void test_boot_storage_783()
{
    vise::core::VehicleAudioManager mgr;
    FakeVehicle veh1{};
    FakeVehicle veh2{};
    veh1.init(0x40001u, vise::core::vehicle_model_hash64("subaru_wrx"), 0u);
    veh2.init(0x40002u, vise::core::vehicle_model_hash64("custom_bike"), 0u);
    veh2.boot_door_index = -1; // no boot door

    g_veh_table[0] = &veh1;
    g_veh_guids[0] = 0x1001u;
    g_veh_table[1] = &veh2;
    g_veh_guids[1] = 0x1002u;
    g_veh_table[2] = nullptr;
    g_veh_table[3] = nullptr;
    g_thread_ready = true;

    vise::core::VehicleAudioGame game{};
    game.resolve_vehicle = &fake_resolve_vehicle;
    game.get_lock_record = &fake_get_lock_record;
    game.get_door_entry_index = &fake_get_door_entry_index;
    mgr.attach_test_game(game, VISE_VEH_AUDIO_CAP_BOOT_STORAGE, &fake_thread_ready);

    // Enable with default sedan layout: sets +0x14 bit 0x20000, +0x18 bits 0x2008, clears 0x20,
    // and populates model_info+0x36C with 0x92FF53C0 because boot door exists.
    CHECK(mgr.set_boot_storage(0x1001u, 0u, true, 0u) == VISE_OK);
    CHECK((veh1.lock.loadout() & 0x20000u) == 0x20000u);
    CHECK((veh1.lock.storage() & (0x2000u | 0x8u)) == (0x2000u | 0x8u));
    CHECK((veh1.lock.storage() & 0x20u) == 0u);
    CHECK(veh1.model_info.boot_layout() == vise::core::kDefaultSedanBootLayout);

    int32_t enabled = 0;
    uint32_t layout = 0u;
    CHECK(mgr.get_boot_storage(0x1001u, 0u, &enabled, &layout) == VISE_OK);
    CHECK(enabled == 1);
    CHECK(layout == vise::core::kDefaultSedanBootLayout);

    // Calling again with a different layout does NOT clobber non-zero CVehicleModelInfo+0x36C.
    CHECK(mgr.set_boot_storage(0x1001u, 0u, true, 0x12345678u) == VISE_OK);
    CHECK(veh1.model_info.boot_layout() == vise::core::kDefaultSedanBootLayout);

    // Disabling clears loadout/storage bits and sets no-storage bit, while preserving shared layout.
    CHECK(mgr.set_boot_storage(0x1001u, 0u, false, 0u) == VISE_OK);
    CHECK((veh1.lock.loadout() & 0x20000u) == 0u);
    CHECK((veh1.lock.storage() & (0x2000u | 0x8u)) == 0u);
    CHECK((veh1.lock.storage() & 0x20u) == 0x20u);
    CHECK(veh1.model_info.boot_layout() == vise::core::kDefaultSedanBootLayout);

    CHECK(mgr.get_boot_storage(0x1001u, 0u, &enabled, &layout) == VISE_OK);
    CHECK(enabled == 0);

    // Vehicle without boot door: lock bits still set, model_info+0x36C remains 0.
    CHECK(mgr.set_boot_storage(0x1002u, 0u, true, 0u) == VISE_OK);
    CHECK((veh2.lock.loadout() & 0x20000u) == 0x20000u);
    CHECK(veh2.model_info.boot_layout() == 0u);

    // Custom layout when model_info+0x36C starts at 0 and vehicle has boot door.
    veh2.boot_door_index = 9;
    CHECK(mgr.set_boot_storage(0x1002u, 0u, true, 0xAABBCCDDu) == VISE_OK);
    CHECK(veh2.model_info.boot_layout() == 0xAABBCCDDu);

    // Unresolved handle & missing lock record & off-thread rejection.
    CHECK(mgr.set_boot_storage(0x9999u, 0u, true, 0u) == VISE_ERR_NOT_FOUND);
    CHECK(mgr.set_boot_storage(0u, 0u, true, 0u) == VISE_ERR_INVALID_ARG);
    veh1.has_lock = false;
    CHECK(mgr.set_boot_storage(0x1001u, 0u, true, 0u) == VISE_ERR_NOT_FOUND);
    veh1.has_lock = true;
    g_thread_ready = false;
    CHECK(mgr.set_boot_storage(0x1001u, 0u, true, 0u) == VISE_ERR_UNAVAILABLE);
    g_thread_ready = true;
}

void test_engine_alias_and_packages_774()
{
    const auto tmp = std::filesystem::temp_directory_path() /
                     ("vise_veh_audio_test_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto pkg_dir = tmp / "packages";

    // Package A (load_order 10): defines subaru_wrx -> sultanrs, and boot storage for subaru_wrx.
    write_text(pkg_dir / "pkg_a" / "vise.mod.json",
               R"({"schema":"vise.mod.v1","id":"pkg_a","load_order":10})");
    write_text(pkg_dir / "pkg_a" / "audio" / "engine_aliases.json",
               R"({"schema":"vise.engine_aliases.v1","aliases":{"subaru_wrx":"sultanrs","m3_gtr":"comet2"}})");
    write_text(pkg_dir / "pkg_a" / "vehicle" / "boot_storage.json",
               R"({"schema":"vise.boot_storage.v1","models":{"subaru_wrx":true,"custom_van":{"enabled":true,"layout":"0x11223344"}}})");

    // Package B (load_order 20): conflicts on subaru_wrx (loses to pkg_a), adds supra_mk4 -> jester.
    write_text(pkg_dir / "pkg_b" / "vise.mod.json",
               R"({"schema":"vise.mod.v1","id":"pkg_b","load_order":20})");
    write_text(pkg_dir / "pkg_b" / "audio" / "engine_aliases.json",
               R"({"schema":"vise.engine_aliases.v1","aliases":{"subaru_wrx":"banshee","supra_mk4":"jester"}})");

    // Package C (invalid schema): skipped without breaking others.
    write_text(pkg_dir / "pkg_c" / "vise.mod.json",
               R"({"schema":"vise.mod.v1","id":"pkg_c","load_order":30})");
    write_text(pkg_dir / "pkg_c" / "audio" / "engine_aliases.json",
               R"({"schema":"vise.engine_aliases.v99","aliases":{"bad":"comet2"}})");

    vise::core::VehicleAudioManager mgr;
    vise::core::VehicleAudioGame game{};
    game.resolve_vehicle = &fake_resolve_vehicle;
    game.get_lock_record = &fake_get_lock_record;
    game.get_door_entry_index = &fake_get_door_entry_index;
    mgr.attach_test_game(game,
                         VISE_VEH_AUDIO_CAP_BOOT_STORAGE | VISE_VEH_AUDIO_CAP_ENGINE_ALIAS |
                             VISE_VEH_AUDIO_CAP_ENGINE_MUTE,
                         &fake_thread_ready);

    const auto scan = mgr.scan_and_load(tmp, pkg_dir);
    CHECK(scan.loaded_aliases == 3u);
    CHECK(scan.duplicate_aliases == 1u);
    CHECK(scan.loaded_boot_rules == 2u);
    CHECK(scan.duplicate_boot_rules == 0u);
    CHECK(scan.issues.size() == 2u); // 1 duplicate conflict + 1 unsupported schema

    const uint64_t wrx_hash = vise::core::vehicle_model_hash64("subaru_wrx");
    const uint64_t supra_hash = vise::core::vehicle_model_hash64("supra_mk4");
    const uint32_t sultanrs_j = vise::core::vehicle_sound_joaat32("sultanrs");
    const uint32_t jester_j = vise::core::vehicle_sound_joaat32("jester");
    const uint32_t comet2_j = vise::core::vehicle_sound_joaat32("comet2");

    uint32_t resolved = 0u;
    CHECK(mgr.get_engine_sound_alias(wrx_hash, &resolved) == VISE_OK && resolved == sultanrs_j);
    CHECK(mgr.get_engine_sound_alias(supra_hash, &resolved) == VISE_OK && resolved == jester_j);

    // Simulate game calling lookup(audio, spare) with audio+0x62C == 0 -> writes sultanrs_j,
    // populates model_info+0x36C, and queues lock-record boot storage for on_script_tick()!
    FakeVehicle veh{};
    veh.init(0x40055u, wrx_hash, 0u);
    g_veh_table[0] = &veh;
    g_veh_guids[0] = 0x2001u;
    g_veh_table[1] = nullptr;

    FakeAudVehicleEntity aud{};
    aud.set_vehicle(&veh);
    aud.set_sound_override(0u);

    mgr.process_engine_audio_lookup(aud.bytes.data());
    CHECK(aud.sound_override() == sultanrs_j);
    CHECK(veh.model_info.boot_layout() == vise::core::kDefaultSedanBootLayout);

    // Lock record hasn't been touched off-thread; on_script_tick applies it on the script thread.
    CHECK((veh.lock.loadout() & 0x20000u) == 0u);
    mgr.on_script_tick();
    CHECK((veh.lock.loadout() & 0x20000u) == 0x20000u);
    CHECK((veh.lock.storage() & (0x2000u | 0x8u)) == (0x2000u | 0x8u));
    CHECK((veh.lock.storage() & 0x20u) == 0u);

    // Preserve pre-existing non-zero audio+0x62C (engine-swap mod compatibility!).
    aud.set_sound_override(0xDEADBEEFu);
    mgr.process_engine_audio_lookup(aud.bytes.data());
    CHECK(aud.sound_override() == 0xDEADBEEFu);

    // Runtime alias overrides package alias; clearing restores package alias.
    CHECK(mgr.set_engine_sound_alias(42u, wrx_hash, comet2_j) == VISE_OK);
    CHECK(mgr.get_engine_sound_alias(wrx_hash, &resolved) == VISE_OK && resolved == comet2_j);
    aud.set_sound_override(0u);
    mgr.process_engine_audio_lookup(aud.bytes.data());
    CHECK(aud.sound_override() == comet2_j);

    CHECK(mgr.clear_owner(42u) == 1u);
    CHECK(mgr.get_engine_sound_alias(wrx_hash, &resolved) == VISE_OK && resolved == sultanrs_j);

    // Stats reflect hits & preserved counts.
    vise_vehicle_audio_stats_v1 st{};
    st.size = static_cast<uint32_t>(sizeof(st));
    CHECK(mgr.fill_stats(&st) == VISE_OK);
    CHECK(st.alias_hits == 2u);
    CHECK(st.alias_preserved == 1u);
    CHECK(st.engine_aliases == 3u);
    CHECK(st.boot_storage_rules == 2u);
    CHECK(st.boot_storage_applied == 1u);

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

void test_stock_engine_mute_793()
{
    vise::core::VehicleAudioManager mgr;
    FakeVehicle veh_a{};
    FakeVehicle veh_b{};
    veh_a.init(0x40101u, vise::core::vehicle_model_hash64("m3_gtr"));
    veh_b.init(0x40102u, vise::core::vehicle_model_hash64("comet2"));
    g_veh_table[0] = &veh_a;
    g_veh_guids[0] = 0x3001u;
    g_veh_table[1] = &veh_b;
    g_veh_guids[1] = 0x3002u;
    g_thread_ready = true;

    vise::core::VehicleAudioGame game{};
    game.resolve_vehicle = &fake_resolve_vehicle;
    mgr.attach_test_game(game, VISE_VEH_AUDIO_CAP_ENGINE_MUTE, &fake_thread_ready);

    FakeAudVehicleEntity aud_a{};
    FakeAudVehicleEntity aud_b{};
    aud_a.set_vehicle(&veh_a);
    aud_b.set_vehicle(&veh_b);

    FakeEngineComp comp_a{};
    FakeEngineComp comp_b{};
    comp_a.set_audio_entity(&aud_a);
    comp_b.set_audio_entity(&aud_b);

    FakeVoiceSlot slot_a{};
    FakeVoiceSlot slot_b{};
    slot_a.set_current_gain(0.85f);
    slot_b.set_current_gain(0.85f);

    // Before muting: neither vehicle is muted.
    float gain_a = 1.0f;
    float gain_b = 1.0f;
    CHECK(!mgr.should_mute_engine_slot(comp_a.bytes.data(), slot_a.bytes.data(), gain_a));
    CHECK(gain_a == 1.0f);
    CHECK(slot_a.current_gain() == 0.85f);

    // Owner 10 and Owner 20 both mute veh_a (e.g., manual mute + engine_bind).
    CHECK(mgr.set_stock_engine_muted(10u, 0x3001u, 0u, true) == VISE_OK);
    CHECK(mgr.set_stock_engine_muted(20u, 0x3001u, 0u, true) == VISE_OK);

    int32_t muted = 0;
    CHECK(mgr.is_stock_engine_muted(0x3001u, 0u, &muted) == VISE_OK && muted == 1);
    CHECK(mgr.is_stock_engine_muted(0x3002u, 0u, &muted) == VISE_OK && muted == 0);

    // veh_a is silenced (target_gain=0, slot+0x40=0), veh_b stays completely audible!
    gain_a = 0.9f;
    gain_b = 0.9f;
    CHECK(mgr.should_mute_engine_slot(comp_a.bytes.data(), slot_a.bytes.data(), gain_a));
    CHECK(gain_a == 0.0f);
    CHECK(slot_a.current_gain() == 0.0f);

    CHECK(!mgr.should_mute_engine_slot(comp_b.bytes.data(), slot_b.bytes.data(), gain_b));
    CHECK(gain_b == 0.9f);
    CHECK(slot_b.current_gain() == 0.85f);

    // Owner 10 unmutes -> veh_a stays muted because Owner 20 still holds a mute!
    CHECK(mgr.set_stock_engine_muted(10u, 0x3001u, 0u, false) == VISE_OK);
    CHECK(mgr.is_stock_engine_muted(0x3001u, 0u, &muted) == VISE_OK && muted == 1);

    // Owner 20 releases via clear_owner (script unload / engine_unbind) -> veh_a immediately unmutes!
    CHECK(mgr.clear_owner(20u) == 1u);
    CHECK(mgr.is_stock_engine_muted(0x3001u, 0u, &muted) == VISE_OK && muted == 0);

    slot_a.set_current_gain(0.75f);
    gain_a = 0.95f;
    CHECK(!mgr.should_mute_engine_slot(comp_a.bytes.data(), slot_a.bytes.data(), gain_a));
    CHECK(gain_a == 0.95f);
    CHECK(slot_a.current_gain() == 0.75f);
}

void test_c_abi_and_builtins_and_fallback()
{
    vise::core::VehicleAudioManager mgr;

    // Fallback when build/image doesn't match 1.0.2.1: zero crashes, caps == 0.
    std::string summary;
    CHECK(!mgr.attach_game_image(0u, 0u, 0u, nullptr, nullptr, &summary));
    CHECK(mgr.capabilities() == 0u);
    CHECK(!mgr.is_available());
    CHECK(mgr.set_boot_storage(1u, 0u, true, 0u) == VISE_ERR_UNAVAILABLE);
    CHECK(mgr.set_engine_sound_alias(1u, 123u, 456u) == VISE_ERR_UNAVAILABLE);
    CHECK(mgr.set_stock_engine_muted(1u, 1u, 0u, true) == VISE_ERR_UNAVAILABLE);

    // C ABI copy_api size-tagging.
    vise_vehicle_audio_api_v1 api{};
    CHECK(mgr.copy_api(nullptr, sizeof(api)) == 0);
    CHECK(mgr.copy_api(&api, 8u) == 0);
    CHECK(mgr.copy_api(&api, sizeof(api)) == 1);
    CHECK(api.size == sizeof(vise_vehicle_audio_api_v1));
    CHECK(api.version == VISE_VEHICLE_AUDIO_API_VERSION);
    CHECK(api.is_available(api.ctx) == 0);

    // Attach fake game and exercise built-in natives directly.
    FakeVehicle veh{};
    veh.init(0x40201u, vise::core::vehicle_model_hash64("civic_ek9"), 0u);
    g_veh_table[0] = &veh;
    g_veh_guids[0] = 0x5001u;
    g_thread_ready = true;
    vise::core::VehicleAudioGame game{};
    game.resolve_vehicle = &fake_resolve_vehicle;
    game.get_lock_record = &fake_get_lock_record;
    game.get_door_entry_index = &fake_get_door_entry_index;
    mgr.attach_test_game(game,
                         VISE_VEH_AUDIO_CAP_BOOT_STORAGE | VISE_VEH_AUDIO_CAP_ENGINE_ALIAS |
                             VISE_VEH_AUDIO_CAP_ENGINE_MUTE,
                         &fake_thread_ready);

    // VISE::_SET_VEHICLE_BOOT_STORAGE
    {
        vise::core::NativeCallContext ctx{};
        ctx.arg_count = 3u;
        ctx.args[0] = 0x5001u;
        ctx.args[1] = 0u;
        ctx.args[2] = 1u;
        CHECK(vise::core::VehicleAudioManager::boot_storage_native(&mgr, ctx) == VISE_OK);
        CHECK(ctx.return_count == 1u && ctx.returns[0] == 1u);
        CHECK((veh.lock.loadout() & 0x20000u) == 0x20000u);
    }

    // VISE::_SET_VEHICLE_STOCK_ENGINE_MUTED
    {
        vise::core::NativeCallContext ctx{};
        ctx.arg_count = 3u;
        ctx.args[0] = 0x5001u;
        ctx.args[1] = 0u;
        ctx.args[2] = 1u;
        CHECK(vise::core::VehicleAudioManager::engine_mute_native(&mgr, ctx) == VISE_OK);
        CHECK(ctx.return_count == 1u && ctx.returns[0] == 1u);
        int32_t m = 0;
        CHECK(mgr.is_stock_engine_muted(0x5001u, 0u, &m) == VISE_OK && m == 1);
    }

    // VISE::_SET_VEHICLE_ENGINE_SOUND_ALIAS
    {
        const uint64_t h64 = vise::core::vehicle_model_hash64("civic_ek9");
        const uint32_t j32 = vise::core::vehicle_sound_joaat32("blista");
        vise::core::NativeCallContext ctx{};
        ctx.arg_count = 2u;
        ctx.args[0] = h64;
        ctx.args[1] = j32;
        CHECK(vise::core::VehicleAudioManager::engine_alias_native(&mgr, ctx) == VISE_OK);
        CHECK(ctx.return_count == 1u && ctx.returns[0] == 1u);
        uint32_t out = 0u;
        CHECK(mgr.get_engine_sound_alias(h64, &out) == VISE_OK && out == j32);
    }
}

} // namespace

int main()
{
    test_hashing_and_parsing();
    test_boot_storage_783();
    test_engine_alias_and_packages_774();
    test_stock_engine_mute_793();
    test_c_abi_and_builtins_and_fallback();

    if (g_failures != 0) {
        std::fprintf(stderr, "vise_vehicle_audio_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("vise_vehicle_audio_tests: all checks passed");
    return 0;
}
