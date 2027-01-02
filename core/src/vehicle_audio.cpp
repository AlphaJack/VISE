#include <vise/vehicle_audio.hpp>

#include <vise/mod_package.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_map>
#include <utility>

namespace vise::core {
namespace {

// Global trampolines published by CallHook / JumpHook before going live.
std::atomic<void*> g_original_engine_audio_lookup{nullptr};
std::atomic<void*> g_original_update_engine_slot{nullptr};

using EngineAudioLookupFn = void* (*)(void* audio, uint32_t spare);
using UpdateEngineSlotFn = void (*)(void* engine_comp, int32_t layer_id, void* voice_slot,
                                    uint64_t sound_key, void* sub_engine_ctx, int32_t p5,
                                    int32_t p6, int32_t p7, float target_gain);

void* engine_audio_lookup_detour(void* audio, uint32_t spare)
{
    vehicle_audio().process_engine_audio_lookup(audio);
    auto* const orig = reinterpret_cast<EngineAudioLookupFn>(
        g_original_engine_audio_lookup.load(std::memory_order_acquire));
    return orig ? orig(audio, spare) : nullptr;
}

void update_engine_slot_detour(void* engine_comp, int32_t layer_id, void* voice_slot,
                               uint64_t sound_key, void* sub_engine_ctx, int32_t p5,
                               int32_t p6, int32_t p7, float target_gain)
{
    float effective_gain = target_gain;
    (void)vehicle_audio().should_mute_engine_slot(engine_comp, voice_slot, effective_gain);
    auto* const orig = reinterpret_cast<UpdateEngineSlotFn>(
        g_original_update_engine_slot.load(std::memory_order_acquire));
    if (orig != nullptr) {
        orig(engine_comp, layer_id, voice_slot, sound_key, sub_engine_ctx, p5, p6, p7,
             effective_gain);
    }
}

[[nodiscard]] bool verify_bytes_guarded(uintptr_t addr, const uint8_t* expected,
                                        std::size_t len) noexcept
{
    struct Probe {
        uintptr_t addr;
        const uint8_t* expected;
        std::size_t len;
        bool match = false;
    };
    Probe probe{addr, expected, len, false};
    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& p = *static_cast<Probe*>(user);
            p.match = (std::memcmp(reinterpret_cast<const void*>(p.addr), p.expected, p.len) == 0);
        },
        &probe);
    return !report.faulted && probe.match;
}

// ---------------------------------------------------------------------------
// Minimal strict JSON reader for engine_aliases.json & boot_storage.json.
// ---------------------------------------------------------------------------

class JsonCursor {
public:
    explicit JsonCursor(std::string_view src) noexcept : src_(src) {}

    void skip_ws() noexcept
    {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                ++pos_;
            else
                break;
        }
    }

    [[nodiscard]] bool eof() noexcept
    {
        skip_ws();
        return pos_ >= src_.size();
    }

    [[nodiscard]] char peek() noexcept
    {
        skip_ws();
        return pos_ < src_.size() ? src_[pos_] : '\0';
    }

    bool consume(char ch) noexcept
    {
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool read_string(std::string& out)
    {
        out.clear();
        if (!consume('"'))
            return false;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"')
                return true;
            if (static_cast<unsigned char>(c) < 0x20u)
                return false;
            if (c == '\\') {
                if (pos_ >= src_.size())
                    return false;
                const char esc = src_[pos_++];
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
                    if (pos_ + 4u > src_.size())
                        return false;
                    uint32_t cp = 0u;
                    for (int i = 0; i < 4; ++i) {
                        const char h = src_[pos_++];
                        cp <<= 4u;
                        if (h >= '0' && h <= '9')
                            cp |= static_cast<uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            cp |= static_cast<uint32_t>(10 + (h - 'a'));
                        else if (h >= 'A' && h <= 'F')
                            cp |= static_cast<uint32_t>(10 + (h - 'A'));
                        else
                            return false;
                    }
                    if (cp == 0u || cp > 0x7Fu)
                        return false; // ASCII-safe identifiers only for keys/values
                    out.push_back(static_cast<char>(cp));
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool read_bool(bool& out) noexcept
    {
        skip_ws();
        if (src_.substr(pos_).starts_with("true")) {
            pos_ += 4u;
            out = true;
            return true;
        }
        if (src_.substr(pos_).starts_with("false")) {
            pos_ += 5u;
            out = false;
            return true;
        }
        return false;
    }

    bool read_u64(uint64_t& out) noexcept
    {
        skip_ws();
        if (pos_ >= src_.size())
            return false;
        const std::size_t start = pos_;
        if (src_[pos_] < '0' || src_[pos_] > '9')
            return false;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
            ++pos_;
        if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E'))
            return false;
        uint64_t val = 0u;
        const auto res = std::from_chars(src_.data() + start, src_.data() + pos_, val, 10);
        if (res.ec != std::errc{} || res.ptr != src_.data() + pos_)
            return false;
        out = val;
        return true;
    }

    bool skip_value(int depth = 0)
    {
        if (depth > 16)
            return false;
        const char ch = peek();
        if (ch == '"') {
            std::string dummy;
            return read_string(dummy);
        }
        if (ch == '{') {
            ++pos_;
            if (consume('}'))
                return true;
            while (true) {
                std::string k;
                if (!read_string(k) || !consume(':') || !skip_value(depth + 1))
                    return false;
                if (consume(','))
                    continue;
                return consume('}');
            }
        }
        if (ch == '[') {
            ++pos_;
            if (consume(']'))
                return true;
            while (true) {
                if (!skip_value(depth + 1))
                    return false;
                if (consume(','))
                    continue;
                return consume(']');
            }
        }
        if (src_.substr(pos_).starts_with("true")) {
            pos_ += 4u;
            return true;
        }
        if (src_.substr(pos_).starts_with("false")) {
            pos_ += 5u;
            return true;
        }
        if (src_.substr(pos_).starts_with("null")) {
            pos_ += 4u;
            return true;
        }
        // Number
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-')
            ++pos_;
        if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
            return false;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
            ++pos_;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
                return false;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
                ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-'))
                ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
                return false;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9')
                ++pos_;
        }
        return pos_ > start;
    }

private:
    std::string_view src_;
    std::size_t pos_ = 0u;
};

[[nodiscard]] bool read_regular_text_file(const std::filesystem::path& path, std::string& out,
                                          std::string& out_error)
{
    out.clear();
    out_error.clear();
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::exists(st))
        return false;
    if (std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
        out_error = "not a regular file";
        return false;
    }
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) {
        out_error = "could not read file size";
        return false;
    }
    if (sz == 0u) {
        out_error = "empty file";
        return false;
    }
    if (sz > kVehicleAudioMaxManifestBytes) {
        out_error = "exceeds 256 KiB limit";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out_error = "could not open file";
        return false;
    }
    out.resize(static_cast<std::size_t>(sz));
    in.read(out.data(), static_cast<std::streamsize>(sz));
    if (!in || in.gcount() != static_cast<std::streamsize>(sz)) {
        out_error = "short read";
        return false;
    }
    // Strip optional UTF-8 BOM.
    if (out.size() >= 3u && static_cast<unsigned char>(out[0]) == 0xEFu &&
        static_cast<unsigned char>(out[1]) == 0xBBu &&
        static_cast<unsigned char>(out[2]) == 0xBFu) {
        out.erase(0u, 3u);
    }
    return true;
}

struct ParsedAliasItem {
    std::string model_label;
    uint64_t model_hash64 = 0u;
    uint32_t sound_joaat32 = 0u;
};

[[nodiscard]] bool parse_engine_aliases_json(std::string_view text,
                                             std::vector<ParsedAliasItem>& out_items,
                                             std::string& out_error)
{
    out_items.clear();
    out_error.clear();
    JsonCursor cur(text);
    if (!cur.consume('{')) {
        out_error = "expected top-level JSON object";
        return false;
    }
    bool saw_schema = false;
    bool saw_aliases = false;
    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.read_string(key) || !cur.consume(':')) {
                out_error = "malformed JSON key/value";
                return false;
            }
            if (key == "schema") {
                std::string schema;
                if (!cur.read_string(schema)) {
                    out_error = "schema must be a string";
                    return false;
                }
                if (schema != kEngineAliasesSchemaV1) {
                    out_error = "unsupported schema '" + schema + "'";
                    return false;
                }
                saw_schema = true;
            } else if (key == "aliases") {
                if (!cur.consume('{')) {
                    out_error = "aliases must be an object";
                    return false;
                }
                saw_aliases = true;
                if (!cur.consume('}')) {
                    while (true) {
                        std::string model_str;
                        if (!cur.read_string(model_str) || !cur.consume(':')) {
                            out_error = "malformed entry in aliases";
                            return false;
                        }
                        uint64_t model_hash = 0u;
                        if (!parse_model_key64(model_str, model_hash) || model_hash == 0u) {
                            out_error = "invalid model key '" + model_str + "'";
                            return false;
                        }
                        uint32_t sound_hash = 0u;
                        if (cur.peek() == '"') {
                            std::string sound_str;
                            if (!cur.read_string(sound_str) ||
                                !parse_sound_key32(sound_str, sound_hash) || sound_hash == 0u) {
                                out_error = "invalid stock sound value for '" + model_str + "'";
                                return false;
                            }
                        } else {
                            uint64_t raw = 0u;
                            if (!cur.read_u64(raw) || raw == 0u ||
                                raw > std::numeric_limits<uint32_t>::max()) {
                                out_error = "invalid numeric sound id for '" + model_str + "'";
                                return false;
                            }
                            sound_hash = static_cast<uint32_t>(raw);
                        }
                        out_items.push_back(
                            ParsedAliasItem{std::move(model_str), model_hash, sound_hash});
                        if (cur.consume(','))
                            continue;
                        if (!cur.consume('}')) {
                            out_error = "expected '}' in aliases";
                            return false;
                        }
                        break;
                    }
                }
            } else {
                if (!cur.skip_value()) {
                    out_error = "malformed JSON field '" + key + "'";
                    return false;
                }
            }
            if (cur.consume(','))
                continue;
            if (!cur.consume('}')) {
                out_error = "expected closing '}'";
                return false;
            }
            break;
        }
    }
    if (!cur.eof()) {
        out_error = "trailing data after JSON object";
        return false;
    }
    if (!saw_schema) {
        out_error = "missing schema field";
        return false;
    }
    if (!saw_aliases) {
        out_error = "missing aliases object";
        return false;
    }
    return true;
}

struct ParsedBootRuleItem {
    std::string model_label;
    uint64_t model_hash64 = 0u;
    uint32_t layout_hash = 0u;
    bool enabled = true;
};

[[nodiscard]] bool parse_boot_storage_json(std::string_view text,
                                           std::vector<ParsedBootRuleItem>& out_items,
                                           std::string& out_error)
{
    out_items.clear();
    out_error.clear();
    JsonCursor cur(text);
    if (!cur.consume('{')) {
        out_error = "expected top-level JSON object";
        return false;
    }
    bool saw_schema = false;
    bool saw_models = false;
    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.read_string(key) || !cur.consume(':')) {
                out_error = "malformed JSON key/value";
                return false;
            }
            if (key == "schema") {
                std::string schema;
                if (!cur.read_string(schema)) {
                    out_error = "schema must be a string";
                    return false;
                }
                if (schema != kBootStorageSchemaV1) {
                    out_error = "unsupported schema '" + schema + "'";
                    return false;
                }
                saw_schema = true;
            } else if (key == "models") {
                if (!cur.consume('{')) {
                    out_error = "models must be an object";
                    return false;
                }
                saw_models = true;
                if (!cur.consume('}')) {
                    while (true) {
                        std::string model_str;
                        if (!cur.read_string(model_str) || !cur.consume(':')) {
                            out_error = "malformed entry in models";
                            return false;
                        }
                        uint64_t model_hash = 0u;
                        if (!parse_model_key64(model_str, model_hash) || model_hash == 0u) {
                            out_error = "invalid model key '" + model_str + "'";
                            return false;
                        }
                        bool enabled = true;
                        uint32_t layout = 0u;
                        if (cur.peek() == '{') {
                            (void)cur.consume('{');
                            if (!cur.consume('}')) {
                                while (true) {
                                    std::string field;
                                    if (!cur.read_string(field) || !cur.consume(':')) {
                                        out_error = "malformed model rule for '" + model_str + "'";
                                        return false;
                                    }
                                    if (field == "enabled") {
                                        if (!cur.read_bool(enabled)) {
                                            out_error =
                                                "enabled must be boolean for '" + model_str + "'";
                                            return false;
                                        }
                                    } else if (field == "layout") {
                                        if (cur.peek() == '"') {
                                            std::string lstr;
                                            if (!cur.read_string(lstr) ||
                                                !parse_sound_key32(lstr, layout)) {
                                                out_error = "invalid layout string for '" +
                                                            model_str + "'";
                                                return false;
                                            }
                                        } else {
                                            uint64_t raw = 0u;
                                            if (!cur.read_u64(raw) ||
                                                raw > std::numeric_limits<uint32_t>::max()) {
                                                out_error = "invalid layout integer for '" +
                                                            model_str + "'";
                                                return false;
                                            }
                                            layout = static_cast<uint32_t>(raw);
                                        }
                                    } else {
                                        if (!cur.skip_value()) {
                                            out_error = "malformed field '" + field + "'";
                                            return false;
                                        }
                                    }
                                    if (cur.consume(','))
                                        continue;
                                    if (!cur.consume('}')) {
                                        out_error = "expected '}' in model rule";
                                        return false;
                                    }
                                    break;
                                }
                            }
                        } else {
                            if (!cur.read_bool(enabled)) {
                                out_error = "model entry must be boolean or object for '" +
                                            model_str + "'";
                                return false;
                            }
                        }
                        out_items.push_back(
                            ParsedBootRuleItem{std::move(model_str), model_hash, layout, enabled});
                        if (cur.consume(','))
                            continue;
                        if (!cur.consume('}')) {
                            out_error = "expected '}' in models";
                            return false;
                        }
                        break;
                    }
                }
            } else {
                if (!cur.skip_value()) {
                    out_error = "malformed JSON field '" + key + "'";
                    return false;
                }
            }
            if (cur.consume(','))
                continue;
            if (!cur.consume('}')) {
                out_error = "expected closing '}'";
                return false;
            }
            break;
        }
    }
    if (!cur.eof()) {
        out_error = "trailing data after JSON object";
        return false;
    }
    if (!saw_schema) {
        out_error = "missing schema field";
        return false;
    }
    if (!saw_models) {
        out_error = "missing models object";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// C ABI trampoline callbacks wired into vise_vehicle_audio_api_v1.
// ---------------------------------------------------------------------------

int32_t VISE_CALL abi_is_available(void* ctx)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    return (mgr && mgr->is_available()) ? 1 : 0;
}

uint32_t VISE_CALL abi_capabilities(void* ctx)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    return mgr ? mgr->capabilities() : 0u;
}

vise_status_t VISE_CALL abi_set_boot_storage(void* ctx, uint64_t guid_lo, uint64_t guid_hi,
                                             int32_t enabled, uint32_t layout_hash)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->set_boot_storage(guid_lo, guid_hi, enabled != 0, layout_hash);
}

vise_status_t VISE_CALL abi_get_boot_storage(void* ctx, uint64_t guid_lo, uint64_t guid_hi,
                                             int32_t* out_enabled, uint32_t* out_layout_hash)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->get_boot_storage(guid_lo, guid_hi, out_enabled, out_layout_hash);
}

vise_status_t VISE_CALL abi_set_model_boot_storage(void* ctx, uint64_t owner_tag,
                                                   uint64_t model_hash64, int32_t enabled,
                                                   uint32_t layout_hash)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->set_model_boot_storage(owner_tag, model_hash64, enabled != 0, layout_hash);
}

vise_status_t VISE_CALL abi_clear_model_boot_storage(void* ctx, uint64_t owner_tag,
                                                     uint64_t model_hash64)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->clear_model_boot_storage(owner_tag, model_hash64);
}

vise_status_t VISE_CALL abi_set_engine_sound_alias(void* ctx, uint64_t owner_tag,
                                                   uint64_t addon_model_hash64,
                                                   uint32_t stock_sound_joaat32)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->set_engine_sound_alias(owner_tag, addon_model_hash64, stock_sound_joaat32);
}

vise_status_t VISE_CALL abi_clear_engine_sound_alias(void* ctx, uint64_t owner_tag,
                                                     uint64_t addon_model_hash64)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->clear_engine_sound_alias(owner_tag, addon_model_hash64);
}

vise_status_t VISE_CALL abi_get_engine_sound_alias(void* ctx, uint64_t addon_model_hash64,
                                                   uint32_t* out_stock_sound_joaat32)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->get_engine_sound_alias(addon_model_hash64, out_stock_sound_joaat32);
}

vise_status_t VISE_CALL abi_set_stock_engine_muted(void* ctx, uint64_t owner_tag,
                                                   uint64_t guid_lo, uint64_t guid_hi,
                                                   int32_t muted)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->set_stock_engine_muted(owner_tag, guid_lo, guid_hi, muted != 0);
}

vise_status_t VISE_CALL abi_is_stock_engine_muted(void* ctx, uint64_t guid_lo, uint64_t guid_hi,
                                                  int32_t* out_muted)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->is_stock_engine_muted(guid_lo, guid_hi, out_muted);
}

uint32_t VISE_CALL abi_clear_owner(void* ctx, uint64_t owner_tag)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    return mgr ? mgr->clear_owner(owner_tag) : 0u;
}

vise_status_t VISE_CALL abi_stats(void* ctx, vise_vehicle_audio_stats_v1* out)
{
    auto* mgr = static_cast<VehicleAudioManager*>(ctx);
    if (!mgr)
        return VISE_ERR_INVALID_ARG;
    return mgr->fill_stats(out);
}

} // namespace

// ---------------------------------------------------------------------------
// Hashing & key parsing helpers
// ---------------------------------------------------------------------------

uint64_t vehicle_model_hash64(std::string_view text) noexcept
{
    constexpr uint64_t c1 = 0x87c37b91114253d5ULL;
    constexpr uint64_t c2 = 0x4cf5ad432745937fULL;
    auto rotl64 = [](uint64_t x, unsigned r) noexcept -> uint64_t {
        return (x << r) | (x >> (64u - r));
    };
    auto fmix64 = [](uint64_t k) noexcept -> uint64_t {
        k ^= k >> 33u;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33u;
        k *= 0xc4ceb9fe1a85ec53ULL;
        k ^= k >> 33u;
        return k;
    };
    auto lower_byte = [&](std::size_t idx) noexcept -> uint8_t {
        unsigned char c = static_cast<unsigned char>(text[idx]);
        if (c >= 'A' && c <= 'Z')
            c = static_cast<unsigned char>(c + ('a' - 'A'));
        return static_cast<uint8_t>(c);
    };

    const std::size_t len = text.size();
    const std::size_t nblocks = len / 16u;
    uint64_t h1 = 0u;
    uint64_t h2 = 0u;

    for (std::size_t i = 0u; i < nblocks; ++i) {
        uint64_t k1 = 0u;
        uint64_t k2 = 0u;
        const std::size_t base = i * 16u;
        for (std::size_t b = 0u; b < 8u; ++b) {
            k1 |= static_cast<uint64_t>(lower_byte(base + b)) << (b * 8u);
            k2 |= static_cast<uint64_t>(lower_byte(base + 8u + b)) << (b * 8u);
        }
        k1 *= c1;
        k1 = rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        h1 = rotl64(h1, 27u);
        h1 += h2;
        h1 = h1 * 5u + 0x52dce729u;
        k2 *= c2;
        k2 = rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        h2 = rotl64(h2, 31u);
        h2 += h1;
        h2 = h2 * 5u + 0x38495ab5u;
    }

    const std::size_t tail = nblocks * 16u;
    uint64_t k1 = 0u;
    uint64_t k2 = 0u;
    switch (len & 15u) {
    case 15u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 14u)) << 48u; [[fallthrough]];
    case 14u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 13u)) << 40u; [[fallthrough]];
    case 13u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 12u)) << 32u; [[fallthrough]];
    case 12u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 11u)) << 24u; [[fallthrough]];
    case 11u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 10u)) << 16u; [[fallthrough]];
    case 10u: k2 ^= static_cast<uint64_t>(lower_byte(tail + 9u)) << 8u; [[fallthrough]];
    case 9u:
        k2 ^= static_cast<uint64_t>(lower_byte(tail + 8u));
        k2 *= c2;
        k2 = rotl64(k2, 33u);
        k2 *= c1;
        h2 ^= k2;
        [[fallthrough]];
    case 8u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 7u)) << 56u; [[fallthrough]];
    case 7u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 6u)) << 48u; [[fallthrough]];
    case 6u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 5u)) << 40u; [[fallthrough]];
    case 5u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 4u)) << 32u; [[fallthrough]];
    case 4u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 3u)) << 24u; [[fallthrough]];
    case 3u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 2u)) << 16u; [[fallthrough]];
    case 2u: k1 ^= static_cast<uint64_t>(lower_byte(tail + 1u)) << 8u; [[fallthrough]];
    case 1u:
        k1 ^= static_cast<uint64_t>(lower_byte(tail + 0u));
        k1 *= c1;
        k1 = rotl64(k1, 31u);
        k1 *= c2;
        h1 ^= k1;
        break;
    default:
        break;
    }

    h1 ^= static_cast<uint64_t>(len);
    h2 ^= static_cast<uint64_t>(len);
    h1 += h2;
    h2 += h1;
    h1 = fmix64(h1);
    h2 = fmix64(h2);
    h1 += h2;
    return h1;
}

uint32_t vehicle_sound_joaat32(std::string_view text) noexcept
{
    uint32_t h = 0u;
    for (const char ch : text) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z')
            c = static_cast<unsigned char>(c + ('a' - 'A'));
        h += c;
        h += (h << 10u);
        h ^= (h >> 6u);
    }
    h += (h << 3u);
    h ^= (h >> 11u);
    h += (h << 15u);
    return h;
}

bool parse_model_key64(std::string_view text, uint64_t& out_hash) noexcept
{
    out_hash = 0u;
    if (text.empty() || text.size() > 128u)
        return false;
    if (text.size() > 2u && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        const std::string_view hex = text.substr(2u);
        if (hex.empty() || hex.size() > 16u)
            return false;
        uint64_t v = 0u;
        const auto res = std::from_chars(hex.data(), hex.data() + hex.size(), v, 16);
        if (res.ec != std::errc{} || res.ptr != hex.data() + hex.size() || v == 0u)
            return false;
        out_hash = v;
        return true;
    }
    out_hash = vehicle_model_hash64(text);
    return out_hash != 0u;
}

bool parse_sound_key32(std::string_view text, uint32_t& out_hash) noexcept
{
    out_hash = 0u;
    if (text.empty() || text.size() > 128u)
        return false;
    if (text.size() > 2u && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        const std::string_view hex = text.substr(2u);
        if (hex.empty() || hex.size() > 8u)
            return false;
        uint32_t v = 0u;
        const auto res = std::from_chars(hex.data(), hex.data() + hex.size(), v, 16);
        if (res.ec != std::errc{} || res.ptr != hex.data() + hex.size())
            return false;
        out_hash = v;
        return true;
    }
    out_hash = vehicle_sound_joaat32(text);
    return out_hash != 0u;
}

// ---------------------------------------------------------------------------
// Pure-logic boot storage entity helpers (#783)
// ---------------------------------------------------------------------------

vise_status_t apply_boot_storage_entity(const VehicleAudioGame& game, void* vehicle_entity,
                                        bool enabled, uint32_t layout_hash) noexcept
{
    if (vehicle_entity == nullptr || game.get_lock_record == nullptr)
        return VISE_ERR_INVALID_ARG;

    auto* const entity_bytes = static_cast<uint8_t*>(vehicle_entity);
    const uint32_t entity_id = *reinterpret_cast<const uint32_t*>(entity_bytes + kVehEntityIdOffset);
    void* const lock_record = game.get_lock_record(entity_id);
    if (lock_record == nullptr)
        return VISE_ERR_NOT_FOUND;

    auto* const lock_bytes = static_cast<uint8_t*>(lock_record);
    auto* const loadout_word = reinterpret_cast<uint32_t*>(lock_bytes + kLockRecordLoadoutOffset);
    auto* const storage_word = reinterpret_cast<uint32_t*>(lock_bytes + kLockRecordStorageOffset);

    if (enabled) {
        *loadout_word |= kLockRecordLoadoutBit;
        *storage_word = (*storage_word | kLockRecordStorageEnableBits) & ~kLockRecordNoStorageBit;

        if (game.get_door_entry_index != nullptr &&
            game.get_door_entry_index(vehicle_entity, kBootDoorEntryIndex) >= 0) {
            void* const model_info =
                *reinterpret_cast<void* const*>(entity_bytes + kVehModelInfoOffset);
            if (model_info != nullptr) {
                auto* const layout_slot = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(model_info) + kModelInfoBootLayoutOffset);
                if (*layout_slot == 0u) {
                    *layout_slot =
                        (layout_hash != 0u) ? layout_hash : kDefaultSedanBootLayout;
                }
            }
        }
    } else {
        *loadout_word &= ~kLockRecordLoadoutBit;
        *storage_word = (*storage_word & ~kLockRecordStorageEnableBits) | kLockRecordNoStorageBit;
    }
    return VISE_OK;
}

vise_status_t query_boot_storage_entity(const VehicleAudioGame& game, void* vehicle_entity,
                                        bool& out_enabled, uint32_t& out_layout_hash) noexcept
{
    out_enabled = false;
    out_layout_hash = 0u;
    if (vehicle_entity == nullptr || game.get_lock_record == nullptr)
        return VISE_ERR_INVALID_ARG;

    auto* const entity_bytes = static_cast<const uint8_t*>(vehicle_entity);
    const uint32_t entity_id = *reinterpret_cast<const uint32_t*>(entity_bytes + kVehEntityIdOffset);
    void* const lock_record = game.get_lock_record(entity_id);
    if (lock_record == nullptr)
        return VISE_ERR_NOT_FOUND;

    const auto* const lock_bytes = static_cast<const uint8_t*>(lock_record);
    const uint32_t loadout_word =
        *reinterpret_cast<const uint32_t*>(lock_bytes + kLockRecordLoadoutOffset);
    const uint32_t storage_word =
        *reinterpret_cast<const uint32_t*>(lock_bytes + kLockRecordStorageOffset);

    out_enabled = ((loadout_word & kLockRecordLoadoutBit) != 0u) &&
                  ((storage_word & kLockRecordStorageEnableBits) == kLockRecordStorageEnableBits) &&
                  ((storage_word & kLockRecordNoStorageBit) == 0u);

    const void* const model_info =
        *reinterpret_cast<void* const*>(entity_bytes + kVehModelInfoOffset);
    if (model_info != nullptr) {
        out_layout_hash = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(model_info) + kModelInfoBootLayoutOffset);
    }
    return VISE_OK;
}

// ---------------------------------------------------------------------------
// VehicleAudioManager
// ---------------------------------------------------------------------------

VehicleAudioManager::VehicleAudioManager() noexcept
{
    api_.size = static_cast<uint32_t>(sizeof(vise_vehicle_audio_api_v1));
    api_.version = VISE_VEHICLE_AUDIO_API_VERSION;
    api_.ctx = this;
    api_.is_available = &abi_is_available;
    api_.capabilities = &abi_capabilities;
    api_.set_boot_storage = &abi_set_boot_storage;
    api_.get_boot_storage = &abi_get_boot_storage;
    api_.set_model_boot_storage = &abi_set_model_boot_storage;
    api_.clear_model_boot_storage = &abi_clear_model_boot_storage;
    api_.set_engine_sound_alias = &abi_set_engine_sound_alias;
    api_.clear_engine_sound_alias = &abi_clear_engine_sound_alias;
    api_.get_engine_sound_alias = &abi_get_engine_sound_alias;
    api_.set_stock_engine_muted = &abi_set_stock_engine_muted;
    api_.is_stock_engine_muted = &abi_is_stock_engine_muted;
    api_.clear_owner = &abi_clear_owner;
    api_.stats = &abi_stats;
}

VehicleAudioManager::~VehicleAudioManager() noexcept
{
    detach();
}

bool VehicleAudioManager::attach_game_image(uintptr_t image_base, std::size_t image_size,
                                            uint32_t coff_timestamp,
                                            bool (*thread_ready)() noexcept,
                                            VehicleAudioFaultFn on_fault,
                                            std::string* out_summary)
{
    std::lock_guard<std::mutex> lock(mutex_);
    test_mode_ = false;
    game_ = {};
    thread_ready_ = thread_ready;
    on_fault_ = on_fault;
    caps_mask_.store(0u, std::memory_order_release);

    if (image_base == 0u || image_size < kVehicleAudioMinImageSize ||
        (coff_timestamp != 0u && coff_timestamp != kVehicleAudioExpectedTimestamp)) {
        if (out_summary)
            *out_summary = "unsupported game build or image bounds";
        return false;
    }

    uint32_t caps = 0u;
    std::string summary;

    // 1. Verify boot storage sites (ResolveVehicle + GetLockRecord + GetDoorEntryIndex).
    const bool resolve_veh_ok =
        (kVehAudioResolveVehicleRva + kResolveVehiclePrologue.size() <= image_size) &&
        verify_bytes_guarded(image_base + kVehAudioResolveVehicleRva,
                             kResolveVehiclePrologue.data(), kResolveVehiclePrologue.size());
    const bool lock_rec_ok =
        (kVehAudioGetLockRecordRva + kGetLockRecordPrologue.size() <= image_size) &&
        verify_bytes_guarded(image_base + kVehAudioGetLockRecordRva,
                             kGetLockRecordPrologue.data(), kGetLockRecordPrologue.size());
    const bool door_idx_ok =
        (kVehAudioGetDoorEntryIndexRva + kGetDoorEntryIndexPrologue.size() <= image_size) &&
        verify_bytes_guarded(image_base + kVehAudioGetDoorEntryIndexRva,
                             kGetDoorEntryIndexPrologue.data(), kGetDoorEntryIndexPrologue.size());

    if (resolve_veh_ok) {
        game_.resolve_vehicle =
            reinterpret_cast<void* (*)(const void*)>(image_base + kVehAudioResolveVehicleRva);
    }
    if (resolve_veh_ok && lock_rec_ok && door_idx_ok) {
        game_.get_lock_record =
            reinterpret_cast<void* (*)(uint32_t)>(image_base + kVehAudioGetLockRecordRva);
        game_.get_door_entry_index =
            reinterpret_cast<int32_t (*)(void*, int32_t)>(image_base + kVehAudioGetDoorEntryIndexRva);
        caps |= VISE_VEH_AUDIO_CAP_BOOT_STORAGE;
        summary += "boot_storage=ok";
    } else {
        summary += "boot_storage=mismatch";
    }

    // 2. Verify engine sound alias pattern (47 bytes at +0xDEF295 + 5-byte call at +0xDEF2C3).
    const bool alias_pat_ok =
        (kVehAudioSetupPatternRva + kEngineAudioSetupPattern.size() + 4u <= image_size) &&
        verify_bytes_guarded(image_base + kVehAudioSetupPatternRva,
                             kEngineAudioSetupPattern.data(), kEngineAudioSetupPattern.size()) &&
        verify_bytes_guarded(image_base + kVehAudioLookupCallRva,
                             kEngineAudioLookupCallBytes.data(), kEngineAudioLookupCallBytes.size());
    if (alias_pat_ok) {
        game_.alias_call_site = reinterpret_cast<void*>(image_base + kVehAudioLookupCallRva);
        caps |= VISE_VEH_AUDIO_CAP_ENGINE_ALIAS;
        summary += " engine_alias=ok";
    } else {
        summary += " engine_alias=mismatch";
    }

    // 3. Verify stock engine mute entry site (+0x051E3290 + ResolveVehicle).
    const bool mute_pat_ok =
        resolve_veh_ok &&
        (kVehAudioUpdateEngineSlotRva + kUpdateEngineSlotPrologue.size() <= image_size) &&
        verify_bytes_guarded(image_base + kVehAudioUpdateEngineSlotRva,
                             kUpdateEngineSlotPrologue.data(), kUpdateEngineSlotPrologue.size());
    if (mute_pat_ok) {
        game_.mute_entry_site = reinterpret_cast<void*>(image_base + kVehAudioUpdateEngineSlotRva);
        caps |= VISE_VEH_AUDIO_CAP_ENGINE_MUTE;
        summary += " engine_mute=ok";
    } else {
        summary += " engine_mute=mismatch";
    }

    caps_mask_.store(caps, std::memory_order_release);
    if (out_summary)
        *out_summary = std::move(summary);
    return caps != 0u;
}

void VehicleAudioManager::attach_test_game(const VehicleAudioGame& game, uint32_t caps_mask,
                                           bool (*thread_ready)() noexcept,
                                           VehicleAudioFaultFn on_fault) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    test_mode_ = true;
    game_ = game;
    thread_ready_ = thread_ready;
    on_fault_ = on_fault;
    alias_faulted_.store(false, std::memory_order_release);
    mute_faulted_.store(false, std::memory_order_release);
    boot_faulted_.store(false, std::memory_order_release);
    caps_mask_.store(caps_mask, std::memory_order_release);
}

VehicleAudioScanResult VehicleAudioManager::scan_and_load(
    const std::filesystem::path& runner_root, const std::filesystem::path& packages_dir)
{
    VehicleAudioScanResult result{};
    std::vector<AliasEntry> new_pkg_aliases;
    std::vector<BootRuleEntry> new_pkg_boot;
    std::unordered_map<uint64_t, std::string> alias_winner;
    std::unordered_map<uint64_t, std::string> boot_winner;

    struct ScanSource {
        std::string label;
        std::filesystem::path alias_file;
        std::filesystem::path boot_file;
    };
    std::vector<ScanSource> sources;

    if (!packages_dir.empty()) {
        const auto scan = vise::mod_package::scan_packages(packages_dir);
        for (const auto& pkg : scan.active) {
            sources.push_back(ScanSource{
                "package:" + pkg.manifest.id,
                pkg.root / "audio" / "engine_aliases.json",
                pkg.root / "vehicle" / "boot_storage.json",
            });
        }
    }
    if (!runner_root.empty()) {
        sources.push_back(ScanSource{
            "mods/",
            runner_root / "mods" / "audio" / "engine_aliases.json",
            runner_root / "mods" / "vehicle" / "boot_storage.json",
        });
    }

    for (const auto& src : sources) {
        // 1. audio/engine_aliases.json
        {
            std::string body;
            std::string err;
            if (read_regular_text_file(src.alias_file, body, err)) {
                std::vector<ParsedAliasItem> parsed;
                if (!parse_engine_aliases_json(body, parsed, err)) {
                    result.issues.push_back(VehicleAudioScanIssue{
                        src.alias_file.generic_string(), err, false});
                } else {
                    for (const auto& item : parsed) {
                        if (new_pkg_aliases.size() >= kVehicleAudioMaxAliases) {
                            result.issues.push_back(VehicleAudioScanIssue{
                                src.alias_file.generic_string(),
                                "alias limit reached (" +
                                    std::to_string(kVehicleAudioMaxAliases) + ")",
                                false});
                            break;
                        }
                        if (auto it = alias_winner.find(item.model_hash64);
                            it != alias_winner.end()) {
                            ++result.duplicate_aliases;
                            result.issues.push_back(VehicleAudioScanIssue{
                                src.label,
                                "engine alias for '" + item.model_label +
                                    "' ignored (already defined by " + it->second + ")",
                                true});
                            continue;
                        }
                        alias_winner.emplace(item.model_hash64, src.label);
                        new_pkg_aliases.push_back(
                            AliasEntry{item.model_hash64, item.sound_joaat32, 0u});
                        ++result.loaded_aliases;
                    }
                }
            } else if (!err.empty()) {
                result.issues.push_back(VehicleAudioScanIssue{
                    src.alias_file.generic_string(), err, false});
            }
        }

        // 2. vehicle/boot_storage.json
        {
            std::string body;
            std::string err;
            if (read_regular_text_file(src.boot_file, body, err)) {
                std::vector<ParsedBootRuleItem> parsed;
                if (!parse_boot_storage_json(body, parsed, err)) {
                    result.issues.push_back(VehicleAudioScanIssue{
                        src.boot_file.generic_string(), err, false});
                } else {
                    for (const auto& item : parsed) {
                        if (new_pkg_boot.size() >= kVehicleAudioMaxBootRules) {
                            result.issues.push_back(VehicleAudioScanIssue{
                                src.boot_file.generic_string(),
                                "boot rule limit reached (" +
                                    std::to_string(kVehicleAudioMaxBootRules) + ")",
                                false});
                            break;
                        }
                        if (auto it = boot_winner.find(item.model_hash64);
                            it != boot_winner.end()) {
                            ++result.duplicate_boot_rules;
                            result.issues.push_back(VehicleAudioScanIssue{
                                src.label,
                                "boot_storage rule for '" + item.model_label +
                                    "' ignored (already defined by " + it->second + ")",
                                true});
                            continue;
                        }
                        boot_winner.emplace(item.model_hash64, src.label);
                        new_pkg_boot.push_back(
                            BootRuleEntry{item.model_hash64, item.layout_hash, item.enabled, 0u});
                        ++result.loaded_boot_rules;
                    }
                }
            } else if (!err.empty()) {
                result.issues.push_back(VehicleAudioScanIssue{
                    src.boot_file.generic_string(), err, false});
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        package_aliases_ = std::move(new_pkg_aliases);
        package_boot_rules_ = std::move(new_pkg_boot);
        rebuild_lookup_snapshot_locked();
    }

    return result;
}

bool VehicleAudioManager::ensure_alias_hook(std::string* out_error)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (alias_hook_.installed())
        return true;
    if ((caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_ALIAS) == 0u) {
        if (out_error)
            *out_error = "engine alias site not verified for this game build";
        return false;
    }
    if (test_mode_) {
        hooks_mask_.fetch_or(VISE_VEH_AUDIO_HOOK_ENGINE_ALIAS, std::memory_order_acq_rel);
        return true;
    }
    if (game_.alias_call_site == nullptr) {
        if (out_error)
            *out_error = "missing engine alias call site";
        return false;
    }
    if (!alias_hook_.install(game_.alias_call_site,
                             reinterpret_cast<void*>(&engine_audio_lookup_detour),
                             kEngineAudioLookupCallBytes,
                             g_original_engine_audio_lookup,
                             out_error)) {
        return false;
    }
    hooks_mask_.fetch_or(VISE_VEH_AUDIO_HOOK_ENGINE_ALIAS, std::memory_order_acq_rel);
    return true;
}

bool VehicleAudioManager::ensure_mute_hook(std::string* out_error)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (mute_hook_.installed())
        return true;
    if ((caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_MUTE) == 0u) {
        if (out_error)
            *out_error = "engine mute site not verified for this game build";
        return false;
    }
    if (test_mode_) {
        hooks_mask_.fetch_or(VISE_VEH_AUDIO_HOOK_ENGINE_MUTE, std::memory_order_acq_rel);
        return true;
    }
    if (game_.mute_entry_site == nullptr) {
        if (out_error)
            *out_error = "missing engine mute entry site";
        return false;
    }
    if (!mute_hook_.install(game_.mute_entry_site,
                            reinterpret_cast<void*>(&update_engine_slot_detour),
                            kUpdateEngineSlotPrologue,
                            kVehAudioUpdateEngineSlotMoveLen,
                            std::nullopt,
                            out_error,
                            &g_original_update_engine_slot)) {
        return false;
    }
    hooks_mask_.fetch_or(VISE_VEH_AUDIO_HOOK_ENGINE_MUTE, std::memory_order_acq_rel);
    return true;
}

void VehicleAudioManager::detach() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (alias_hook_.installed())
        (void)alias_hook_.uninstall();
    if (mute_hook_.installed())
        (void)mute_hook_.uninstall();
    hooks_mask_.store(0u, std::memory_order_release);
    caps_mask_.store(0u, std::memory_order_release);
    game_ = {};
    thread_ready_ = nullptr;
    on_fault_ = nullptr;
    test_mode_ = false;
}

void VehicleAudioManager::reset_for_tests() noexcept
{
    detach();
    std::lock_guard<std::mutex> lock(mutex_);
    package_aliases_.clear();
    runtime_aliases_.clear();
    package_boot_rules_.clear();
    runtime_boot_rules_.clear();
    mutes_.clear();
    lookup_snapshot_.store(nullptr);
    mute_snapshot_.store(nullptr);
    muted_count_.store(0u, std::memory_order_release);
    pending_boot_head_.store(0u, std::memory_order_release);
    pending_boot_tail_.store(0u, std::memory_order_release);
    alias_faulted_.store(false, std::memory_order_release);
    mute_faulted_.store(false, std::memory_order_release);
    boot_faulted_.store(false, std::memory_order_release);
    alias_hits_.store(0u, std::memory_order_release);
    alias_preserved_.store(0u, std::memory_order_release);
    muted_calls_.store(0u, std::memory_order_release);
    boot_storage_applied_.store(0u, std::memory_order_release);
    faults_.store(0u, std::memory_order_release);
}

uint32_t VehicleAudioManager::capabilities() const noexcept
{
    return caps_mask_.load(std::memory_order_acquire);
}

uint32_t VehicleAudioManager::hooks_mask() const noexcept
{
    return hooks_mask_.load(std::memory_order_acquire);
}

void VehicleAudioManager::record_fault(const char* step, const void* target,
                                       const FaultReport& report) noexcept
{
    faults_.fetch_add(1u, std::memory_order_relaxed);
    if (on_fault_ != nullptr)
        on_fault_(step, target, report);
}

bool VehicleAudioManager::resolve_entity_id(uint64_t guid_lo, uint64_t guid_hi,
                                            uint32_t& out_entity_id,
                                            void** out_entity) const noexcept
{
    out_entity_id = 0u;
    if (out_entity)
        *out_entity = nullptr;
    if (guid_lo == 0u || game_.resolve_vehicle == nullptr)
        return false;
    if (thread_ready_ != nullptr && !thread_ready_())
        return false;

    alignas(16) const uint64_t handle[2]{guid_lo, guid_hi};
    struct ResolveCtx {
        const uint64_t* handle = nullptr;
        void* (*resolve_vehicle)(const void*) = nullptr;
        void* entity = nullptr;
        uint32_t entity_id = 0u;
    };
    ResolveCtx rctx{};
    rctx.handle = handle;
    rctx.resolve_vehicle = game_.resolve_vehicle;

    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<ResolveCtx*>(user);
            c.entity = c.resolve_vehicle(c.handle);
            if (c.entity != nullptr) {
                c.entity_id = *reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(c.entity) + kVehEntityIdOffset);
            }
        },
        &rctx);
    if (report.faulted || rctx.entity == nullptr)
        return false;
    out_entity_id = rctx.entity_id;
    if (out_entity)
        *out_entity = rctx.entity;
    return true;
}

vise_status_t VehicleAudioManager::set_boot_storage(uint64_t guid_lo, uint64_t guid_hi,
                                                    bool enabled, uint32_t layout_hash) noexcept
{
    if (guid_lo == 0u)
        return VISE_ERR_INVALID_ARG;
    if (boot_faulted_.load(std::memory_order_acquire) ||
        (caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_BOOT_STORAGE) == 0u) {
        return VISE_ERR_UNAVAILABLE;
    }
    if (thread_ready_ != nullptr && !thread_ready_())
        return VISE_ERR_UNAVAILABLE;

    alignas(16) const uint64_t handle[2]{guid_lo, guid_hi};
    struct BootCall {
        const uint64_t* handle = nullptr;
        VehicleAudioGame game{};
        bool enabled = false;
        uint32_t layout_hash = 0u;
        vise_status_t status = VISE_ERR_NOT_FOUND;
    };
    BootCall call{};
    call.handle = handle;
    call.game = game_;
    call.enabled = enabled;
    call.layout_hash = layout_hash;

    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<BootCall*>(user);
            void* const veh = c.game.resolve_vehicle(c.handle);
            if (veh == nullptr) {
                c.status = VISE_ERR_NOT_FOUND;
                return;
            }
            c.status = apply_boot_storage_entity(c.game, veh, c.enabled, c.layout_hash);
        },
        &call);
    if (report.faulted) {
        boot_faulted_.store(true, std::memory_order_release);
        record_fault("set_boot_storage", reinterpret_cast<const void*>(game_.get_lock_record),
                     report);
        return VISE_ERR_UNAVAILABLE;
    }
    if (call.status == VISE_OK)
        boot_storage_applied_.fetch_add(1u, std::memory_order_relaxed);
    return call.status;
}

vise_status_t VehicleAudioManager::get_boot_storage(uint64_t guid_lo, uint64_t guid_hi,
                                                    int32_t* out_enabled,
                                                    uint32_t* out_layout_hash) noexcept
{
    if (guid_lo == 0u)
        return VISE_ERR_INVALID_ARG;
    if (boot_faulted_.load(std::memory_order_acquire) ||
        (caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_BOOT_STORAGE) == 0u) {
        return VISE_ERR_UNAVAILABLE;
    }
    if (thread_ready_ != nullptr && !thread_ready_())
        return VISE_ERR_UNAVAILABLE;

    alignas(16) const uint64_t handle[2]{guid_lo, guid_hi};
    struct QueryCall {
        const uint64_t* handle = nullptr;
        VehicleAudioGame game{};
        bool enabled = false;
        uint32_t layout_hash = 0u;
        vise_status_t status = VISE_ERR_NOT_FOUND;
    };
    QueryCall call{};
    call.handle = handle;
    call.game = game_;

    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<QueryCall*>(user);
            void* const veh = c.game.resolve_vehicle(c.handle);
            if (veh == nullptr) {
                c.status = VISE_ERR_NOT_FOUND;
                return;
            }
            c.status = query_boot_storage_entity(c.game, veh, c.enabled, c.layout_hash);
        },
        &call);
    if (report.faulted) {
        boot_faulted_.store(true, std::memory_order_release);
        record_fault("get_boot_storage", reinterpret_cast<const void*>(game_.get_lock_record),
                     report);
        return VISE_ERR_UNAVAILABLE;
    }
    if (call.status == VISE_OK) {
        if (out_enabled != nullptr)
            *out_enabled = call.enabled ? 1 : 0;
        if (out_layout_hash != nullptr)
            *out_layout_hash = call.layout_hash;
    }
    return call.status;
}

vise_status_t VehicleAudioManager::set_model_boot_storage(uint64_t owner_tag,
                                                          uint64_t model_hash64, bool enabled,
                                                          uint32_t layout_hash)
{
    if (model_hash64 == 0u)
        return VISE_ERR_INVALID_ARG;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool updated = false;
        for (auto& rule : runtime_boot_rules_) {
            if (rule.owner_tag == owner_tag && rule.model_hash64 == model_hash64) {
                rule.enabled = enabled;
                rule.layout_hash = layout_hash;
                updated = true;
                break;
            }
        }
        if (!updated) {
            if (runtime_boot_rules_.size() >= kVehicleAudioMaxBootRules)
                return VISE_ERR_OUT_OF_MEMORY;
            runtime_boot_rules_.push_back(
                BootRuleEntry{model_hash64, layout_hash, enabled, owner_tag});
        }
        rebuild_lookup_snapshot_locked();
    }
    // Lazily arm the vehicle audio setup hook if available so spawns get auto-applied.
    if ((caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_ALIAS) != 0u)
        (void)ensure_alias_hook(nullptr);
    return VISE_OK;
}

vise_status_t VehicleAudioManager::clear_model_boot_storage(uint64_t owner_tag,
                                                            uint64_t model_hash64)
{
    if (model_hash64 == 0u)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t before = runtime_boot_rules_.size();
    std::erase_if(runtime_boot_rules_, [&](const BootRuleEntry& r) {
        return r.owner_tag == owner_tag && r.model_hash64 == model_hash64;
    });
    if (runtime_boot_rules_.size() == before)
        return VISE_ERR_NOT_FOUND;
    rebuild_lookup_snapshot_locked();
    return VISE_OK;
}

vise_status_t VehicleAudioManager::set_engine_sound_alias(uint64_t owner_tag,
                                                          uint64_t addon_model_hash64,
                                                          uint32_t stock_sound_joaat32)
{
    if (addon_model_hash64 == 0u)
        return VISE_ERR_INVALID_ARG;
    if (stock_sound_joaat32 == 0u)
        return clear_engine_sound_alias(owner_tag, addon_model_hash64);
    if ((caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_ALIAS) == 0u)
        return VISE_ERR_UNAVAILABLE;

    if (!ensure_alias_hook(nullptr))
        return VISE_ERR_UNAVAILABLE;

    std::lock_guard<std::mutex> lock(mutex_);
    bool updated = false;
    for (auto& e : runtime_aliases_) {
        if (e.owner_tag == owner_tag && e.model_hash64 == addon_model_hash64) {
            e.sound_joaat32 = stock_sound_joaat32;
            updated = true;
            break;
        }
    }
    if (!updated) {
        if (runtime_aliases_.size() >= kVehicleAudioMaxAliases)
            return VISE_ERR_OUT_OF_MEMORY;
        runtime_aliases_.push_back(
            AliasEntry{addon_model_hash64, stock_sound_joaat32, owner_tag});
    }
    rebuild_lookup_snapshot_locked();
    return VISE_OK;
}

vise_status_t VehicleAudioManager::clear_engine_sound_alias(uint64_t owner_tag,
                                                            uint64_t addon_model_hash64)
{
    if (addon_model_hash64 == 0u)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t before = runtime_aliases_.size();
    std::erase_if(runtime_aliases_, [&](const AliasEntry& e) {
        return e.owner_tag == owner_tag && e.model_hash64 == addon_model_hash64;
    });
    if (runtime_aliases_.size() == before)
        return VISE_ERR_NOT_FOUND;
    rebuild_lookup_snapshot_locked();
    return VISE_OK;
}

vise_status_t VehicleAudioManager::get_engine_sound_alias(
    uint64_t addon_model_hash64, uint32_t* out_stock_sound_joaat32) const noexcept
{
    if (addon_model_hash64 == 0u)
        return VISE_ERR_INVALID_ARG;
    const auto snap = lookup_snapshot_.load();
    if (!snap || snap->aliases.empty())
        return VISE_ERR_NOT_FOUND;
    const auto it = std::lower_bound(
        snap->aliases.begin(), snap->aliases.end(), addon_model_hash64,
        [](const auto& entry, uint64_t key) { return entry.first < key; });
    if (it == snap->aliases.end() || it->first != addon_model_hash64)
        return VISE_ERR_NOT_FOUND;
    if (out_stock_sound_joaat32 != nullptr)
        *out_stock_sound_joaat32 = it->second;
    return VISE_OK;
}

vise_status_t VehicleAudioManager::set_stock_engine_muted(uint64_t owner_tag, uint64_t guid_lo,
                                                          uint64_t guid_hi, bool muted)
{
    if (guid_lo == 0u)
        return VISE_ERR_INVALID_ARG;
    if (mute_faulted_.load(std::memory_order_acquire) ||
        (caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_MUTE) == 0u) {
        return VISE_ERR_UNAVAILABLE;
    }

    uint32_t entity_id = 0u;
    if (!resolve_entity_id(guid_lo, guid_hi, entity_id))
        return VISE_ERR_NOT_FOUND;

    if (muted && !ensure_mute_hook(nullptr))
        return VISE_ERR_UNAVAILABLE;

    std::lock_guard<std::mutex> lock(mutex_);
    if (muted) {
        for (const auto& m : mutes_) {
            if (m.entity_id == entity_id && m.owner_tag == owner_tag)
                return VISE_OK;
        }
        if (mutes_.size() >= kVehicleAudioMaxMutedVehicles)
            return VISE_ERR_OUT_OF_MEMORY;
        mutes_.push_back(MuteEntry{entity_id, owner_tag});
    } else {
        std::erase_if(mutes_, [&](const MuteEntry& m) {
            return m.entity_id == entity_id && m.owner_tag == owner_tag;
        });
    }
    rebuild_mute_snapshot_locked();
    return VISE_OK;
}

vise_status_t VehicleAudioManager::is_stock_engine_muted(uint64_t guid_lo, uint64_t guid_hi,
                                                         int32_t* out_muted) const noexcept
{
    if (guid_lo == 0u || out_muted == nullptr)
        return VISE_ERR_INVALID_ARG;
    *out_muted = 0;
    if ((caps_mask_.load(std::memory_order_acquire) & VISE_VEH_AUDIO_CAP_ENGINE_MUTE) == 0u)
        return VISE_ERR_UNAVAILABLE;

    uint32_t entity_id = 0u;
    if (!resolve_entity_id(guid_lo, guid_hi, entity_id))
        return VISE_ERR_NOT_FOUND;

    const auto snap = mute_snapshot_.load();
    if (!snap || snap->muted_entity_ids.empty())
        return VISE_OK;
    if (std::binary_search(snap->muted_entity_ids.begin(), snap->muted_entity_ids.end(),
                           entity_id)) {
        *out_muted = 1;
    }
    return VISE_OK;
}

uint32_t VehicleAudioManager::clear_owner(uint64_t owner_tag)
{
    if (owner_tag == 0u)
        return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t a_before = runtime_aliases_.size();
    const std::size_t b_before = runtime_boot_rules_.size();
    const std::size_t m_before = mutes_.size();

    std::erase_if(runtime_aliases_, [&](const AliasEntry& e) { return e.owner_tag == owner_tag; });
    std::erase_if(runtime_boot_rules_,
                  [&](const BootRuleEntry& e) { return e.owner_tag == owner_tag; });
    std::erase_if(mutes_, [&](const MuteEntry& e) { return e.owner_tag == owner_tag; });

    const std::size_t removed_lookup =
        (a_before - runtime_aliases_.size()) + (b_before - runtime_boot_rules_.size());
    const std::size_t removed_mutes = m_before - mutes_.size();
    if (removed_lookup > 0u)
        rebuild_lookup_snapshot_locked();
    if (removed_mutes > 0u)
        rebuild_mute_snapshot_locked();
    return static_cast<uint32_t>(removed_lookup + removed_mutes);
}

vise_status_t VehicleAudioManager::fill_stats(vise_vehicle_audio_stats_v1* out) const noexcept
{
    if (out == nullptr || out->size < sizeof(vise_vehicle_audio_stats_v1))
        return VISE_ERR_INVALID_ARG;
    const auto lsnap = lookup_snapshot_.load();
    const auto msnap = mute_snapshot_.load();

    out->size = static_cast<uint32_t>(sizeof(vise_vehicle_audio_stats_v1));
    out->caps_mask = caps_mask_.load(std::memory_order_acquire);
    out->hooks_mask = hooks_mask_.load(std::memory_order_acquire);
    out->boot_storage_rules =
        lsnap ? static_cast<uint32_t>(lsnap->boot_rules.size()) : 0u;
    out->engine_aliases =
        lsnap ? static_cast<uint32_t>(lsnap->aliases.size()) : 0u;
    out->muted_vehicles =
        msnap ? static_cast<uint32_t>(msnap->muted_entity_ids.size()) : 0u;
    out->alias_hits = alias_hits_.load(std::memory_order_relaxed);
    out->alias_preserved = alias_preserved_.load(std::memory_order_relaxed);
    out->muted_calls = muted_calls_.load(std::memory_order_relaxed);
    out->boot_storage_applied = boot_storage_applied_.load(std::memory_order_relaxed);
    out->faults = faults_.load(std::memory_order_relaxed);
    return VISE_OK;
}

int VehicleAudioManager::copy_api(void* out_api, uint32_t api_size) noexcept
{
    if (out_api == nullptr ||
        api_size < offsetof(vise_vehicle_audio_api_v1, ctx) + sizeof(void*)) {
        return 0;
    }
    const uint32_t copy_size = api_size < api_.size ? api_size : api_.size;
    std::memcpy(out_api, &api_, copy_size);
    std::memcpy(out_api, &copy_size, sizeof(copy_size));
    return 1;
}

void VehicleAudioManager::rebuild_lookup_snapshot_locked()
{
    auto snap = std::make_shared<LookupSnapshot>();

    // Merge aliases: package entries first, runtime entries override matching models.
    std::unordered_map<uint64_t, uint32_t> merged_aliases;
    merged_aliases.reserve(package_aliases_.size() + runtime_aliases_.size());
    for (const auto& e : package_aliases_)
        merged_aliases[e.model_hash64] = e.sound_joaat32;
    for (const auto& e : runtime_aliases_)
        merged_aliases[e.model_hash64] = e.sound_joaat32;

    snap->aliases.reserve(merged_aliases.size());
    for (const auto& kv : merged_aliases)
        snap->aliases.emplace_back(kv.first, kv.second);
    std::sort(snap->aliases.begin(), snap->aliases.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // Merge declarative boot rules: package entries first, runtime overrides matching models.
    std::unordered_map<uint64_t, BootStorageRule> merged_boot;
    merged_boot.reserve(package_boot_rules_.size() + runtime_boot_rules_.size());
    for (const auto& r : package_boot_rules_)
        merged_boot[r.model_hash64] = BootStorageRule{r.model_hash64, r.layout_hash, r.enabled};
    for (const auto& r : runtime_boot_rules_)
        merged_boot[r.model_hash64] = BootStorageRule{r.model_hash64, r.layout_hash, r.enabled};

    snap->boot_rules.reserve(merged_boot.size());
    for (const auto& kv : merged_boot)
        snap->boot_rules.push_back(kv.second);
    std::sort(snap->boot_rules.begin(), snap->boot_rules.end(),
              [](const BootStorageRule& a, const BootStorageRule& b) {
                  return a.model_hash64 < b.model_hash64;
              });

    lookup_snapshot_.store(std::move(snap));
}

void VehicleAudioManager::rebuild_mute_snapshot_locked()
{
    auto snap = std::make_shared<MuteSnapshot>();
    snap->muted_entity_ids.reserve(mutes_.size());
    for (const auto& m : mutes_)
        snap->muted_entity_ids.push_back(m.entity_id);
    std::sort(snap->muted_entity_ids.begin(), snap->muted_entity_ids.end());
    snap->muted_entity_ids.erase(
        std::unique(snap->muted_entity_ids.begin(), snap->muted_entity_ids.end()),
        snap->muted_entity_ids.end());
    muted_count_.store(static_cast<uint32_t>(snap->muted_entity_ids.size()),
                       std::memory_order_release);
    mute_snapshot_.store(std::move(snap));
}

void VehicleAudioManager::enqueue_pending_boot_spawn(uint32_t entity_id, bool enabled,
                                                     uint32_t layout_hash) noexcept
{
    if (entity_id == 0u)
        return;
    const uint32_t head = pending_boot_head_.load(std::memory_order_relaxed);
    const uint32_t next = (head + 1u) % static_cast<uint32_t>(kPendingBootRingSize);
    if (next == pending_boot_tail_.load(std::memory_order_acquire))
        return; // Ring full; drop rather than block audio thread.
    pending_boot_ring_[head] = PendingBootSpawn{entity_id, layout_hash, enabled};
    pending_boot_head_.store(next, std::memory_order_release);
}

void VehicleAudioManager::on_script_tick() noexcept
{
    uint32_t tail = pending_boot_tail_.load(std::memory_order_relaxed);
    const uint32_t head = pending_boot_head_.load(std::memory_order_acquire);
    if (tail == head)
        return;
    if (boot_faulted_.load(std::memory_order_acquire) || game_.get_lock_record == nullptr) {
        pending_boot_tail_.store(head, std::memory_order_release);
        return;
    }
    if (thread_ready_ != nullptr && !thread_ready_())
        return;

    while (tail != head) {
        const PendingBootSpawn item = pending_boot_ring_[tail];
        tail = (tail + 1u) % static_cast<uint32_t>(kPendingBootRingSize);
        pending_boot_tail_.store(tail, std::memory_order_release);

        struct TickBootCtx {
            void* (*get_lock_record)(uint32_t) = nullptr;
            PendingBootSpawn item{};
            bool applied = false;
        };
        TickBootCtx tctx{game_.get_lock_record, item, false};
        const FaultReport report = invoke_guarded(
            [](void* user) {
                auto& c = *static_cast<TickBootCtx*>(user);
                void* const lock_rec = c.get_lock_record(c.item.entity_id);
                if (lock_rec == nullptr)
                    return;
                auto* const lock_bytes = static_cast<uint8_t*>(lock_rec);
                auto* const loadout =
                    reinterpret_cast<uint32_t*>(lock_bytes + kLockRecordLoadoutOffset);
                auto* const storage =
                    reinterpret_cast<uint32_t*>(lock_bytes + kLockRecordStorageOffset);
                if (c.item.enabled) {
                    *loadout |= kLockRecordLoadoutBit;
                    *storage = (*storage | kLockRecordStorageEnableBits) & ~kLockRecordNoStorageBit;
                } else {
                    *loadout &= ~kLockRecordLoadoutBit;
                    *storage = (*storage & ~kLockRecordStorageEnableBits) | kLockRecordNoStorageBit;
                }
                c.applied = true;
            },
            &tctx);
        if (report.faulted) {
            boot_faulted_.store(true, std::memory_order_release);
            record_fault("on_script_tick_boot_storage",
                         reinterpret_cast<const void*>(game_.get_lock_record), report);
            break;
        }
        if (tctx.applied)
            boot_storage_applied_.fetch_add(1u, std::memory_order_relaxed);
    }
}

void VehicleAudioManager::process_engine_audio_lookup(void* audio) noexcept
{
    if (audio == nullptr || alias_faulted_.load(std::memory_order_acquire))
        return;

    const auto snap = lookup_snapshot_.load();
    if (!snap || (snap->aliases.empty() && snap->boot_rules.empty()))
        return;

    struct LookupCtx {
        void* audio = nullptr;
        const LookupSnapshot* snap = nullptr;
        bool preserved = false;
        bool aliased = false;
        bool has_boot = false;
        uint32_t boot_entity_id = 0u;
        uint32_t boot_layout = 0u;
        bool boot_enabled = true;
    };
    LookupCtx lctx{};
    lctx.audio = audio;
    lctx.snap = snap.get();

    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<LookupCtx*>(user);
            auto* const audio_bytes = static_cast<uint8_t*>(c.audio);

            void* const veh =
                *reinterpret_cast<void* const*>(audio_bytes + kAudVehicleEntityOffset);
            if (veh == nullptr)
                return;
            auto* const veh_bytes = static_cast<uint8_t*>(veh);
            void* const model_info =
                *reinterpret_cast<void* const*>(veh_bytes + kVehModelInfoOffset);
            if (model_info == nullptr)
                return;
            auto* const mi_bytes = static_cast<uint8_t*>(model_info);
            const uint64_t model_hash64 =
                *reinterpret_cast<const uint64_t*>(mi_bytes + kModelInfoHash64Offset);
            if (model_hash64 == 0u)
                return;

            // 1. Engine sound alias (#774): only write audio+0x62C when currently 0.
            if (!c.snap->aliases.empty()) {
                auto* const sound_id_slot =
                    reinterpret_cast<uint32_t*>(audio_bytes + kAudVehicleOverrideSoundIdOffset);
                if (*sound_id_slot != 0u) {
                    c.preserved = true;
                } else {
                    const auto it = std::lower_bound(
                        c.snap->aliases.begin(), c.snap->aliases.end(), model_hash64,
                        [](const auto& entry, uint64_t key) { return entry.first < key; });
                    if (it != c.snap->aliases.end() && it->first == model_hash64 &&
                        it->second != 0u) {
                        *sound_id_slot = it->second;
                        c.aliased = true;
                    }
                }
            }

            // 2. Declarative boot storage rule (#783): queue entity_id for script thread
            //    and populate model_info+0x36C atomically if currently zero.
            if (!c.snap->boot_rules.empty()) {
                const auto it = std::lower_bound(
                    c.snap->boot_rules.begin(), c.snap->boot_rules.end(), model_hash64,
                    [](const BootStorageRule& r, uint64_t key) { return r.model_hash64 < key; });
                if (it != c.snap->boot_rules.end() && it->model_hash64 == model_hash64) {
                    const uint32_t entity_id =
                        *reinterpret_cast<const uint32_t*>(veh_bytes + kVehEntityIdOffset);
                    if (it->enabled) {
                        auto* const layout_slot = reinterpret_cast<uint32_t*>(
                            mi_bytes + kModelInfoBootLayoutOffset);
                        uint32_t expected = 0u;
                        const uint32_t desired = (it->layout_hash != 0u) ? it->layout_hash
                                                                         : kDefaultSedanBootLayout;
                        std::atomic_ref<uint32_t>(*layout_slot)
                            .compare_exchange_strong(expected, desired,
                                                     std::memory_order_acq_rel);
                    }
                    c.has_boot = true;
                    c.boot_entity_id = entity_id;
                    c.boot_layout = it->layout_hash;
                    c.boot_enabled = it->enabled;
                }
            }
        },
        &lctx);

    if (report.faulted) {
        alias_faulted_.store(true, std::memory_order_release);
        record_fault("engine_audio_lookup", game_.alias_call_site, report);
        return;
    }
    if (lctx.preserved)
        alias_preserved_.fetch_add(1u, std::memory_order_relaxed);
    if (lctx.aliased)
        alias_hits_.fetch_add(1u, std::memory_order_relaxed);
    if (lctx.has_boot)
        enqueue_pending_boot_spawn(lctx.boot_entity_id, lctx.boot_enabled, lctx.boot_layout);
}

bool VehicleAudioManager::should_mute_engine_slot(void* engine_comp, void* voice_slot,
                                                  float& io_target_gain) noexcept
{
    if (engine_comp == nullptr || mute_faulted_.load(std::memory_order_acquire) ||
        muted_count_.load(std::memory_order_acquire) == 0u) {
        return false;
    }

    const auto snap = mute_snapshot_.load();
    if (!snap || snap->muted_entity_ids.empty())
        return false;

    struct MuteCheckCtx {
        void* engine_comp = nullptr;
        void* voice_slot = nullptr;
        const MuteSnapshot* snap = nullptr;
        bool muted = false;
    };
    MuteCheckCtx mctx{engine_comp, voice_slot, snap.get(), false};

    const FaultReport report = invoke_guarded(
        [](void* user) {
            auto& c = *static_cast<MuteCheckCtx*>(user);
            const auto* const comp_bytes = static_cast<const uint8_t*>(c.engine_comp);
            const void* const aud_entity =
                *reinterpret_cast<void* const*>(comp_bytes + kEngineCompAudioEntityOffset);
            if (aud_entity == nullptr)
                return;
            const auto* const aud_bytes = static_cast<const uint8_t*>(aud_entity);
            const void* const veh =
                *reinterpret_cast<void* const*>(aud_bytes + kAudVehicleEntityOffset);
            if (veh == nullptr)
                return;
            const uint32_t entity_id = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(veh) + kVehEntityIdOffset);
            if (entity_id == 0u)
                return;
            if (!std::binary_search(c.snap->muted_entity_ids.begin(),
                                    c.snap->muted_entity_ids.end(), entity_id)) {
                return;
            }
            c.muted = true;
            if (c.voice_slot != nullptr) {
                *reinterpret_cast<float*>(static_cast<uint8_t*>(c.voice_slot) +
                                          kEngineVoiceSlotCurrentGainOffset) = 0.0f;
            }
        },
        &mctx);

    if (report.faulted) {
        mute_faulted_.store(true, std::memory_order_release);
        record_fault("update_engine_sound_slot", game_.mute_entry_site, report);
        return false;
    }
    if (mctx.muted) {
        io_target_gain = 0.0f;
        muted_calls_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Built-in VISE::_* native entrypoints
// ---------------------------------------------------------------------------

vise_status_t VehicleAudioManager::boot_storage_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* mgr = static_cast<VehicleAudioManager*>(user);
    if (!mgr)
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count < vehicle_boot_storage_native_min_args)
        return VISE_ERR_INVALID_ARG;
    const uint64_t guid_lo = ctx.arg_u64(0);
    const uint64_t guid_hi = ctx.arg_u64(1);
    const bool enabled = (ctx.arg_u64(2) & 0xFFu) != 0u;
    const uint32_t layout = ctx.arg_count >= 4u ? static_cast<uint32_t>(ctx.arg_u64(3)) : 0u;
    const vise_status_t st = mgr->set_boot_storage(guid_lo, guid_hi, enabled, layout);
    if (st == VISE_ERR_UNAVAILABLE)
        return st;
    ctx.set_return_u64(st == VISE_OK ? 1u : 0u);
    return VISE_OK;
}

vise_status_t VehicleAudioManager::engine_mute_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* mgr = static_cast<VehicleAudioManager*>(user);
    if (!mgr)
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count < vehicle_engine_mute_native_args)
        return VISE_ERR_INVALID_ARG;
    const uint64_t guid_lo = ctx.arg_u64(0);
    const uint64_t guid_hi = ctx.arg_u64(1);
    const bool muted = (ctx.arg_u64(2) & 0xFFu) != 0u;
    // Built-in native uses a dedicated non-zero owner tag distinct from Luau script tags.
    constexpr uint64_t kBuiltinOwnerTag = 0x564953454E415456ull; // "VISENATV"
    const vise_status_t st = mgr->set_stock_engine_muted(kBuiltinOwnerTag, guid_lo, guid_hi, muted);
    if (st == VISE_ERR_UNAVAILABLE)
        return st;
    ctx.set_return_u64(st == VISE_OK ? 1u : 0u);
    return VISE_OK;
}

vise_status_t VehicleAudioManager::engine_alias_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* mgr = static_cast<VehicleAudioManager*>(user);
    if (!mgr)
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count < vehicle_engine_alias_native_args)
        return VISE_ERR_INVALID_ARG;
    const uint64_t model_hash64 = ctx.arg_u64(0);
    const uint32_t sound_joaat32 = static_cast<uint32_t>(ctx.arg_u64(1));
    constexpr uint64_t kBuiltinOwnerTag = 0x564953454E415456ull; // "VISENATV"
    const vise_status_t st =
        mgr->set_engine_sound_alias(kBuiltinOwnerTag, model_hash64, sound_joaat32);
    if (st == VISE_ERR_UNAVAILABLE)
        return st;
    ctx.set_return_u64(st == VISE_OK ? 1u : 0u);
    return VISE_OK;
}

VehicleAudioManager& vehicle_audio() noexcept
{
    static VehicleAudioManager instance;
    return instance;
}

} // namespace vise::core
