#include "console_diagnostics.hpp"

#include <vise/mod_package.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <sstream>

namespace vise::console {
namespace {

std::string lower_ascii(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::vector<std::string> split_ws(std::string_view text)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n'))
            ++i;
        if (i >= text.size())
            break;
        const size_t start = i;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '\r' && text[i] != '\n')
            ++i;
        out.emplace_back(text.substr(start, i - start));
    }
    return out;
}

std::string fmt_double(double value, int precision = 2)
{
    std::ostringstream os;
    os << std::fixed << std::setprecision(precision) << value;
    return os.str();
}

std::string fmt_bytes(uint64_t bytes)
{
    if (bytes >= 1024ull * 1024ull)
        return fmt_double(static_cast<double>(bytes) / (1024.0 * 1024.0), 2) + " MiB";
    if (bytes >= 1024ull)
        return fmt_double(static_cast<double>(bytes) / 1024.0, 1) + " KiB";
    return std::to_string(bytes) + " B";
}

// Compact JSON serializer for displaying arbitrary `result` values from Luau eval.
std::string stringify_json_value(const mod_package::detail::JsonValue& v, size_t depth = 0)
{
    using Type = mod_package::detail::JsonValue::Type;
    if (depth > 8)
        return "...";
    switch (v.type) {
    case Type::null_value: return "nil";
    case Type::boolean: return v.boolean ? "true" : "false";
    case Type::number: return v.text;
    case Type::string: return "\"" + v.text + "\"";
    case Type::array: {
        std::string out = "[";
        for (size_t i = 0; i < v.array.size(); ++i) {
            if (i > 0)
                out += ", ";
            if (i >= 16) {
                out += "...(" + std::to_string(v.array.size()) + " items)";
                break;
            }
            out += stringify_json_value(v.array[i], depth + 1);
        }
        out += "]";
        return out;
    }
    case Type::object: {
        std::string out = "{";
        for (size_t i = 0; i < v.object.size(); ++i) {
            if (i > 0)
                out += ", ";
            if (i >= 16) {
                out += "...(" + std::to_string(v.object.size()) + " keys)";
                break;
            }
            out += v.object[i].first + "=" + stringify_json_value(v.object[i].second, depth + 1);
        }
        out += "}";
        return out;
    }
    }
    return "nil";
}

uint64_t parse_u64_token(std::string_view text)
{
    uint64_t val = 0;
    for (char c : text) {
        if (c < '0' || c > '9')
            break;
        val = val * 10u + static_cast<uint64_t>(c - '0');
    }
    return val;
}

} // namespace

void PerfMonitor::record_tick(double dt_seconds)
{
    std::lock_guard lock(mutex_);
    ++frames_;
    if (std::isfinite(dt_seconds) && dt_seconds > 0.0) {
        // Clamp absurdly large pauses (e.g. debugger break) for rolling window stability.
        const double clamped_s = std::min(dt_seconds, 10.0);
        uptime_s_ += clamped_s;
        const double ms = clamped_s * 1000.0;
        last_ms_ = ms;
        if (ms > max_ms_)
            max_ms_ = ms;
        if (ms > 16.67)
            ++hitches_16ms_;
        if (ms > 33.33)
            ++severe_33ms_;
        samples_ms_[head_] = ms;
        head_ = (head_ + 1u) % window_size;
        if (count_ < window_size)
            ++count_;
    }
}

void PerfMonitor::record_drain_us(uint64_t us)
{
    std::lock_guard lock(mutex_);
    last_drain_us_ = us;
    if (us > max_drain_us_)
        max_drain_us_ = us;
}

void PerfMonitor::record_hud_us(uint64_t us)
{
    std::lock_guard lock(mutex_);
    last_hud_us_ = us;
    if (us > max_hud_us_)
        max_hud_us_ = us;
}

void PerfMonitor::reset()
{
    std::lock_guard lock(mutex_);
    count_ = 0;
    head_ = 0;
    frames_ = 0;
    uptime_s_ = 0.0;
    last_ms_ = 0.0;
    max_ms_ = 0.0;
    hitches_16ms_ = 0;
    severe_33ms_ = 0;
    last_drain_us_ = 0;
    max_drain_us_ = 0;
    last_hud_us_ = 0;
    max_hud_us_ = 0;
}

PerfMonitor::Snapshot PerfMonitor::snapshot() const
{
    std::lock_guard lock(mutex_);
    Snapshot snap{};
    snap.frames = frames_;
    snap.uptime_s = uptime_s_;
    snap.last_ms = last_ms_;
    snap.max_ms = max_ms_;
    snap.hitches_16ms = hitches_16ms_;
    snap.severe_33ms = severe_33ms_;
    snap.last_drain_us = last_drain_us_;
    snap.max_drain_us = max_drain_us_;
    snap.last_hud_us = last_hud_us_;
    snap.max_hud_us = max_hud_us_;

    if (count_ > 0) {
        std::array<double, window_size> sorted{};
        double sum = 0.0;
        for (size_t i = 0; i < count_; ++i) {
            sorted[i] = samples_ms_[i];
            sum += samples_ms_[i];
        }
        snap.avg_ms = sum / static_cast<double>(count_);
        if (snap.avg_ms > 0.001)
            snap.fps = 1000.0 / snap.avg_ms;
        std::sort(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(count_));
        const size_t p95_idx = std::min(count_ - 1u, (count_ * 95u) / 100u);
        snap.p95_ms = sorted[p95_idx];
    }
    return snap;
}

std::string json_escape(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 8u);
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

std::vector<std::string> format_packages_report(const std::filesystem::path& packages_dir,
                                                std::string_view args)
{
    const auto flags = split_ws(args);
    bool show_active = false;
    bool show_disabled = false;
    bool show_invalid = false;
    bool show_plugins = false;
    bool verbose = false;
    for (const auto& raw : flags) {
        const auto f = lower_ascii(raw);
        if (f == "--all" || f == "-a") {
            show_active = show_disabled = show_invalid = true;
        } else if (f == "--active") {
            show_active = true;
        } else if (f == "--disabled") {
            show_disabled = true;
        } else if (f == "--invalid") {
            show_invalid = true;
        } else if (f == "--plugins") {
            show_plugins = true;
        } else if (f == "--verbose" || f == "-v") {
            verbose = true;
        } else {
            return {"! packages [--all|--active|--disabled|--invalid|--plugins|--verbose]"};
        }
    }
    if (!show_active && !show_disabled && !show_invalid && !show_plugins) {
        show_active = true;
        show_disabled = true;
        show_invalid = true;
    }

    const auto scan = mod_package::scan_packages(packages_dir);
    std::vector<std::string> lines;
    if (!scan.root_error.empty()) {
        lines.push_back("! packages: " + scan.root_error);
        return lines;
    }

    lines.push_back("= packages: " + std::to_string(scan.active.size()) + " active, " +
                    std::to_string(scan.disabled.size()) + " disabled, " +
                    std::to_string(scan.invalid.size()) + " invalid");
    if (verbose)
        lines.push_back("  root: " + mod_package::detail::path_to_utf8(packages_dir));

    if (show_plugins) {
        const auto refs = mod_package::package_plugin_load_list(scan);
        lines.push_back("= package plugins (" + std::to_string(refs.size()) + "):");
        for (const auto& ref : refs) {
            lines.push_back("  [" + std::to_string(ref.load_order) + "] " + ref.package_id +
                            " -> " + ref.relative_path);
        }
        return lines;
    }

    auto append_pkg = [&](std::string_view state, const mod_package::PackageEntry& entry) {
        std::string row = "  [" + std::string(state) + "] " + entry.manifest.id;
        if (!entry.manifest.version.empty())
            row += " v" + entry.manifest.version;
        if (!entry.manifest.name.empty() && entry.manifest.name != entry.manifest.id)
            row += " (\"" + entry.manifest.name + "\")";
        row += " order=" + std::to_string(entry.manifest.load_order);
        if (!entry.manifest.entry.empty())
            row += " entry=" + entry.manifest.entry;
        if (!entry.manifest.plugins.empty())
            row += " plugins=" + std::to_string(entry.manifest.plugins.size());
        if (!entry.manifest.modshop.empty())
            row += " modshop=" + std::to_string(entry.manifest.modshop.size());
        lines.push_back(std::move(row));
        if (verbose)
            lines.push_back("    path: " + mod_package::detail::path_to_utf8(entry.root));
    };

    if (show_active) {
        for (const auto& entry : scan.active)
            append_pkg("active", entry);
    }
    if (show_disabled) {
        for (const auto& entry : scan.disabled)
            append_pkg("disabled", entry);
    }
    if (show_invalid) {
        for (const auto& entry : scan.invalid) {
            const std::string label =
                !entry.id.empty() ? entry.id : mod_package::detail::path_to_utf8(entry.root.filename());
            lines.push_back("  [invalid] " + label + ": " +
                            (entry.error.empty() ? std::string("invalid manifest") : entry.error));
        }
    }
    if (scan.active.empty() && scan.disabled.empty() && scan.invalid.empty())
        lines.push_back("  (no packages found)");
    return lines;
}

std::vector<std::string> format_perf_report(const PerfMonitor::Snapshot& snap,
                                            std::string_view args,
                                            const std::vector<std::string>& hitch_logs,
                                            uint64_t core_ticks,
                                            std::string_view build)
{
    const auto flags = split_ws(args);
    bool show_hitches = false;
    bool show_all = false;
    for (const auto& raw : flags) {
        const auto f = lower_ascii(raw);
        if (f == "--hitches")
            show_hitches = true;
        else if (f == "--all")
            show_all = true;
        else if (f == "--reset")
            continue;
        else
            return {"! perf [--reset|--hitches|--all]"};
    }

    std::vector<std::string> lines;
    std::string header = "= perf: fps=" + fmt_double(snap.fps, 1) +
                         " avg=" + fmt_double(snap.avg_ms, 2) + "ms" +
                         " p95=" + fmt_double(snap.p95_ms, 2) + "ms" +
                         " max=" + fmt_double(snap.max_ms, 2) + "ms";
    if (!build.empty())
        header += " build=" + std::string(build);
    lines.push_back(std::move(header));

    std::string counts = "  ticks=" + std::to_string(snap.frames);
    if (core_ticks != 0)
        counts += " core_ticks=" + std::to_string(core_ticks);
    counts += " uptime=" + fmt_double(snap.uptime_s, 1) + "s" +
              " hitches(>16.7ms)=" + std::to_string(snap.hitches_16ms) +
              " severe(>33.3ms)=" + std::to_string(snap.severe_33ms);
    lines.push_back(std::move(counts));

    lines.push_back("  console: drain=" + std::to_string(snap.last_drain_us) + "us (max " +
                    std::to_string(snap.max_drain_us) + "us)  hud=" +
                    std::to_string(snap.last_hud_us) + "us (max " +
                    std::to_string(snap.max_hud_us) + "us)");

    if (show_hitches || show_all) {
        if (hitch_logs.empty()) {
            lines.push_back("  core hitches: none recorded in console buffer");
        } else {
            lines.push_back("  recent core hitches (" + std::to_string(hitch_logs.size()) + "):");
            for (const auto& h : hitch_logs)
                lines.push_back("    " + h);
        }
    }
    return lines;
}

std::vector<std::string> format_luau_eval_json(std::string_view json)
{
    mod_package::detail::JsonValue root;
    mod_package::detail::JsonReader reader(json);
    if (!reader.parse(root) || root.type != mod_package::detail::JsonValue::Type::object)
        return {"! [luau] malformed eval response"};

    std::vector<std::string> lines;
    const auto* prints = mod_package::detail::member(root, "prints");
    if (prints && prints->type == mod_package::detail::JsonValue::Type::array) {
        for (const auto& item : prints->array) {
            if (item.type == mod_package::detail::JsonValue::Type::string)
                lines.push_back("[luau] " + item.text);
        }
    }

    const auto* ok_val = mod_package::detail::member(root, "ok");
    const bool ok = ok_val && ok_val->type == mod_package::detail::JsonValue::Type::boolean && ok_val->boolean;
    const auto* elapsed = mod_package::detail::member(root, "elapsed_ms");
    const std::string elapsed_suffix =
        (elapsed && elapsed->type == mod_package::detail::JsonValue::Type::number)
            ? (" (" + elapsed->text + " ms)")
            : std::string{};

    if (!ok) {
        const auto* err = mod_package::detail::member(root, "error");
        const std::string msg =
            (err && err->type == mod_package::detail::JsonValue::Type::string && !err->text.empty())
                ? err->text
                : "evaluation failed";
        lines.push_back("! [luau] " + msg + elapsed_suffix);
        return lines;
    }

    const auto* result_val = mod_package::detail::member(root, "result");
    const std::string rendered = result_val ? stringify_json_value(*result_val) : "nil";
    lines.push_back("= [luau] " + rendered + elapsed_suffix);
    return lines;
}

std::vector<std::string> format_luau_reload_json(std::string_view json)
{
    mod_package::detail::JsonValue root;
    mod_package::detail::JsonReader reader(json);
    if (!reader.parse(root) || root.type != mod_package::detail::JsonValue::Type::object)
        return {"! [luau] malformed reload response"};

    const auto* ok_val = mod_package::detail::member(root, "ok");
    const bool ok = ok_val && ok_val->type == mod_package::detail::JsonValue::Type::boolean && ok_val->boolean;
    const auto* reloaded = mod_package::detail::member(root, "reloaded");
    const auto* message = mod_package::detail::member(root, "message");
    const uint64_t count =
        (reloaded && reloaded->type == mod_package::detail::JsonValue::Type::number)
            ? parse_u64_token(reloaded->text)
            : 0u;
    const std::string msg =
        (message && message->type == mod_package::detail::JsonValue::Type::string) ? message->text : "";

    if (!ok)
        return {"! [luau] reload failed: " + (msg.empty() ? "unknown error" : msg)};
    std::string line = "= [luau] reloaded " + std::to_string(count) + " script(s)";
    if (!msg.empty())
        line += " (" + msg + ")";
    return {std::move(line)};
}

std::vector<std::string> format_luau_scripts_json(std::string_view json, std::string_view args)
{
    bool errors_only = false;
    bool verbose = false;
    for (const auto& raw : split_ws(args)) {
        const auto f = lower_ascii(raw);
        if (f == "--errors")
            errors_only = true;
        else if (f == "--verbose" || f == "-v")
            verbose = true;
        else if (f == "--all")
            continue;
        else
            return {"! scripts [--all|--errors|--verbose]"};
    }

    mod_package::detail::JsonValue root;
    mod_package::detail::JsonReader reader(json);
    if (!reader.parse(root) || root.type != mod_package::detail::JsonValue::Type::object)
        return {"! [luau] malformed scripts response"};

    const auto* scripts = mod_package::detail::member(root, "scripts");
    if (!scripts || scripts->type != mod_package::detail::JsonValue::Type::array)
        return {"= scripts: 0 loaded"};

    size_t active_count = 0;
    size_t error_count = 0;
    std::vector<std::string> rows;
    for (const auto& entry : scripts->array) {
        if (entry.type != mod_package::detail::JsonValue::Type::object)
            continue;
        const auto* name_v = mod_package::detail::member(entry, "name");
        const auto* path_v = mod_package::detail::member(entry, "path");
        const auto* active_v = mod_package::detail::member(entry, "active");
        const auto* err_v = mod_package::detail::member(entry, "last_error");
        const auto* mem_v = mod_package::detail::member(entry, "memory_bytes");

        const std::string name =
            (name_v && name_v->type == mod_package::detail::JsonValue::Type::string) ? name_v->text : "<unnamed>";
        const bool active =
            active_v && active_v->type == mod_package::detail::JsonValue::Type::boolean && active_v->boolean;
        const std::string err =
            (err_v && err_v->type == mod_package::detail::JsonValue::Type::string) ? err_v->text : "";
        const uint64_t mem =
            (mem_v && mem_v->type == mod_package::detail::JsonValue::Type::number)
                ? parse_u64_token(mem_v->text)
                : 0u;

        if (active)
            ++active_count;
        if (!err.empty())
            ++error_count;
        if (errors_only && err.empty())
            continue;

        std::string row = "  [" + std::string(active ? "active" : "stopped") + "] " + name +
                          " (" + fmt_bytes(mem) + ")";
        if (!err.empty())
            row += "  err: " + err;
        rows.push_back(std::move(row));
        if (verbose && path_v && path_v->type == mod_package::detail::JsonValue::Type::string &&
            !path_v->text.empty()) {
            rows.push_back("    path: " + path_v->text);
        }
    }

    std::vector<std::string> lines;
    lines.push_back("= scripts: " + std::to_string(scripts->array.size()) + " total, " +
                    std::to_string(active_count) + " active, " + std::to_string(error_count) + " with errors");
    if (rows.empty()) {
        lines.push_back(errors_only ? "  (no script errors)" : "  (no scripts loaded)");
    } else {
        for (auto& r : rows)
            lines.push_back(std::move(r));
    }
    return lines;
}

std::optional<std::pair<std::string, std::string>> parse_register_alias_json(std::string_view json)
{
    mod_package::detail::JsonValue root;
    mod_package::detail::JsonReader reader(json);
    if (!reader.parse(root) || root.type != mod_package::detail::JsonValue::Type::object)
        return std::nullopt;
    const auto* name = mod_package::detail::member(root, "name");
    const auto* cmd = mod_package::detail::member(root, "command");
    if (!cmd)
        cmd = mod_package::detail::member(root, "expansion");
    if (!name || name->type != mod_package::detail::JsonValue::Type::string ||
        !cmd || cmd->type != mod_package::detail::JsonValue::Type::string) {
        return std::nullopt;
    }
    return std::make_pair(name->text, cmd->text);
}

std::string parse_console_print_payload(std::string_view payload)
{
    if (payload.empty())
        return {};
    mod_package::detail::JsonValue root;
    mod_package::detail::JsonReader reader(payload);
    if (reader.parse(root)) {
        if (root.type == mod_package::detail::JsonValue::Type::string)
            return root.text;
        if (root.type == mod_package::detail::JsonValue::Type::object) {
            for (const char* key : {"text", "message", "line"}) {
                if (const auto* val = mod_package::detail::member(root, key);
                    val && val->type == mod_package::detail::JsonValue::Type::string) {
                    return val->text;
                }
            }
        }
        return stringify_json_value(root);
    }
    return std::string(payload);
}

} // namespace vise::console
