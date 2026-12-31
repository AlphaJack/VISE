#define VISE_TABLE_MERGE_EXPORTS 1
#include "vise_table_merge_abi.h"
#include "table_merge.hpp"

#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace tmg = vise_vfs::table_merge;

struct CachedStockState {
    std::mutex mu{};
    std::filesystem::path title_root{};
    bool stock_source_logged = false;
    std::map<std::string, std::pair<std::vector<std::uint8_t>, std::string>> stock_entries{};
};

CachedStockState& cache_state() {
    static CachedStockState state{};
    return state;
}

std::filesystem::path path_from_utf8(const char* utf8) {
    if (utf8 == nullptr || utf8[0] == '\0') {
        return {};
    }
    const std::string_view sv(utf8);
    std::u8string u8(reinterpret_cast<const char8_t*>(sv.data()), sv.size());
    return std::filesystem::path(u8);
}

bool has_title_exe(const std::filesystem::path& dir) {
    std::error_code ec;
    return dir.is_absolute() &&
           std::filesystem::is_regular_file(dir / vise_vfs::rpf9::Title::kExeName, ec);
}

void emit_log(const vise_table_merge_request_v1* req, int32_t level, const std::string& msg) {
    if (req != nullptr && req->log_fn != nullptr) {
        req->log_fn(req->log_user, level, msg.c_str());
    }
}

} // namespace

extern "C" VISE_TMG_API void VISE_TMG_CALL vise_table_merge_reset_cache_v1(void) {
    auto& state = cache_state();
    std::lock_guard lock(state.mu);
    state.title_root.clear();
    state.stock_source_logged = false;
    state.stock_entries.clear();
}

extern "C" VISE_TMG_API int32_t VISE_TMG_CALL vise_table_merge_run_v1(
    const vise_table_merge_request_v1* request,
    vise_table_merge_result_v1* out_result) {
    if (request == nullptr || out_result == nullptr ||
        request->struct_size < sizeof(vise_table_merge_request_v1) ||
        request->abi_version != VISE_TABLE_MERGE_ABI_VERSION ||
        out_result->struct_size < sizeof(vise_table_merge_result_v1)) {
        return 0;
    }

    out_result->tables_served = 0;
    out_result->table_paths_served = 0;
    out_result->published_ok = 0;

    const std::filesystem::path title_root = path_from_utf8(request->title_root_utf8);
    const std::filesystem::path out_dir = path_from_utf8(request->out_dir_utf8);
    const std::filesystem::path table_paths_dir = path_from_utf8(request->table_paths_dir_utf8);
    const char* label = (request->label_utf8 != nullptr && request->label_utf8[0] != '\0')
                            ? request->label_utf8
                            : "scan";

    std::vector<tmg::PackageTables> pkgs;
    pkgs.reserve(request->package_count);
    for (size_t i = 0; i < request->package_count; ++i) {
        if (request->packages == nullptr) break;
        const auto& p = request->packages[i];
        if (p.package_id_utf8 == nullptr || p.tables_dir_utf8 == nullptr) continue;
        pkgs.push_back(tmg::PackageTables{
            std::string(p.package_id_utf8),
            path_from_utf8(p.tables_dir_utf8),
        });
    }

    std::vector<tmg::BuiltEntry> built;
    tmg::LoadReport report;

    auto& state = cache_state();
    std::lock_guard lock(state.mu);
    if (!title_root.empty() && state.title_root != title_root) {
        state.title_root = title_root;
        state.stock_source_logged = false;
        state.stock_entries.clear();
    }

    if (request->enable_table_merge != 0 && !pkgs.empty()) {
        if (!title_root.empty() && !state.stock_source_logged) {
            state.stock_source_logged = true;
            if (has_title_exe(title_root)) {
                emit_log(request, 0,
                         "[vise-vfs] table merge: stock entries from " + tmg::detail::path_utf8(title_root));
            } else {
                emit_log(request, 1,
                         "[vise-vfs] table merge: no game_scarlett_master.exe in " +
                             tmg::detail::path_utf8(title_root));
            }
        }

        std::unique_ptr<vise_vfs::rpf9::Title> title;
        const tmg::StockReader stock = [&](const tmg::StockRef& ref, tmg::Bytes& loose,
                                           std::string& ext, std::string& why) {
            const std::string key = ref.describe() + "/0x" + tmg::detail::hex64(ref.entry);
            if (const auto it = state.stock_entries.find(key); it != state.stock_entries.end()) {
                loose = it->second.first;
                ext = it->second.second;
                return true;
            }
            if (!has_title_exe(title_root)) {
                why = "game folder not found";
                return false;
            }
            if (!title) {
                title = std::make_unique<vise_vfs::rpf9::Title>(title_root);
            }
            if (!tmg::title_reader(*title, tmg::kMaxFileBytes)(ref, loose, ext, why)) {
                return false;
            }
            state.stock_entries.emplace(key, std::make_pair(loose, ext));
            return true;
        };

        try {
            built = tmg::load(pkgs, stock, report);
        } catch (const std::exception& ex) {
            emit_log(request, 1,
                     std::string("[vise-vfs] table merge (") + label + "): failed (" +
                         ex.what() + "); no merged tables served");
            built.clear();
        }
    }

    // Tables the title opens by path go to a Layer 1 root, the others to a stream root.
    std::vector<tmg::BuiltEntry> by_path;
    for (auto it = built.begin(); it != built.end();) {
        if (it->by_path()) {
            by_path.push_back(std::move(*it));
            it = built.erase(it);
        } else {
            ++it;
        }
    }

    std::string error;
    bool published = false;
    try {
        published = tmg::publish(out_dir, built, error) &&
                    (table_paths_dir.empty() || tmg::publish(table_paths_dir, by_path, error));
    } catch (const std::exception& ex) {
        error = ex.what();
    }
    if (!published) {
        emit_log(request, 1,
                 std::string("[vise-vfs] table merge (") + label +
                     "): cannot write mods/.vise_cache (" + error +
                     "); no merged tables served");
        built.clear();
        by_path.clear();
    }

    const bool had = request->had_tables_served != 0;
    const bool served = !built.empty();
    const bool paths_served = !by_path.empty();
    if (report.manifests > 0u || had) {
        const bool problems = report.skipped > 0u || report.bad_manifests > 0u;
        emit_log(request, problems ? 1 : 0, tmg::format_summary(report, label));
        for (const std::string& line : report.built) {
            emit_log(request, 0, "[vise-vfs] table merge: " + line);
        }
        for (const std::string& message : report.messages) {
            emit_log(request, 1, "[vise-vfs] table merge: " + message);
        }
        if (report.dropped_messages > 0u) {
            emit_log(request, 1,
                     "[vise-vfs] table merge: " + std::to_string(report.dropped_messages) +
                         " more line(s) not shown");
        }
    }

    out_result->tables_served = served ? 1 : 0;
    out_result->table_paths_served = paths_served ? 1 : 0;
    out_result->published_ok = published ? 1 : 0;
    return 1;
}
