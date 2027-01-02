#pragma once

#include <filesystem>
#include <fstream>
#include <string>

namespace vise::launcher {

// Parse a single-line game-dir.txt file used by native runners such as
// LarpSandwich_Native (written by MAKE.cmd beside bin\).
inline std::filesystem::path read_game_dir_txt(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) {
        return {};
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return {};
    }
    std::string line;
    if (!std::getline(in, line)) {
        return {};
    }
    if (line.size() >= 3u && static_cast<unsigned char>(line[0]) == 0xEFu &&
        static_cast<unsigned char>(line[1]) == 0xBBu && static_cast<unsigned char>(line[2]) == 0xBFu) {
        line.erase(0, 3);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    std::size_t first = 0;
    while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) {
        ++first;
    }
    line.erase(0, first);
    if (line.size() >= 2u && line.front() == '"' && line.back() == '"') {
        line = line.substr(1, line.size() - 2);
    }
    if (line.empty()) {
        return {};
    }
    try {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(line.data()), line.size()));
    } catch (...) {
        return {};
    }
}

// Extract a literal [paths] game_dir / game_data_dir string from enginehook.toml,
// victory.toml, or vesper.toml.
inline std::filesystem::path read_toml_game_dir(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) {
        return {};
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return {};
    }
    bool in_paths = false;
    std::string fallback_data_dir;
    std::string line;
    for (int count = 0; count < 512 && std::getline(in, line); ++count) {
        if (count == 0 && line.size() >= 3u && static_cast<unsigned char>(line[0]) == 0xEFu &&
            static_cast<unsigned char>(line[1]) == 0xBBu && static_cast<unsigned char>(line[2]) == 0xBFu) {
            line.erase(0, 3);
        }
        auto trim = [](std::string_view sv) {
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
                sv.remove_prefix(1);
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
                sv.remove_suffix(1);
            return sv;
        };
        std::string_view sv = trim(line);
        if (sv.empty() || sv.front() == '#') continue;
        if (sv.front() == '[') {
            auto close = sv.find(']');
            in_paths = (close != std::string_view::npos && trim(sv.substr(1, close - 1)) == "paths");
            continue;
        }
        if (!in_paths) continue;
        auto eq = sv.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view key = trim(sv.substr(0, eq));
        if (key != "game_dir" && key != "game_data_dir") continue;
        std::string_view val = trim(sv.substr(eq + 1));
        if (val.size() < 2u || (val.front() != '\'' && val.front() != '"')) continue;
        const char quote = val.front();
        std::string parsed;
        bool closed = false;
        for (std::size_t i = 1u; i < val.size(); ++i) {
            if (quote == '"' && val[i] == '\\' && i + 1u < val.size()) {
                ++i;
                parsed.push_back(val[i]);
                continue;
            }
            if (val[i] == quote) {
                closed = true;
                break;
            }
            parsed.push_back(val[i]);
        }
        if (!closed || parsed.empty()) continue;
        try {
            auto p = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(parsed.data()), parsed.size()));
            if (key == "game_dir") return p;
            if (fallback_data_dir.empty()) fallback_data_dir = std::move(parsed);
        } catch (...) {
        }
    }
    if (!fallback_data_dir.empty()) {
        try {
            return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(fallback_data_dir.data()), fallback_data_dir.size()));
        } catch (...) {
        }
    }
    return {};
}

} // namespace vise::launcher

#ifdef _WIN32
#include "vodka_paths.hpp"

namespace vise::launcher {

template <typename Accept>
inline std::filesystem::path find_game_root(const std::filesystem::path& base_dir,
                                            const std::filesystem::path& exe,
                                            Accept accept, std::string& tried) {
    namespace fs = std::filesystem;
    const auto record = [&](const fs::path& path) {
        const auto bytes = path.u8string();
        tried += " ";
        tried.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    const auto probe = [&](const fs::path& dir) -> fs::path {
        if (!dir.is_absolute()) return {};
        for (const auto& candidate : {dir, dir / L"game", dir / L"GTA6", dir / L"content"}) {
            if (accept(candidate)) return candidate;
            record(candidate);
        }
        return {};
    };
    for (const auto* var : {L"VISE_GAME_DIR", L"LARP_GAME_DIR", L"DARNER_GAME_DIR", L"VICTORY_GAME_DIR", L"VICTORY_GAME_EXE"}) {
        fs::path dir = env(var);
        if (_wcsicmp(var, L"VICTORY_GAME_EXE") == 0) dir = dir.parent_path();
        if (auto found = probe(dir); !found.empty()) return found;
    }
    if (auto eh_cfg = env(L"ENGINEHOOK_CONFIG"); !eh_cfg.empty()) {
        const fs::path cfg_path(eh_cfg);
        record(cfg_path);
        if (auto found = probe(read_toml_game_dir(cfg_path)); !found.empty()) return found;
    }
    const fs::path local = env(L"LOCALAPPDATA");
    const fs::path roaming = env(L"APPDATA");
    for (const auto& dir : {exe, exe.parent_path(), base_dir, base_dir.parent_path()}) {
        if (auto found = probe(dir); !found.empty()) return found;
    }
    for (const auto& dir : {base_dir, base_dir.parent_path(), exe, exe.parent_path()}) {
        if (!dir.is_absolute()) continue;
        for (const auto* toml_name : {L"enginehook.toml", L"victory.toml", L"vesper.toml"}) {
            const auto file = dir / toml_name;
            record(file);
            if (auto found = probe(read_toml_game_dir(file)); !found.empty()) return found;
        }
        for (const auto* json_name : {L"launcher.json", L"launcher-config.json"}) {
            const auto file = dir / json_name;
            record(file);
            if (auto found = probe(read_vodka_config(file)); !found.empty()) return found;
        }
    }
    for (const auto& dir : {base_dir, base_dir.parent_path(), exe, exe.parent_path(),
                            local / L"Darner", roaming / L"Darner", local / L"Hustler"}) {
        if (!dir.is_absolute()) continue;
        const auto file = dir / L"game-dir.txt";
        record(file);
        if (auto found = probe(read_game_dir_txt(file)); !found.empty()) return found;
    }
    // Unbranded hosts can also run VODKA or its fork Tequila. Check their
    // settings after runner paths, the running host's own launcher first.
    if (roaming.is_absolute()) {
        const bool tequila_host = host_is_tequila();
        for (const bool tequila : {tequila_host, !tequila_host}) {
            record(roaming / (tequila ? L"app.tequila.launcher/launcher-config.json"
                                      : L"app.skuza.vodka/launcher-config.json"));
            if (auto found = probe(tequila ? tequilaFolder() : vodkaFolder()); !found.empty()) return found;
        }
    }
    for (const auto& dir : {local / L"VODKA", local / L"app.skuza.vodka"}) {
        if (!dir.is_absolute()) continue;
        const auto file = dir / L"launcher-config.json";
        record(file);
        if (auto found = probe(read_vodka_config(file)); !found.empty()) return found;
    }
    std::error_code ec;
    return probe(fs::current_path(ec));
}

} // namespace vise::launcher
#endif
