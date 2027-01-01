#pragma once

// One entry of an RPF9 archive replaced, for the opt-in tints rebuild of vise-vfs
// (`allow_unsigned_archives`). Header-only, C++20, portable.
//
// What the rebuilt archive looks like follows the writing half of vicerpf-core 0.2.1
// (`src/write.rs`, `chunk_word` in `src/rpf.rs`), as bundled with s21carloader's builder:
//   Copyright (c) 2026 Ethan Aldrich
//   MIT License. The full notice is in docs/licenses/vicerpf-core.txt.
// The executable holds only the decrypting direction of the TOC keys, so the TOC is
// written in the clear (header +0x2E = 0) and without chunk 1, the chunk whose presence
// makes the title decrypt the rest of a TOC. Header +0x0C is 0 (the block whose length
// it gives is encrypted under a key the executable does not hold). The new contents are
// stored unencrypted, as 64 KiB chunks stored as they are (codec 0) under the entry's
// format-3 chunk table. Unlike that writer, everything else stays byte for byte where it
// is: the contents go after the archive's end, and the TOC changes only in the chunk
// directory and in the entry's location, cipher index and chunk table. The archive's
// signature then no longer matches, so the title loads it only with its signature check
// off.

#include "rpf9.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace vise_vfs::rpf9 {

inline constexpr std::size_t kFileChunk = 0x10000u;

// A format-3 chunk descriptor: what chunk_desc() reads back. `at` is where the chunk
// starts among the entry's chunks (stored and padding bytes of those before it).
[[nodiscard]] inline std::uint64_t chunk_word3(std::uint32_t stored, std::uint32_t size, std::uint8_t codec,
                                               std::uint64_t at) {
    detail::ensure(stored >= 1u && stored <= 0x10000u && size >= 1u && size <= 0x10000u && codec < 4u,
                   "format 3 cannot hold that chunk");
    detail::ensure(at % 16u == 0u && (at >> 4u) < (std::uint64_t{1} << 28u), "format 3 cannot hold a chunk there");
    return static_cast<std::uint64_t>(codec) << 60u | (at >> 4u) << 32u |
           static_cast<std::uint64_t>((0x10000u - stored) & 0xFFFFu) << 16u |
           static_cast<std::uint64_t>((0x10000u - size) & 0xFFFFu);
}

namespace detail {

inline void wr16(Bytes& d, std::size_t at, std::uint16_t v) {
    need(d, at, 2u);
    d[at] = static_cast<std::uint8_t>(v);
    d[at + 1u] = static_cast<std::uint8_t>(v >> 8u);
}

inline void wr32(Bytes& d, std::size_t at, std::uint32_t v) {
    need(d, at, 4u);
    for (std::size_t i = 0; i < 4u; ++i) {
        d[at + i] = static_cast<std::uint8_t>(v >> (8u * i));
    }
}

inline void wr64(Bytes& d, std::size_t at, std::uint64_t v) {
    need(d, at, 8u);
    for (std::size_t i = 0; i < 8u; ++i) {
        d[at + i] = static_cast<std::uint8_t>(v >> (8u * i));
    }
}

// Where the entries' indices and values of a decrypted TOC are (parse_toc's layout).
inline std::uint32_t shifted_offset(std::uint32_t offset, std::size_t shift) {
    if (shift > 0xFFFFFFFFull - offset) {
        fail("chunk offset overflow");
    }
    return static_cast<std::uint32_t>(offset + shift);
}

struct TocLayout {
    Sections s{};
    std::size_t ncol = 0u;
    std::size_t nmain = 0u;
    std::size_t count = 0u;
    std::size_t width = 0u;
    std::size_t null = 0u;
    std::vector<std::uint64_t> hashes;
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint16_t> strides;

    [[nodiscard]] static TocLayout of(const Header& h, View buf) {
        TocLayout l;
        l.s = sections(h);
        l.ncol = h.columns();
        l.nmain = l.ncol - h.trailer_columns();
        l.count = h.entries();
        l.width = h.index_width();
        l.null = l.width == 4u ? 0xFFFFFFFFu : (std::size_t{1} << (8u * l.width)) - 1u;
        for (std::size_t j = 0; j < l.ncol; ++j) {
            const std::size_t o = l.s.desc + j * 24u;
            l.hashes.push_back(rd64(buf, o));
            l.offsets.push_back(rd32(buf, o + 12u));
            l.strides.push_back(rd16(buf, o + 16u));
        }
        return l;
    }

    [[nodiscard]] std::optional<std::size_t> column(std::uint64_t hash) const {
        for (std::size_t j = 0; j < ncol; ++j) {
            if (hashes[j] == hash) {
                return j;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::size_t index_at(std::size_t e, std::size_t j) const {
        const bool main = j < nmain;
        const std::size_t nc = main ? nmain : ncol - nmain;
        const std::size_t jj = main ? j : j - nmain;
        return (main ? s.idx : s.tidx) + (e * nc + jj) * width;
    }

    [[nodiscard]] std::size_t index(View buf, std::size_t e, std::size_t j) const {
        const std::size_t o = index_at(e, j);
        need(buf, o, width);
        return width == 1u ? buf[o] : width == 2u ? rd16(buf, o) : rd32(buf, o);
    }

    void set_index(Bytes& buf, std::size_t e, std::size_t j, std::size_t v) const {
        if ((width != 1u && width != 2u && width != 4u) || v >= (1ull << (8u * width))) {
            fail("TOC index overflow");
        }
        const std::size_t o = index_at(e, j);
        if (width == 1u) {
            need(buf, o, 1u);
            buf[o] = static_cast<std::uint8_t>(v);
        } else if (width == 2u) {
            wr16(buf, o, static_cast<std::uint16_t>(v));
        } else {
            wr32(buf, o, static_cast<std::uint32_t>(v));
        }
    }

    // Where entry `e`'s value of column `j` is; nullopt when it has none.
    [[nodiscard]] std::optional<std::size_t> value_at(View buf, std::size_t e, std::size_t j) const {
        const std::size_t i = index(buf, e, j);
        if (i == null) {
            return std::nullopt;
        }
        const std::size_t at = (j < nmain ? s.data : s.tdata) + offsets[j] + i * strides[j];
        need(buf, at, strides[j]);
        return at;
    }
};

}  // namespace detail

// `archive` (a whole RPF9 file) with its entry `name` holding `contents`, as described
// at the top of this file; `keys` decrypts an encrypted TOC. The entry must be an
// ordinary file (location column 0x33F70DFAF2C50989) under a format-3 chunk table with
// at least as many chunks as `contents` needs. The result is read back before it is
// returned. Throws Error.
[[nodiscard]] inline Bytes replace_entry(ExeKeys* keys, View archive, std::uint64_t name, View contents) {
    using namespace detail;
    ensure(archive.size() >= 0x40u && std::memcmp(archive.data(), "9FPR", 4u) == 0, "not an RPF9 archive");
    Header h;
    std::memcpy(h.raw.data(), archive.data(), 0x40u);
    const std::size_t toc_size = h.toc_size();
    ensure(toc_size >= 0x40u && toc_size <= archive.size(), "implausible TOC size");
    Bytes toc(archive.begin(), archive.begin() + static_cast<std::ptrdiff_t>(toc_size));
    decrypt_toc(keys, h, toc);
    const std::vector<Entry> entries = parse_toc(h, toc);
    std::optional<std::size_t> pick;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].name == name) {
            ensure(!pick, "two entries of that name");
            pick = i;
        }
    }
    if (!pick) {
        fail("no entry " + hex64(name));
    }
    const std::size_t e = *pick;
    ensure(!entries[e].rsc && !entries[e].chunks.empty(), "the entry is not a file under a chunk table");
    ensure(!contents.empty(), "no contents");
    const std::size_t n_new = (contents.size() + kFileChunk - 1u) / kFileChunk;
    ensure(n_new <= entries[e].chunks.size(), "the contents need more chunks than the entry's chunk table holds");

    const TocLayout l = TocLayout::of(h, toc);
    const auto loc = l.column(kColLoc);
    const auto chunks = l.column(kColChunks);
    ensure(loc && chunks, "the archive has no location or chunk table column");
    for (const std::size_t j : {*loc, *chunks}) {
        const std::size_t own = l.index(toc, e, j);
        for (std::size_t k = 0; k < l.count; ++k) {
            ensure(k == e || l.index(toc, k, j) != own, "the entry shares its location or chunk table");
        }
    }
    const auto lo = l.value_at(toc, e, *loc);
    const auto co = l.value_at(toc, e, *chunks);
    ensure(lo && co, "the entry has no location or no chunk table");
    const std::size_t n_old = rd16(toc, *co + 4u);
    need(toc, *co + 7u, 1u);
    ensure(toc[*co + 7u] == 3u, "the entry's chunk table is not of format 3");
    const std::size_t table = *co + rd32(toc, *co);
    need(toc, table, n_old * 8u);

    // The new stored bytes: 64 KiB chunks as they are, each padded to 16.
    const std::uint64_t at = align(archive.size(), 16u);
    Bytes data;
    data.reserve(align(contents.size(), 16u) + n_new * 16u);
    std::vector<std::uint64_t> words;
    for (std::size_t k = 0; k < n_new; ++k) {
        const std::size_t from = k * kFileChunk;
        const std::size_t len = std::min(kFileChunk, contents.size() - from);
        words.push_back(chunk_word3(static_cast<std::uint32_t>(len), static_cast<std::uint32_t>(len), 0u, data.size()));
        data.insert(data.end(), contents.begin() + static_cast<std::ptrdiff_t>(from),
                    contents.begin() + static_cast<std::ptrdiff_t>(from + len));
        data.resize(align(data.size(), 16u), 0u);
    }
    constexpr std::uint64_t k40 = (std::uint64_t{1} << 40u) - 1u;
    constexpr std::uint64_t k44 = (std::uint64_t{1} << 44u) - 1u;
    ensure((at >> 4u) <= k40 && (data.size() >> 4u) <= k40 && contents.size() <= k44,
           "past what a location can hold");

    // The entry: its location, its chunk table, no cipher.
    wr64(toc, *lo, (rd64(toc, *lo) & ~k40) | (at >> 4u));
    wr64(toc, *lo + 8u, (rd64(toc, *lo + 8u) & ~k40) | (data.size() >> 4u));
    wr64(toc, *lo + 16u, (rd64(toc, *lo + 16u) & ~k44) | contents.size());
    for (std::size_t k = 0; k < n_old; ++k) {
        wr64(toc, table + k * 8u, k < n_new ? words[k] : 0u);
    }
    wr16(toc, *co + 4u, static_cast<std::uint16_t>(n_new));
    if (const auto cipher = l.column(kColCipher)) {
        l.set_index(toc, e, *cipher, l.null);
    }

    // The chunk directory without chunk 1. The chunks' data stays where it is: the
    // directory gets shorter by `shift` bytes and the chunk data starts that much
    // earlier, with as many zero bytes ahead of it, so every section after keeps its place.
    const std::size_t n0 = h.chunk_dir_len();
    std::vector<std::array<std::uint8_t, 8>> kept;
    for (std::size_t i = 0; i < n0; ++i) {
        need(toc, 0x40u + i * 8u, 8u);
        if (rd16(toc, 0x40u + i * 8u) == 1u) {
            continue;
        }
        std::array<std::uint8_t, 8> d{};
        std::memcpy(d.data(), toc.data() + 0x40u + i * 8u, 8u);
        kept.push_back(d);
    }
    const std::size_t shift = align(n0 * 8u, 16u) - align(kept.size() * 8u, 16u);
    need(toc, 0x40u, align(n0 * 8u, 16u));
    std::fill(toc.begin() + 0x40, toc.begin() + static_cast<std::ptrdiff_t>(0x40u + align(n0 * 8u, 16u)),
              std::uint8_t{0});
    for (std::size_t i = 0; i < kept.size(); ++i) {
        std::memcpy(toc.data() + 0x40u + i * 8u, kept[i].data(), 8u);
        wr32(toc, 0x40u + i * 8u + 4u, shifted_offset(rd32(kept[i], 4u), shift));
    }
    wr32(toc, 0x0Cu, 0u);
    wr16(toc, 0x1Au, static_cast<std::uint16_t>(kept.size()));
    wr32(toc, 0x1Cu, shifted_offset(h.chunk_data_len(), shift));
    toc[0x2Eu] = 0u;

    Bytes out(archive.begin(), archive.end());
    std::copy(toc.begin(), toc.end(), out.begin());
    out.resize(static_cast<std::size_t>(at), 0u);
    out.insert(out.end(), data.begin(), data.end());

    // Read back: the TOC parses in the clear and the entry gives the contents.
    const auto source = [&out](std::uint64_t offset, std::size_t len) {
        ensure(offset <= out.size() && len <= out.size() - offset, "read past the rebuilt archive");
        return Bytes(out.begin() + static_cast<std::ptrdiff_t>(offset),
                     out.begin() + static_cast<std::ptrdiff_t>(offset + len));
    };
    const Archive back = Archive::open(nullptr, source, 0u, out.size(), "rebuilt");
    ensure(back.entries().size() == entries.size(), "the rebuilt archive lists another number of entries");
    const Entry* got = back.find(name);
    ensure(got != nullptr && back.read(nullptr, *got, contents.size()) == Bytes(contents.begin(), contents.end()),
           "the rebuilt entry reads back different");
    return out;
}

}  // namespace vise_vfs::rpf9
