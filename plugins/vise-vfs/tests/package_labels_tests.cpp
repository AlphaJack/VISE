#include "package_labels.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] package_labels_tests.cpp:%d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view suffix) {
        std::error_code ec;
        path = std::filesystem::temp_directory_path(ec) / ("vise_vfs_pkg_labels_" + std::string(suffix));
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_text_file(const std::filesystem::path& path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    CHECK(static_cast<bool>(out));
}

void test_keys_and_values() {
    namespace pl = vise_vfs::package_labels;

    // JOAAT32 case folding
    CHECK(pl::joaat32_lower("mycar_name") == pl::joaat32_lower("MYCAR_NAME"));
    CHECK(pl::joaat32_lower("american") != 0u);

    std::uint32_t hash = 0u;
    std::string err;

    // Label name key
    CHECK(pl::parse_label_key("mycar_name", hash, err));
    CHECK(hash == pl::joaat32_lower("mycar_name"));

    // Hex key (lower & upper)
    CHECK(pl::parse_label_key("0x1a2b3c4d", hash, err));
    CHECK(hash == 0x1A2B3C4Du);
    CHECK(pl::parse_label_key("0XDEADBEEF", hash, err));
    CHECK(hash == 0xDEADBEEFu);

    // Invalid keys
    CHECK(!pl::parse_label_key("", hash, err));
    CHECK(!pl::parse_label_key("0x00000000", hash, err));
    CHECK(!pl::parse_label_key("0x1234", hash, err));
    CHECK(!pl::parse_label_key("0x1234567g", hash, err));
    CHECK(!pl::parse_label_key("has space", hash, err));
    CHECK(!pl::parse_label_key("bad\tkey", hash, err));
    CHECK(!pl::parse_label_key(std::string(129u, 'a'), hash, err));

    // Value validation
    CHECK(pl::validate_label_value("My Car", err));
    CHECK(pl::validate_label_value("Машина Вайс-Сити", err));     // UTF-8 Cyrillic
    CHECK(pl::validate_label_value("罪城跑车", err));              // UTF-8 CJK
    CHECK(pl::validate_label_value(std::string(511u, 'A'), err));
    CHECK(!pl::validate_label_value("", err));
    CHECK(!pl::validate_label_value(std::string(512u, 'A'), err));
    CHECK(!pl::validate_label_value("line1\nline2", err));         // C0 control
    CHECK(!pl::validate_label_value("bad\x7F" "del", err));        // DEL
    CHECK(!pl::validate_label_value("\xC2\x85", err));             // C1 control U+0085
    CHECK(!pl::validate_label_value("\xC0\xAF", err));             // overlong UTF-8
    CHECK(!pl::validate_label_value("\xE4\xB8", err));             // truncated UTF-8

    // Language stems
    std::string norm;
    CHECK(pl::valid_language_stem("American", norm) && norm == "american");
    CHECK(pl::valid_language_stem("chinesesimp", norm) && norm == "chinesesimp");
    CHECK(pl::valid_language_stem("pt-BR", norm) && norm == "pt-br");
    CHECK(!pl::valid_language_stem("", norm));
    CHECK(!pl::valid_language_stem("con", norm));
    CHECK(!pl::valid_language_stem("nul", norm));
    CHECK(!pl::valid_language_stem("com1", norm));
    CHECK(!pl::valid_language_stem("../evil", norm));
    CHECK(!pl::valid_language_stem(".hidden", norm));
}

void test_language_mapping() {
    namespace pl = vise_vfs::package_labels;

    // Classic numeric IDs
    CHECK(pl::language_archive_from_game_raw(0u) == "american");
    CHECK(pl::language_archive_from_game_raw(1u) == "french");
    CHECK(pl::language_archive_from_game_raw(2u) == "german");
    CHECK(pl::language_archive_from_game_raw(3u) == "italian");
    CHECK(pl::language_archive_from_game_raw(4u) == "spanish");
    CHECK(pl::language_archive_from_game_raw(5u) == "portuguese");
    CHECK(pl::language_archive_from_game_raw(6u) == "polish");
    CHECK(pl::language_archive_from_game_raw(7u) == "russian");
    CHECK(pl::language_archive_from_game_raw(8u) == "korean");
    CHECK(pl::language_archive_from_game_raw(9u) == "chinese");
    CHECK(pl::language_archive_from_game_raw(10u) == "japanese");
    CHECK(pl::language_archive_from_game_raw(11u) == "mexican");
    CHECK(pl::language_archive_from_game_raw(12u) == "chinesesimp");

    // RAGE9 JOAAT32 hashes
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("american")) == "american");
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("fr-fr")) == "french");
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("ru-ru")) == "russian");
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("zh-hans")) == "chinesesimp");
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("zh-hant")) == "chinese");
    CHECK(pl::language_archive_from_game_raw(pl::joaat32_lower("es-mx")) == "mexican");
    CHECK(pl::language_archive_from_game_raw(0x11223344u).empty());
}

void test_json_parsing_and_partial_errors() {
    namespace pl = vise_vfs::package_labels;

    // Valid UTF-8 BOM + unicode escapes + mixed name/hex keys
    const std::string bom_json =
        "\xEF\xBB\xBF{ \"mycar_name\": \"My Car \\u2014 GT\", \"0x1a2b3c4d\": \"My Make\" }";
    const auto ok = pl::parse_language_json(bom_json);
    CHECK(ok.file_ok);
    CHECK(ok.entries.size() == 2u);
    CHECK(ok.entries_refused == 0u);
    CHECK(ok.entries[0].hash == pl::joaat32_lower("mycar_name"));
    CHECK(ok.entries[0].value == "My Car \xE2\x80\x94 GT");
    CHECK(ok.entries[1].hash == 0x1A2B3C4Du);
    CHECK(ok.entries[1].value == "My Make");

    // Syntax error refuses whole file
    const auto bad_syntax = pl::parse_language_json("{ \"a\": \"ok\", bad }");
    CHECK(!bad_syntax.file_ok);
    CHECK(!bad_syntax.file_error.empty());

    // Non-object root refuses whole file
    const auto bad_root = pl::parse_language_json("[\"not\", \"an\", \"object\"]");
    CHECK(!bad_root.file_ok);

    // Individual invalid entries skipped, valid entries survive
    const auto partial = pl::parse_language_json(R"({
        "good_one": "Valid Label",
        "bad key": "Skipped Key",
        "non_string": 42,
        "empty_val": "",
        "ctrl_val": "bad\nline",
        "0x00000000": "Zero Hash",
        "0xabcdef12": "Second Valid"
    })");
    CHECK(partial.file_ok);
    CHECK(partial.entries.size() == 2u);
    CHECK(partial.entries_refused == 5u);
    CHECK(partial.warnings.size() == 5u);
    CHECK(partial.entries[0].value == "Valid Label");
    CHECK(partial.entries[1].hash == 0xABCDEF12u);

    // Duplicate hash in same file: later entry wins with warning
    const std::string hex_of_car = pl::format_hex32(pl::joaat32_lower("mycar"));
    const auto dup = pl::parse_language_json(
        "{ \"mycar\": \"First\", \"" + hex_of_car + "\": \"Second\" }");
    CHECK(dup.file_ok);
    CHECK(dup.entries.size() == 1u);
    CHECK(dup.entries[0].value == "Second");
    CHECK(dup.warnings.size() == 1u);
}

void test_multi_package_merge_and_fallback() {
    namespace pl = vise_vfs::package_labels;

    ScopedTempDir tmp("merge");
    const auto pkg_a = tmp.path / "pkg_a" / "labels";
    const auto pkg_b = tmp.path / "pkg_b" / "labels";
    const auto pkg_c = tmp.path / "pkg_c" / "labels";

    // pkg_a provides american + french + non-json README (ignored)
    write_text_file(pkg_a / "american.json", R"({
        "car_a_name": "Alpha GT",
        "shared_make": "Alpha Motors",
        "0x11223344": "Alpha Trim"
    })");
    write_text_file(pkg_a / "french.json", R"json({
        "car_a_name": "Alpha GT (FR)"
    })json");
    write_text_file(pkg_a / "README.txt", "ignored readme");

    // pkg_b (later in load order) overrides shared_make in american only, adds car_b_name
    write_text_file(pkg_b / "american.json", R"({
        "shared_make": "Beta Motors",
        "car_b_name": "Beta Coupe"
    })");
    write_text_file(pkg_b / "russian.json", R"({
        "car_b_name": "Бета Купе"
    })");

    // pkg_c has a broken JSON file (refused whole) and a valid german.json
    write_text_file(pkg_c / "american.json", "{ broken json");
    write_text_file(pkg_c / "german.json", R"({
        "car_c_name": "Gamma Sport"
    })");

    pl::LoadReport load_report{};
    const auto catalog = pl::load(
        {
            {"pkg_a", pkg_a},
            {"pkg_b", pkg_b},
            {"pkg_c", pkg_c},
        },
        load_report);

    CHECK(load_report.packages == 3u);
    CHECK(load_report.files_loaded == 5u);
    CHECK(load_report.files_refused == 1u);
    CHECK(load_report.labels_loaded == 8u);
    CHECK(load_report.languages.size() == 4u);

    // Merge for french:
    // - pkg_a: car_a_name from french.json, shared_make & 0x11223344 from american.json fallback
    // - pkg_b: no french.json -> takes its american.json fallback, winning shared_make over pkg_a!
    // - pkg_c: no american.json (refused) and no french.json -> contributes nothing
    pl::MergeReport fr_report{};
    const auto fr = catalog.merge_for_language("french", fr_report);
    CHECK(fr_report.language == "french");
    CHECK(fr_report.packages_contributing == 2u);
    CHECK(fr_report.overlaps == 1u);
    CHECK(fr_report.messages.size() == 1u);
    CHECK(fr_report.messages[0].find("pkg_b wins over pkg_a") != std::string::npos);
    CHECK(fr.size() == 4u);
    CHECK(fr.at(pl::joaat32_lower("car_a_name")).value == "Alpha GT (FR)");
    CHECK(fr.at(pl::joaat32_lower("car_a_name")).source_language == "french");
    CHECK(fr.at(pl::joaat32_lower("shared_make")).value == "Beta Motors");
    CHECK(fr.at(pl::joaat32_lower("shared_make")).owner_package == "pkg_b");
    CHECK(fr.at(0x11223344u).value == "Alpha Trim");
    CHECK(fr.at(pl::joaat32_lower("car_b_name")).value == "Beta Coupe");
    CHECK(fr.at(pl::joaat32_lower("car_b_name")).source_language == "american");

    // Merge for russian: pkg_b's russian.json overrides its own american.json for car_b_name
    pl::MergeReport ru_report{};
    const auto ru = catalog.merge_for_language("russian", ru_report);
    CHECK(ru_report.overlaps == 1u);  // only cross-package shared_make overlap, not pkg_b self-override
    CHECK(ru.at(pl::joaat32_lower("car_b_name")).value == "Бета Купе");
    CHECK(ru.at(pl::joaat32_lower("car_a_name")).value == "Alpha GT");

    // Merge for german: pkg_c's german.json contributes car_c_name
    pl::MergeReport de_report{};
    const auto de = catalog.merge_for_language("german", de_report);
    CHECK(de_report.packages_contributing == 3u);
    CHECK(de.at(pl::joaat32_lower("car_c_name")).value == "Gamma Sport");
}

void test_sync_ops_rescan_and_language_switch() {
    namespace pl = vise_vfs::package_labels;

    const std::uint32_t h1 = pl::joaat32_lower("car_one");
    const std::uint32_t h2 = pl::joaat32_lower("car_two");
    const std::uint32_t h3 = pl::joaat32_lower("car_three");

    std::map<std::uint32_t, std::string> applied{
        {h1, "Car One"},
        {h2, "Car Two Old"},
    };
    std::map<std::uint32_t, pl::MergedLabel> desired{
        {h1, {h1, "car_one", "Car One", "pkg_a", "american"}},      // unchanged
        {h2, {h2, "car_two", "Car Two New", "pkg_a", "french"}},    // updated
        {h3, {h3, "car_three", "Car Three", "pkg_b", "american"}},  // added
    };

    const auto ops = pl::compute_sync_ops(applied, desired);
    CHECK(ops.to_clear.empty());
    CHECK(ops.to_set.size() == 2u);
    CHECK((ops.to_set[0].hash == h2 && ops.to_set[1].hash == h3) ||
          (ops.to_set[0].hash == h3 && ops.to_set[1].hash == h2));

    // Removing h2 and h3 on Rescan clears them
    applied[h2] = "Car Two New";
    applied[h3] = "Car Three";
    std::map<std::uint32_t, pl::MergedLabel> reduced{
        {h1, {h1, "car_one", "Car One", "pkg_a", "american"}},
    };
    const auto ops2 = pl::compute_sync_ops(applied, reduced);
    CHECK(ops2.to_clear.size() == 2u);
    CHECK(ops2.to_set.empty());
}

void test_mod_package_asset_dir() {
    CHECK(vise::mod_package::is_asset_subsystem_dir("labels"));
    CHECK(vise::mod_package::is_asset_subsystem_dir("LABELS"));
}

}  // namespace

int main() {
    test_keys_and_values();
    test_language_mapping();
    test_json_parsing_and_partial_errors();
    test_multi_package_merge_and_fallback();
    test_sync_ops_rescan_and_language_switch();
    test_mod_package_asset_dir();

    if (g_failures == 0) {
        std::printf("[PASS] package_labels_tests: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] package_labels_tests: %d failure(s)\n", g_failures);
    return 1;
}
