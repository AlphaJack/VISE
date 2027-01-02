#pragma once

// Stock entries under new keys (`packages/<id>/entries/entries.json`, schema
// `vise.stock_entries.v1`). Header-only, C++20, portable: a package names a stock entry of
// the title (by its key and the archive holding it) and a new key or name, and vise-vfs reads
// the entry from the player's own archives (rpf9.hpp, as the table merge does), applies the
// package's S21DIFF1 to it when it gives one, and serves it as a new asset under that key
// (`addon/0x<16 hex>.<ext>`) or name (`addon/<name>.<ext>`, see plugin_entry.cpp). A vehicle
// that reuses a stock model or sheet under its own key needs no copy of the title's bytes.
// A model (`.zft`, `.zdr`, `.zdd`) is served with a `<file>.like` sidecar (stream_like.hpp)
// naming `from`, or the entry's `like`, so it takes that model's texture list as a new asset,
// and an optional `<file>.textures` sidecar (stream_textures.hpp) listing extra 64-bit keys.

#include "stream_like.hpp"
#include "stream_textures.hpp"
#include "table_merge.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vise_vfs::stock_entries {

using table_merge::Bytes;

inline constexpr char kSchemaId[] = "vise.stock_entries.v1";
inline constexpr char kManifestName[] = "entries.json";
inline constexpr std::size_t kMaxManifestBytes = 1u << 20;
inline constexpr std::size_t kMaxItems = 256u;
// All entries served at once: the same budget as byte ranges.
inline constexpr std::uint64_t kMaxTotalBytes = 512ull << 20;

// A new entry's name: 1 to 80 lowercase letters, digits or `_`, not `0x` and 16 hex digits
// (that is a key) nor a Windows device name (`con`, `nul`, `com1`...). Served as `<name>.<ext>`, registered under the hash of its name.
inline constexpr std::size_t kMaxNameBytes = 80u;

[[nodiscard]] inline bool valid_name(std::string_view s) noexcept {
    const bool numbered = s.size() == 18u && s.substr(0u, 2u) == "0x" &&
                          std::all_of(s.begin() + 2, s.end(),
                                      [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    // Windows device names: `nul.zmt` may open the device, not a file.
    const bool device = s == "con" || s == "prn" || s == "aux" || s == "nul" ||
                        (s.size() == 4u && (s.substr(0u, 3u) == "com" || s.substr(0u, 3u) == "lpt") && s[3] >= '1' &&
                         s[3] <= '9');
    return !s.empty() && s.size() <= kMaxNameBytes && !numbered && !device &&
           std::all_of(s.begin(), s.end(),
                       [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

struct EntryDecl {
    std::uint64_t key = 0u;     // the new key (with `name`: the hash of the name)
    std::string name;           // the new name; empty: served by `key`
    std::string ext;            // the entry's file extension
    std::uint64_t from = 0u;    // the stock entry's key
    std::string file;           // the title archive holding it
    std::uint64_t nested = 0u;  // nested archive inside `file`, 0 for none
    std::string diff;           // S21DIFF1 over the stock entry, relative to entries/; empty: none
    std::string like;           // a model's texture list donor (`.like` line); empty: no list
    std::vector<std::uint64_t> textures;  // extra 64-bit texture keys (`.textures` sidecar)
    std::size_t index = 0u;

    // `addon/` file name of the served entry.
    [[nodiscard]] std::string file_name() const {
        return (name.empty() ? "0x" + table_merge::detail::hex64(key) : name) + "." + ext;
    }
};

// The donor an entry's `like` names, as a `.like` sidecar line: an asset name (letters,
// digits, `_`, `-`, `.`; any case, stored lowercase) or `0x` and 16 hex digits. Empty when
// `text` is neither.
[[nodiscard]] inline std::string like_donor(std::string_view text) {
    const bool plain = !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
               c == '.';
    });
    if (!plain) {
        return {};
    }
    const LikeParse parsed = parse_like(text);
    if (!parsed.error.empty()) {
        return {};
    }
    return parsed.name.empty() ? "0x" + table_merge::detail::hex64(parsed.number) : parsed.name;
}

struct ParseResult {
    bool ok = false;
    std::string error;
    std::vector<EntryDecl> entries;
};

[[nodiscard]] inline ParseResult parse_manifest(std::string_view text) {
    using JsonValue = table_merge::detail::JsonValue;
    ParseResult result;
    const auto fail = [&result](std::string message) {
        result.ok = false;
        result.error = std::move(message);
        result.entries.clear();
        return result;
    };
    if (text.size() > kMaxManifestBytes) {
        return fail("manifest larger than 1 MiB");
    }
    if (text.size() >= 3u && static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu && static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.remove_prefix(3u);
    }
    xml_patch::detail::JsonParser parser;
    parser.input = text;
    JsonValue root;
    if (!parser.parse_value(root, 0u)) {
        return fail(parser.error);
    }
    parser.skip_ws();
    if (parser.index != text.size()) {
        return fail("JSON: trailing characters");
    }
    if (root.type != JsonValue::Type::Object) {
        return fail("the manifest must be a JSON object");
    }
    std::string bad;
    if (!table_merge::detail::only_keys(root, {"schema", "description", "entries"}, bad)) {
        return fail("unknown key '" + bad + "'");
    }
    const JsonValue* schema = table_merge::detail::field(root, "schema");
    if (schema == nullptr || schema->type != JsonValue::Type::String || schema->text != kSchemaId) {
        return fail(std::string("schema must be \"") + kSchemaId + "\"");
    }
    if (const JsonValue* d = table_merge::detail::field(root, "description");
        d != nullptr && d->type != JsonValue::Type::String) {
        return fail("description: must be a string");
    }
    const JsonValue* entries = table_merge::detail::field(root, "entries");
    if (entries == nullptr || entries->type != JsonValue::Type::Array || entries->array.empty() ||
        entries->array.size() > kMaxItems) {
        return fail("entries: must be an array of 1 to 256 items");
    }
    std::string error;
    for (std::size_t i = 0; i < entries->array.size(); ++i) {
        const JsonValue& item = entries->array[i];
        const std::string where = "entries[" + std::to_string(i) + "]: ";
        if (item.type != JsonValue::Type::Object) {
            return fail(where + "must be an object");
        }
        if (!table_merge::detail::only_keys(
                item, {"key", "name", "ext", "from", "file", "archive", "diff", "like", "textures", "note"}, bad)) {
            return fail(where + "unknown key '" + bad + "'");
        }
        EntryDecl decl;
        decl.index = i;
        const JsonValue* key = table_merge::detail::field(item, "key");
        const JsonValue* name = table_merge::detail::field(item, "name");
        if ((key == nullptr) == (name == nullptr)) {
            return fail(where + "give one of key and name");
        }
        if (key != nullptr && (key->type != JsonValue::Type::String ||
                               !table_merge::parse_entry_number(key->text, decl.key))) {
            return fail(where + "key: must be \"0x\" and 16 hex digits");
        }
        if (name != nullptr) {
            if (name->type != JsonValue::Type::String || !valid_name(name->text)) {
                return fail(where + "name: 1 to 80 lowercase letters, digits or _ (not a key, not a reserved device name)");
            }
            decl.name = name->text;
            decl.key = vise_vfs::stem_hash64(decl.name);
        }
        const JsonValue* from = table_merge::detail::field(item, "from");
        if (from == nullptr || from->type != JsonValue::Type::String ||
            !table_merge::parse_entry_number(from->text, decl.from)) {
            return fail(where + "from: must be \"0x\" and 16 hex digits (the stock entry's key)");
        }
        if (decl.key == decl.from) {
            return fail(where + (decl.name.empty() ? "key: another key than from" : "name: the name of from itself"));
        }
        const JsonValue* ext = table_merge::detail::field(item, "ext");
        if (ext == nullptr || ext->type != JsonValue::Type::String || !table_merge::valid_ext(ext->text)) {
            return fail(where + "ext: 1 to 8 lowercase letters or digits");
        }
        decl.ext = ext->text;
        const JsonValue* file = table_merge::detail::field(item, "file");
        if (file == nullptr || file->type != JsonValue::Type::String ||
            !table_merge::normalize_relative(file->text, decl.file, error)) {
            return fail(where + "file: the title archive holding the entry, e.g. \"levels.rpf\"" +
                        (file != nullptr && file->type == JsonValue::Type::String ? " (" + error + ")"
                                                                                  : std::string()));
        }
        if (!table_merge::detail::ends_with_rpf(decl.file)) {
            return fail(where + "file: must name an .rpf archive");
        }
        if (const JsonValue* archive = table_merge::detail::field(item, "archive"); archive != nullptr) {
            if (archive->type != JsonValue::Type::String ||
                !table_merge::parse_entry_number(archive->text, decl.nested)) {
                return fail(where + "archive: must be \"0x\" and 16 hex digits (the nested archive's key)");
            }
        }
        if (const JsonValue* diff = table_merge::detail::field(item, "diff"); diff != nullptr) {
            if (diff->type != JsonValue::Type::String ||
                !table_merge::normalize_relative(diff->text, decl.diff, error)) {
                return fail(where + "diff: a S21DIFF1 file under entries/" +
                            (diff->type == JsonValue::Type::String ? " (" + error + ")" : std::string()));
            }
        }
        // A model takes `from`'s texture list unless `like` names another donor or is false.
        if (const JsonValue* like = table_merge::detail::field(item, "like"); like != nullptr) {
            if (!takes_texture_list(decl.ext)) {
                return fail(where + "like: only a .zft, .zdr or .zdd entry takes a texture list");
            }
            const bool none = like->type == JsonValue::Type::Bool && !like->bool_value;
            if (!none && like->type == JsonValue::Type::String) {
                decl.like = like_donor(like->text);
            }
            if (!none && decl.like.empty()) {
                return fail(where + "like: the donor's asset name, \"0x\" and 16 hex digits, or false");
            }
        } else if (takes_texture_list(decl.ext)) {
            decl.like = "0x" + table_merge::detail::hex64(decl.from);
        }
        if (const JsonValue* textures = table_merge::detail::field(item, "textures"); textures != nullptr) {
            if (!takes_texture_list(decl.ext)) {
                return fail(where + "textures: only a .zft, .zdr or .zdd entry takes a texture list");
            }
            if (textures->type != JsonValue::Type::Array || textures->array.empty() ||
                textures->array.size() > kTexturesMaxKeys) {
                return fail(where + "textures: must be an array of 1 to 4096 texture keys");
            }
            std::set<std::uint64_t> seen_tex;
            decl.textures.reserve(textures->array.size());
            for (std::size_t ti = 0u; ti < textures->array.size(); ++ti) {
                const JsonValue& tv = textures->array[ti];
                std::uint64_t tkey = 0u;
                if (tv.type != JsonValue::Type::String ||
                    !table_merge::parse_entry_number(tv.text, tkey) || tkey == 0u) {
                    return fail(where + "textures[" + std::to_string(ti) +
                                "]: must be \"0x\" and 16 hex digits (non-zero)");
                }
                if (seen_tex.insert(tkey).second) {
                    decl.textures.push_back(tkey);
                }
            }
        }
        if (const JsonValue* note = table_merge::detail::field(item, "note");
            note != nullptr && note->type != JsonValue::Type::String) {
            return fail(where + "note: must be a string");
        }
        const bool twice = std::any_of(result.entries.begin(), result.entries.end(),
                                       [&decl](const EntryDecl& e) { return e.key == decl.key; });
        if (twice) {
            return fail(where + (decl.name.empty() ? "key" : "name") + ": given twice");
        }
        result.entries.push_back(std::move(decl));
    }
    result.ok = true;
    return result;
}

struct LoadReport {
    std::size_t manifests = 0u;
    std::size_t bad_manifests = 0u;
    std::size_t added = 0u;
    std::size_t skipped = 0u;
    std::uint64_t bytes = 0u;
    std::vector<std::string> messages;  // one per skip
    std::size_t dropped_messages = 0u;

    void note(std::string message) {
        if (messages.size() < table_merge::kMaxMessages) {
            messages.push_back(std::move(message));
        } else {
            ++dropped_messages;
        }
    }
};

// Reads `entries/entries.json` of every package in `packages` (package order, lowest
// first) and, for each entry, the stock entry `stock` reads from the title, with the
// entry's diff applied. A key (or name) given by an earlier package stays that package's: a
// later one is skipped with one message, as is an entry whose stock entry cannot be read, is
// of another type than `ext` says or does not take its diff. A manifest that does not parse
// is skipped whole. Never writes.
[[nodiscard]] inline std::vector<table_merge::BuiltEntry> load(const std::vector<table_merge::PackageTables>& packages,
                                                               const table_merge::StockReader& stock,
                                                               LoadReport& report) {
    std::vector<table_merge::BuiltEntry> built;
    std::map<std::uint64_t, std::string> owner;  // new key -> package
    for (const table_merge::PackageTables& pkg : packages) {
        const std::filesystem::path manifest = pkg.dir / kManifestName;
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::symlink_status(manifest, ec))) {
            continue;
        }
        ++report.manifests;
        Bytes raw;
        std::string why;
        if (!table_merge::detail::read_plain(manifest, kMaxManifestBytes, raw, why)) {
            ++report.bad_manifests;
            report.note(pkg.id + ": entries/entries.json is " + why + "; skipped");
            continue;
        }
        const ParseResult parsed =
            parse_manifest(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
        if (!parsed.ok) {
            ++report.bad_manifests;
            report.note(pkg.id + ": entries/entries.json: " + parsed.error);
            continue;
        }
        for (const EntryDecl& e : parsed.entries) {
            const std::string where = pkg.id + " entries[" + std::to_string(e.index) + "] " + e.file_name();
            const auto skip = [&report, &where](const std::string& reason) {
                ++report.skipped;
                report.note(where + ": " + reason + "; skipped");
            };
            if (const auto it = owner.find(e.key); it != owner.end()) {
                skip(std::string(e.name.empty() ? "the key" : "the name") + " is " + it->second + "'s already");
                continue;
            }
            const table_merge::StockRef ref{e.file, e.nested, e.from};
            Bytes loose;
            std::string ext;
            std::string w;
            if (!stock || !stock(ref, loose, ext, w)) {
                skip("cannot read the stock entry 0x" + table_merge::detail::hex64(e.from) + " from " +
                     ref.describe() + " (" + (w.empty() ? std::string("no title archives") : w) + ")");
                continue;
            }
            if (ext != e.ext) {
                skip("the stock entry is " + (ext.empty() ? std::string("of a type with no extension") : "a ." + ext) +
                     " entry, not ." + e.ext);
                continue;
            }
            if (!e.diff.empty()) {
                Bytes d;
                std::string dw;
                if (!table_merge::detail::read_contained(pkg.dir, e.diff, d, dw)) {
                    skip("diff " + e.diff + " is " + dw);
                    continue;
                }
                try {
                    const table_merge::LooseEntry split = table_merge::split_loose(loose);
                    loose = table_merge::join_loose(split, table_merge::diff_apply(d, split.body));
                } catch (const std::exception& ex) {
                    skip("diff " + e.diff + ": " + ex.what());
                    continue;
                }
            }
            if (report.bytes + loose.size() > kMaxTotalBytes) {
                skip("past the 512 MiB budget of all entries");
                continue;
            }
            report.bytes += loose.size();
            owner.emplace(e.key, pkg.id);
            table_merge::BuiltEntry b;
            b.entry = e.key;
            b.ext = e.ext;
            b.bytes = std::move(loose);
            if (!e.name.empty()) {
                b.served = e.file_name();
            }
            if (!e.like.empty()) {
                b.like = e.like + "\n";
            }
            if (!e.textures.empty()) {
                for (const std::uint64_t tkey : e.textures) {
                    b.textures += "0x" + table_merge::detail::hex64(tkey) + "\n";
                }
            }
            built.push_back(std::move(b));
            ++report.added;
        }
    }
    return built;
}

// One summary line, as `vise.log` shows it.
[[nodiscard]] inline std::string format_summary(const LoadReport& report, std::string_view label) {
    std::string line = "[vise-vfs] stock entries (" + std::string(label) + "): " + std::to_string(report.added) +
                       " added, " + std::to_string(report.skipped) + " skipped, " + std::to_string(report.bytes) +
                       " bytes from " + std::to_string(report.manifests) + " manifest(s)";
    if (report.bad_manifests > 0u) {
        line += ", " + std::to_string(report.bad_manifests) + " manifest(s) rejected";
    }
    return line;
}

}  // namespace vise_vfs::stock_entries
