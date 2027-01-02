#include "pause_input.hpp"

#include <vise/game_input_pad.hpp>
#include <vise/sony_pad.hpp>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <Xinput.h>

#include <array>
#include <cmath>

namespace vise::core {
namespace {
using Input = offline::Core::PauseInput;

Input::GamepadKind classify_sdl_gamepad_type(int sdl_type) noexcept
{
    // SDL_GamepadType: 4=PS3, 5=PS4, 6=PS5; 7=Switch Pro, 8/9/10=Joy-Con.
    if (sdl_type == 4 || sdl_type == 5 || sdl_type == 6)
        return Input::GamepadKind::playstation;
    if (sdl_type == 7 || sdl_type == 8 || sdl_type == 9 || sdl_type == 10)
        return Input::GamepadKind::nintendo;
    return Input::GamepadKind::xbox;
}

struct SdlSample {
    uint32_t buttons = 0;
    Input::GamepadKind kind = Input::GamepadKind::xbox;
    bool connected = false;
};

// Read already-opened gamepads from the host's SDL3 instance under SDL's joystick lock.
// Never call SDL_OpenGamepad / SDL_CloseGamepad from the DX12 Present thread: opening or
// closing controllers off the main thread races with SDL3 hot-plug on wireless connect.
SdlSample sdl_sample() noexcept
{
    SdlSample out{};
    const HMODULE module = GetModuleHandleW(L"SDL3.dll");
    if (!module)
        return out;

    using WasInitFn = uint32_t (*)(uint32_t);
    using LockFn = void (*)();
    using ListFn = uint32_t* (*)(int*);
    using LookupFn = void* (*)(uint32_t);
    using ConnectedFn = bool (*)(void*);
    using ButtonFn = bool (*)(void*, int);
    using AxisFn = int16_t (*)(void*, int);
    using TypeFn = int (*)(void*);
    using IsVirtualFn = bool (*)(uint32_t);
    using FreeFn = void (*)(void*);

    struct SdlApi {
        HMODULE mod = nullptr;
        WasInitFn was_init = nullptr;
        LockFn lock = nullptr;
        LockFn unlock = nullptr;
        ListFn list = nullptr;
        LookupFn lookup = nullptr;
        ConnectedFn connected = nullptr;
        ButtonFn button = nullptr;
        AxisFn axis = nullptr;
        TypeFn get_type = nullptr;
        IsVirtualFn is_virtual = nullptr;
        FreeFn release = nullptr;
    };
    static SdlApi api{};
    if (api.mod != module) {
        api = SdlApi{};
        api.mod = module;
        api.was_init = reinterpret_cast<WasInitFn>(GetProcAddress(module, "SDL_WasInit"));
        api.lock = reinterpret_cast<LockFn>(GetProcAddress(module, "SDL_LockJoysticks"));
        api.unlock = reinterpret_cast<LockFn>(GetProcAddress(module, "SDL_UnlockJoysticks"));
        api.list = reinterpret_cast<ListFn>(GetProcAddress(module, "SDL_GetGamepads"));
        api.lookup = reinterpret_cast<LookupFn>(GetProcAddress(module, "SDL_GetGamepadFromID"));
        api.connected = reinterpret_cast<ConnectedFn>(GetProcAddress(module, "SDL_GamepadConnected"));
        api.button = reinterpret_cast<ButtonFn>(GetProcAddress(module, "SDL_GetGamepadButton"));
        api.axis = reinterpret_cast<AxisFn>(GetProcAddress(module, "SDL_GetGamepadAxis"));
        api.get_type = reinterpret_cast<TypeFn>(GetProcAddress(module, "SDL_GetGamepadType"));
        api.is_virtual = reinterpret_cast<IsVirtualFn>(GetProcAddress(module, "SDL_IsJoystickVirtual"));
        api.release = reinterpret_cast<FreeFn>(GetProcAddress(module, "SDL_free"));
    }
    if (!api.was_init || !api.lock || !api.unlock || !api.list || !api.lookup ||
        !api.button || !api.axis || !api.release) {
        return out;
    }

    constexpr uint32_t kSdlInitGamepad = 0x00002000u;
    if ((api.was_init(kSdlInitGamepad) & kSdlInitGamepad) == 0u)
        return out;

    api.lock();
    struct UnlockGuard {
        LockFn fn;
        ~UnlockGuard() { fn(); }
    } guard{api.unlock};

    int count = 0;
    auto* ids = api.list(&count);
    if (!ids)
        return out;
    static uint32_t last_active_id = 0;
    static Input::GamepadKind last_active_kind = Input::GamepadKind::xbox;
    bool last_active_connected = false;
    bool have_fallback_kind = false;
    Input::GamepadKind fallback_kind = Input::GamepadKind::xbox;

    for (int i = 0; i < count; ++i) {
        const uint32_t id = ids[i];
        if (id == 0u || (api.is_virtual && api.is_virtual(id)))
            continue;
        void* pad = api.lookup(id);
        if (!pad || (api.connected && !api.connected(pad)))
            continue;
        out.connected = true;
        uint32_t pad_bits = 0;
        // SDL_GamepadButton: 0=SOUTH, 1=EAST, 9=LB, 10=RB, 11=UP, 12=DOWN, 13=LEFT, 14=RIGHT.
        const auto lx = api.axis(pad, 0);
        const auto ly = api.axis(pad, 1);
        if (api.button(pad, 11) || ly < -14000) pad_bits |= Input::up;
        if (api.button(pad, 12) || ly > 14000) pad_bits |= Input::down;
        if (api.button(pad, 13) || lx < -14000) pad_bits |= Input::left;
        if (api.button(pad, 14) || lx > 14000) pad_bits |= Input::right;
        if (api.button(pad, 9)) pad_bits |= Input::lb;
        if (api.button(pad, 10)) pad_bits |= Input::rb;
        if (api.button(pad, 0)) pad_bits |= Input::accept;
        if (api.button(pad, 1)) pad_bits |= Input::back;
        if (api.get_type) {
            const auto kind = classify_sdl_gamepad_type(api.get_type(pad));
            if (!have_fallback_kind) {
                fallback_kind = kind;
                have_fallback_kind = true;
            }
            if (id == last_active_id && last_active_id != 0) {
                last_active_connected = true;
                last_active_kind = kind;
            }
            if (pad_bits != 0) {
                last_active_id = id;
                last_active_kind = kind;
                last_active_connected = true;
            }
        }
        out.buttons |= pad_bits;
    }
    if (last_active_connected) {
        out.kind = last_active_kind;
    } else {
        last_active_id = 0;
        if (have_fallback_kind)
            out.kind = fallback_kind;
    }
    api.release(ids);
    return out;
}
} // namespace

void apply_sony_pause_input(Input& input) noexcept
{
    // An idle XInput or SDL device (including a virtual pad) can coexist with
    // a DualSense that the runner exposes only through native HID.
    if (input.pad != 0)
        return;

    SonyPadState sony{};
    if (!read_sony_pad(sony))
        return;

    uint32_t sb = 0u;
    if ((sony.buttons & XINPUT_GAMEPAD_DPAD_UP) || sony.left_y > 14000) sb |= Input::up;
    if ((sony.buttons & XINPUT_GAMEPAD_DPAD_DOWN) || sony.left_y < -14000) sb |= Input::down;
    if ((sony.buttons & XINPUT_GAMEPAD_DPAD_LEFT) || sony.left_x < -14000) sb |= Input::left;
    if ((sony.buttons & XINPUT_GAMEPAD_DPAD_RIGHT) || sony.left_x > 14000) sb |= Input::right;
    if (sony.buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) sb |= Input::lb;
    if (sony.buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) sb |= Input::rb;
    if (sony.buttons & XINPUT_GAMEPAD_A) sb |= Input::accept;
    if (sony.buttons & XINPUT_GAMEPAD_B) sb |= Input::back;

    // Keep the existing button prompts when both sources are idle.
    if (sb != 0 || !input.pad_connected) {
        input.pad_connected = true;
        input.pad_kind = Input::GamepadKind::playstation;
        input.pad = sb;
    }
}

offline::Core::PauseInput sample_pause_input(const vise_draw_api_v1& draw,
                                             uint64_t image_base) noexcept
{
    Input input{};
    const HWND window = GetForegroundWindow();
    DWORD pid = 0;
    if (!window || !GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId())
        return input;

    // Poll XInput directly for Xbox controllers with a 2-second empty-slot cooldown so
    // connected Xbox pads read live hardware state (especially quick LB/RB bumper taps)
    // without SDL3 event-pump lag, while disconnected slots never stall the Present thread.
    uint32_t xi_buttons = 0;
    bool xi_connected = false;
    {
        static std::array<uint64_t, XUSER_MAX_COUNT> next_probe_ms{};
        const uint64_t now_ms = GetTickCount64();
        for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index) {
            if (next_probe_ms[index] != 0 && now_ms < next_probe_ms[index])
                continue;
            XINPUT_STATE state{};
            if (XInputGetState(index, &state) != ERROR_SUCCESS) {
                next_probe_ms[index] = now_ms + 2000u;
                continue;
            }
            next_probe_ms[index] = 0;
            xi_connected = true;
            const auto& pad = state.Gamepad;
            if ((pad.wButtons & XINPUT_GAMEPAD_DPAD_UP) || pad.sThumbLY > 14000)
                xi_buttons |= Input::up;
            if ((pad.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) || pad.sThumbLY < -14000)
                xi_buttons |= Input::down;
            if ((pad.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) || pad.sThumbLX < -14000)
                xi_buttons |= Input::left;
            if ((pad.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) || pad.sThumbLX > 14000)
                xi_buttons |= Input::right;
            if (pad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) xi_buttons |= Input::lb;
            if (pad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) xi_buttons |= Input::rb;
            if (pad.wButtons & XINPUT_GAMEPAD_A) xi_buttons |= Input::accept;
            if (pad.wButtons & XINPUT_GAMEPAD_B) xi_buttons |= Input::back;
        }
    }

    const SdlSample sdl = sdl_sample();
    if (xi_connected && sdl.connected) {
        input.pad_connected = true;
        input.pad = xi_buttons | sdl.buttons;
        if (sdl.kind != Input::GamepadKind::xbox && (sdl.buttons != 0 || xi_buttons == 0))
            input.pad_kind = sdl.kind;
        else
            input.pad_kind = Input::GamepadKind::xbox;
    } else if (xi_connected) {
        input.pad_connected = true;
        input.pad = xi_buttons;
        input.pad_kind = Input::GamepadKind::xbox;
    } else if (sdl.connected) {
        input.pad = sdl.buttons;
        input.pad_kind = sdl.kind;
        input.pad_connected = true;
    }

    apply_sony_pause_input(input);
    if (!input.pad_connected && image_base != 0u) {
        GameInputPadState gi{};
        if (read_game_input_pad(image_base, gi) && gi.connected) {
            input.pad_connected = true;
            input.pad_kind = Input::GamepadKind::xbox;
            uint32_t gb = 0u;
            const float lx = std::isfinite(gi.left_x) ? gi.left_x : 0.0f;
            const float ly = std::isfinite(gi.left_y) ? gi.left_y : 0.0f;
            if ((gi.buttons & 0x0040u) != 0u || ly > 0.45f) gb |= Input::up;
            if ((gi.buttons & 0x0080u) != 0u || ly < -0.45f) gb |= Input::down;
            if ((gi.buttons & 0x0100u) != 0u || lx < -0.45f) gb |= Input::left;
            if ((gi.buttons & 0x0200u) != 0u || lx > 0.45f) gb |= Input::right;
            if ((gi.buttons & 0x0400u) != 0u) gb |= Input::lb;
            if ((gi.buttons & 0x0800u) != 0u) gb |= Input::rb;
            if ((gi.buttons & 0x0004u) != 0u) gb |= Input::accept;
            if ((gi.buttons & 0x0008u) != 0u) gb |= Input::back;
            input.pad = gb;
        }
    }
    const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (down(VK_UP) || down('W')) input.held |= Input::up;
    if (down(VK_DOWN) || down('S')) input.held |= Input::down;
    if (down(VK_LEFT) || down('A')) input.held |= Input::left;
    if (down(VK_RIGHT) || down('D')) input.held |= Input::right;
    if (down('Q')) input.held |= Input::lb;
    if (down('E')) input.held |= Input::rb;
    if (down(VK_RETURN) || down(VK_SPACE)) input.held |= Input::accept;
    if (down(VK_ESCAPE) || down(VK_BACK) || down(VK_RBUTTON)) input.held |= Input::back;
    if (down(VK_LBUTTON)) input.held |= Input::click;
    POINT point{};
    RECT rect{};
    if (GetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &rect) &&
        rect.right > 0 && rect.bottom > 0) {
        input.x = static_cast<float>(point.x) * draw.viewport_width / static_cast<float>(rect.right);
        input.y = static_cast<float>(point.y) * draw.viewport_height / static_cast<float>(rect.bottom);
    }
    return input;
}
} // namespace vise::core
#endif
