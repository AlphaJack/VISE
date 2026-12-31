#pragma once

// A VISE root in a temporary folder with a copy of vise_core.dll loaded from it, while
// the test exe stays in the build tree: the layout of runners whose exe is not in the
// VISE root. The core is not bootstrapped, only its module path matters here.

#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

namespace vise_menu_tests {

class TempRoot {
public:
    TempRoot() {
        std::error_code ec;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path(ec) /
                (L"vise-menu-root-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(stamp));
        std::filesystem::create_directories(path_, ec);
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

inline bool write_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    return out.good();
}

inline std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class StagedCore {
public:
    StagedCore() {
        const auto dll = root_.path() / L"vise_core.dll";
        std::error_code ec;
        if (std::filesystem::copy_file(std::filesystem::path(u8"" VISE_MENU_TEST_CORE_DLL), dll, ec)) {
            module_ = LoadLibraryW(dll.c_str());
        }
    }
    ~StagedCore() {
        if (module_ != nullptr) {
            FreeLibrary(module_);
        }
    }
    StagedCore(const StagedCore&) = delete;
    StagedCore& operator=(const StagedCore&) = delete;

    [[nodiscard]] bool loaded() const noexcept { return module_ != nullptr; }
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_.path(); }
    [[nodiscard]] std::filesystem::path ini() const { return root() / L"vise.ini"; }

private:
    TempRoot root_; // Outlives module_, so the folder goes away after the DLL is unloaded.
    HMODULE module_ = nullptr;
};

} // namespace vise_menu_tests
