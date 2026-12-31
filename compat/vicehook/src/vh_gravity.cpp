#include "gravity_signatures.hpp"
// Included by vicehook_dll.cpp. Only bind the verified 1.0.2.1 image.
namespace {
struct GravityCode {
    uintptr_t set, reset, cars, car, strength, pool;
};

template<class T>
bool gravity_read(uintptr_t address, T& value)
{
    return memRead(reinterpret_cast<void*>(address), &value, sizeof(value)) != FALSE;
}

uintptr_t gravity_target(uintptr_t displacement)
{
    int32_t relative{};
    if (!gravity_read(displacement, relative)) return 0;
    return displacement + 4 + static_cast<intptr_t>(relative);
}

bool wrongCode(const GravityCode& code)
{
    return !code.set || !code.reset || !code.cars || !code.car ||
           gravity_target(code.reset + 0x16) != code.set ||
           gravity_target(code.set + 0xC1) != code.cars ||
           gravity_target(code.cars + 0x74) != code.car;
}

GravityCode resolve_gravity()
{
    size_t size{};
    const auto base = reinterpret_cast<uintptr_t>(getGameImage(&size));
    if (!base || size != 0xB06D000 || getGameVersion() != kStoryBuild) return {};
    auto match = [base](const char* signature, uintptr_t rva) -> uintptr_t {
        int hits{};
        auto address = reinterpret_cast<uintptr_t>(patternFind(signature, &hits));
        return hits == 1 && address == base + rva ? address : 0;
    };
    GravityCode code{};
    code.set = match(vh_gravity_signatures::set, 0x59B2640);
    code.reset = match(vh_gravity_signatures::reset, 0x59B2620);
    code.cars = match(vh_gravity_signatures::cars, 0x1CA5040);
    code.car = match(vh_gravity_signatures::car, 0x11D9480);

    if (wrongCode(code)) return {};
    code.strength = gravity_target(code.set + 0x5F);
    code.pool = gravity_target(code.cars + 0xF);
    if (code.strength < base || code.strength > base + size - sizeof(float) ||
        code.pool < base || code.pool > base + size - sizeof(void*)) return {};
    return code;
}

struct GravityState {
    std::mutex mutex;
    GravityCode code{};
    bool scanned = false;
    HMODULE holder = nullptr;
    float requested = 9.8f;
    bool pending = false;
    unsigned faults = 0;
    unsigned waits = 0;
    bool logged = false;
} gravity;

bool gravity_works()
{
    if (!runtime().live_game.load() || !gameStoryKnown()) return false;
    std::lock_guard lock(gravity.mutex);
    if (!gravity.scanned) {
        gravity.code = resolve_gravity();
        gravity.scanned = true;
    }
    return gravity.code.set != 0;
}

bool carsReady(uintptr_t address)
{
    auto* pool = *reinterpret_cast<unsigned char**>(address);
    if (!pool) return false;
    auto* cars = *reinterpret_cast<unsigned char**>(pool);
    const auto stride = *reinterpret_cast<uint32_t*>(pool + 8);
    const auto capacity = *reinterpret_cast<uint32_t*>(pool + 12);
    auto* slots = *reinterpret_cast<uint32_t**>(pool + 0x28);
    const auto mask = *reinterpret_cast<uint32_t*>(pool + 0x30);
    if (capacity > 0x20000 || (capacity && (!cars || !slots || stride <= 0x448))) return false;
    for (size_t i = 0; i < capacity; ++i) {
        if ((~slots[i] & mask) == 0 &&
            (*reinterpret_cast<uint64_t*>(cars + stride * i + 8) & ~15ull) == 0) return false;
    }
    return true;
}

enum class GravityResult { waiting, applied, fault };
GravityResult apply_gravity(const GravityCode& code, float strength)
{
    __try {
        if (!carsReady(code.pool)) return GravityResult::waiting;
        if (strength == 9.8f) {
            reinterpret_cast<void(*)()>(code.reset)();
        } else {
            alignas(16) const float vector[]{0, 0, -strength, 0};
            reinterpret_cast<void(*)(const float*)>(code.set)(vector);
            reinterpret_cast<void(*)(float)>(code.cars)(1.f);
        }
        return GravityResult::applied;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return GravityResult::fault;
    }
}

void gravity_tick()
{
    std::lock_guard lock(gravity.mutex);
    if (!gravity.pending) return;
    switch (apply_gravity(gravity.code, gravity.requested)) {
    case GravityResult::waiting:
        if (++gravity.waits == 600) OutputDebugStringA("ViceHook gravity waiting for car models\n");
        break;
    case GravityResult::fault:
        if (++gravity.faults == 3) {
            gravity.pending = false;
            OutputDebugStringA("ViceHook gravity failed three times\n");
        }
        break;
    case GravityResult::applied:
        gravity.pending = false;
        if (!gravity.logged) OutputDebugStringA("ViceHook gravity applied\n");
        gravity.logged = true;
        break;
    }
}

bool queue_gravity(HMODULE module, float value, bool reset)
{
    std::lock_guard lock(gravity.mutex);
    if (reset && (!gravity.holder || (module && module != gravity.holder))) return false;
    gravity.holder = reset ? nullptr : module;
    gravity.requested = value;
    gravity.pending = true;
    gravity.faults = gravity.waits = 0;
    return true;
}

void gravityDrop(HMODULE module)
{
    if (queue_gravity(module, 9.8f, true) && runtime().script_thread_id == GetCurrentThreadId())
        gravity_tick();
}

void gravity_shutdown()
{
    gravityDrop(nullptr);
    std::lock_guard lock(gravity.mutex);
    gravity.pending = false;
    gravity.code = {};
    gravity.scanned = gravity.logged = false;
}
}

VH_API BOOL gravitySet(HMODULE module, float strength)
{
    if (!module || !(strength >= 1.6f && strength <= 9.8f) ||
        !native_on_script_fiber() || !gravity_works()) return FALSE;
    queue_gravity(module, strength, false);
    gravity_tick();
    return TRUE;
}

VH_API BOOL gravityReset(HMODULE module)
{
    if (!module || !native_on_script_fiber() || !gravity_works() ||
        !queue_gravity(module, 9.8f, true)) return FALSE;
    gravity_tick();
    return TRUE;
}

VH_API float gravityGet(void)
{
    if (!gravity_works()) return 0.f;
    std::lock_guard lock(gravity.mutex);
    float value{};
    return gravity_read(gravity.code.strength, value) ? value : 0.f;
}
