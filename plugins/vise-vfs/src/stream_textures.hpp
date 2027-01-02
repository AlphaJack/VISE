#pragma once

// Extra external texture keys for a loose model (`<file>.textures`, #784).
//
// A loose `.zft`, `.zdr` or `.zdd` takes its external texture list (archive TOC column
// 0x97C27D974803FFEC, section 4) from the stock entry it replaces or from its `<file>.like`
// donor. An add-on model that ships new `.dgtex` textures (badges, liveries, decals) served
// by `vise-textures` needs those new 64-bit keys in its own TOC texture list so the game
// requests and streams every mip level together with the model.
//
// A sidecar next to the stream file (`<file>.textures`, or `"textures"` in `entries.json`)
// lists those extra 64-bit keys, one per line. At registration, vise-vfs merges any stock
// or donor keys with the sidecar's keys into an immutable, self-contained fiCollection view
// matching GTA VI 1.0.2.1's column 0x97C27D974803FFEC / section 4 layout.
//
// Everything here is portable C++20 so the parser, merger and binary view layout are tested
// offline on every platform.

#include "stream_index.hpp"
#include "stream_like.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vise_vfs {

inline constexpr std::size_t kTexturesMaxBytes = 256u * 1024u;
inline constexpr std::size_t kTexturesMaxKeys = 4096u;
// Cap on the merged (stock/donor + sidecar) list. Keeps the game's stack alloca
// (`count * 8` in 0x528F2E0) <= 32 KiB and well below the 14-bit texture-set limit.
inline constexpr std::size_t kTexturesMaxCombinedKeys = 4096u;

// Archive TOC column hash for external texture dependencies (section 4 key table).
inline constexpr uint64_t kExternalTexturesColumnHash = 0x97C27D974803FFECull;
inline constexpr uint16_t kExternalTexturesSectionId = 4u;
inline constexpr int32_t kExternalTexturesCollectionType = 9;

// Synthetic fiCollection high-16-bit tag (never used by packfile collections, which
// partition around 0x3E8 in fiCollection::GetCollection). Low 16 bits hold raw_entry_idx
// (< 0xFFFF), so `(handle & 0xFFFF) != 0xFFFF` holds in both 0x518C3E0 and 0x528F2E0.
inline constexpr uint16_t kCustomTextureCollectionTag = 0xFFFFu;

[[nodiscard]] constexpr uint32_t make_custom_texture_handle(uint16_t raw_entry_idx) noexcept {
    return (static_cast<uint32_t>(kCustomTextureCollectionTag) << 16u) | static_cast<uint32_t>(raw_entry_idx);
}

[[nodiscard]] constexpr bool is_custom_texture_handle(uint32_t handle) noexcept {
    return (handle >> 16u) == kCustomTextureCollectionTag && (handle & 0xFFFFu) != 0xFFFFu;
}

struct TexturesParse {
    std::vector<uint64_t> keys;  // in file order, without repeats
    std::size_t repeats = 0u;
    std::string error;           // empty when the file is good
};

// One 64-bit hex texture key per line: up to 16 hex digits, with or without `0x`.
// `#` starts a comment; blank lines and spaces around a key are allowed. Any other
// line or an empty key list rejects the file.
[[nodiscard]] inline TexturesParse parse_textures(std::string_view text) {
    TexturesParse out;
    if (text.size() > kTexturesMaxBytes) {
        out.error = "larger than 256 KiB";
        return out;
    }
    std::unordered_set<uint64_t> seen;
    std::size_t line_no = 0u;
    while (!text.empty()) {
        ++line_no;
        const auto end = text.find('\n');
        std::string_view line = text.substr(0u, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1u);
        if (const auto hash = line.find('#'); hash != std::string_view::npos) {
            line = line.substr(0u, hash);
        }
        if (line_no == 1u && line.starts_with("\xEF\xBB\xBF")) {
            line.remove_prefix(3u);
        }
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
            line.remove_prefix(1u);
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
            line.remove_suffix(1u);
        }
        if (line.empty()) {
            continue;
        }
        if (line.size() > 2u && line[0] == '0' && (line[1] == 'x' || line[1] == 'X')) {
            line.remove_prefix(2u);
        }
        uint64_t key = 0u;
        bool ok = !line.empty() && line.size() <= 16u;
        for (const char c : line) {
            uint64_t digit = 0u;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint64_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<uint64_t>(c - 'a') + 10u;
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<uint64_t>(c - 'A') + 10u;
            } else {
                ok = false;
                break;
            }
            key = (key << 4u) | digit;
        }
        if (!ok || key == 0u) {
            out.keys.clear();
            out.error = "line " + std::to_string(line_no) + " is not a 64-bit texture key";
            return out;
        }
        if (!seen.insert(key).second) {
            ++out.repeats;
            continue;
        }
        if (out.keys.size() >= kTexturesMaxKeys) {
            out.keys.clear();
            out.error = "more than 4096 keys";
            return out;
        }
        out.keys.push_back(key);
    }
    if (out.keys.empty()) {
        out.error = "no keys";
    }
    return out;
}

// The stream file a `.textures` sidecar belongs to: its path without `.textures`.
[[nodiscard]] inline std::string textures_target(std::string_view sidecar) {
    const std::string_view suffix = ".textures";
    if (sidecar.size() <= suffix.size()) {
        return {};
    }
    const auto tail = sidecar.substr(sidecar.size() - suffix.size());
    for (std::size_t i = 0u; i < suffix.size(); ++i) {
        const char c = tail[i] >= 'A' && tail[i] <= 'Z' ? static_cast<char>(tail[i] - 'A' + 'a') : tail[i];
        if (c != suffix[i]) {
            return {};
        }
    }
    return std::string(sidecar.substr(0u, sidecar.size() - suffix.size()));
}

// Reads the `.textures` sidecars of a scan. `entries` are StreamIndex::snapshot_entries()
// (sorted by path). Only sidecars next to a used `.zft`, `.zdr` or `.zdd` are kept; every
// other case appends one diagnostic line to `messages`.
[[nodiscard]] inline std::vector<TextureAdditions> load_textures(const std::vector<std::string>& sidecars,
                                                                 const std::vector<StreamEntry>& entries,
                                                                 std::vector<std::string>& messages) {
    std::vector<TextureAdditions> lists;
    for (const auto& sidecar : sidecars) {
        const std::string target = textures_target(sidecar);
        const auto it = std::lower_bound(entries.begin(), entries.end(), target,
                                         [](const StreamEntry& e, const std::string& p) {
                                             return e.local_utf8_path < p;
                                         });
        if (target.empty() || it == entries.end() || it->local_utf8_path != target) {
            messages.push_back(sidecar + ": no stream file " + target + " is used; ignored");
            continue;
        }
        if (!takes_texture_list(it->ext)) {
            messages.push_back(sidecar + ": only .zft, .zdr and .zdd files take a texture list; ignored");
            continue;
        }
        std::ifstream in(std::filesystem::path(std::u8string(
                             reinterpret_cast<const char8_t*>(sidecar.data()), sidecar.size())),
                         std::ios::binary);
        std::string text;
        if (in) {
            text.resize(kTexturesMaxBytes + 1u);
            in.read(text.data(), static_cast<std::streamsize>(text.size()));
            text.resize(static_cast<std::size_t>(in.gcount()));
        }
        if (!in && !in.eof()) {
            messages.push_back(sidecar + ": cannot be read; ignored");
            continue;
        }
        auto parsed = parse_textures(text);
        if (!parsed.error.empty()) {
            messages.push_back(sidecar + ": " + parsed.error + "; ignored");
            continue;
        }
        lists.push_back(TextureAdditions{target, std::move(parsed.keys)});
    }
    return lists;
}

// Merges stock/donor keys followed by extra sidecar keys, preserving first-seen order,
// skipping zeros and duplicates, and capping at `max_keys`.
[[nodiscard]] inline std::vector<uint64_t> merge_texture_keys(
    std::span<const uint64_t> base_keys,
    std::span<const uint64_t> extra_keys,
    std::size_t max_keys = kTexturesMaxCombinedKeys,
    std::size_t* out_added = nullptr,
    bool* out_truncated = nullptr) {
    if (out_added != nullptr) {
        *out_added = 0u;
    }
    if (out_truncated != nullptr) {
        *out_truncated = false;
    }
    std::vector<uint64_t> merged;
    merged.reserve(std::min(base_keys.size() + extra_keys.size(), max_keys));
    std::unordered_set<uint64_t> seen;
    seen.reserve(std::min(base_keys.size() + extra_keys.size(), max_keys));

    for (const uint64_t k : base_keys) {
        if (k == 0u) {
            continue;
        }
        if (!seen.insert(k).second) {
            continue;
        }
        if (merged.size() >= max_keys) {
            if (out_truncated != nullptr) {
                *out_truncated = true;
            }
            return merged;
        }
        merged.push_back(k);
    }
    std::size_t added = 0u;
    for (const uint64_t k : extra_keys) {
        if (k == 0u) {
            continue;
        }
        if (!seen.insert(k).second) {
            continue;
        }
        if (merged.size() >= max_keys) {
            if (out_truncated != nullptr) {
                *out_truncated = true;
            }
            break;
        }
        merged.push_back(k);
        ++added;
    }
    if (out_added != nullptr) {
        *out_added = added;
    }
    return merged;
}

// Self-contained, immutable fiCollection-compatible view for GTA VI 1.0.2.1's external
// texture dependency loader (0x518C3E0, 0x518C4C0, 0x4657A0, 0x528F2E0):
//
//   +0x00: const void* const* vtable   (slots +0x1D8, +0x3E8, +0x3F8)
//   +0x08: uint32_t col_rel_offset     (unsigned byte delta from +0x08 to indices[0])
//   +0x0C: uint32_t col_count_flags    (low 29 bits = key count)
//   +0x10: uint32_t sec4_count         (number of 64-bit keys at +0x18)
//   +0x14: uint8_t  sec4_index_width   (4 bytes per index -> ExpandU32 0x28D4C10)
//   +0x15: uint8_t  sec4_pad[3]
//   +0x18: uint64_t keys[count]        (8-byte aligned)
//   +0x18 + 8*count: uint32_t indices[count] = {0, 1, ..., count - 1}
//
// Each registered model with `.textures` gets its own immutable CustomTextureView, so
// concurrent streaming threads calling vtable[+0x3F8] and vtable[+0x3E8] need zero locks
// and share zero mutable state.
struct alignas(8) CustomTextureViewHeader {
    const void* const* vtable = nullptr;
    uint32_t col_rel_offset = 0u;
    uint32_t col_count_flags = 0u;
    uint32_t sec4_count = 0u;
    uint8_t sec4_index_width = 4u;
    uint8_t sec4_pad[3]{};
};
static_assert(sizeof(CustomTextureViewHeader) == 0x18u, "CustomTextureViewHeader layout");
static_assert(offsetof(CustomTextureViewHeader, vtable) == 0x00u);
static_assert(offsetof(CustomTextureViewHeader, col_rel_offset) == 0x08u);
static_assert(offsetof(CustomTextureViewHeader, col_count_flags) == 0x0Cu);
static_assert(offsetof(CustomTextureViewHeader, sec4_count) == 0x10u);
static_assert(offsetof(CustomTextureViewHeader, sec4_index_width) == 0x14u);

namespace detail {

inline constexpr std::size_t kVtableSlotType = 0x1D8u / sizeof(void*);     // 59
inline constexpr std::size_t kVtableSlotSection = 0x3E8u / sizeof(void*);  // 125
inline constexpr std::size_t kVtableSlotColumn = 0x3F8u / sizeof(void*);   // 127
inline constexpr std::size_t kVtableSlotCount = kVtableSlotColumn + 1u;    // 128

inline int32_t custom_view_get_type(const void* /*self*/) noexcept {
    return kExternalTexturesCollectionType;
}

inline const void* custom_view_get_section(const void* self, uint16_t section_id) noexcept {
    if (self == nullptr || section_id != kExternalTexturesSectionId) {
        return nullptr;
    }
    const auto* hdr = static_cast<const CustomTextureViewHeader*>(self);
    return &hdr->sec4_count;
}

inline const void* custom_view_get_column(const void* self, uint64_t col_hash, uint32_t /*handle*/) noexcept {
    if (self == nullptr || col_hash != kExternalTexturesColumnHash) {
        return nullptr;
    }
    const auto* hdr = static_cast<const CustomTextureViewHeader*>(self);
    return &hdr->col_rel_offset;
}

inline const void* const* custom_texture_view_vtable() noexcept {
    static const std::array<const void*, kVtableSlotCount> kVtable = [] {
        std::array<const void*, kVtableSlotCount> vt{};
        vt[kVtableSlotType] = reinterpret_cast<const void*>(&custom_view_get_type);
        vt[kVtableSlotSection] = reinterpret_cast<const void*>(&custom_view_get_section);
        vt[kVtableSlotColumn] = reinterpret_cast<const void*>(&custom_view_get_column);
        return vt;
    }();
    return kVtable.data();
}

}  // namespace detail

class CustomTextureView {
public:
    CustomTextureView() = default;

    // Allocates an 8-byte-aligned buffer holding header + keys[] + indices[].
    // Returns nullptr if `keys` is empty or exceeds kTexturesMaxCombinedKeys.
    [[nodiscard]] static std::unique_ptr<CustomTextureView> create(std::span<const uint64_t> keys) {
        if (keys.empty() || keys.size() > kTexturesMaxCombinedKeys) {
            return nullptr;
        }
        const auto count = static_cast<uint32_t>(keys.size());
        const std::size_t keys_bytes = static_cast<std::size_t>(count) * sizeof(uint64_t);
        const std::size_t indices_bytes = static_cast<std::size_t>(count) * sizeof(uint32_t);
        const std::size_t total_bytes = sizeof(CustomTextureViewHeader) + keys_bytes + indices_bytes;
        const std::size_t qwords = (total_bytes + sizeof(uint64_t) - 1u) / sizeof(uint64_t);

        auto view = std::unique_ptr<CustomTextureView>(new CustomTextureView());
        view->storage_.resize(qwords, 0u);

        auto* raw = reinterpret_cast<uint8_t*>(view->storage_.data());
        CustomTextureViewHeader hdr{};
        hdr.vtable = detail::custom_texture_view_vtable();
        // Relative unsigned byte offset from &col_rel_offset (+0x08) to indices[0] (+0x18 + 8*count).
        hdr.col_rel_offset = static_cast<uint32_t>(0x10u + keys_bytes);
        hdr.col_count_flags = count & 0x1FFFFFFFu;
        hdr.sec4_count = count;
        hdr.sec4_index_width = 4u;
        std::memcpy(raw, &hdr, sizeof(hdr));

        uint8_t* keys_dst = raw + sizeof(CustomTextureViewHeader);
        std::memcpy(keys_dst, keys.data(), keys_bytes);

        uint8_t* idx_dst = keys_dst + keys_bytes;
        for (uint32_t i = 0u; i < count; ++i) {
            std::memcpy(idx_dst + static_cast<std::size_t>(i) * sizeof(uint32_t), &i, sizeof(uint32_t));
        }
        view->key_count_ = count;
        return view;
    }

    // Pointer passed as `fiCollection*` to GTA VI 1.0.2.1 (0x518C3E0 / 0x528F2E0).
    [[nodiscard]] void* collection_ptr() noexcept {
        return storage_.empty() ? nullptr : static_cast<void*>(storage_.data());
    }
    [[nodiscard]] const void* collection_ptr() const noexcept {
        return storage_.empty() ? nullptr : static_cast<const void*>(storage_.data());
    }
    [[nodiscard]] uint32_t key_count() const noexcept { return key_count_; }

private:
    std::vector<uint64_t> storage_;
    uint32_t key_count_ = 0u;
};

}  // namespace vise_vfs
