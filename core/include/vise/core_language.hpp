#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace vise::core {

inline constexpr std::size_t kCoreLanguageSettingCount = 13u; // 0=auto, 1..12 explicit

// 0="auto", 1="en", 2="zh-CN", 3="zh-TW", 4="ko-KR", 5="de",
// 6="es", 7="fr", 8="pt-BR", 9="ru", 10="tr", 11="vi", 12="ar"
std::string_view core_language_setting_code(uint8_t index) noexcept;
uint8_t core_language_setting_index(std::string_view raw) noexcept; // unknown/auto -> 0

std::string_view normalize_core_language(std::string_view raw) noexcept;
std::string_view core_language_from_game_hash(uint32_t raw) noexcept;

std::string detect_os_language();
std::string detect_vise_menu_language(const std::filesystem::path& root_dir);

std::string_view resolve_effective_language(std::string_view setting,
                                            std::string_view game_lang,
                                            std::string_view menu_lang,
                                            std::string_view os_lang) noexcept;

void initialize_core_language(std::string_view setting,
                              std::string_view menu_lang,
                              std::string_view os_lang) noexcept;
bool set_core_language_setting(std::string_view setting) noexcept;
bool update_detected_game_language(std::string_view game_lang) noexcept;
bool update_detected_menu_language(std::string_view menu_lang) noexcept;
void reset_core_language_for_tests() noexcept;

std::string active_core_language() noexcept;
std::string active_core_language_setting() noexcept;
uint8_t active_core_language_setting_index() noexcept;
uint64_t active_core_language_generation() noexcept;
bool active_core_language_needs_cjk() noexcept;

struct PauseUiStrings {
    const char* pause_entry_plugins;
    const char* sidebar_header;
    const char* sidebar_settings_row;
    const char* sidebar_footer_settings;

    const char* settings_title;
    const char* settings_header_overlay;
    const char* tab_general;
    const char* tab_advanced;
    const char* tab_general_upper;
    const char* tab_advanced_upper;
    const char* sec_qol;
    const char* sec_compat;
    const char* sec_runtime;
    const char* sec_qol_upper;
    const char* sec_compat_upper;
    const char* sec_runtime_upper;

    const char* label_language;
    const char* help_language;
    const char* language_options[kCoreLanguageSettingCount];

    const char* label_hide_cursor;
    const char* help_hide_cursor;
    const char* label_auto_skip_intro;
    const char* help_auto_skip_intro;
    const char* label_skip_intro_videos;
    const char* help_skip_intro_videos;
    const char* label_update_reminder;
    const char* help_update_reminder;
    const char* label_frame_gen_compat;
    const char* help_frame_gen_compat;
    const char* label_save_blob;
    const char* help_save_blob;
    const char* label_luau_watch;
    const char* help_luau_watch;
    const char* label_log_level;
    const char* help_log_level;
    const char* label_game_ui_phone;
    const char* help_game_ui_phone;
    const char* label_game_ui_text;
    const char* help_game_ui_text;

    const char* fg_options[3];
    const char* log_options[4];

    const char* on_label;
    const char* off_label;
    const char* badge_live;
    const char* badge_restart;
    const char* status_auto_saved;
    const char* status_restart_needed;
    const char* status_save_failed;
    const char* prompt_back;
    const char* prompt_change;
    const char* prompt_toggle;
};

const PauseUiStrings& pause_ui_strings(std::string_view lang) noexcept;
const PauseUiStrings& active_pause_ui_strings() noexcept;

} // namespace vise::core
