#pragma once

// Per-language package text labels (`packages/<id>/labels/<language>.json`).
// Header-only, C++20, portable.
//
// Each active package may provide a `labels/` folder containing flat JSON
// objects named after GTA language archives (e.g. `american.json`,
// `french.json`, `russian.json`):
//
//   { "mycar_name": "My Car", "0x1a2b3c4d": "My Make" }
//
// Rules:
// - Key: either a label name (1..128 printable ASCII chars, no whitespace;
//   lowercased JOAAT32 hash) or `0x` + 8 hex digits (rejecting 0x00000000).
// - Value: valid RFC 3629 UTF-8 text, 1..511 bytes, no C0/DEL/C1 control
//   characters (matching `VISE::_SET_TEXT_LABEL`).
// - A file that fails to read, exceeds 1 MiB, is a symlink/reparse point,
//   fails JSON parsing, or is not a flat JSON object is refused whole with
//   one log line. Individual invalid entries inside a valid JSON object are
//   skipped with one log line each; valid entries in the same file still load.
// - Merging for an active language `<lang>` runs in `(load_order, id)` order:
//   each package applies its `american.json` fallback first and then its
//   `<lang>.json` (when `<lang> != "american"`). Across packages, the later
//   package wins per label hash with one overlap log line.
// - `compute_sync_ops()` computes the minimal diff (clear / set) against the
//   currently published labels so live Rescan, language switches, and clean
//   shutdown update the live GameUI text lookup table without touching game
//   archives on disk.

#include <vise/mod_package.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vise_vfs::package_labels {

inline constexpr std::size_t kMaxFileBytes = 1u << 20;          // 1 MiB per <language>.json
inline constexpr std::size_t kMaxFilesPerPackage = 64u;
inline constexpr std::size_t kMaxLanguageNameBytes = 32u;
inline constexpr std::size_t kMaxKeyNameBytes = 128u;
inline constexpr std::size_t kMaxLabelBytes = 511u;             // matches VISE::_SET_TEXT_LABEL
inline constexpr std::size_t kGameUiLabelMaxBytes = 255u;       // matches vise_gameui_api_v1::text_override
inline constexpr std::size_t kMaxMergedLabels = 4096u;          // matches game_ui set_text_max
inline constexpr std::size_t kMaxMessages = 64u;

inline constexpr std::string_view kFallbackLanguage = "american";

// Standard GTA/RAGE lowercased JOAAT32 hash.
[[nodiscard]] inline constexpr std::uint32_t joaat32_lower(std::string_view text) noexcept {
    std::uint32_t hash = 0u;
    for (char ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        hash += static_cast<std::uint8_t>(ch);
        hash += (hash << 10u);
        hash ^= (hash >> 6u);
    }
    hash += (hash << 3u);
    hash ^= (hash >> 11u);
    hash += (hash << 15u);
    return hash;
}

[[nodiscard]] inline std::string format_hex32(std::uint32_t value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(10u, '0');
    out[0] = '0';
    out[1] = 'x';
    for (int i = 9; i >= 2; --i) {
        out[static_cast<std::size_t>(i)] = kHex[value & 0xFu];
        value >>= 4u;
    }
    return out;
}

namespace detail {

[[nodiscard]] inline constexpr char lower_ascii(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] inline std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        out.push_back(lower_ascii(ch));
    }
    return out;
}

[[nodiscard]] inline int hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

[[nodiscard]] inline std::string path_utf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

inline void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Strict RFC 3629 UTF-8 validation; rejects C0 (<0x20), DEL (0x7F), C1 (U+0080..U+009F),
// lone continuations, overlong forms, UTF-16 surrogates, and code points > U+10FFFF.
[[nodiscard]] inline bool is_valid_utf8_printable(std::string_view text) noexcept {
    std::size_t i = 0u;
    const std::size_t length = text.size();
    while (i < length) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            if (b0 < 0x20u || b0 == 0x7Fu) {
                return false;
            }
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= length) return false;
            const auto b1 = static_cast<unsigned char>(text[i + 1u]);
            if ((b1 & 0xC0u) != 0x80u || (b0 == 0xC2u && b1 < 0xA0u)) {
                return false;
            }
            i += 2u;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2u >= length) return false;
            const auto b1 = static_cast<unsigned char>(text[i + 1u]);
            const auto b2 = static_cast<unsigned char>(text[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            if ((b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u)) {
                return false;
            }
            i += 3u;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3u >= length) return false;
            const auto b1 = static_cast<unsigned char>(text[i + 1u]);
            const auto b2 = static_cast<unsigned char>(text[i + 2u]);
            const auto b3 = static_cast<unsigned char>(text[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            if ((b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 > 0x8Fu)) {
                return false;
            }
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] inline bool is_windows_device_name(std::string_view lower) noexcept {
    if (lower == "con" || lower == "prn" || lower == "aux" || lower == "nul") {
        return true;
    }
    if (lower.size() == 4u &&
        (lower.substr(0u, 3u) == "com" || lower.substr(0u, 3u) == "lpt") &&
        lower[3] >= '1' && lower[3] <= '9') {
        return true;
    }
    return false;
}

// Lightweight RFC 8259 flat-object JSON parser for label tables.
// Syntax errors reject the whole file; non-string member values are skipped
// cleanly so per-entry validation can report them individually while keeping
// all valid entries in the same file.
class FlatObjectParser {
public:
    struct Member {
        std::string key;
        bool is_string = false;
        std::string value;
    };

    explicit FlatObjectParser(std::string_view input) noexcept : input_(input) {}

    [[nodiscard]] bool parse(std::vector<Member>& out, std::string& error) {
        out.clear();
        skip_ws();
        if (pos_ >= input_.size() || input_[pos_] != '{') {
            error = "must be a JSON object";
            return false;
        }
        ++pos_;
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            skip_ws();
            if (pos_ != input_.size()) {
                error = "unexpected trailing characters";
                return false;
            }
            return true;
        }
        for (;;) {
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                error = "expected string key at offset " + std::to_string(pos_);
                return false;
            }
            Member m{};
            if (!parse_string(m.key, error)) {
                return false;
            }
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
                error = "expected ':' at offset " + std::to_string(pos_);
                return false;
            }
            ++pos_;
            skip_ws();
            if (pos_ >= input_.size()) {
                error = "unexpected end of input";
                return false;
            }
            if (input_[pos_] == '"') {
                if (!parse_string(m.value, error)) {
                    return false;
                }
                m.is_string = true;
            } else {
                if (!skip_value(0u, error)) {
                    return false;
                }
                m.is_string = false;
            }
            out.push_back(std::move(m));
            skip_ws();
            if (pos_ < input_.size() && input_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < input_.size() && input_[pos_] == '}') {
                ++pos_;
                break;
            }
            error = "expected ',' or '}' at offset " + std::to_string(pos_);
            return false;
        }
        skip_ws();
        if (pos_ != input_.size()) {
            error = "unexpected trailing characters";
            return false;
        }
        return true;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < input_.size()) {
            const char ch = input_[pos_];
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                break;
            }
            ++pos_;
        }
    }

    [[nodiscard]] bool parse_hex4(std::uint32_t& out, std::string& error) {
        if (pos_ + 4u > input_.size()) {
            error = "truncated \\u escape";
            return false;
        }
        std::uint32_t v = 0u;
        for (int i = 0; i < 4; ++i) {
            const int d = hex_nibble(input_[pos_++]);
            if (d < 0) {
                error = "invalid \\u hex digit";
                return false;
            }
            v = (v << 4u) | static_cast<std::uint32_t>(d);
        }
        out = v;
        return true;
    }

    [[nodiscard]] bool parse_string(std::string& out, std::string& error) {
        out.clear();
        if (pos_ >= input_.size() || input_[pos_] != '"') {
            error = "expected '\"'";
            return false;
        }
        ++pos_;
        while (pos_ < input_.size()) {
            const unsigned char ch = static_cast<unsigned char>(input_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20u) {
                error = "unescaped control character in string";
                return false;
            }
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                continue;
            }
            if (pos_ >= input_.size()) {
                error = "truncated escape sequence";
                return false;
            }
            const char esc = input_[pos_++];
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
                    std::uint32_t cp = 0u;
                    if (!parse_hex4(cp, error)) {
                        return false;
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 1u >= input_.size() || input_[pos_] != '\\' || input_[pos_ + 1u] != 'u') {
                            error = "unpaired high surrogate";
                            return false;
                        }
                        pos_ += 2u;
                        std::uint32_t low = 0u;
                        if (!parse_hex4(low, error)) {
                            return false;
                        }
                        if (low < 0xDC00u || low > 0xDFFFu) {
                            error = "invalid low surrogate";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10u) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        error = "unpaired low surrogate";
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    error = "invalid escape sequence";
                    return false;
            }
        }
        error = "unterminated string";
        return false;
    }

    [[nodiscard]] bool skip_literal(std::string_view lit, std::string& error) {
        if (input_.substr(pos_, lit.size()) != lit) {
            error = "invalid JSON literal";
            return false;
        }
        pos_ += lit.size();
        return true;
    }

    [[nodiscard]] bool skip_number(std::string& error) {
        if (pos_ < input_.size() && input_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= input_.size()) {
            error = "truncated number";
            return false;
        }
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            error = "invalid number";
            return false;
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            const std::size_t start = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
            if (pos_ == start) {
                error = "fraction without digits";
                return false;
            }
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                ++pos_;
            }
            const std::size_t start = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
            if (pos_ == start) {
                error = "exponent without digits";
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool skip_value(std::size_t depth, std::string& error) {
        if (depth > 32u) {
            error = "JSON nesting too deep";
            return false;
        }
        skip_ws();
        if (pos_ >= input_.size()) {
            error = "unexpected end of input";
            return false;
        }
        const char ch = input_[pos_];
        if (ch == '"') {
            std::string ignored;
            return parse_string(ignored, error);
        }
        if (ch == 't') return skip_literal("true", error);
        if (ch == 'f') return skip_literal("false", error);
        if (ch == 'n') return skip_literal("null", error);
        if (ch == '-' || (ch >= '0' && ch <= '9')) return skip_number(error);
        if (ch == '[') {
            ++pos_;
            skip_ws();
            if (pos_ < input_.size() && input_[pos_] == ']') {
                ++pos_;
                return true;
            }
            for (;;) {
                if (!skip_value(depth + 1u, error)) return false;
                skip_ws();
                if (pos_ < input_.size() && input_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < input_.size() && input_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                error = "expected ',' or ']'";
                return false;
            }
        }
        if (ch == '{') {
            ++pos_;
            skip_ws();
            if (pos_ < input_.size() && input_[pos_] == '}') {
                ++pos_;
                return true;
            }
            for (;;) {
                skip_ws();
                std::string ignored;
                if (!parse_string(ignored, error)) return false;
                skip_ws();
                if (pos_ >= input_.size() || input_[pos_] != ':') {
                    error = "expected ':'";
                    return false;
                }
                ++pos_;
                if (!skip_value(depth + 1u, error)) return false;
                skip_ws();
                if (pos_ < input_.size() && input_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < input_.size() && input_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                error = "expected ',' or '}'";
                return false;
            }
        }
        error = "unexpected character at offset " + std::to_string(pos_);
        return false;
    }

    std::string_view input_;
    std::size_t pos_ = 0u;
};

}  // namespace detail

// Validates a language file stem (e.g. "american", "french", "chinesesimp").
[[nodiscard]] inline bool valid_language_stem(std::string_view stem, std::string& normalized_out) {
    normalized_out.clear();
    if (stem.empty() || stem.size() > kMaxLanguageNameBytes) {
        return false;
    }
    const std::string lower = detail::to_lower_ascii(stem);
    const char first = lower.front();
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) {
        return false;
    }
    for (const char ch : lower) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
            return false;
        }
    }
    if (detail::is_windows_device_name(lower)) {
        return false;
    }
    normalized_out = lower;
    return true;
}

// Parses a label key: either `0x` + 8 hex digits (non-zero) or a label name
// (1..128 printable ASCII chars, no whitespace), lowercased and hashed with JOAAT32.
[[nodiscard]] inline bool parse_label_key(std::string_view key, std::uint32_t& out_hash, std::string& error) {
    out_hash = 0u;
    if (key.empty() || key.size() > kMaxKeyNameBytes) {
        error = "key must be 1 to 128 characters";
        return false;
    }
    if (key.size() >= 2u && key[0] == '0' && (key[1] == 'x' || key[1] == 'X')) {
        if (key.size() != 10u) {
            error = "hex key must be '0x' followed by 8 hex digits";
            return false;
        }
        std::uint32_t value = 0u;
        for (std::size_t i = 2u; i < 10u; ++i) {
            const int d = detail::hex_nibble(key[i]);
            if (d < 0) {
                error = "hex key must be '0x' followed by 8 hex digits";
                return false;
            }
            value = (value << 4u) | static_cast<std::uint32_t>(d);
        }
        if (value == 0u) {
            error = "hash 0x00000000 is reserved";
            return false;
        }
        out_hash = value;
        return true;
    }
    for (const char ch : key) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc <= 0x20u || uc >= 0x7Fu) {
            error = "label name must contain only printable ASCII characters without spaces";
            return false;
        }
    }
    const std::uint32_t h = joaat32_lower(key);
    if (h == 0u) {
        error = "label hashes to reserved 0x00000000";
        return false;
    }
    out_hash = h;
    return true;
}

// Validates label text: 1..511 UTF-8 bytes, no C0/DEL/C1 control characters.
[[nodiscard]] inline bool validate_label_value(std::string_view value, std::string& error) {
    if (value.empty()) {
        error = "value must not be empty";
        return false;
    }
    if (value.size() > kMaxLabelBytes) {
        error = "value exceeds 511 bytes";
        return false;
    }
    if (!detail::is_valid_utf8_printable(value)) {
        error = "value must be valid UTF-8 with no control characters";
        return false;
    }
    return true;
}

// Maps LOCALIZATION::GET_CURRENT_LANGUAGE return values (either classic RAGE
// integer language IDs or RAGE9 JOAAT32 language hashes) to GTA language
// archive stems (`american`, `french`, `russian`, ...). Empty when unknown.
[[nodiscard]] inline std::string_view language_archive_from_game_raw(std::uint32_t raw) noexcept {
    switch (raw) {
        case 0u:  return "american";
        case 1u:  return "french";
        case 2u:  return "german";
        case 3u:  return "italian";
        case 4u:  return "spanish";
        case 5u:  return "portuguese";
        case 6u:  return "polish";
        case 7u:  return "russian";
        case 8u:  return "korean";
        case 9u:  return "chinese";
        case 10u: return "japanese";
        case 11u: return "mexican";
        case 12u: return "chinesesimp";
        default:  break;
    }

    struct HashLang {
        std::uint32_t hash;
        std::string_view archive;
    };
    static constexpr HashLang kHashes[] = {
        {joaat32_lower("american"), "american"},
        {joaat32_lower("english"), "american"},
        {joaat32_lower("en"), "american"},
        {joaat32_lower("en-us"), "american"},
        {joaat32_lower("en_us"), "american"},
        {joaat32_lower("en-gb"), "american"},
        {joaat32_lower("en_gb"), "american"},
        {joaat32_lower("french"), "french"},
        {joaat32_lower("fr"), "french"},
        {joaat32_lower("fr-fr"), "french"},
        {joaat32_lower("fr_fr"), "french"},
        {joaat32_lower("fr-ca"), "french"},
        {joaat32_lower("fr_ca"), "french"},
        {joaat32_lower("german"), "german"},
        {joaat32_lower("deutsch"), "german"},
        {joaat32_lower("de"), "german"},
        {joaat32_lower("de-de"), "german"},
        {joaat32_lower("de_de"), "german"},
        {joaat32_lower("italian"), "italian"},
        {joaat32_lower("italiano"), "italian"},
        {joaat32_lower("it"), "italian"},
        {joaat32_lower("it-it"), "italian"},
        {joaat32_lower("it_it"), "italian"},
        {joaat32_lower("spanish"), "spanish"},
        {joaat32_lower("es"), "spanish"},
        {joaat32_lower("es-es"), "spanish"},
        {joaat32_lower("es_es"), "spanish"},
        {joaat32_lower("mexican"), "mexican"},
        {joaat32_lower("es-mx"), "mexican"},
        {joaat32_lower("es_mx"), "mexican"},
        {joaat32_lower("es-419"), "mexican"},
        {joaat32_lower("es_419"), "mexican"},
        {joaat32_lower("portuguese"), "portuguese"},
        {joaat32_lower("brazilian"), "portuguese"},
        {joaat32_lower("pt"), "portuguese"},
        {joaat32_lower("pt-br"), "portuguese"},
        {joaat32_lower("pt_br"), "portuguese"},
        {joaat32_lower("pt-pt"), "portuguese"},
        {joaat32_lower("pt_pt"), "portuguese"},
        {joaat32_lower("polish"), "polish"},
        {joaat32_lower("pl"), "polish"},
        {joaat32_lower("pl-pl"), "polish"},
        {joaat32_lower("pl_pl"), "polish"},
        {joaat32_lower("russian"), "russian"},
        {joaat32_lower("ru"), "russian"},
        {joaat32_lower("ru-ru"), "russian"},
        {joaat32_lower("ru_ru"), "russian"},
        {joaat32_lower("korean"), "korean"},
        {joaat32_lower("ko"), "korean"},
        {joaat32_lower("ko-kr"), "korean"},
        {joaat32_lower("ko_kr"), "korean"},
        {joaat32_lower("japanese"), "japanese"},
        {joaat32_lower("ja"), "japanese"},
        {joaat32_lower("ja-jp"), "japanese"},
        {joaat32_lower("ja_jp"), "japanese"},
        {joaat32_lower("chinese"), "chinese"},
        {joaat32_lower("chinese-traditional"), "chinese"},
        {joaat32_lower("chinese_traditional"), "chinese"},
        {joaat32_lower("traditional"), "chinese"},
        {joaat32_lower("zh-hant"), "chinese"},
        {joaat32_lower("zh_hant"), "chinese"},
        {joaat32_lower("zh-tw"), "chinese"},
        {joaat32_lower("zh_tw"), "chinese"},
        {joaat32_lower("zh-hk"), "chinese"},
        {joaat32_lower("zh_hk"), "chinese"},
        {joaat32_lower("chinesesimp"), "chinesesimp"},
        {joaat32_lower("chinese-simplified"), "chinesesimp"},
        {joaat32_lower("chinese_simplified"), "chinesesimp"},
        {joaat32_lower("simplified"), "chinesesimp"},
        {joaat32_lower("zh-hans"), "chinesesimp"},
        {joaat32_lower("zh_hans"), "chinesesimp"},
        {joaat32_lower("zh-cn"), "chinesesimp"},
        {joaat32_lower("zh_cn"), "chinesesimp"},
        {joaat32_lower("zh"), "chinesesimp"},
        {joaat32_lower("turkish"), "turkish"},
        {joaat32_lower("tr"), "turkish"},
        {joaat32_lower("tr-tr"), "turkish"},
        {joaat32_lower("tr_tr"), "turkish"},
        {joaat32_lower("vietnamese"), "vietnamese"},
        {joaat32_lower("vi"), "vietnamese"},
        {joaat32_lower("vi-vn"), "vietnamese"},
        {joaat32_lower("vi_vn"), "vietnamese"},
        {joaat32_lower("arabic"), "arabic"},
        {joaat32_lower("ar"), "arabic"},
        {joaat32_lower("ar-sa"), "arabic"},
        {joaat32_lower("ar_sa"), "arabic"},
    };
    for (const auto& entry : kHashes) {
        if (entry.hash == raw) {
            return entry.archive;
        }
    }
    return {};
}

struct PackageLabelsRoot {
    std::string package_id;
    std::filesystem::path labels_dir;
};

struct LabelEntry {
    std::uint32_t hash = 0u;
    std::string key_display;
    std::string value;
};

struct ParsedFileResult {
    bool file_ok = false;
    std::string file_error;
    std::vector<LabelEntry> entries;
    std::size_t entries_refused = 0u;
    std::vector<std::string> warnings;
};

// Parses a single `<language>.json` text buffer.
// Syntax errors or non-object roots return `file_ok = false` (refuse file whole).
// Individual invalid entries are skipped with one warning per entry.
[[nodiscard]] inline ParsedFileResult parse_language_json(std::string_view text) {
    ParsedFileResult result{};
    if (text.size() > kMaxFileBytes) {
        result.file_error = "file exceeds 1 MiB limit";
        return result;
    }
    if (text.size() >= 3u &&
        static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.remove_prefix(3u);
    }

    detail::FlatObjectParser parser(text);
    std::vector<detail::FlatObjectParser::Member> members;
    if (!parser.parse(members, result.file_error)) {
        return result;
    }

    result.file_ok = true;
    std::map<std::uint32_t, std::size_t> seen_index;
    for (const auto& m : members) {
        std::uint32_t hash = 0u;
        std::string err;
        if (!parse_label_key(m.key, hash, err)) {
            ++result.entries_refused;
            result.warnings.push_back("key '" + m.key + "': " + err + "; skipped");
            continue;
        }
        if (!m.is_string) {
            ++result.entries_refused;
            result.warnings.push_back("key '" + m.key + "': value must be a string; skipped");
            continue;
        }
        if (!validate_label_value(m.value, err)) {
            ++result.entries_refused;
            result.warnings.push_back("key '" + m.key + "': " + err + "; skipped");
            continue;
        }
        if (const auto it = seen_index.find(hash); it != seen_index.end()) {
            result.warnings.push_back(format_hex32(hash) + " ('" + m.key +
                                      "'): duplicate hash in same file; later entry wins");
            result.entries[it->second] = LabelEntry{hash, m.key, m.value};
        } else {
            seen_index.emplace(hash, result.entries.size());
            result.entries.push_back(LabelEntry{hash, m.key, m.value});
        }
    }
    return result;
}

struct LoadReport {
    std::size_t packages = 0u;
    std::size_t files_loaded = 0u;
    std::size_t files_refused = 0u;
    std::size_t labels_loaded = 0u;
    std::size_t labels_refused = 0u;
    std::set<std::string> languages;
    std::vector<std::string> messages;
    std::size_t dropped_messages = 0u;

    void note(std::string message) {
        if (messages.size() < kMaxMessages) {
            messages.push_back(std::move(message));
        } else {
            ++dropped_messages;
        }
    }
};

struct MergedLabel {
    std::uint32_t hash = 0u;
    std::string key_display;
    std::string value;
    std::string owner_package;
    std::string source_language;  // e.g. "american" (fallback) or "french"
};

struct MergeReport {
    std::string language;
    std::size_t labels = 0u;
    std::size_t packages_contributing = 0u;
    std::size_t overlaps = 0u;
    std::size_t capped = 0u;
    std::vector<std::string> messages;
    std::size_t dropped_messages = 0u;

    void note(std::string message) {
        if (messages.size() < kMaxMessages) {
            messages.push_back(std::move(message));
        } else {
            ++dropped_messages;
        }
    }
};

struct PackageTable {
    std::string package_id;
    // language stem -> validated label entries
    std::map<std::string, std::vector<LabelEntry>> by_language;
};

struct LabelCatalog {
    // Packages in `(load_order, id)` scan order.
    std::vector<PackageTable> packages;

    [[nodiscard]] bool empty() const noexcept {
        for (const auto& pkg : packages) {
            if (!pkg.by_language.empty()) {
                return false;
            }
        }
        return true;
    }

    // Merges every active package's labels for `target_language` in `(load_order, id)`
    // order. Each package contributes its `american.json` first (fallback) and then its
    // `<target_language>.json` (when different from `american`). Across packages, the
    // later package wins per label hash with one log line per overlap.
    [[nodiscard]] std::map<std::uint32_t, MergedLabel> merge_for_language(
        std::string_view target_language,
        MergeReport& report) const {
        report = MergeReport{};
        std::string lang;
        if (!valid_language_stem(target_language, lang)) {
            lang = std::string(kFallbackLanguage);
        }
        report.language = lang;

        std::map<std::uint32_t, MergedLabel> merged;
        for (const auto& pkg : packages) {
            std::map<std::uint32_t, MergedLabel> pkg_effective;
            const auto apply_file = [&](const std::string& lang_key) {
                const auto it = pkg.by_language.find(lang_key);
                if (it == pkg.by_language.end()) {
                    return;
                }
                for (const auto& entry : it->second) {
                    pkg_effective[entry.hash] = MergedLabel{
                        entry.hash,
                        entry.key_display,
                        entry.value,
                        pkg.package_id,
                        lang_key,
                    };
                }
            };

            apply_file(std::string(kFallbackLanguage));
            if (lang != kFallbackLanguage) {
                apply_file(lang);
            }
            if (pkg_effective.empty()) {
                continue;
            }
            ++report.packages_contributing;

            for (auto& [hash, item] : pkg_effective) {
                if (const auto existing = merged.find(hash); existing != merged.end()) {
                    ++report.overlaps;
                    report.note(format_hex32(hash) + " ('" + item.key_display + "'): " +
                                pkg.package_id + " wins over " + existing->second.owner_package);
                    existing->second = std::move(item);
                } else {
                    if (merged.size() >= kMaxMergedLabels) {
                        ++report.capped;
                        if (report.capped == 1u) {
                            report.note("label cap (" + std::to_string(kMaxMergedLabels) +
                                        ") reached; skipping additional labels");
                        }
                        continue;
                    }
                    merged.emplace(hash, std::move(item));
                }
            }
        }
        report.labels = merged.size();
        return merged;
    }
};

// Loads all `<language>.json` files from each package's `labels/` directory
// in `(load_order, id)` order. Non-JSON files are ignored; symlinks and
// reparse points are refused; malformed JSON files are refused whole.
[[nodiscard]] inline LabelCatalog load(const std::vector<PackageLabelsRoot>& roots, LoadReport& report) {
    report = LoadReport{};
    LabelCatalog catalog{};

    for (const auto& root : roots) {
        if (root.labels_dir.empty()) {
            continue;
        }
        ++report.packages;
        if (vise::mod_package::is_link_or_reparse_point(root.labels_dir)) {
            ++report.files_refused;
            report.note(root.package_id + ": labels/ is a symlink or reparse point; skipped");
            continue;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(root.labels_dir, ec) || ec) {
            continue;
        }

        // Collect regular `.json` files in deterministic sorted filename order.
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator it(root.labels_dir, ec), end;
             !ec && it != end; it.increment(ec)) {
            const auto p = it->path();
            const std::string ext = detail::to_lower_ascii(detail::path_utf8(p.extension()));
            if (ext != ".json") {
                continue;
            }
            files.push_back(p);
        }
        if (ec) {
            ++report.files_refused;
            report.note(root.package_id + ": cannot enumerate labels/: " + ec.message());
            continue;
        }
        std::sort(files.begin(), files.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
            return detail::to_lower_ascii(detail::path_utf8(a.filename())) <
                   detail::to_lower_ascii(detail::path_utf8(b.filename()));
        });

        PackageTable pkg_table{};
        pkg_table.package_id = root.package_id;
        std::size_t files_seen = 0u;

        for (const auto& file : files) {
            const std::string filename = detail::path_utf8(file.filename());
            if (++files_seen > kMaxFilesPerPackage) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename +
                            ": exceeds max " + std::to_string(kMaxFilesPerPackage) + " files per package; skipped");
                continue;
            }
            if (vise::mod_package::is_link_or_reparse_point(file)) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": symlink or reparse point; refused");
                continue;
            }
            std::string reason;
            if (!vise::mod_package::contained_regular_file(file, root.labels_dir, reason)) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": " + reason + "; refused");
                continue;
            }
            std::string lang;
            if (!valid_language_stem(detail::path_utf8(file.stem()), lang)) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": invalid language name; refused");
                continue;
            }
            std::error_code sz_ec;
            const auto fsize = std::filesystem::file_size(file, sz_ec);
            if (sz_ec) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": cannot read file size; refused");
                continue;
            }
            if (fsize > kMaxFileBytes) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": exceeds 1 MiB limit; refused");
                continue;
            }
            std::ifstream in(file, std::ios::binary);
            if (!in.is_open()) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": cannot open file; refused");
                continue;
            }
            std::string raw(static_cast<std::size_t>(fsize), '\0');
            if (fsize > 0u) {
                in.read(raw.data(), static_cast<std::streamsize>(fsize));
            }
            if (in.bad() || static_cast<std::uintmax_t>(in.gcount()) != fsize) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": read failed; refused");
                continue;
            }

            ParsedFileResult parsed = parse_language_json(raw);
            if (!parsed.file_ok) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename + ": " + parsed.file_error + "; refused");
                continue;
            }
            for (const auto& w : parsed.warnings) {
                report.note(root.package_id + ": labels/" + filename + ": " + w);
            }
            report.labels_refused += parsed.entries_refused;
            if (pkg_table.by_language.find(lang) != pkg_table.by_language.end()) {
                ++report.files_refused;
                report.note(root.package_id + ": labels/" + filename +
                            ": duplicate case-folded language file for '" + lang + "'; refused");
                continue;
            }
            ++report.files_loaded;
            report.labels_loaded += parsed.entries.size();
            report.languages.insert(lang);
            pkg_table.by_language.emplace(std::move(lang), std::move(parsed.entries));
        }

        if (!pkg_table.by_language.empty()) {
            catalog.packages.push_back(std::move(pkg_table));
        }
    }

    return catalog;
}

struct SyncOps {
    std::vector<std::uint32_t> to_clear;
    std::vector<MergedLabel> to_set;
};

// Computes the minimal live update from `applied` (hash -> currently served text)
// to `desired` (the newly merged active-language table).
[[nodiscard]] inline SyncOps compute_sync_ops(
    const std::map<std::uint32_t, std::string>& applied,
    const std::map<std::uint32_t, MergedLabel>& desired) {
    SyncOps ops{};
    for (const auto& [hash, old_value] : applied) {
        (void)old_value;
        if (desired.find(hash) == desired.end()) {
            ops.to_clear.push_back(hash);
        }
    }
    for (const auto& [hash, item] : desired) {
        const auto it = applied.find(hash);
        if (it == applied.end() || it->second != item.value) {
            ops.to_set.push_back(item);
        }
    }
    return ops;
}

[[nodiscard]] inline std::string format_load_summary(const LoadReport& report, const char* scan_label) {
    return std::string("[vise-vfs] labels (") + (scan_label ? scan_label : "scan") + "): " +
           std::to_string(report.files_loaded) + " file(s), " +
           std::to_string(report.labels_loaded) + " label(s) across " +
           std::to_string(report.languages.size()) + " language(s) from " +
           std::to_string(report.packages) + " package(s)" +
           (report.files_refused > 0u ? ", " + std::to_string(report.files_refused) + " file(s) refused" : "") +
           (report.labels_refused > 0u ? ", " + std::to_string(report.labels_refused) + " label(s) refused" : "");
}

[[nodiscard]] inline std::string format_merge_summary(const MergeReport& report, std::size_t applied_count) {
    return "[vise-vfs] labels (" + report.language + "): " +
           std::to_string(applied_count) + " of " + std::to_string(report.labels) +
           " label(s) active from " + std::to_string(report.packages_contributing) + " package(s)" +
           (report.overlaps > 0u ? ", " + std::to_string(report.overlaps) + " overlap(s)" : "") +
           (report.capped > 0u ? ", " + std::to_string(report.capped) + " over cap" : "");
}

}  // namespace vise_vfs::package_labels
