#pragma once

// Finds vise.ini for code that runs in the game process without being handed the
// VISE root: the overlay libraries and vise-menu.asi. vise_core loads
// `<root>/vise.ini`. Its root is the folder its adapter passes, which for every
// shipped adapter is the folder of vise_core.dll. The host exe is usually in that
// folder too, but not always: Tequila Native runs `<root>/native/tequila.exe`.
// vise_core has no export for its root, so a loader that passes a root other than
// the folder of vise_core.dll is not followed here.

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

namespace vise::core {

// The vise.ini beside `core_module`, else the one beside `host_exe`: the first that
// is a regular file. With neither present, the first one whose folder is known, so a
// writer creates the file where vise_core reads it. Pass an empty `core_module` when
// vise_core is not loaded (unit tests, tools). Empty when neither folder is known.
[[nodiscard]] inline std::filesystem::path pick_vise_ini_path(const std::filesystem::path& core_module,
                                                              const std::filesystem::path& host_exe)
{
    std::filesystem::path fallback;
    for (const std::filesystem::path* const module : {&core_module, &host_exe}) {
        const std::filesystem::path folder = module->parent_path();
        if (folder.empty())
            continue;
        std::filesystem::path ini = folder / L"vise.ini";
        std::error_code ec;
        if (std::filesystem::is_regular_file(ini, ec))
            return ini;
        if (fallback.empty())
            fallback = std::move(ini);
    }
    return fallback;
}

// Full path of a loaded module, or of the host exe for nullptr. Empty on failure.
[[nodiscard]] inline std::filesystem::path loaded_module_path(HMODULE module)
{
    // Not limited to MAX_PATH: 32768 is the longest path Windows has.
    for (DWORD capacity = 512u; capacity <= 32768u; capacity *= 2u) {
        std::wstring buffer(capacity, L'\0');
        const DWORD written = GetModuleFileNameW(module, buffer.data(), capacity);
        if (written == 0u)
            return {};
        if (written < capacity) {
            buffer.resize(written);
            return std::filesystem::path(std::move(buffer));
        }
    }
    return {};
}

// The vise.ini to use in this process: the one beside vise_core.dll, which is the one
// vise_core loads, else the one beside the host exe. Empty when neither folder is known.
[[nodiscard]] inline std::filesystem::path find_vise_ini_path() noexcept
{
    try {
        std::filesystem::path core_module;
        if (const HMODULE core = GetModuleHandleW(L"vise_core.dll"))
            core_module = loaded_module_path(core);
        return pick_vise_ini_path(core_module, loaded_module_path(nullptr));
    } catch (...) {
        return {};
    }
}

} // namespace vise::core

#endif // _WIN32
