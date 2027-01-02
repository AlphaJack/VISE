# Vehicle Boot Storage & Engine Audio SDK (GTA VI 1.0.2.1)

VISE provides three integrated, fault-guarded vehicle platform capabilities across its **C ABI** (`sdk/include/vise_vehicle_audio.h`), **C++20 built-in natives** (`sdk/include/vise_builtins.hpp`), **Luau stdlib** (`vise.vehicle.*` and `vise.audio.*`), and **declarative package manifests** (`packages/<id>/`):

1. **Add-on Vehicle Boot (Trunk) Storage (#783)** — Enable native boot storage on add-on vehicles without shipping a separate memory-patching `.asi`.
2. **Add-on Vehicle Engine Sound Aliasing (#774)** — Alias add-on vehicle models to a stock vehicle's engine/exhaust sound cooperatively across multiple packages without shipping conflicting `game_common.dat581.rel` overrides.
3. **Per-Vehicle Stock Engine Mute (#793)** — Mute one live vehicle's stock engine/exhaust audio on the fly (no game restart required) while preserving tires, wind, collisions, doors, horn, radio, sirens, and live RPM telemetry for custom `vise.audio.engine_bind` audio mods.

---

## 1. Boot Storage on Add-on Vehicles (#783)

### Luau API

```luau
-- Enable native boot storage on a spawned vehicle (fills sedan layout 0x92FF53C0
-- when the vehicle has a boot door and CVehicleModelInfo+0x36C is 0).
local ok, err = vise.vehicle.set_boot_storage(veh, true)

-- Or specify a custom 32-bit layout hash (uint32, "0x..." hex, or JOAAT string):
local ok2 = vise.vehicle.set_boot_storage(veh, true, "0x92FF53C0")

-- Query current state:
local enabled, layout = vise.vehicle.get_boot_storage(veh)

-- Disable again:
vise.vehicle.set_boot_storage(veh, false)

-- Register a runtime per-model rule (auto-applied when that model spawns):
vise.vehicle.set_model_boot_storage("subaru_wrx", true)
```

### Declarative Package Manifest (`packages/<id>/vehicle/boot_storage.json`)

Packages can declare boot storage per model without any script at all:

```json
{
  "schema": "vise.boot_storage.v1",
  "models": {
    "subaru_wrx": true,
    "custom_van": { "enabled": true, "layout": "0x92FF53C0" }
  }
}
```

Active packages are merged in `(load_order, id)` order (first package wins per model; shadowed duplicates are logged). Model keys accept model name strings (hashed with case-insensitive MurmurHash3_x64_128 low64, matching `CModelInfo+0x60`) or `"0x..."` 64-bit hex literals.

---

## 2. Engine Sound Aliasing for Add-on Models (#774)

### Declarative Package Manifest (`packages/<id>/audio/engine_aliases.json`)

```json
{
  "schema": "vise.engine_aliases.v1",
  "aliases": {
    "subaru_wrx": "sultanrs",
    "0xb9b296cd940e3afe": "comet2"
  }
}
```

- VISE merges every active package's `audio/engine_aliases.json` in `(load_order, id)` order (first package wins per model, with a warning logged naming the winner and loser).
- `vise_core.dll` hooks the vehicle audio lookup call site once (via `CallHook` after verifying the exact 47-byte 1.0.2.1 pattern).
- Only models with `audio + 0x62C == 0` receive the alias; if another engine-swap mod already populated `audio + 0x62C`, VISE leaves it untouched.
- If the game build's pattern does not match 1.0.2.1, VISE logs a warning and falls back gracefully to the stock spare sound.

### Luau Runtime Overrides

```luau
-- Call before spawning the add-on model (overrides any package alias while active;
-- automatically cleared on script reload/unload):
vise.vehicle.set_engine_sound_alias("subaru_wrx", "sultanrs")

-- Inspect effective JOAAT32 engine sound hash:
local sound_hash = vise.vehicle.get_engine_sound_alias("subaru_wrx")

-- Clear runtime override (restores package alias if present):
vise.vehicle.clear_engine_sound_alias("subaru_wrx")
```

---

## 3. Per-Vehicle Stock Engine Mute (#793)

### Integrated with `vise.audio.engine_bind`

Pass `mute_stock_engine = true` directly to `vise.audio.engine_bind(...)`. VISE automatically mutes that vehicle's stock engine/exhaust audio while bound and restores it when `vise.audio.engine_unbind(id)` is called or the script unloads/reloads:

```luau
local bind_id = vise.audio.engine_bind(veh, {
    mute_stock_engine = true,
    volume = 1.0,
    near = 4.0,
    far = 65.0,
    loops = {
        { path = "m3_gtr_idle.opus", rpm = 900 },
        { path = "m3_gtr_mid.opus",  rpm = 3800 },
        { path = "m3_gtr_high.opus", rpm = 7600 },
    },
})

-- Later, unbind stops the custom layers and restores the stock engine sound:
vise.audio.engine_unbind(bind_id)
```

### Standalone Toggle

```luau
-- Available under both vise.audio and vise.vehicle:
vise.audio.set_stock_engine_muted(veh, true)
local muted = vise.audio.is_stock_engine_muted(veh)
vise.audio.set_stock_engine_muted(veh, false)
```

- **Owner-refcounted:** If two binds or scripts mute the same vehicle, it stays muted until every owner unmutes or unloads.
- **No game restart required:** Takes effect on the very next audio tick by routing the muted vehicle's stock engine voice slots through the engine's own voice-shutdown path, leaving tires, wind, collisions, doors, horn, radio, sirens, and live RPM (`VEHICLE::GET_VEHICLE_ENVEFF_SCALE`) completely unaffected.

---

## 4. Public C ABI & Built-in Natives

### C ABI Pull Export (`sdk/include/vise_vehicle_audio.h`)

Native `.asi` plugins can resolve `vise_core_get_vehicle_audio_api_v1` from `vise_core.dll` (or `libvise_core.so`):

```c
#include <vise_vehicle_audio.h>

vise_get_vehicle_audio_api_v1_fn get_api =
    (vise_get_vehicle_audio_api_v1_fn)GetProcAddress(core, "vise_core_get_vehicle_audio_api_v1");

vise_vehicle_audio_api_v1 api = {0};
if (get_api && get_api(&api, sizeof(api)) && api.is_available(api.ctx)) {
    api.set_boot_storage(api.ctx, veh.lo, veh.hi, 1, 0);
    api.set_stock_engine_muted(api.ctx, my_owner_tag, veh.lo, veh.hi, 1);
}
```

### C++20 Built-in Natives (`sdk/include/vise_builtins.hpp`)

| Built-in Native | Hash | Signature |
| --- | --- | --- |
| `VISE::_SET_VEHICLE_BOOT_STORAGE` | `0x56495345424F4F54` (`VISEBOOT`) | `(Vehicle, bool enabled [, u32 layout_hash]) -> bool` |
| `VISE::_SET_VEHICLE_STOCK_ENGINE_MUTED` | `0x56495345454D5554` (`VISEEMUT`) | `(Vehicle, bool muted) -> bool` |
| `VISE::_SET_VEHICLE_ENGINE_SOUND_ALIAS` | `0x5649534545414C53` (`VISEEALS`) | `(u64 model_hash64, u32 stock_joaat32) -> bool` |

---

## 5. Verified GTA VI 1.0.2.1 Binary Assumptions

All sites are verified byte-for-byte against `game_scarlett_master.exe` (COFF timestamp `0x69AA7A22`) before enabling; mismatches degrade gracefully without patching or crashing:

| Symbol / Offset | 1.0.2.1 RVA / Offset | Verification |
| --- | --- | --- |
| `ResolveVehicle(handle16*) -> CVehicle*` | `0x00D35050` | 16-byte prologue check (validates `IsVehicle` `0xF820AAA9`) |
| `GetLockRecord(u32 entity_id) -> LockRecord*` | `0x04EB3780` | 16-byte prologue check (`entity + 0x9C`) |
| `GetDoorEntryIndex(CVehicle*, i32) -> i32` | `0x04ED5A70` | 16-byte prologue check (`idx = 9` for boot door) |
| `CVehicle::m_modelInfo` / `m_ecsHandle` | `+0x20` / `+0x9C` | Ptr to `CVehicleModelInfo*` / u32 ECS entity id |
| `CVehicleModelInfo::m_nameHash64` / `m_bootLayoutHash` | `+0x60` / `+0x36C` | Murmur3 low64 / u32 (`0x92FF53C0` sedan default) |
| `LockRecord::m_loadoutFlags` / `m_storageFlags` | `+0x14` / `+0x18` | Bit `0x20000` / enable `0x2000 \| 0x8`, block `0x20` |
| Engine audio setup & lookup call | `0x00DEF295` (47B) / `0x00DEF2C3` (`E8 -> 0x00DEF480`) | Full 47-byte + 5-byte `CallHook` verification |
| `audVehicleAudioEntity::m_vehicle` / `m_overrideSoundId` | `+0xB0` / `+0x62C` | `CVehicle*` / u32 JOAAT32 (cleared by game after lookup) |
| `audVehicleEngineAudioComponent::UpdateEngineSoundSlot` | `0x051E3290` | 19-byte prologue check; 12-byte non-RIP-relative `JumpHook` |
| `EngineComp::m_audioEntity` / `VoiceSlot::m_currentGain` | `+0x40` / `+0x40` | `audVehicleAudioEntity*` / f32 smoothed voice gain |
