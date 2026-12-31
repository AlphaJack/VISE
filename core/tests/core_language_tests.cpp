#include <vise/core_config.hpp>
#include <vise/core_language.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, const char* fn, int line)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", fn, line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __func__, __LINE__)

constexpr uint32_t test_joaat32(std::string_view text) noexcept
{
    uint32_t hash = 0u;
    for (char ch : text) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
        hash += static_cast<uint8_t>(ch);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

void test_default_state_invariant()
{
    using namespace vise::core;

    // Fresh process state before initialize_core_language() MUST be auto -> en
    // so offline pause menu tests remain English regardless of host OS locale.
    CHECK(active_core_language_setting() == "auto");
    CHECK(active_core_language_setting_index() == 0u);
    CHECK(active_core_language() == "en");
    CHECK(active_core_language_generation() == 0u);
    CHECK(!active_core_language_needs_cjk());
    CHECK(std::string_view(active_pause_ui_strings().pause_entry_plugins) == "VISE Plugins");
    CHECK(std::string_view(active_pause_ui_strings().sidebar_settings_row) == "VISE Settings");
}

void test_setting_codes_and_indices()
{
    using namespace vise::core;

    constexpr const char* kExpected[kCoreLanguageSettingCount] = {
        "auto", "en", "zh-CN", "zh-TW", "ko-KR", "de",
        "es", "fr", "pt-BR", "ru", "tr", "vi", "ar",
    };

    for (uint8_t i = 0u; i < kCoreLanguageSettingCount; ++i) {
        const std::string_view code = core_language_setting_code(i);
        CHECK(code == kExpected[i]);
        CHECK(core_language_setting_index(code) == i);
    }

    CHECK(core_language_setting_code(13u) == "auto");
    CHECK(core_language_setting_code(255u) == "auto");
    CHECK(core_language_setting_index("") == 0u);
    CHECK(core_language_setting_index("auto") == 0u);
    CHECK(core_language_setting_index("automatic") == 0u);
    CHECK(core_language_setting_index("unknown-xx") == 0u);
    CHECK(core_language_setting_index("zh_cn") == 2u);
    CHECK(core_language_setting_index("zh-Hant-TW") == 3u);
    CHECK(core_language_setting_index("ko") == 4u);
    CHECK(core_language_setting_index("pt_BR") == 8u);
}

void test_normalize_aliases()
{
    using namespace vise::core;

    // English
    CHECK(normalize_core_language("en") == "en");
    CHECK(normalize_core_language("en-US") == "en");
    CHECK(normalize_core_language("en_GB.UTF-8") == "en");
    CHECK(normalize_core_language("  English ") == "en");
    CHECK(normalize_core_language("american") == "en");

    // Simplified Chinese
    CHECK(normalize_core_language("zh") == "zh-CN");
    CHECK(normalize_core_language("zh-CN") == "zh-CN");
    CHECK(normalize_core_language("zh_CN.UTF-8") == "zh-CN");
    CHECK(normalize_core_language("zh-Hans") == "zh-CN");
    CHECK(normalize_core_language("zh-Hans-CN") == "zh-CN");
    CHECK(normalize_core_language("zh-SG") == "zh-CN");
    CHECK(normalize_core_language("chs") == "zh-CN");
    CHECK(normalize_core_language("simplified") == "zh-CN");
    CHECK(normalize_core_language("简体中文") == "zh-CN");

    // Traditional Chinese
    CHECK(normalize_core_language("zh-TW") == "zh-TW");
    CHECK(normalize_core_language("zh_TW.UTF-8") == "zh-TW");
    CHECK(normalize_core_language("zh-HK") == "zh-TW");
    CHECK(normalize_core_language("zh-MO") == "zh-TW");
    CHECK(normalize_core_language("zh-Hant") == "zh-TW");
    CHECK(normalize_core_language("zh-Hant-TW") == "zh-TW");
    CHECK(normalize_core_language("zh-Hant-HK") == "zh-TW");
    CHECK(normalize_core_language("cht") == "zh-TW");
    CHECK(normalize_core_language("traditional") == "zh-TW");
    CHECK(normalize_core_language("繁體中文") == "zh-TW");

    // Korean, German, Spanish, French, Portuguese, Russian, Turkish, Vietnamese, Arabic
    CHECK(normalize_core_language("ko") == "ko-KR");
    CHECK(normalize_core_language("ko_KR.UTF-8") == "ko-KR");
    CHECK(normalize_core_language("korean") == "ko-KR");
    CHECK(normalize_core_language("한국어") == "ko-KR");

    CHECK(normalize_core_language("de") == "de");
    CHECK(normalize_core_language("de_DE.UTF-8@euro") == "de");
    CHECK(normalize_core_language("de-AT") == "de");
    CHECK(normalize_core_language("Deutsch") == "de");

    CHECK(normalize_core_language("es") == "es");
    CHECK(normalize_core_language("es-ES") == "es");
    CHECK(normalize_core_language("es-MX") == "es");
    CHECK(normalize_core_language("es-419") == "es");
    CHECK(normalize_core_language("Español") == "es");

    CHECK(normalize_core_language("fr") == "fr");
    CHECK(normalize_core_language("fr-FR") == "fr");
    CHECK(normalize_core_language("fr-CA") == "fr");
    CHECK(normalize_core_language("Français") == "fr");

    CHECK(normalize_core_language("pt") == "pt-BR");
    CHECK(normalize_core_language("pt-BR") == "pt-BR");
    CHECK(normalize_core_language("pt_PT") == "pt-BR");
    CHECK(normalize_core_language("Português (Brasil)") == "pt-BR");

    CHECK(normalize_core_language("ru") == "ru");
    CHECK(normalize_core_language("ru_RU.UTF-8") == "ru");
    CHECK(normalize_core_language("Русский") == "ru");

    CHECK(normalize_core_language("tr") == "tr");
    CHECK(normalize_core_language("tr_TR") == "tr");
    CHECK(normalize_core_language("Türkçe") == "tr");

    CHECK(normalize_core_language("vi") == "vi");
    CHECK(normalize_core_language("vi_VN") == "vi");
    CHECK(normalize_core_language("Tiếng Việt") == "vi");

    CHECK(normalize_core_language("ar") == "ar");
    CHECK(normalize_core_language("ar-SA") == "ar");
    CHECK(normalize_core_language("ar_EG.UTF-8") == "ar");
    CHECK(normalize_core_language("العربية") == "ar");

    // Non-concrete / invalid inputs
    CHECK(normalize_core_language("").empty());
    CHECK(normalize_core_language("auto").empty());
    CHECK(normalize_core_language("C").empty());
    CHECK(normalize_core_language("POSIX").empty());
    CHECK(normalize_core_language("ja-JP").empty());
    CHECK(normalize_core_language("enter").empty());
    CHECK(normalize_core_language("archive").empty());
    CHECK(normalize_core_language("klingon").empty());
}

void test_game_hash_and_enum_mapping()
{
    using namespace vise::core;

    // Exact GTA VI 1.0.2.1 JOAAT32 hashes
    CHECK(core_language_from_game_hash(0xB45136C5u) == "zh-CN"); // zh-hans
    CHECK(core_language_from_game_hash(0x137FA7ACu) == "zh-CN"); // zh-cn
    CHECK(core_language_from_game_hash(0x5E7ECB4Cu) == "zh-CN"); // zh_cn
    CHECK(core_language_from_game_hash(0xFD3F6CF4u) == "zh-CN"); // zh
    CHECK(core_language_from_game_hash(0x306BAA1Cu) == "zh-CN"); // zh-sg

    CHECK(core_language_from_game_hash(test_joaat32("zh-hant")) == "zh-TW");
    CHECK(core_language_from_game_hash(test_joaat32("zh-tw")) == "zh-TW");
    CHECK(core_language_from_game_hash(test_joaat32("zh-hk")) == "zh-TW");
    CHECK(core_language_from_game_hash(test_joaat32("ko")) == "ko-KR");
    CHECK(core_language_from_game_hash(test_joaat32("ko-kr")) == "ko-KR");
    CHECK(core_language_from_game_hash(test_joaat32("de")) == "de");
    CHECK(core_language_from_game_hash(test_joaat32("de-de")) == "de");
    CHECK(core_language_from_game_hash(test_joaat32("es")) == "es");
    CHECK(core_language_from_game_hash(test_joaat32("es-es")) == "es");
    CHECK(core_language_from_game_hash(test_joaat32("es-mx")) == "es");
    CHECK(core_language_from_game_hash(test_joaat32("es-419")) == "es");
    CHECK(core_language_from_game_hash(test_joaat32("fr")) == "fr");
    CHECK(core_language_from_game_hash(test_joaat32("fr-fr")) == "fr");
    CHECK(core_language_from_game_hash(test_joaat32("fr-ca")) == "fr");
    CHECK(core_language_from_game_hash(test_joaat32("pt")) == "pt-BR");
    CHECK(core_language_from_game_hash(test_joaat32("pt-br")) == "pt-BR");
    CHECK(core_language_from_game_hash(test_joaat32("ru")) == "ru");
    CHECK(core_language_from_game_hash(test_joaat32("ru-ru")) == "ru");
    CHECK(core_language_from_game_hash(test_joaat32("tr")) == "tr");
    CHECK(core_language_from_game_hash(test_joaat32("tr-tr")) == "tr");
    CHECK(core_language_from_game_hash(test_joaat32("vi")) == "vi");
    CHECK(core_language_from_game_hash(test_joaat32("vi-vn")) == "vi");
    CHECK(core_language_from_game_hash(test_joaat32("ar")) == "ar");
    CHECK(core_language_from_game_hash(test_joaat32("ar-sa")) == "ar");
    CHECK(core_language_from_game_hash(test_joaat32("en")) == "en");
    CHECK(core_language_from_game_hash(test_joaat32("en-us")) == "en");
    CHECK(core_language_from_game_hash(test_joaat32("en-gb")) == "en");

    // Legacy RAGE enum 0..12
    CHECK(core_language_from_game_hash(0u) == "en");
    CHECK(core_language_from_game_hash(1u) == "fr");
    CHECK(core_language_from_game_hash(2u) == "de");
    CHECK(core_language_from_game_hash(3u).empty());
    CHECK(core_language_from_game_hash(4u) == "es");
    CHECK(core_language_from_game_hash(5u) == "pt-BR");
    CHECK(core_language_from_game_hash(6u).empty());
    CHECK(core_language_from_game_hash(7u) == "ru");
    CHECK(core_language_from_game_hash(8u) == "ko-KR");
    CHECK(core_language_from_game_hash(9u) == "zh-TW");
    CHECK(core_language_from_game_hash(10u).empty());
    CHECK(core_language_from_game_hash(11u) == "es");
    CHECK(core_language_from_game_hash(12u) == "zh-CN");

    CHECK(core_language_from_game_hash(0xDEADBEEFu).empty());
}

void test_priority_and_state_transitions()
{
    using namespace vise::core;

    // Priority: explicit > game > menu > os > en
    CHECK(resolve_effective_language("fr", "zh-CN", "ko-KR", "de") == "fr");
    CHECK(resolve_effective_language("auto", "zh-CN", "ko-KR", "de") == "zh-CN");
    CHECK(resolve_effective_language("auto", "", "ko-KR", "de") == "ko-KR");
    CHECK(resolve_effective_language("auto", "", "", "de") == "de");
    CHECK(resolve_effective_language("auto", "", "", "") == "en");
    CHECK(resolve_effective_language("bogus", "bogus", "bogus", "bogus") == "en");

    reset_core_language_for_tests();
    CHECK(active_core_language() == "en");
    CHECK(active_core_language_generation() == 0u);
    CHECK(!active_core_language_needs_cjk());

    initialize_core_language("auto", "", "zh-CN");
    CHECK(active_core_language() == "zh-CN");
    CHECK(active_core_language_setting() == "auto");
    CHECK(active_core_language_setting_index() == 0u);
    CHECK(active_core_language_generation() == 1u);
    CHECK(active_core_language_needs_cjk());

    // Menu language overrides OS when game language is absent
    CHECK(update_detected_menu_language("ko-KR"));
    CHECK(active_core_language() == "ko-KR");
    CHECK(active_core_language_generation() == 2u);
    CHECK(active_core_language_needs_cjk());

    // Idempotent update returns false and keeps generation unchanged
    CHECK(!update_detected_menu_language("ko_KR"));
    CHECK(active_core_language_generation() == 2u);

    // Game language overrides menu and OS
    CHECK(update_detected_game_language("de"));
    CHECK(active_core_language() == "de");
    CHECK(active_core_language_generation() == 3u);
    CHECK(!active_core_language_needs_cjk());

    // Explicit setting overrides everything
    CHECK(set_core_language_setting("zh-TW"));
    CHECK(active_core_language() == "zh-TW");
    CHECK(active_core_language_setting() == "zh-TW");
    CHECK(active_core_language_setting_index() == 3u);
    CHECK(active_core_language_generation() == 4u);
    CHECK(active_core_language_needs_cjk());

    // Game language change while explicit setting is active does not alter active language
    CHECK(!update_detected_game_language("ru"));
    CHECK(active_core_language() == "zh-TW");
    CHECK(active_core_language_generation() == 4u);

    // Switching back to auto exposes the latest detected game language ("ru")
    CHECK(set_core_language_setting("auto"));
    CHECK(active_core_language() == "ru");
    CHECK(active_core_language_setting() == "auto");
    CHECK(active_core_language_generation() == 5u);
    CHECK(!active_core_language_needs_cjk());

    // Detect OS language should always be empty or canonical
    const std::string os_lang = detect_os_language();
    CHECK(os_lang.empty() || normalize_core_language(os_lang) == os_lang);

    reset_core_language_for_tests();
    CHECK(active_core_language() == "en");
    CHECK(active_core_language_setting() == "auto");
    CHECK(active_core_language_generation() == 0u);
}

void test_vise_menu_settings_json()
{
    using namespace vise::core;

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("vise_core_lang_test_" + std::to_string(stamp));
    const std::filesystem::path plugins_dir = root / "plugins";
    const std::filesystem::path json_path = plugins_dir / "vise-menu-settings.json";

    struct TempCleanup {
        std::filesystem::path dir;
        ~TempCleanup()
        {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{root};

    std::error_code ec;
    CHECK(std::filesystem::create_directories(plugins_dir, ec));

    // Missing file -> ""
    CHECK(detect_vise_menu_language(root).empty());

    const auto write_json = [&](std::string_view content) {
        std::ofstream out(json_path, std::ios::binary | std::ios::trunc);
        CHECK(static_cast<bool>(out));
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    };

    // Real vise-menu-settings.json schema: "language" nested under "ui"
    write_json(R"({"version":1,"ui":{"theme":4,"language":"zh-CN"},"tuning":{"language":"fr"},"bookmarks":[{"language":"de"}]})");
    CHECK(detect_vise_menu_language(root) == "zh-CN");

    // "ui"."language" takes precedence over top-level "language"
    write_json(R"({"version":1,"language":"de","ui":{"theme":4,"language":"ko-KR"},"row_key_bindings":{"language":"ru"}})");
    CHECK(detect_vise_menu_language(root) == "ko-KR");

    // Unrelated nested objects ("tuning", "bookmarks", "row_key_bindings") must be ignored
    write_json(R"({"version":1,"ui":{"theme":4},"tuning":{"language":"fr"},"bookmarks":[{"language":"de"}],"row_key_bindings":{"language":"es"}})");
    CHECK(detect_vise_menu_language(root).empty());

    // Legacy / flat top-level "language" remains supported
    write_json(R"({"theme":"vice","language":"zh-CN","bookmarks":[]})");
    CHECK(detect_vise_menu_language(root) == "zh-CN");

    // Nested unrelated "language" must be ignored in favor of top-level "language"
    write_json(R"({"nested":{"language":"fr"},"arr":[{"language":"de"}],"language":"pt_BR"})");
    CHECK(detect_vise_menu_language(root) == "pt-BR");

    // UTF-8 BOM + whitespace + "ui"."language"
    write_json("\xEF\xBB\xBF{\n  \"version\": 1,\n  \"ui\": { \"language\" : \"zh-TW\" }\n}");
    CHECK(detect_vise_menu_language(root) == "zh-TW");

    // "auto" or missing returns empty
    write_json(R"({"version":1,"ui":{"language":"auto"}})");
    CHECK(detect_vise_menu_language(root).empty());

    write_json(R"({"language":"auto"})");
    CHECK(detect_vise_menu_language(root).empty());

    write_json(R"({"theme":"vice"})");
    CHECK(detect_vise_menu_language(root).empty());

    // Malformed / non-string returns empty
    write_json(R"({"language":123})");
    CHECK(detect_vise_menu_language(root).empty());

    // Oversized > 64 KiB file safely rejected
    std::string huge = R"({"language":"ko-KR","pad":")";
    huge.append(70u * 1024u, 'x');
    huge += "\"}";
    write_json(huge);
    CHECK(detect_vise_menu_language(root).empty());
}

void test_core_config_language_parsing()
{
    using namespace vise::core;

    const auto defaults = parse_core_config("");
    CHECK(defaults.ok);
    CHECK(defaults.config.language == "auto");

    const auto auto_val = parse_core_config("[vise]\nlanguage = auto\n");
    CHECK(auto_val.ok);
    CHECK(auto_val.config.language == "auto");

    const auto zh = parse_core_config("[vise]\nlanguage = zh_cn\n");
    CHECK(zh.ok);
    CHECK(zh.config.language == "zh-CN");

    const auto quoted_tw = parse_core_config("[vise]\nlanguage = \"zh-Hant-TW\" # comment\n");
    CHECK(quoted_tw.ok);
    CHECK(quoted_tw.config.language == "zh-TW");

    const auto ko = parse_core_config("LANGUAGE = ko\n");
    CHECK(ko.ok);
    CHECK(ko.config.language == "ko-KR");

    const auto pt = parse_core_config("[vise]\nlanguage = pt_br\n");
    CHECK(pt.ok);
    CHECK(pt.config.language == "pt-BR");

    const auto ar = parse_core_config("[vise]\nlanguage = ar-SA\n");
    CHECK(ar.ok);
    CHECK(ar.config.language == "ar");

    // Invalid value warns safely and falls back to "auto" without breaking other keys
    const auto invalid = parse_core_config("[vise]\ntick_hz = 120\nlanguage = klingon\n");
    CHECK(!invalid.ok);
    CHECK(invalid.config.tick_hz == 120u);
    CHECK(invalid.config.language == "auto");
    CHECK(invalid.error.find("language") != std::string::npos);

    // [luau] section language key must not override [vise] language
    const auto luau_sec = parse_core_config("[vise]\nlanguage = fr\n[luau]\nlanguage = de\n");
    CHECK(luau_sec.ok);
    CHECK(luau_sec.config.language == "fr");
}

void verify_non_empty(const char* ptr, const char* lang, const char* field)
{
    if (ptr == nullptr || ptr[0] == '\0') {
        std::fprintf(stderr, "FAIL empty PauseUiStrings field: lang=%s field=%s\n", lang, field);
        ++g_failures;
    }
}

void test_all_12_pause_ui_string_tables()
{
    using namespace vise::core;

    constexpr const char* kExpectedNativeNames[kCoreLanguageSettingCount - 1u] = {
        "English",
        "简体中文",
        "繁體中文",
        "한국어",
        "Deutsch",
        "Español",
        "Français",
        "Português (Brasil)",
        "Русский",
        "Türkçe",
        "Tiếng Việt",
        "العربية",
    };

    for (uint8_t idx = 1u; idx < kCoreLanguageSettingCount; ++idx) {
        const std::string_view code = core_language_setting_code(idx);
        const char* lang = code.data();
        const PauseUiStrings& s = pause_ui_strings(code);

        verify_non_empty(s.pause_entry_plugins, lang, "pause_entry_plugins");
        verify_non_empty(s.sidebar_header, lang, "sidebar_header");
        verify_non_empty(s.sidebar_settings_row, lang, "sidebar_settings_row");
        verify_non_empty(s.sidebar_footer_settings, lang, "sidebar_footer_settings");
        verify_non_empty(s.settings_title, lang, "settings_title");
        verify_non_empty(s.settings_header_overlay, lang, "settings_header_overlay");
        verify_non_empty(s.tab_general, lang, "tab_general");
        verify_non_empty(s.tab_advanced, lang, "tab_advanced");
        verify_non_empty(s.tab_general_upper, lang, "tab_general_upper");
        verify_non_empty(s.tab_advanced_upper, lang, "tab_advanced_upper");
        verify_non_empty(s.sec_qol, lang, "sec_qol");
        verify_non_empty(s.sec_compat, lang, "sec_compat");
        verify_non_empty(s.sec_runtime, lang, "sec_runtime");
        verify_non_empty(s.sec_qol_upper, lang, "sec_qol_upper");
        verify_non_empty(s.sec_compat_upper, lang, "sec_compat_upper");
        verify_non_empty(s.sec_runtime_upper, lang, "sec_runtime_upper");
        verify_non_empty(s.label_language, lang, "label_language");
        verify_non_empty(s.help_language, lang, "help_language");

        verify_non_empty(s.language_options[0], lang, "language_options[0]");
        for (std::size_t opt = 1u; opt < kCoreLanguageSettingCount; ++opt) {
            verify_non_empty(s.language_options[opt], lang, "language_options[opt]");
            CHECK(std::string_view(s.language_options[opt]) == kExpectedNativeNames[opt - 1u]);
        }

        verify_non_empty(s.label_hide_cursor, lang, "label_hide_cursor");
        verify_non_empty(s.help_hide_cursor, lang, "help_hide_cursor");
        verify_non_empty(s.label_auto_skip_intro, lang, "label_auto_skip_intro");
        verify_non_empty(s.help_auto_skip_intro, lang, "help_auto_skip_intro");
        verify_non_empty(s.label_skip_intro_videos, lang, "label_skip_intro_videos");
        verify_non_empty(s.help_skip_intro_videos, lang, "help_skip_intro_videos");
        verify_non_empty(s.label_update_reminder, lang, "label_update_reminder");
        verify_non_empty(s.help_update_reminder, lang, "help_update_reminder");
        verify_non_empty(s.label_frame_gen_compat, lang, "label_frame_gen_compat");
        verify_non_empty(s.help_frame_gen_compat, lang, "help_frame_gen_compat");
        verify_non_empty(s.label_save_blob, lang, "label_save_blob");
        verify_non_empty(s.help_save_blob, lang, "help_save_blob");
        verify_non_empty(s.label_luau_watch, lang, "label_luau_watch");
        verify_non_empty(s.help_luau_watch, lang, "help_luau_watch");
        verify_non_empty(s.label_log_level, lang, "label_log_level");
        verify_non_empty(s.help_log_level, lang, "help_log_level");
        verify_non_empty(s.label_game_ui_phone, lang, "label_game_ui_phone");
        verify_non_empty(s.help_game_ui_phone, lang, "help_game_ui_phone");
        verify_non_empty(s.label_game_ui_text, lang, "label_game_ui_text");
        verify_non_empty(s.help_game_ui_text, lang, "help_game_ui_text");

        for (std::size_t i = 0u; i < 3u; ++i)
            verify_non_empty(s.fg_options[i], lang, "fg_options");
        for (std::size_t i = 0u; i < 4u; ++i)
            verify_non_empty(s.log_options[i], lang, "log_options");

        verify_non_empty(s.on_label, lang, "on_label");
        verify_non_empty(s.off_label, lang, "off_label");
        verify_non_empty(s.badge_live, lang, "badge_live");
        verify_non_empty(s.badge_restart, lang, "badge_restart");
        verify_non_empty(s.status_auto_saved, lang, "status_auto_saved");
        verify_non_empty(s.status_restart_needed, lang, "status_restart_needed");
        verify_non_empty(s.status_save_failed, lang, "status_save_failed");
        verify_non_empty(s.prompt_back, lang, "prompt_back");
        verify_non_empty(s.prompt_change, lang, "prompt_change");
        verify_non_empty(s.prompt_toggle, lang, "prompt_toggle");

        // Ensure non-English tables are genuinely localized
        if (idx != 1u) {
            CHECK(std::string_view(s.settings_title) != "VISE Settings");
            CHECK(std::string_view(s.label_language) != "Language");
        }
    }

    // English baseline check against legacy strings
    const PauseUiStrings& en = pause_ui_strings("en");
    CHECK(std::string_view(en.pause_entry_plugins) == "VISE Plugins");
    CHECK(std::string_view(en.sidebar_header) == "VISE PLUGINS");
    CHECK(std::string_view(en.sidebar_settings_row) == "VISE Settings");
    CHECK(std::string_view(en.settings_title) == "VISE Settings");
    CHECK(std::string_view(en.settings_header_overlay) == "VISE SETTINGS");

    // Unknown / auto falls back to English table
    CHECK(&pause_ui_strings("unknown") == &en);
    CHECK(&pause_ui_strings("auto") == &en);
    CHECK(&pause_ui_strings("") == &en);
}

} // namespace

int main()
{
    test_default_state_invariant();
    test_setting_codes_and_indices();
    test_normalize_aliases();
    test_game_hash_and_enum_mapping();
    test_priority_and_state_transitions();
    test_vise_menu_settings_json();
    test_core_config_language_parsing();
    test_all_12_pause_ui_string_tables();

    if (g_failures != 0) {
        std::fprintf(stderr, "core_language_tests: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("core_language_tests: PASS\n");
    return EXIT_SUCCESS;
}
