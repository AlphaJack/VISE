#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vise::console {

// Rolling tick / frame timing monitor for the in-game `perf` command.
class PerfMonitor {
public:
    static constexpr size_t window_size = 240;

    struct Snapshot {
        uint64_t frames = 0;
        double uptime_s = 0.0;
        double last_ms = 0.0;
        double avg_ms = 0.0;
        double p95_ms = 0.0;
        double max_ms = 0.0;
        double fps = 0.0;
        uint64_t hitches_16ms = 0;
        uint64_t severe_33ms = 0;
        uint64_t last_drain_us = 0;
        uint64_t max_drain_us = 0;
        uint64_t last_hud_us = 0;
        uint64_t max_hud_us = 0;
    };

    void record_tick(double dt_seconds);
    void record_drain_us(uint64_t us);
    void record_hud_us(uint64_t us);
    void reset();
    Snapshot snapshot() const;

private:
    mutable std::mutex mutex_;
    double samples_ms_[window_size]{};
    size_t count_ = 0;
    size_t head_ = 0;
    uint64_t frames_ = 0;
    double uptime_s_ = 0.0;
    double last_ms_ = 0.0;
    double max_ms_ = 0.0;
    uint64_t hitches_16ms_ = 0;
    uint64_t severe_33ms_ = 0;
    uint64_t last_drain_us_ = 0;
    uint64_t max_drain_us_ = 0;
    uint64_t last_hud_us_ = 0;
    uint64_t max_hud_us_ = 0;
};

// JSON string escaping (returns content without outer quotes).
std::string json_escape(std::string_view text);

// Scans `packages_dir` with VISE's shared mod_package manifest validator and formats
// console lines for `packages [--all|--active|--disabled|--invalid|--plugins|--verbose]`.
std::vector<std::string> format_packages_report(const std::filesystem::path& packages_dir,
                                                std::string_view args);

// Formats a `perf` command report from rolling monitor stats + captured hitch log lines.
std::vector<std::string> format_perf_report(const PerfMonitor::Snapshot& snap,
                                            std::string_view args,
                                            const std::vector<std::string>& hitch_logs,
                                            uint64_t core_ticks = 0,
                                            std::string_view build = {});

// Formats JSON payloads returned by vise-luau.asi dev bridge exports (or event-bus replies).
std::vector<std::string> format_luau_eval_json(std::string_view json);
std::vector<std::string> format_luau_reload_json(std::string_view json);
std::vector<std::string> format_luau_scripts_json(std::string_view json, std::string_view args = {});

// Parses a `vise.console.register_alias` event payload `{"name":"...","command":"..."}`.
std::optional<std::pair<std::string, std::string>> parse_register_alias_json(std::string_view json);

// Parses a `vise.console.print` event payload (either a JSON string, `{"text":"..."}`,
// `{"message":"..."}`, or raw plain text).
std::string parse_console_print_payload(std::string_view payload);

} // namespace vise::console
