#include <vise/core_language.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace vise::core {
namespace {

constexpr std::array<std::string_view, kCoreLanguageSettingCount> kSettingCodes = {
    "auto",
    "en",
    "zh-CN",
    "zh-TW",
    "ko-KR",
    "de",
    "es",
    "fr",
    "pt-BR",
    "ru",
    "tr",
    "vi",
    "ar",
};

constexpr uint8_t kIdxAuto = 0u;
constexpr uint8_t kIdxEn = 1u;
constexpr uint8_t kIdxZhCn = 2u;
constexpr uint8_t kIdxZhTw = 3u;
constexpr uint8_t kIdxKoKr = 4u;
constexpr uint8_t kIdxDe = 5u;
constexpr uint8_t kIdxEs = 6u;
constexpr uint8_t kIdxFr = 7u;
constexpr uint8_t kIdxPtBr = 8u;
constexpr uint8_t kIdxRu = 9u;
constexpr uint8_t kIdxTr = 10u;
constexpr uint8_t kIdxVi = 11u;
constexpr uint8_t kIdxAr = 12u;

constexpr std::size_t kMaxMenuSettingsBytes = 64u * 1024u;

constexpr uint32_t joaat32(std::string_view text) noexcept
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

static_assert(joaat32("zh-hans") == 0xB45136C5u);
static_assert(joaat32("zh-cn") == 0x137FA7ACu);
static_assert(joaat32("zh_cn") == 0x5E7ECB4Cu);
static_assert(joaat32("zh") == 0xFD3F6CF4u);
static_assert(joaat32("zh-sg") == 0x306BAA1Cu);

struct GameHashEntry {
    uint32_t hash;
    std::string_view lang;
};

constexpr GameHashEntry kGameHashTable[] = {
    // English
    {joaat32("en"), "en"},
    {joaat32("en-us"), "en"},
    {joaat32("en_us"), "en"},
    {joaat32("en-gb"), "en"},
    {joaat32("en_gb"), "en"},
    {joaat32("en-au"), "en"},
    {joaat32("en_au"), "en"},
    {joaat32("en-ca"), "en"},
    {joaat32("en_ca"), "en"},
    {joaat32("american"), "en"},
    {joaat32("english"), "en"},

    // Simplified Chinese
    {joaat32("zh-hans"), "zh-CN"},
    {joaat32("zh_hans"), "zh-CN"},
    {joaat32("zh-hans-cn"), "zh-CN"},
    {joaat32("zh_hans_cn"), "zh-CN"},
    {joaat32("zh-cn"), "zh-CN"},
    {joaat32("zh_cn"), "zh-CN"},
    {joaat32("zh"), "zh-CN"},
    {joaat32("zh-sg"), "zh-CN"},
    {joaat32("zh_sg"), "zh-CN"},
    {joaat32("zh-chs"), "zh-CN"},
    {joaat32("zh_chs"), "zh-CN"},
    {joaat32("chs"), "zh-CN"},
    {joaat32("chinese"), "zh-CN"},
    {joaat32("chinese-simplified"), "zh-CN"},
    {joaat32("chinese_simplified"), "zh-CN"},
    {joaat32("simplified"), "zh-CN"},

    // Traditional Chinese
    {joaat32("zh-hant"), "zh-TW"},
    {joaat32("zh_hant"), "zh-TW"},
    {joaat32("zh-hant-tw"), "zh-TW"},
    {joaat32("zh_hant_tw"), "zh-TW"},
    {joaat32("zh-hant-hk"), "zh-TW"},
    {joaat32("zh_hant_hk"), "zh-TW"},
    {joaat32("zh-tw"), "zh-TW"},
    {joaat32("zh_tw"), "zh-TW"},
    {joaat32("zh-hk"), "zh-TW"},
    {joaat32("zh_hk"), "zh-TW"},
    {joaat32("zh-mo"), "zh-TW"},
    {joaat32("zh_mo"), "zh-TW"},
    {joaat32("zh-cht"), "zh-TW"},
    {joaat32("zh_cht"), "zh-TW"},
    {joaat32("cht"), "zh-TW"},
    {joaat32("chinese-traditional"), "zh-TW"},
    {joaat32("chinese_traditional"), "zh-TW"},
    {joaat32("traditional"), "zh-TW"},

    // Korean
    {joaat32("ko"), "ko-KR"},
    {joaat32("ko-kr"), "ko-KR"},
    {joaat32("ko_kr"), "ko-KR"},
    {joaat32("korean"), "ko-KR"},

    // German
    {joaat32("de"), "de"},
    {joaat32("de-de"), "de"},
    {joaat32("de_de"), "de"},
    {joaat32("german"), "de"},
    {joaat32("deutsch"), "de"},

    // Spanish
    {joaat32("es"), "es"},
    {joaat32("es-es"), "es"},
    {joaat32("es_es"), "es"},
    {joaat32("es-mx"), "es"},
    {joaat32("es_mx"), "es"},
    {joaat32("es-419"), "es"},
    {joaat32("es_419"), "es"},
    {joaat32("spanish"), "es"},
    {joaat32("mexican"), "es"},

    // French
    {joaat32("fr"), "fr"},
    {joaat32("fr-fr"), "fr"},
    {joaat32("fr_fr"), "fr"},
    {joaat32("fr-ca"), "fr"},
    {joaat32("fr_ca"), "fr"},
    {joaat32("french"), "fr"},

    // Brazilian Portuguese
    {joaat32("pt"), "pt-BR"},
    {joaat32("pt-br"), "pt-BR"},
    {joaat32("pt_br"), "pt-BR"},
    {joaat32("pt-pt"), "pt-BR"},
    {joaat32("pt_pt"), "pt-BR"},
    {joaat32("portuguese"), "pt-BR"},
    {joaat32("brazilian"), "pt-BR"},

    // Russian
    {joaat32("ru"), "ru"},
    {joaat32("ru-ru"), "ru"},
    {joaat32("ru_ru"), "ru"},
    {joaat32("russian"), "ru"},

    // Turkish
    {joaat32("tr"), "tr"},
    {joaat32("tr-tr"), "tr"},
    {joaat32("tr_tr"), "tr"},
    {joaat32("turkish"), "tr"},

    // Vietnamese
    {joaat32("vi"), "vi"},
    {joaat32("vi-vn"), "vi"},
    {joaat32("vi_vn"), "vi"},
    {joaat32("vietnamese"), "vi"},

    // Arabic
    {joaat32("ar"), "ar"},
    {joaat32("ar-sa"), "ar"},
    {joaat32("ar_sa"), "ar"},
    {joaat32("ar-ae"), "ar"},
    {joaat32("ar-eg"), "ar"},
    {joaat32("arabic"), "ar"},
};

bool is_ascii_space(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string_view trim_view(std::string_view s) noexcept
{
    while (!s.empty() && is_ascii_space(s.front()))
        s.remove_prefix(1u);
    while (!s.empty() && is_ascii_space(s.back()))
        s.remove_suffix(1u);
    return s;
}

bool has_prefix_segment(std::string_view s, std::string_view prefix) noexcept
{
    return s == prefix || (s.size() > prefix.size() && s.substr(0u, prefix.size()) == prefix &&
                           s[prefix.size()] == '-');
}

bool has_subtag(std::string_view s, std::string_view subtag) noexcept
{
    std::size_t pos = 0u;
    while (pos < s.size()) {
        const std::size_t dash = s.find('-', pos);
        const std::size_t end = (dash == std::string_view::npos) ? s.size() : dash;
        if (s.substr(pos, end - pos) == subtag)
            return true;
        if (dash == std::string_view::npos)
            break;
        pos = dash + 1u;
    }
    return false;
}

uint8_t index_for_canonical(std::string_view canonical) noexcept
{
    for (uint8_t i = 1u; i < kSettingCodes.size(); ++i) {
        if (kSettingCodes[i] == canonical)
            return i;
    }
    return kIdxAuto;
}

uint8_t resolve_index_locked(uint8_t setting_idx,
                             uint8_t game_idx,
                             uint8_t menu_idx,
                             uint8_t os_idx) noexcept
{
    if (setting_idx >= kIdxEn && setting_idx < kSettingCodes.size())
        return setting_idx;
    if (game_idx >= kIdxEn && game_idx < kSettingCodes.size())
        return game_idx;
    if (menu_idx >= kIdxEn && menu_idx < kSettingCodes.size())
        return menu_idx;
    if (os_idx >= kIdxEn && os_idx < kSettingCodes.size())
        return os_idx;
    return kIdxEn;
}

struct CoreLanguageState {
    std::mutex mutex{};
    uint8_t setting_idx = kIdxAuto;
    uint8_t game_idx = kIdxAuto;
    uint8_t menu_idx = kIdxAuto;
    uint8_t os_idx = kIdxAuto;
    std::atomic<uint8_t> active_idx{kIdxEn};
    std::atomic<uint8_t> published_setting_idx{kIdxAuto};
    std::atomic<uint64_t> generation{0u};
};

CoreLanguageState& language_state() noexcept
{
    static CoreLanguageState* instance = new CoreLanguageState();
    return *instance;
}

bool skip_json_ws(std::string_view json, std::size_t& pos) noexcept
{
    while (pos < json.size() && is_ascii_space(json[pos]))
        ++pos;
    return pos < json.size();
}

bool parse_json_string(std::string_view json, std::size_t& pos, std::string& out)
{
    out.clear();
    if (pos >= json.size() || json[pos] != '"')
        return false;
    ++pos;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (ch == '"')
            return true;
        if (static_cast<unsigned char>(ch) < 0x20u)
            return false;
        if (ch == '\\') {
            if (pos >= json.size())
                return false;
            const char esc = json[pos++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (pos + 4u > json.size())
                    return false;
                uint32_t cp = 0u;
                for (std::size_t i = 0u; i < 4u; ++i) {
                    const char hex = json[pos++];
                    cp <<= 4u;
                    if (hex >= '0' && hex <= '9')
                        cp |= static_cast<uint32_t>(hex - '0');
                    else if (hex >= 'a' && hex <= 'f')
                        cp |= static_cast<uint32_t>(hex - 'a' + 10);
                    else if (hex >= 'A' && hex <= 'F')
                        cp |= static_cast<uint32_t>(hex - 'A' + 10);
                    else
                        return false;
                }
                if (cp < 0x80u) {
                    out.push_back(static_cast<char>(cp));
                } else if (cp < 0x800u) {
                    out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                } else {
                    out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
                    out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                }
                break;
            }
            default:
                return false;
            }
        } else {
            out.push_back(ch);
        }
    }
    return false;
}

bool skip_json_value(std::string_view json, std::size_t& pos)
{
    if (!skip_json_ws(json, pos))
        return false;
    const char ch = json[pos];
    if (ch == '"') {
        std::string discarded;
        return parse_json_string(json, pos, discarded);
    }
    if (ch == '{' || ch == '[') {
        const char open = ch;
        const char close = (ch == '{') ? '}' : ']';
        int depth = 1;
        ++pos;
        while (pos < json.size() && depth > 0) {
            const char cur = json[pos];
            if (cur == '"') {
                std::string discarded;
                if (!parse_json_string(json, pos, discarded))
                    return false;
                continue;
            }
            ++pos;
            if (cur == open)
                ++depth;
            else if (cur == close)
                --depth;
        }
        return depth == 0;
    }
    while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && json[pos] != ']' &&
           !is_ascii_space(json[pos])) {
        ++pos;
    }
    return true;
}

bool extract_object_language_field(std::string_view json, std::size_t& pos, std::string& out_value)
{
    out_value.clear();
    if (!skip_json_ws(json, pos) || json[pos] != '{')
        return false;
    ++pos;

    bool found = false;
    while (skip_json_ws(json, pos)) {
        if (json[pos] == '}') {
            ++pos;
            return found;
        }
        std::string key;
        if (!parse_json_string(json, pos, key))
            return false;
        if (!skip_json_ws(json, pos) || json[pos] != ':')
            return false;
        ++pos;
        if (!skip_json_ws(json, pos))
            return false;
        if (key == "language" && json[pos] == '"') {
            if (!parse_json_string(json, pos, out_value))
                return false;
            found = true;
        } else {
            if (!skip_json_value(json, pos))
                return false;
        }
        if (!skip_json_ws(json, pos))
            return false;
        if (json[pos] == ',') {
            ++pos;
            continue;
        }
        if (json[pos] == '}') {
            ++pos;
            return found;
        }
        return false;
    }
    return false;
}

bool extract_vise_menu_json_language(std::string_view json, std::string& out_value)
{
    out_value.clear();
    if (json.size() >= 3u &&
        static_cast<unsigned char>(json[0]) == 0xEFu &&
        static_cast<unsigned char>(json[1]) == 0xBBu &&
        static_cast<unsigned char>(json[2]) == 0xBFu) {
        json.remove_prefix(3u);
    }

    std::size_t pos = 0u;
    if (!skip_json_ws(json, pos) || json[pos] != '{')
        return false;
    ++pos;

    bool has_ui_lang = false;
    std::string ui_lang;
    bool has_top_lang = false;
    std::string top_lang;

    while (skip_json_ws(json, pos)) {
        if (json[pos] == '}')
            break;
        std::string key;
        if (!parse_json_string(json, pos, key))
            return false;
        if (!skip_json_ws(json, pos) || json[pos] != ':')
            return false;
        ++pos;
        if (!skip_json_ws(json, pos))
            return false;

        if (key == "ui" && json[pos] == '{') {
            std::string candidate;
            if (extract_object_language_field(json, pos, candidate)) {
                ui_lang = std::move(candidate);
                has_ui_lang = true;
            }
        } else if (key == "language" && json[pos] == '"') {
            std::string candidate;
            if (!parse_json_string(json, pos, candidate))
                return false;
            top_lang = std::move(candidate);
            has_top_lang = true;
        } else {
            if (!skip_json_value(json, pos))
                return false;
        }

        if (!skip_json_ws(json, pos))
            return false;
        if (json[pos] == ',') {
            ++pos;
            continue;
        }
        if (json[pos] == '}')
            break;
        return false;
    }

    if (has_ui_lang) {
        out_value = std::move(ui_lang);
        return true;
    }
    if (has_top_lang) {
        out_value = std::move(top_lang);
        return true;
    }
    return false;
}

// ---- 12-language PauseUiStrings translation tables --------------------------

#define VISE_NATIVE_LANG_OPTIONS(AUTO_LABEL) \
    {                                        \
        AUTO_LABEL,                          \
        "English",                           \
        "简体中文",                          \
        "繁體中文",                          \
        "한국어",                            \
        "Deutsch",                           \
        "Español",                           \
        "Français",                          \
        "Português (Brasil)",                \
        "Русский",                           \
        "Türkçe",                            \
        "Tiếng Việt",                        \
        "العربية",                           \
    }

constexpr PauseUiStrings kStringsEn = {
    .pause_entry_plugins = "VISE Plugins",
    .sidebar_header = "VISE PLUGINS",
    .sidebar_settings_row = "VISE Settings",
    .sidebar_footer_settings = "SETTINGS",

    .settings_title = "VISE Settings",
    .settings_header_overlay = "VISE SETTINGS",
    .tab_general = "General",
    .tab_advanced = "Advanced",
    .tab_general_upper = "GENERAL",
    .tab_advanced_upper = "ADVANCED",
    .sec_qol = "Quality of Life",
    .sec_compat = "Compatibility",
    .sec_runtime = "Runtime & Hooks",
    .sec_qol_upper = "QUALITY OF LIFE",
    .sec_compat_upper = "COMPATIBILITY",
    .sec_runtime_upper = "RUNTIME & HOOKS",

    .label_language = "Language",
    .help_language = "Display language for VISE Plugins and VISE Settings. Auto follows the game language, then VISE Menu, then Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Auto"),

    .label_hide_cursor = "Hide Cursor on Controller",
    .help_hide_cursor = "Automatically hides the Windows mouse cursor over the game window while using a controller and restores it as soon as you move the mouse or type.",
    .label_auto_skip_intro = "Auto-Skip Title Screen",
    .help_auto_skip_intro = "Automatically advances past the startup title screen into gameplay, even if the game window is in the background.",
    .label_skip_intro_videos = "Skip Intro Videos",
    .help_skip_intro_videos = "Skips startup logo and intro Bink videos before gameplay begins while leaving in-world TVs and menus untouched. Yields to recognized runner skip settings and common IAT/inline hooks.",
    .label_update_reminder = "Update Reminder",
    .help_update_reminder = "Checks GitHub once per session and displays a subtle bottom-right watermark when a newer VISE release is available.",
    .label_frame_gen_compat = "Frame Gen Compatibility",
    .help_frame_gen_compat = "Controls how VISE coordinates its in-process DX12 overlay with DLSS/FSR Frame Generation. Auto keeps overlays active when plugins need them; Safe prioritizes Frame Generation.",
    .label_save_blob = "Story Save Blobs",
    .help_save_blob = "Stores plugin and script state inside story save files. Turn off only if a runner's save subsystem conflicts with save hooks.",
    .label_luau_watch = "Luau Script Hot-Reload",
    .help_luau_watch = "Watches the scripts directory and automatically reloads edited Luau scripts without restarting the game.",
    .label_log_level = "Log Level",
    .help_log_level = "Minimum severity written to vise.log. Keep Info for normal play or switch to Debug when troubleshooting a plugin.",
    .label_game_ui_phone = "Game UI Phone Hooks",
    .help_game_ui_phone = "Enables VISE's native phone app, contacts, and messaging hooks. Disable only if another mod hooks the same phone functions.",
    .label_game_ui_text = "Game UI Text Hooks",
    .help_game_ui_text = "Enables VISE's custom text label and override hooks. Disable only if another mod hooks the same text lookup function.",

    .fg_options = {"Auto", "Safe", "Off"},
    .log_options = {"Error", "Warn", "Info", "Debug"},

    .on_label = "ON",
    .off_label = "OFF",
    .badge_live = "APPLIES IMMEDIATELY",
    .badge_restart = "APPLIES ON NEXT LAUNCH",
    .status_auto_saved = "Changes are saved automatically to vise.ini.",
    .status_restart_needed = "Saved to vise.ini - restart the game for next-launch options to take effect.",
    .status_save_failed = "Failed to save vise.ini - changes are still pending.",
    .prompt_back = "BACK",
    .prompt_change = "CHANGE",
    .prompt_toggle = "TOGGLE",
};

constexpr PauseUiStrings kStringsZhCn = {
    .pause_entry_plugins = "VISE 插件",
    .sidebar_header = "VISE 插件",
    .sidebar_settings_row = "VISE 设置",
    .sidebar_footer_settings = "设置",

    .settings_title = "VISE 设置",
    .settings_header_overlay = "VISE 设置",
    .tab_general = "常规",
    .tab_advanced = "高级",
    .tab_general_upper = "常规",
    .tab_advanced_upper = "高级",
    .sec_qol = "体验优化",
    .sec_compat = "兼容性",
    .sec_runtime = "运行时与钩子",
    .sec_qol_upper = "体验优化",
    .sec_compat_upper = "兼容性",
    .sec_runtime_upper = "运行时与钩子",

    .label_language = "界面语言",
    .help_language = "设置 VISE 插件列表与 VISE 设置页面的显示语言。“自动”依次跟随游戏语言、VISE 菜单语言与系统语言。",
    .language_options = VISE_NATIVE_LANG_OPTIONS("自动"),

    .label_hide_cursor = "手柄操作时隐藏鼠标指针",
    .help_hide_cursor = "使用手柄游玩时自动隐藏游戏窗口上的 Windows 鼠标指针，移动鼠标或按键后立即恢复显示。",
    .label_auto_skip_intro = "自动跳过标题界面",
    .help_auto_skip_intro = "启动后自动跳过标题界面进入游戏，即使游戏窗口处于后台也会生效。",
    .label_skip_intro_videos = "跳过开场动画",
    .help_skip_intro_videos = "跳过进入游戏前的启动徽标与开场 Bink 视频，不影响菜单背景和游戏内电视/过场动画。",
    .label_update_reminder = "更新提醒",
    .help_update_reminder = "每次启动时向 GitHub 检查一次新版本，若有更新则在右下角显示简洁提示水印。",
    .label_frame_gen_compat = "帧生成兼容模式",
    .help_frame_gen_compat = "控制 VISE 进程内 DX12 叠加层与 DLSS/FSR 帧生成的协作方式。“自动”按插件需求启用，“安全”优先保障帧生成。",
    .label_save_blob = "剧情存档扩展数据",
    .help_save_blob = "将插件和脚本状态随剧情存档一并保存。仅在启动器存档子系统与存档钩子冲突时关闭。",
    .label_luau_watch = "Luau 脚本热重载",
    .help_luau_watch = "监视 scripts 目录，在修改 Luau 脚本后自动重载，无需重启游戏。",
    .label_log_level = "日志级别",
    .help_log_level = "写入 vise.log 的最低日志等级。日常游玩建议保持“信息”，排查插件问题时可切换到“调试”。",
    .label_game_ui_phone = "游戏 UI 手机钩子",
    .help_game_ui_phone = "启用 VISE 原生手机应用、联系人与短信钩子。仅在与其他修改同一手机函数的模组冲突时关闭。",
    .label_game_ui_text = "游戏 UI 文本钩子",
    .help_game_ui_text = "启用 VISE 自定义文本标签与覆写钩子。仅在与其他挂钩文本查询函数的模组冲突时关闭。",

    .fg_options = {"自动", "安全", "关闭"},
    .log_options = {"错误", "警告", "信息", "调试"},

    .on_label = "开启",
    .off_label = "关闭",
    .badge_live = "立即生效",
    .badge_restart = "下次启动生效",
    .status_auto_saved = "更改会自动保存到 vise.ini。",
    .status_restart_needed = "已保存到 vise.ini，重启游戏后“下次启动生效”的选项将生效。",
    .status_save_failed = "保存 vise.ini 失败，更改尚未写入磁盘。",
    .prompt_back = "返回",
    .prompt_change = "更改",
    .prompt_toggle = "切换",
};

constexpr PauseUiStrings kStringsZhTw = {
    .pause_entry_plugins = "VISE 外掛",
    .sidebar_header = "VISE 外掛",
    .sidebar_settings_row = "VISE 設定",
    .sidebar_footer_settings = "設定",

    .settings_title = "VISE 設定",
    .settings_header_overlay = "VISE 設定",
    .tab_general = "一般",
    .tab_advanced = "進階",
    .tab_general_upper = "一般",
    .tab_advanced_upper = "進階",
    .sec_qol = "體驗最佳化",
    .sec_compat = "相容性",
    .sec_runtime = "執行階段與掛鉤",
    .sec_qol_upper = "體驗最佳化",
    .sec_compat_upper = "相容性",
    .sec_runtime_upper = "執行階段與掛鉤",

    .label_language = "介面語言",
    .help_language = "設定 VISE 外掛清單與 VISE 設定頁面的顯示語言。「自動」會依序跟隨遊戲語言、VISE 選單語言與系統語言。",
    .language_options = VISE_NATIVE_LANG_OPTIONS("自動"),

    .label_hide_cursor = "使用控制器時隱藏游標",
    .help_hide_cursor = "使用控制器遊玩時自動隱藏遊戲視窗上的 Windows 滑鼠游標，移動滑鼠或鍵入時立即恢復。",
    .label_auto_skip_intro = "自動略過標題畫面",
    .help_auto_skip_intro = "啟動後自動略過標題畫面進入遊戲，即使遊戲視窗位於背景也會生效。",
    .label_skip_intro_videos = "略過開場影片",
    .help_skip_intro_videos = "略過進入遊戲前的啟動標誌與開場 Bink 影片，不影響選單背景與遊戲內電視或過場動畫。",
    .label_update_reminder = "更新提醒",
    .help_update_reminder = "每次啟動向 GitHub 檢查一次最新版本，若有新版則於右下角顯示低調提示浮水印。",
    .label_frame_gen_compat = "影格生成相容模式",
    .help_frame_gen_compat = "控制 VISE 處理程序內 DX12 疊加層與 DLSS/FSR 影格生成的協調方式。「自動」視外掛需求啟用，「安全」優先確保影格生成。",
    .label_save_blob = "劇情存檔擴充資料",
    .help_save_blob = "將外掛與腳本狀態一併寫入劇情存檔。僅在啟動器存檔子系統與存檔掛鉤衝突時停用。",
    .label_luau_watch = "Luau 腳本熱重載",
    .help_luau_watch = "監看 scripts 目錄，編輯 Luau 腳本後自動重新載入，無須重啟遊戲。",
    .label_log_level = "記錄層級",
    .help_log_level = "寫入 vise.log 的最低嚴重層級。一般遊玩建議維持「資訊」，除錯外掛時可切換為「除錯」。",
    .label_game_ui_phone = "遊戲 UI 手機掛鉤",
    .help_game_ui_phone = "啟用 VISE 原生手機應用、聯絡人與訊息掛鉤。僅在與其他掛鉤相同手機函式的模組衝突時停用。",
    .label_game_ui_text = "遊戲 UI 文字掛鉤",
    .help_game_ui_text = "啟用 VISE 自訂文字標籤與覆寫掛鉤。僅在與其他掛鉤文字查詢函式的模組衝突時停用。",

    .fg_options = {"自動", "安全", "關閉"},
    .log_options = {"錯誤", "警告", "資訊", "除錯"},

    .on_label = "開啟",
    .off_label = "關閉",
    .badge_live = "立即套用",
    .badge_restart = "下次啟動套用",
    .status_auto_saved = "變更會自動儲存至 vise.ini。",
    .status_restart_needed = "已儲存至 vise.ini，請重新啟動遊戲以套用下次啟動選項。",
    .status_save_failed = "儲存 vise.ini 失敗，變更仍尚未寫入。",
    .prompt_back = "返回",
    .prompt_change = "變更",
    .prompt_toggle = "切換",
};

constexpr PauseUiStrings kStringsKoKr = {
    .pause_entry_plugins = "VISE 플러그인",
    .sidebar_header = "VISE 플러그인",
    .sidebar_settings_row = "VISE 설정",
    .sidebar_footer_settings = "설정",

    .settings_title = "VISE 설정",
    .settings_header_overlay = "VISE 설정",
    .tab_general = "일반",
    .tab_advanced = "고급",
    .tab_general_upper = "일반",
    .tab_advanced_upper = "고급",
    .sec_qol = "편의 기능",
    .sec_compat = "호환성",
    .sec_runtime = "런타임 및 훅",
    .sec_qol_upper = "편의 기능",
    .sec_compat_upper = "호환성",
    .sec_runtime_upper = "런타임 및 훅",

    .label_language = "언어",
    .help_language = "VISE 플러그인과 VISE 설정 화면의 표시 언어입니다. 자동은 게임 언어, VISE 메뉴, Windows 순으로 따릅니다.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("자동"),

    .label_hide_cursor = "컨트롤러 사용 시 커서 숨기기",
    .help_hide_cursor = "컨트롤러를 사용하는 동안 게임 창 위의 Windows 마우스 커서를 자동으로 숨기고 마우스나 키보드를 사용하면 복원합니다.",
    .label_auto_skip_intro = "타이틀 화면 자동 건너뛰기",
    .help_auto_skip_intro = "게임 창이 백그라운드에 있어도 시작 타이틀 화면을 자동으로 넘기고 게임으로 진입합니다.",
    .label_skip_intro_videos = "인트로 영상 건너뛰기",
    .help_skip_intro_videos = "메뉴 배경과 게임 내 TV·컷신은 유지하면서 시작 로고와 인트로 Bink 영상만 건너뜁니다.",
    .label_update_reminder = "업데이트 알림",
    .help_update_reminder = "세션당 한 번 GitHub를 확인하여 새 VISE 버전이 있으면 우측 하단에 간단한 워터마크를 표시합니다.",
    .label_frame_gen_compat = "프레임 생성 호환성",
    .help_frame_gen_compat = "VISE 내부 DX12 오버레이와 DLSS/FSR 프레임 생성의 동작을 제어합니다. 자동은 플러그인 필요 시 활성화, 안전은 프레임 생성을 우선합니다.",
    .label_save_blob = "스토리 세이브 확장 데이터",
    .help_save_blob = "스토리 세이브 파일에 플러그인 및 스크립트 상태를 저장합니다. 런처 세이브 기능과 충돌할 때만 끄세요.",
    .label_luau_watch = "Luau 스크립트 핫 리로드",
    .help_luau_watch = "scripts 폴더를 감시하여 수정된 Luau 스크립트를 재시작 없이 자동으로 다시 불러옵니다.",
    .label_log_level = "로그 수준",
    .help_log_level = "vise.log에 기록할 최소 심각도입니다. 평소에는 정보로 두고 문제 해결 시 디버그로 전환하세요.",
    .label_game_ui_phone = "게임 UI 휴대폰 훅",
    .help_game_ui_phone = "VISE 네이티브 휴대폰 앱, 연락처 및 메시지 훅을 활성화합니다. 다른 모드와 충돌할 때만 비활성화하세요.",
    .label_game_ui_text = "게임 UI 텍스트 훅",
    .help_game_ui_text = "VISE 사용자 지정 텍스트 라벨 및 재정의 훅을 활성화합니다. 다른 모드와 충돌할 때만 비활성화하세요.",

    .fg_options = {"자동", "안전", "끄기"},
    .log_options = {"오류", "경고", "정보", "디버그"},

    .on_label = "켜기",
    .off_label = "끄기",
    .badge_live = "즉시 적용",
    .badge_restart = "다음 실행 시 적용",
    .status_auto_saved = "변경 사항은 vise.ini에 자동으로 저장됩니다.",
    .status_restart_needed = "vise.ini에 저장됨 - 다음 실행 시 적용되는 옵션을 반영하려면 게임을 재시작하세요.",
    .status_save_failed = "vise.ini 저장에 실패했습니다 - 변경 사항이 아직 대기 중입니다.",
    .prompt_back = "뒤로",
    .prompt_change = "변경",
    .prompt_toggle = "전환",
};

constexpr PauseUiStrings kStringsDe = {
    .pause_entry_plugins = "VISE-Plugins",
    .sidebar_header = "VISE-PLUGINS",
    .sidebar_settings_row = "VISE-Einstellungen",
    .sidebar_footer_settings = "EINSTELLUNGEN",

    .settings_title = "VISE-Einstellungen",
    .settings_header_overlay = "VISE-EINSTELLUNGEN",
    .tab_general = "Allgemein",
    .tab_advanced = "Erweitert",
    .tab_general_upper = "ALLGEMEIN",
    .tab_advanced_upper = "ERWEITERT",
    .sec_qol = "Komfort",
    .sec_compat = "Kompatibilität",
    .sec_runtime = "Laufzeit & Hooks",
    .sec_qol_upper = "KOMFORT",
    .sec_compat_upper = "KOMPATIBILITÄT",
    .sec_runtime_upper = "LAUFZEIT & HOOKS",

    .label_language = "Sprache",
    .help_language = "Anzeigesprache für VISE-Plugins und VISE-Einstellungen. Automatisch folgt zuerst der Spielsprache, dann dem VISE-Menü, dann Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Automatisch"),

    .label_hide_cursor = "Mauszeiger bei Controller ausblenden",
    .help_hide_cursor = "Blendet den Windows-Mauszeiger über dem Spielfenster bei Controller-Steuerung automatisch aus und zeigt ihn bei Maus- oder Tastatureingabe wieder an.",
    .label_auto_skip_intro = "Titelbildschirm überspringen",
    .help_auto_skip_intro = "Überspringt beim Start automatisch den Titelbildschirm bis ins Spiel, auch wenn das Fenster im Hintergrund liegt.",
    .label_skip_intro_videos = "Intro-Videos überspringen",
    .help_skip_intro_videos = "Überspringt Startlogos und Intro-Bink-Videos vor dem Spielstart, während Menühintergründe und Spiel-TVs unberührt bleiben.",
    .label_update_reminder = "Update-Hinweis",
    .help_update_reminder = "Prüft einmal pro Sitzung auf GitHub nach einer neueren VISE-Version und zeigt unten rechts ein dezentes Wasserzeichen an.",
    .label_frame_gen_compat = "Frame-Gen-Kompatibilität",
    .help_frame_gen_compat = "Steuert das Zusammenspiel zwischen DX12-Overlay und DLSS/FSR Frame Generation. Automatisch aktiviert Overlays bei Bedarf; Sicher bevorzugt Frame Generation.",
    .label_save_blob = "Story-Speicherdaten",
    .help_save_blob = "Speichert Plugin- und Skriptzustände in Story-Spielständen. Nur deaktivieren, wenn ein Runner-Speichersystem mit Hooks kollidiert.",
    .label_luau_watch = "Luau-Skript-Hot-Reload",
    .help_luau_watch = "Überwacht den Ordner scripts und lädt bearbeitete Luau-Skripte ohne Spielneustart automatisch neu.",
    .label_log_level = "Protokollstufe",
    .help_log_level = "Mindeststufe für vise.log. Für normales Spielen bei Info belassen oder zur Fehlersuche auf Debug stellen.",
    .label_game_ui_phone = "Spiel-UI-Telefon-Hooks",
    .help_game_ui_phone = "Aktiviert native Telefon-App-, Kontakt- und Nachrichten-Hooks von VISE. Nur bei Konflikten mit anderen Mods deaktivieren.",
    .label_game_ui_text = "Spiel-UI-Text-Hooks",
    .help_game_ui_text = "Aktiviert benutzerdefinierte Textlabel- und Überschreibungs-Hooks von VISE. Nur bei Konflikten mit anderen Mods deaktivieren.",

    .fg_options = {"Auto", "Sicher", "Aus"},
    .log_options = {"Fehler", "Warnung", "Info", "Debug"},

    .on_label = "EIN",
    .off_label = "AUS",
    .badge_live = "WIRKT SOFORT",
    .badge_restart = "AB NÄCHSTEM START",
    .status_auto_saved = "Änderungen werden automatisch in vise.ini gespeichert.",
    .status_restart_needed = "In vise.ini gespeichert - Spiel neu starten, um Neustart-Optionen zu übernehmen.",
    .status_save_failed = "Fehler beim Speichern von vise.ini - Änderungen stehen noch aus.",
    .prompt_back = "ZURÜCK",
    .prompt_change = "ÄNDERN",
    .prompt_toggle = "UMSCHALTEN",
};

constexpr PauseUiStrings kStringsEs = {
    .pause_entry_plugins = "Plugins de VISE",
    .sidebar_header = "PLUGINS DE VISE",
    .sidebar_settings_row = "Ajustes de VISE",
    .sidebar_footer_settings = "AJUSTES",

    .settings_title = "Ajustes de VISE",
    .settings_header_overlay = "AJUSTES DE VISE",
    .tab_general = "General",
    .tab_advanced = "Avanzado",
    .tab_general_upper = "GENERAL",
    .tab_advanced_upper = "AVANZADO",
    .sec_qol = "Calidad de vida",
    .sec_compat = "Compatibilidad",
    .sec_runtime = "Entorno y hooks",
    .sec_qol_upper = "CALIDAD DE VIDA",
    .sec_compat_upper = "COMPATIBILIDAD",
    .sec_runtime_upper = "ENTORNO Y HOOKS",

    .label_language = "Idioma",
    .help_language = "Idioma de interfaz para Plugins y Ajustes de VISE. Automático sigue primero el idioma del juego, luego VISE Menu y después Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Automático"),

    .label_hide_cursor = "Ocultar cursor con mando",
    .help_hide_cursor = "Oculta automáticamente el cursor de Windows sobre la ventana del juego al usar mando y lo restaura al mover el ratón o escribir.",
    .label_auto_skip_intro = "Omitir pantalla de título",
    .help_auto_skip_intro = "Avanza automáticamente desde la pantalla de título inicial al juego, incluso si la ventana está en segundo plano.",
    .label_skip_intro_videos = "Omitir vídeos de intro",
    .help_skip_intro_videos = "Omite los logos y vídeos Bink iniciales antes de jugar, dejando intactos los menús y las televisiones o escenas del juego.",
    .label_update_reminder = "Aviso de actualización",
    .help_update_reminder = "Consulta GitHub una vez por sesión y muestra una marca discreta abajo a la derecha cuando hay una versión más reciente de VISE.",
    .label_frame_gen_compat = "Compatibilidad con Frame Gen",
    .help_frame_gen_compat = "Controla cómo coordina VISE su capa DX12 con DLSS/FSR Frame Generation. Auto mantiene la capa si un plugin la necesita; Seguro prioriza Frame Generation.",
    .label_save_blob = "Datos en partidas del modo historia",
    .help_save_blob = "Guarda el estado de plugins y scripts dentro de las partidas guardadas. Desactívalo solo si hay conflicto con el sistema de guardado.",
    .label_luau_watch = "Recarga en caliente de Luau",
    .help_luau_watch = "Vigila la carpeta scripts y recarga automáticamente los scripts Luau editados sin reiniciar el juego.",
    .label_log_level = "Nivel de registro",
    .help_log_level = "Nivel mínimo escrito en vise.log. Mantén Info para jugar normalmente o cambia a Debug al depurar un plugin.",
    .label_game_ui_phone = "Hooks de teléfono de interfaz",
    .help_game_ui_phone = "Activa los hooks nativos de apps, contactos y mensajes del teléfono. Desactívalo solo si otro mod usa las mismas funciones.",
    .label_game_ui_text = "Hooks de texto de interfaz",
    .help_game_ui_text = "Activa las etiquetas y sustituciones de texto personalizadas de VISE. Desactívalo solo si otro mod modifica la búsqueda de texto.",

    .fg_options = {"Auto", "Seguro", "No"},
    .log_options = {"Error", "Aviso", "Info", "Debug"},

    .on_label = "SÍ",
    .off_label = "NO",
    .badge_live = "SE APLICA AL INSTANTE",
    .badge_restart = "AL PRÓXIMO INICIO",
    .status_auto_saved = "Los cambios se guardan automáticamente en vise.ini.",
    .status_restart_needed = "Guardado en vise.ini: reinicia el juego para aplicar las opciones de próximo inicio.",
    .status_save_failed = "No se pudo guardar vise.ini: los cambios siguen pendientes.",
    .prompt_back = "VOLVER",
    .prompt_change = "CAMBIAR",
    .prompt_toggle = "ALTERNAR",
};

constexpr PauseUiStrings kStringsFr = {
    .pause_entry_plugins = "Plugins VISE",
    .sidebar_header = "PLUGINS VISE",
    .sidebar_settings_row = "Paramètres VISE",
    .sidebar_footer_settings = "PARAMÈTRES",

    .settings_title = "Paramètres VISE",
    .settings_header_overlay = "PARAMÈTRES VISE",
    .tab_general = "Général",
    .tab_advanced = "Avancé",
    .tab_general_upper = "GÉNÉRAL",
    .tab_advanced_upper = "AVANCÉ",
    .sec_qol = "Confort",
    .sec_compat = "Compatibilité",
    .sec_runtime = "Exécution et hooks",
    .sec_qol_upper = "CONFORT",
    .sec_compat_upper = "COMPATIBILITÉ",
    .sec_runtime_upper = "EXÉCUTION ET HOOKS",

    .label_language = "Langue",
    .help_language = "Langue d'affichage des plugins et paramètres VISE. Automatique suit la langue du jeu, puis VISE Menu, puis Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Automatique"),

    .label_hide_cursor = "Masquer le curseur à la manette",
    .help_hide_cursor = "Masque automatiquement le curseur Windows sur la fenêtre du jeu lors de l'utilisation d'une manette et le rétablit dès que vous bougez la souris ou tapez.",
    .label_auto_skip_intro = "Passer l'écran titre",
    .help_auto_skip_intro = "Passe automatiquement l'écran titre au démarrage pour entrer en jeu, même lorsque la fenêtre est en arrière-plan.",
    .label_skip_intro_videos = "Passer les vidéos d'intro",
    .help_skip_intro_videos = "Ignore les logos et vidéos Bink d'introduction avant le jeu, sans toucher aux menus ni aux téléviseurs et cinématiques.",
    .label_update_reminder = "Rappel de mise à jour",
    .help_update_reminder = "Vérifie GitHub une fois par session et affiche un discret filigrane en bas à droite lorsqu'une version plus récente de VISE existe.",
    .label_frame_gen_compat = "Compatibilité Frame Gen",
    .help_frame_gen_compat = "Gère la coordination entre l'overlay DX12 et DLSS/FSR Frame Generation. Auto active l'overlay si nécessaire ; Sûr privilégie Frame Generation.",
    .label_save_blob = "Données dans les sauvegardes",
    .help_save_blob = "Enregistre l'état des plugins et scripts dans les sauvegardes histoire. Désactivez uniquement en cas de conflit de sauvegarde.",
    .label_luau_watch = "Rechargement auto Luau",
    .help_luau_watch = "Surveille le dossier scripts et recharge automatiquement les scripts Luau modifiés sans redémarrer le jeu.",
    .label_log_level = "Niveau de journal",
    .help_log_level = "Sévérité minimale écrite dans vise.log. Gardez Info en jeu normal ou passez à Debug pour diagnostiquer un plugin.",
    .label_game_ui_phone = "Hooks téléphone IU",
    .help_game_ui_phone = "Active les hooks natifs d'applications, contacts et messages du téléphone. Désactivez uniquement si un autre mod les utilise.",
    .label_game_ui_text = "Hooks texte IU",
    .help_game_ui_text = "Active les libellés et remplacements de texte personnalisés de VISE. Désactivez uniquement en cas de conflit avec un autre mod.",

    .fg_options = {"Auto", "Sûr", "Désact."},
    .log_options = {"Erreur", "Avert.", "Info", "Debug"},

    .on_label = "OUI",
    .off_label = "NON",
    .badge_live = "EFFET IMMÉDIAT",
    .badge_restart = "AU PROCHAIN LANCEMENT",
    .status_auto_saved = "Les modifications sont enregistrées automatiquement dans vise.ini.",
    .status_restart_needed = "Enregistré dans vise.ini - redémarrez le jeu pour appliquer les options au prochain lancement.",
    .status_save_failed = "Échec de l'enregistrement de vise.ini - les modifications restent en attente.",
    .prompt_back = "RETOUR",
    .prompt_change = "MODIFIER",
    .prompt_toggle = "BASCULER",
};

constexpr PauseUiStrings kStringsPtBr = {
    .pause_entry_plugins = "Plugins VISE",
    .sidebar_header = "PLUGINS VISE",
    .sidebar_settings_row = "Configurações VISE",
    .sidebar_footer_settings = "CONFIGURAÇÕES",

    .settings_title = "Configurações VISE",
    .settings_header_overlay = "CONFIGURAÇÕES VISE",
    .tab_general = "Geral",
    .tab_advanced = "Avançado",
    .tab_general_upper = "GERAL",
    .tab_advanced_upper = "AVANÇADO",
    .sec_qol = "Qualidade de vida",
    .sec_compat = "Compatibilidade",
    .sec_runtime = "Execução e hooks",
    .sec_qol_upper = "QUALIDADE DE VIDA",
    .sec_compat_upper = "COMPATIBILIDADE",
    .sec_runtime_upper = "EXECUÇÃO E HOOKS",

    .label_language = "Idioma",
    .help_language = "Idioma de exibição para Plugins e Configurações do VISE. Automático segue o idioma do jogo, depois o VISE Menu e o Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Automático"),

    .label_hide_cursor = "Ocultar cursor no controle",
    .help_hide_cursor = "Oculta automaticamente o cursor do Windows sobre a janela do jogo ao usar controle e o restaura ao mover o mouse ou digitar.",
    .label_auto_skip_intro = "Pular tela de título",
    .help_auto_skip_intro = "Avança automaticamente da tela de título inicial para o jogo, mesmo quando a janela está em segundo plano.",
    .label_skip_intro_videos = "Pular vídeos de abertura",
    .help_skip_intro_videos = "Pula logotipos e vídeos Bink de abertura antes do jogo, mantendo intactos os menus e TVs ou cutscenes no mundo.",
    .label_update_reminder = "Lembrete de atualização",
    .help_update_reminder = "Verifica o GitHub uma vez por sessão e exibe uma marca discreta no canto inferior direito quando há uma nova versão do VISE.",
    .label_frame_gen_compat = "Compatibilidade Frame Gen",
    .help_frame_gen_compat = "Controla como o VISE coordena a sobreposição DX12 com DLSS/FSR Frame Generation. Auto ativa quando plugins precisam; Seguro prioriza Frame Generation.",
    .label_save_blob = "Dados nos saves de história",
    .help_save_blob = "Armazena o estado de plugins e scripts nos arquivos de save da história. Desative apenas se houver conflito com o sistema de save.",
    .label_luau_watch = "Recarga automática Luau",
    .help_luau_watch = "Monitora a pasta scripts e recarrega automaticamente scripts Luau editados sem reiniciar o jogo.",
    .label_log_level = "Nível de log",
    .help_log_level = "Gravidade mínima gravada em vise.log. Mantenha Info para uso normal ou mude para Debug ao diagnosticar um plugin.",
    .label_game_ui_phone = "Hooks de celular da UI",
    .help_game_ui_phone = "Ativa os hooks nativos de aplicativos, contatos e mensagens do celular. Desative apenas se outro mod usar as mesmas funções.",
    .label_game_ui_text = "Hooks de texto da UI",
    .help_game_ui_text = "Ativa rótulos e substituições de texto personalizados do VISE. Desative apenas se outro mod interceptar a busca de texto.",

    .fg_options = {"Auto", "Seguro", "Deslig."},
    .log_options = {"Erro", "Aviso", "Info", "Debug"},

    .on_label = "LIG",
    .off_label = "DESL",
    .badge_live = "APLICA NA HORA",
    .badge_restart = "NO PRÓXIMO INÍCIO",
    .status_auto_saved = "As alterações são salvas automaticamente em vise.ini.",
    .status_restart_needed = "Salvo em vise.ini - reinicie o jogo para aplicar as opções do próximo início.",
    .status_save_failed = "Falha ao salvar vise.ini - as alterações ainda estão pendentes.",
    .prompt_back = "VOLTAR",
    .prompt_change = "ALTERAR",
    .prompt_toggle = "ALTERNAR",
};

constexpr PauseUiStrings kStringsRu = {
    .pause_entry_plugins = "Плагины VISE",
    .sidebar_header = "ПЛАГИНЫ VISE",
    .sidebar_settings_row = "Настройки VISE",
    .sidebar_footer_settings = "НАСТРОЙКИ",

    .settings_title = "Настройки VISE",
    .settings_header_overlay = "НАСТРОЙКИ VISE",
    .tab_general = "Основные",
    .tab_advanced = "Расширенные",
    .tab_general_upper = "ОСНОВНЫЕ",
    .tab_advanced_upper = "РАСШИРЕННЫЕ",
    .sec_qol = "Удобство",
    .sec_compat = "Совместимость",
    .sec_runtime = "Среда и хуки",
    .sec_qol_upper = "УДОБСТВО",
    .sec_compat_upper = "СОВМЕСТИМОСТЬ",
    .sec_runtime_upper = "СРЕДА И ХУКИ",

    .label_language = "Язык",
    .help_language = "Язык интерфейса для плагинов и настроек VISE. «Авто» следует языку игры, затем VISE Menu, затем Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Авто"),

    .label_hide_cursor = "Скрывать курсор с геймпадом",
    .help_hide_cursor = "Автоматически скрывает курсор Windows поверх окна игры при использовании геймпада и возвращает его при движении мыши или нажатии клавиш.",
    .label_auto_skip_intro = "Пропуск титульного экрана",
    .help_auto_skip_intro = "Автоматически пропускает стартовый титульный экран и переходит в игру, даже если окно находится в фоне.",
    .label_skip_intro_videos = "Пропуск вступительных роликов",
    .help_skip_intro_videos = "Пропускает логотипы и стартовые Bink-ролики до начала игры, не затрагивая фоны меню и внутриигровые телевизоры.",
    .label_update_reminder = "Напоминание об обновлении",
    .help_update_reminder = "Раз за сессию проверяет GitHub и показывает ненавязчивую метку внизу справа при выходе новой версии VISE.",
    .label_frame_gen_compat = "Совместимость Frame Gen",
    .help_frame_gen_compat = "Управляет взаимодействием оверлея DX12 с DLSS/FSR Frame Generation. Авто включает оверлей при необходимости; Безопасно даёт приоритет Frame Generation.",
    .label_save_blob = "Данные в сюжетных сохранениях",
    .help_save_blob = "Сохраняет состояние плагинов и скриптов внутри сюжетных сохранений. Отключайте только при конфликте с системой сохранений.",
    .label_luau_watch = "Горячая перезагрузка Luau",
    .help_luau_watch = "Отслеживает папку scripts и автоматически перезагружает изменённые скрипты Luau без перезапуска игры.",
    .label_log_level = "Уровень журнала",
    .help_log_level = "Минимальный уровень записей в vise.log. Для обычной игры оставьте Инфо, а для отладки плагинов переключите на Отладка.",
    .label_game_ui_phone = "Хуки телефона интерфейса",
    .help_game_ui_phone = "Включает встроенные хуки приложений, контактов и сообщений телефона. Отключайте только при конфликте с другим модом.",
    .label_game_ui_text = "Хуки текста интерфейса",
    .help_game_ui_text = "Включает пользовательские текстовые метки и замены VISE. Отключайте только при конфликте с другим модом.",

    .fg_options = {"Авто", "Безоп.", "Выкл"},
    .log_options = {"Ошибка", "Предупр.", "Инфо", "Отладка"},

    .on_label = "ВКЛ",
    .off_label = "ВЫКЛ",
    .badge_live = "ПРИМЕНЯЕТСЯ СРАЗУ",
    .badge_restart = "ПОСЛЕ ПЕРЕЗАПУСКА",
    .status_auto_saved = "Изменения автоматически сохраняются в vise.ini.",
    .status_restart_needed = "Сохранено в vise.ini — перезапустите игру, чтобы применить отложенные параметры.",
    .status_save_failed = "Не удалось сохранить vise.ini — изменения ещё не записаны.",
    .prompt_back = "НАЗАД",
    .prompt_change = "ИЗМЕНИТЬ",
    .prompt_toggle = "ПЕРЕКЛЮЧИТЬ",
};

constexpr PauseUiStrings kStringsTr = {
    .pause_entry_plugins = "VISE Eklentileri",
    .sidebar_header = "VISE EKLENTİLERİ",
    .sidebar_settings_row = "VISE Ayarları",
    .sidebar_footer_settings = "AYARLAR",

    .settings_title = "VISE Ayarları",
    .settings_header_overlay = "VISE AYARLARI",
    .tab_general = "Genel",
    .tab_advanced = "Gelişmiş",
    .tab_general_upper = "GENEL",
    .tab_advanced_upper = "GELİŞMİŞ",
    .sec_qol = "Yaşam Kalitesi",
    .sec_compat = "Uyumluluk",
    .sec_runtime = "Çalışma Zamanı ve Kancalar",
    .sec_qol_upper = "YAŞAM KALİTESİ",
    .sec_compat_upper = "UYUMLULUK",
    .sec_runtime_upper = "ÇALIŞMA ZAMANI VE KANCALAR",

    .label_language = "Dil",
    .help_language = "VISE Eklentileri ve VISE Ayarları arayüz dili. Otomatik seçeneği önce oyun dilini, sonra VISE Menu ve Windows dilini izler.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Otomatik"),

    .label_hide_cursor = "Kumandada İmleci Gizle",
    .help_hide_cursor = "Oyun kumandası kullanırken oyun penceresi üzerindeki Windows fare imlecini otomatik gizler; fareyi hareket ettirince veya yazınca geri getirir.",
    .label_auto_skip_intro = "Başlık Ekranını Otomatik Geç",
    .help_auto_skip_intro = "Oyun penceresi arka planda olsa bile başlangıç başlık ekranını otomatik olarak geçip oyuna girer.",
    .label_skip_intro_videos = "Giriş Videolarını Atla",
    .help_skip_intro_videos = "Menü arka planlarına ve oyun içi TV veya ara sahnelere dokunmadan başlangıç logo ve Bink videolarını atlar.",
    .label_update_reminder = "Güncelleme Hatırlatıcısı",
    .help_update_reminder = "Her oturumda bir kez GitHub'ı kontrol eder ve daha yeni bir VISE sürümü varsa sağ altta sade bir filigran gösterir.",
    .label_frame_gen_compat = "Kare Oluşturma Uyumluluğu",
    .help_frame_gen_compat = "VISE DX12 katmanının DLSS/FSR Frame Generation ile eşgüdümünü yönetir. Otomatik gerektiğinde etkinleştirir; Güvenli kare oluşturmaya öncelik verir.",
    .label_save_blob = "Hikâye Kayıt Verileri",
    .help_save_blob = "Eklenti ve betik durumunu hikâye kayıt dosyalarında saklar. Yalnızca kayıt sistemiyle çakışma varsa kapatın.",
    .label_luau_watch = "Luau Betiği Canlı Yenileme",
    .help_luau_watch = "scripts klasörünü izler ve düzenlenen Luau betiklerini oyunu yeniden başlatmadan otomatik olarak yeniden yükler.",
    .label_log_level = "Günlük Düzeyi",
    .help_log_level = "vise.log dosyasına yazılacak en düşük önem düzeyi. Normal kullanım için Bilgi, sorun giderme için Hata Ayıklama seçin.",
    .label_game_ui_phone = "Oyun Arayüzü Telefon Kancaları",
    .help_game_ui_phone = "VISE yerel telefon uygulaması, kişiler ve mesaj kancalarını etkinleştirir. Yalnızca başka bir modla çakışırsa kapatın.",
    .label_game_ui_text = "Oyun Arayüzü Metin Kancaları",
    .help_game_ui_text = "VISE özel metin etiketi ve geçersiz kılma kancalarını etkinleştirir. Yalnızca başka bir modla çakışırsa kapatın.",

    .fg_options = {"Oto", "Güvenli", "Kapalı"},
    .log_options = {"Hata", "Uyarı", "Bilgi", "Hata Ayıkla"},

    .on_label = "AÇIK",
    .off_label = "KAPALI",
    .badge_live = "HEMEN UYGULANIR",
    .badge_restart = "SONRAKİ BAŞLATMADA",
    .status_auto_saved = "Değişiklikler otomatik olarak vise.ini dosyasına kaydedilir.",
    .status_restart_needed = "vise.ini kaydedildi - sonraki başlatma seçenekleri için oyunu yeniden başlatın.",
    .status_save_failed = "vise.ini kaydedilemedi - değişiklikler hâlâ beklemede.",
    .prompt_back = "GERİ",
    .prompt_change = "DEĞİŞTİR",
    .prompt_toggle = "AÇ/KAPAT",
};

constexpr PauseUiStrings kStringsVi = {
    .pause_entry_plugins = "Plugin VISE",
    .sidebar_header = "PLUGIN VISE",
    .sidebar_settings_row = "Cài đặt VISE",
    .sidebar_footer_settings = "CÀI ĐẶT",

    .settings_title = "Cài đặt VISE",
    .settings_header_overlay = "CÀI ĐẶT VISE",
    .tab_general = "Chung",
    .tab_advanced = "Nâng cao",
    .tab_general_upper = "CHUNG",
    .tab_advanced_upper = "NÂNG CAO",
    .sec_qol = "Tiện ích",
    .sec_compat = "Tương thích",
    .sec_runtime = "Thực thi & Hook",
    .sec_qol_upper = "TIỆN ÍCH",
    .sec_compat_upper = "TƯƠNG THÍCH",
    .sec_runtime_upper = "THỰC THI & HOOK",

    .label_language = "Ngôn ngữ",
    .help_language = "Ngôn ngữ hiển thị cho Plugin VISE và Cài đặt VISE. Tự động ưu tiên ngôn ngữ game, rồi VISE Menu, sau đó Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("Tự động"),

    .label_hide_cursor = "Ẩn con trỏ khi dùng tay cầm",
    .help_hide_cursor = "Tự động ẩn con trỏ chuột Windows trên cửa sổ game khi dùng tay cầm và hiện lại ngay khi di chuyển chuột hoặc gõ phím.",
    .label_auto_skip_intro = "Tự bỏ qua màn hình tiêu đề",
    .help_auto_skip_intro = "Tự động vượt qua màn hình tiêu đề khi khởi động để vào game, ngay cả khi cửa sổ game chạy nền.",
    .label_skip_intro_videos = "Bỏ qua video mở đầu",
    .help_skip_intro_videos = "Bỏ qua logo khởi động và video Bink mở đầu trước khi vào game, giữ nguyên nền menu và TV/cắt cảnh trong game.",
    .label_update_reminder = "Nhắc cập nhật",
    .help_update_reminder = "Kiểm tra GitHub một lần mỗi phiên và hiển thị dấu mờ tinh tế ở góc dưới bên phải khi có bản VISE mới.",
    .label_frame_gen_compat = "Tương thích Tạo khung hình",
    .help_frame_gen_compat = "Điều phối lớp phủ DX12 của VISE với DLSS/FSR Frame Generation. Tự động giữ lớp phủ khi plugin cần; An toàn ưu tiên tạo khung hình.",
    .label_save_blob = "Dữ liệu mở rộng file lưu",
    .help_save_blob = "Lưu trạng thái plugin và script trong file lưu cốt truyện. Chỉ tắt nếu hệ thống lưu của trình chạy bị xung đột.",
    .label_luau_watch = "Tự tải lại script Luau",
    .help_luau_watch = "Theo dõi thư mục scripts và tự động tải lại script Luau đã sửa mà không cần khởi động lại game.",
    .label_log_level = "Mức nhật ký",
    .help_log_level = "Mức độ tối thiểu ghi vào vise.log. Giữ Thông tin khi chơi bình thường hoặc chuyển sang Gỡ lỗi khi kiểm tra plugin.",
    .label_game_ui_phone = "Hook điện thoại UI game",
    .help_game_ui_phone = "Bật các hook ứng dụng, danh bạ và tin nhắn điện thoại gốc của VISE. Chỉ tắt nếu mod khác cùng can thiệp hàm điện thoại.",
    .label_game_ui_text = "Hook văn bản UI game",
    .help_game_ui_text = "Bật hook nhãn và ghi đè văn bản tùy chỉnh của VISE. Chỉ tắt nếu mod khác cũng can thiệp hàm tra cứu văn bản.",

    .fg_options = {"Tự động", "An toàn", "Tắt"},
    .log_options = {"Lỗi", "Cảnh báo", "Thông tin", "Gỡ lỗi"},

    .on_label = "BẬT",
    .off_label = "TẮT",
    .badge_live = "ÁP DỤNG NGAY",
    .badge_restart = "ÁP DỤNG KHI KHỞI ĐỘNG LẠI",
    .status_auto_saved = "Thay đổi được tự động lưu vào vise.ini.",
    .status_restart_needed = "Đã lưu vào vise.ini - khởi động lại game để áp dụng các tùy chọn lần chạy sau.",
    .status_save_failed = "Không thể lưu vise.ini - các thay đổi vẫn đang chờ xử lý.",
    .prompt_back = "QUAY LẠI",
    .prompt_change = "THAY ĐỔI",
    .prompt_toggle = "BẬT/TẮT",
};

constexpr PauseUiStrings kStringsAr = {
    .pause_entry_plugins = "إضافات VISE",
    .sidebar_header = "إضافات VISE",
    .sidebar_settings_row = "إعدادات VISE",
    .sidebar_footer_settings = "الإعدادات",

    .settings_title = "إعدادات VISE",
    .settings_header_overlay = "إعدادات VISE",
    .tab_general = "عام",
    .tab_advanced = "متقدم",
    .tab_general_upper = "عام",
    .tab_advanced_upper = "متقدم",
    .sec_qol = "تحسينات التجربة",
    .sec_compat = "التوافق",
    .sec_runtime = "التشغيل والخطافات",
    .sec_qol_upper = "تحسينات التجربة",
    .sec_compat_upper = "التوافق",
    .sec_runtime_upper = "التشغيل والخطافات",

    .label_language = "اللغة",
    .help_language = "لغة العرض لإضافات وإعدادات VISE. الخيار التلقائي يتبع لغة اللعبة أولاً ثم قائمة VISE ثم نظام Windows.",
    .language_options = VISE_NATIVE_LANG_OPTIONS("تلقائي"),

    .label_hide_cursor = "إخفاء المؤشر مع وحدة التحكم",
    .help_hide_cursor = "يخفي مؤشر فأرة Windows تلقائياً فوق نافذة اللعبة أثناء استخدام وحدة التحكم ويعيده فور تحريك الفأرة أو الكتابة.",
    .label_auto_skip_intro = "تخطي شاشة العنوان تلقائياً",
    .help_auto_skip_intro = "يتجاوز شاشة العنوان عند بدء التشغيل للدخول إلى اللعب تلقائياً حتى لو كانت نافذة اللعبة في الخلفية.",
    .label_skip_intro_videos = "تخطي مقاطع البداية",
    .help_skip_intro_videos = "يتخطى شعارات البدء ومقاطع Bink الافتتاحية قبل اللعب مع إبقاء خلفيات القوائم وتلفاز اللعبة دون تغيير.",
    .label_update_reminder = "تذكير التحديث",
    .help_update_reminder = "يتحقق من GitHub مرة واحدة في كل جلسة ويعرض علامة مائية خفيفة أسفل اليمين عند توفر إصدار أحدث من VISE.",
    .label_frame_gen_compat = "توافق توليد الإطارات",
    .help_frame_gen_compat = "ينسق طبقة DX12 في VISE مع توليد إطارات DLSS/FSR. تلقائي يبقيها فعالة عند الحاجة، وآمن يمنح الأولوية لتوليد الإطارات.",
    .label_save_blob = "بيانات حفظ القصة",
    .help_save_blob = "يحفظ حالة الإضافات والسكربتات داخل ملفات حفظ القصة. عطله فقط عند تعارض نظام الحفظ مع الخطافات.",
    .label_luau_watch = "إعادة تحميل سكربتات Luau",
    .help_luau_watch = "يراقب مجلد scripts ويعيد تحميل سكربتات Luau المعدلة تلقائياً دون إعادة تشغيل اللعبة.",
    .label_log_level = "مستوى السجل",
    .help_log_level = "أدنى مستوى خطورة يُكتب في vise.log. أبقِه على معلومات للعب العادي أو بدّله إلى تصحيح عند فحص مشكلة.",
    .label_game_ui_phone = "خطافات هاتف واجهة اللعبة",
    .help_game_ui_phone = "يفعّل خطافات تطبيقات الهاتف وجهات الاتصال والرسائل في VISE. عطله فقط عند التعارض مع تعديل آخر.",
    .label_game_ui_text = "خطافات نصوص واجهة اللعبة",
    .help_game_ui_text = "يفعّل خطافات تسميات النصوص المخصصة في VISE. عطله فقط عند تعارضه مع تعديل آخر لنفس الدالة.",

    .fg_options = {"تلقائي", "آمن", "إيقاف"},
    .log_options = {"خطأ", "تحذير", "معلومات", "تصحيح"},

    .on_label = "تشغيل",
    .off_label = "إيقاف",
    .badge_live = "يُطبَّق فوراً",
    .badge_restart = "عند التشغيل القادم",
    .status_auto_saved = "تُحفظ التغييرات تلقائياً في vise.ini.",
    .status_restart_needed = "تم الحفظ في vise.ini - أعد تشغيل اللعبة لتفعيل خيارات التشغيل القادم.",
    .status_save_failed = "فشل حفظ vise.ini - التغييرات ما زالت معلّقة.",
    .prompt_back = "رجوع",
    .prompt_change = "تغيير",
    .prompt_toggle = "تبديل",
};

#undef VISE_NATIVE_LANG_OPTIONS

const PauseUiStrings& strings_for_index(uint8_t idx) noexcept
{
    switch (idx) {
    case kIdxZhCn: return kStringsZhCn;
    case kIdxZhTw: return kStringsZhTw;
    case kIdxKoKr: return kStringsKoKr;
    case kIdxDe:   return kStringsDe;
    case kIdxEs:   return kStringsEs;
    case kIdxFr:   return kStringsFr;
    case kIdxPtBr: return kStringsPtBr;
    case kIdxRu:   return kStringsRu;
    case kIdxTr:   return kStringsTr;
    case kIdxVi:   return kStringsVi;
    case kIdxAr:   return kStringsAr;
    case kIdxEn:
    default:
        return kStringsEn;
    }
}

} // namespace

std::string_view core_language_setting_code(uint8_t index) noexcept
{
    if (index < kSettingCodes.size())
        return kSettingCodes[index];
    return kSettingCodes[kIdxAuto];
}

uint8_t core_language_setting_index(std::string_view raw) noexcept
{
    const std::string_view normalized = normalize_core_language(raw);
    if (normalized.empty())
        return kIdxAuto;
    return index_for_canonical(normalized);
}

std::string_view normalize_core_language(std::string_view raw) noexcept
{
    raw = trim_view(raw);
    if (raw.empty())
        return {};

    // Direct UTF-8 native endonym matching.
    if (raw == "简体中文" || raw == "中文" || raw == "中文(简体)" || raw == "中文（简体）")
        return "zh-CN";
    if (raw == "繁體中文" || raw == "正體中文" || raw == "中文(繁體)" || raw == "中文（繁體）")
        return "zh-TW";
    if (raw == "한국어")
        return "ko-KR";
    if (raw == "Español")
        return "es";
    if (raw == "Français")
        return "fr";
    if (raw == "Português" || raw == "Português (Brasil)" || raw == "Português (BR)")
        return "pt-BR";
    if (raw == "Русский")
        return "ru";
    if (raw == "Türkçe")
        return "tr";
    if (raw == "Tiếng Việt")
        return "vi";
    if (raw == "العربية")
        return "ar";

    // Normalize ASCII locale tag into stack buffer (lowercase, '_'/' ' -> '-', drop '.'/'@' suffix).
    char buf[64]{};
    std::size_t len = 0u;
    for (char ch : raw) {
        if (ch == '.' || ch == '@')
            break;
        if (len >= sizeof(buf))
            return {};
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
        else if (ch == '_' || ch == ' ')
            ch = '-';
        buf[len++] = ch;
    }
    const std::string_view norm(buf, len);
    if (norm.empty() || norm == "auto" || norm == "automatic" ||
        norm == "default" || norm == "system" || norm == "c" || norm == "posix") {
        return {};
    }

    // Chinese (check Traditional markers before defaulting zh* to zh-CN).
    if (has_prefix_segment(norm, "zh") || has_prefix_segment(norm, "cmn") ||
        norm == "chinese" || norm == "zho" || norm == "chi") {
        if (has_subtag(norm, "hant") || has_subtag(norm, "tw") || has_subtag(norm, "hk") ||
            has_subtag(norm, "mo") || has_subtag(norm, "cht") || has_subtag(norm, "traditional") ||
            has_subtag(norm, "trad")) {
            return "zh-TW";
        }
        return "zh-CN";
    }
    if (norm == "chs" || norm == "sc" || norm == "simplified" ||
        norm == "simplified-chinese" || norm == "chinese-simplified") {
        return "zh-CN";
    }
    if (norm == "cht" || norm == "tc" || norm == "traditional" ||
        norm == "traditional-chinese" || norm == "chinese-traditional" ||
        has_prefix_segment(norm, "yue")) {
        return "zh-TW";
    }

    if (has_prefix_segment(norm, "en") || norm == "english" || norm == "eng" ||
        norm == "american" || norm == "british") {
        return "en";
    }
    if (has_prefix_segment(norm, "ko") || norm == "kor" || norm == "korean")
        return "ko-KR";
    if (has_prefix_segment(norm, "de") || norm == "deu" || norm == "ger" ||
        norm == "german" || norm == "deutsch") {
        return "de";
    }
    if (has_prefix_segment(norm, "es") || norm == "spa" || norm == "spanish" ||
        norm == "espanol" || norm == "mexican") {
        return "es";
    }
    if (has_prefix_segment(norm, "fr") || norm == "fra" || norm == "fre" ||
        norm == "french" || norm == "francais") {
        return "fr";
    }
    if (has_prefix_segment(norm, "pt") || norm == "por" || norm == "portuguese" ||
        norm == "portugues" || norm == "brazilian") {
        return "pt-BR";
    }
    if (has_prefix_segment(norm, "ru") || norm == "rus" || norm == "russian")
        return "ru";
    if (has_prefix_segment(norm, "tr") || norm == "tur" || norm == "turkish" ||
        norm == "turkce") {
        return "tr";
    }
    if (has_prefix_segment(norm, "vi") || norm == "vie" || norm == "vietnamese" ||
        norm == "tieng-viet") {
        return "vi";
    }
    if (has_prefix_segment(norm, "ar") || norm == "ara" || norm == "arabic")
        return "ar";

    return {};
}

std::string_view core_language_from_game_hash(uint32_t raw) noexcept
{
    // Legacy RAGE language enum (0..12).
    switch (raw) {
    case 0u:  return "en";
    case 1u:  return "fr";
    case 2u:  return "de";
    case 4u:  return "es";
    case 5u:  return "pt-BR";
    case 7u:  return "ru";
    case 8u:  return "ko-KR";
    case 9u:  return "zh-TW";
    case 11u: return "es";
    case 12u: return "zh-CN";
    default:  break;
    }

    for (const auto& entry : kGameHashTable) {
        if (entry.hash == raw)
            return entry.lang;
    }
    return {};
}

std::string detect_os_language()
{
#ifdef _WIN32
    // Prefer the Windows Display UI language over the regional format so users
    // with e.g. Chinese Windows UI and US date/number format get zh-CN cleanly.
    const LANGID lang_id = GetUserDefaultUILanguage();
    const WORD primary = PRIMARYLANGID(lang_id);
    const WORD sub = SUBLANGID(lang_id);
    switch (primary) {
    case LANG_CHINESE:
        if (sub == SUBLANG_CHINESE_TRADITIONAL ||
            sub == SUBLANG_CHINESE_HONGKONG ||
            sub == SUBLANG_CHINESE_MACAU) {
            return "zh-TW";
        }
        return "zh-CN";
    case LANG_ENGLISH:    return "en";
    case LANG_KOREAN:     return "ko-KR";
    case LANG_GERMAN:     return "de";
    case LANG_SPANISH:    return "es";
    case LANG_FRENCH:     return "fr";
    case LANG_PORTUGUESE: return "pt-BR";
    case LANG_RUSSIAN:    return "ru";
    case LANG_TURKISH:    return "tr";
    case LANG_VIETNAMESE: return "vi";
    case LANG_ARABIC:     return "ar";
    default:              break;
    }

    wchar_t locale_buf[LOCALE_NAME_MAX_LENGTH]{};
    const int written = GetUserDefaultLocaleName(locale_buf, LOCALE_NAME_MAX_LENGTH);
    if (written > 1) {
        std::string ascii;
        ascii.reserve(static_cast<std::size_t>(written - 1));
        for (int i = 0; i < written - 1 && locale_buf[i] != L'\0'; ++i) {
            const uint32_t wc = static_cast<uint32_t>(locale_buf[i]);
            if (wc < 0x80u)
                ascii.push_back(static_cast<char>(wc));
        }
        const std::string_view normalized = normalize_core_language(ascii);
        if (!normalized.empty())
            return std::string(normalized);
    }
    return {};
#else
    constexpr const char* kVars[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
    for (const char* var : kVars) {
        const char* raw = std::getenv(var);
        if (raw == nullptr || raw[0] == '\0')
            continue;
        const std::string_view normalized = normalize_core_language(raw);
        if (!normalized.empty())
            return std::string(normalized);
    }
    return {};
#endif
}

std::string detect_vise_menu_language(const std::filesystem::path& root_dir)
{
    if (root_dir.empty())
        return {};

    const std::filesystem::path settings_path =
        root_dir / "plugins" / "vise-menu-settings.json";
    std::error_code ec;
    const auto st = std::filesystem::status(settings_path, ec);
    if (ec || !std::filesystem::is_regular_file(st))
        return {};

    const auto file_size = std::filesystem::file_size(settings_path, ec);
    if (ec || file_size == 0u || file_size > kMaxMenuSettingsBytes)
        return {};

    std::ifstream in(settings_path, std::ios::binary);
    if (!in)
        return {};

    std::string contents;
    contents.reserve(static_cast<std::size_t>(file_size));
    char buf[4096];
    while (in) {
        in.read(buf, sizeof(buf));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            if (contents.size() + static_cast<std::size_t>(got) > kMaxMenuSettingsBytes)
                return {};
            contents.append(buf, static_cast<std::size_t>(got));
        }
    }
    if (in.bad() || contents.find('\0') != std::string::npos)
        return {};

    std::string raw_lang;
    if (!extract_vise_menu_json_language(contents, raw_lang))
        return {};

    const std::string_view normalized = normalize_core_language(raw_lang);
    return normalized.empty() ? std::string{} : std::string(normalized);
}

std::string_view resolve_effective_language(std::string_view setting,
                                            std::string_view game_lang,
                                            std::string_view menu_lang,
                                            std::string_view os_lang) noexcept
{
    if (const auto s = normalize_core_language(setting); !s.empty())
        return s;
    if (const auto g = normalize_core_language(game_lang); !g.empty())
        return g;
    if (const auto m = normalize_core_language(menu_lang); !m.empty())
        return m;
    if (const auto o = normalize_core_language(os_lang); !o.empty())
        return o;
    return "en";
}

void initialize_core_language(std::string_view setting,
                              std::string_view menu_lang,
                              std::string_view os_lang) noexcept
{
    auto& st = language_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const uint8_t prev_active = st.active_idx.load(std::memory_order_relaxed);
    st.setting_idx = core_language_setting_index(setting);
    st.game_idx = kIdxAuto;
    st.menu_idx = core_language_setting_index(menu_lang);
    st.os_idx = core_language_setting_index(os_lang);
    const uint8_t next_active = resolve_index_locked(
        st.setting_idx, st.game_idx, st.menu_idx, st.os_idx);
    st.published_setting_idx.store(st.setting_idx, std::memory_order_release);
    st.active_idx.store(next_active, std::memory_order_release);
    if (next_active != prev_active)
        st.generation.fetch_add(1u, std::memory_order_acq_rel);
}

bool set_core_language_setting(std::string_view setting) noexcept
{
    auto& st = language_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const uint8_t prev_active = st.active_idx.load(std::memory_order_relaxed);
    st.setting_idx = core_language_setting_index(setting);
    const uint8_t next_active = resolve_index_locked(
        st.setting_idx, st.game_idx, st.menu_idx, st.os_idx);
    st.published_setting_idx.store(st.setting_idx, std::memory_order_release);
    st.active_idx.store(next_active, std::memory_order_release);
    if (next_active != prev_active) {
        st.generation.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

bool update_detected_game_language(std::string_view game_lang) noexcept
{
    auto& st = language_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const uint8_t prev_active = st.active_idx.load(std::memory_order_relaxed);
    st.game_idx = core_language_setting_index(game_lang);
    const uint8_t next_active = resolve_index_locked(
        st.setting_idx, st.game_idx, st.menu_idx, st.os_idx);
    st.active_idx.store(next_active, std::memory_order_release);
    if (next_active != prev_active) {
        st.generation.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

bool update_detected_menu_language(std::string_view menu_lang) noexcept
{
    auto& st = language_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    const uint8_t prev_active = st.active_idx.load(std::memory_order_relaxed);
    st.menu_idx = core_language_setting_index(menu_lang);
    const uint8_t next_active = resolve_index_locked(
        st.setting_idx, st.game_idx, st.menu_idx, st.os_idx);
    st.active_idx.store(next_active, std::memory_order_release);
    if (next_active != prev_active) {
        st.generation.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }
    return false;
}

void reset_core_language_for_tests() noexcept
{
    auto& st = language_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.setting_idx = kIdxAuto;
    st.game_idx = kIdxAuto;
    st.menu_idx = kIdxAuto;
    st.os_idx = kIdxAuto;
    st.published_setting_idx.store(kIdxAuto, std::memory_order_release);
    st.active_idx.store(kIdxEn, std::memory_order_release);
    st.generation.store(0u, std::memory_order_release);
}

std::string active_core_language() noexcept
{
    const uint8_t idx = language_state().active_idx.load(std::memory_order_acquire);
    const std::string_view code = (idx >= kIdxEn && idx < kSettingCodes.size())
                                      ? kSettingCodes[idx]
                                      : kSettingCodes[kIdxEn];
    return std::string(code);
}

std::string active_core_language_setting() noexcept
{
    const uint8_t idx = language_state().published_setting_idx.load(std::memory_order_acquire);
    return std::string(core_language_setting_code(idx));
}

uint8_t active_core_language_setting_index() noexcept
{
    return language_state().published_setting_idx.load(std::memory_order_acquire);
}

uint64_t active_core_language_generation() noexcept
{
    return language_state().generation.load(std::memory_order_acquire);
}

bool active_core_language_needs_cjk() noexcept
{
    const uint8_t idx = language_state().active_idx.load(std::memory_order_acquire);
    return idx == kIdxZhCn || idx == kIdxZhTw || idx == kIdxKoKr;
}

const PauseUiStrings& pause_ui_strings(std::string_view lang) noexcept
{
    const std::string_view normalized = normalize_core_language(lang);
    const uint8_t idx = normalized.empty() ? kIdxEn : index_for_canonical(normalized);
    return strings_for_index(idx);
}

const PauseUiStrings& active_pause_ui_strings() noexcept
{
    const uint8_t idx = language_state().active_idx.load(std::memory_order_acquire);
    return strings_for_index(idx);
}

} // namespace vise::core
