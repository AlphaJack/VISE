#pragma once

#include "input_nav.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vise_menu {

[[nodiscard]] inline FilterKeyText translate_filter_key(int vk, bool shift, bool altgr,
                                                        bool caps, HKL layout) noexcept {
    if (!layout) return {};
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        return static_cast<char>('0' + (vk - VK_NUMPAD0));

    BYTE state[256]{};
    if (shift) state[VK_SHIFT] = state[VK_LSHIFT] = 0x80u;
    if (altgr) {
        state[VK_CONTROL] = state[VK_LCONTROL] = 0x80u;
        state[VK_MENU] = state[VK_RMENU] = 0x80u;
    }
    if (caps) state[VK_CAPITAL] = 1u;
    wchar_t text[8]{};
    const auto key = static_cast<UINT>(vk);
    const UINT scan = MapVirtualKeyExW(key, MAPVK_VK_TO_VSC, layout);
    // Keep Windows' dead-key state intact (Win10 1607+).
    const int n = ToUnicodeEx(key, scan, state, text, 8, 0x04u, layout);
    if (n < 0 || n > 8) return {};
    if (!n) return altgr ? FilterKeyText{} : FilterKeyText{fallback_filter_char_us(vk, shift)};
    FilterKeyText out{};
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, n,
                                           out.bytes, static_cast<int>(sizeof out.bytes), nullptr, nullptr);
    if (bytes > 0) out.size = static_cast<std::size_t>(bytes);
    return out;
}

[[nodiscard]] inline FilterKeyText filter_key_text(int vk, bool shift, bool altgr) noexcept {
    // The overlay is not activated. Win+Space changes the game window's
    // input language while the overlay thread can keep its initial one.
    if (vk == VK_SPACE && ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000))
        return {};
    const HWND game = GetForegroundWindow();
    if (!game) return {};
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(game, &pid);
    if (!thread || pid != GetCurrentProcessId()) return {};
    return translate_filter_key(vk, shift, altgr, (GetKeyState(VK_CAPITAL) & 1) != 0,
                                GetKeyboardLayout(thread));
}

} // namespace vise_menu
