#include "stream_textures.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* what) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void test_parse_textures() {
    using namespace vise_vfs;

    const auto ok = parse_textures(
        "\xEF\xBB\xBF"
        "# custom badge and livery keys\r\n"
        "\n"
        "  0xFFFAAF03D8994415  # badge\r\n"
        "24f99b4113561b3f\n"
        "0XFFFAAF03D8994415\n"  // duplicate of first key
        "1\n");
    check(ok.error.empty(), "valid .textures parses cleanly");
    check(ok.keys.size() == 3u && ok.repeats == 1u, "deduplicates while preserving order");
    if (ok.keys.size() == 3u) {
        check(ok.keys[0] == 0xFFFAAF03D8994415ull && ok.keys[1] == 0x24F99B4113561B3Full && ok.keys[2] == 1ull,
              "parsed 64-bit hex values match");
    }

    check(!parse_textures("").error.empty(), "empty file rejected");
    check(!parse_textures("# only comments\n   \r\n").error.empty(), "comment-only file rejected");
    check(!parse_textures("0x0\n").error.empty(), "zero key rejected");
    check(!parse_textures("0x0000000000000000\n").error.empty(), "16-digit zero key rejected");
    check(!parse_textures("0x1234567890abcdef0\n").error.empty(), "17 hex digits rejected");
    check(!parse_textures("0x\n").error.empty(), "bare 0x rejected");
    check(!parse_textures("not_hex\n").error.empty(), "non-hex line rejected");
    check(!parse_textures("0x11 0x22\n").error.empty(), "two keys on one line rejected");
    check(!parse_textures(std::string(kTexturesMaxBytes + 1u, ' ')).error.empty(), ">256 KiB rejected");

    // 4096 keys accepted; 4097 rejected.
    std::string max_keys;
    max_keys.reserve(4097u * 10u);
    for (uint64_t i = 1u; i <= kTexturesMaxKeys; ++i) {
        char line[32];
        std::snprintf(line, sizeof(line), "0x%llx\n", static_cast<unsigned long long>(i));
        max_keys += line;
    }
    const auto at_cap = parse_textures(max_keys);
    check(at_cap.error.empty() && at_cap.keys.size() == kTexturesMaxKeys, "4096 unique keys accepted");
    max_keys += "0x99999999\n";
    check(!parse_textures(max_keys).error.empty(), "4097 unique keys rejected");

    check(textures_target("F:/m/car.zft.textures") == "F:/m/car.zft", "target path stripped");
    check(textures_target("F:/m/car.zft.TEXTURES") == "F:/m/car.zft", "case-insensitive suffix stripped");
    check(textures_target(".textures").empty() && textures_target("car.zft").empty(), "non-sidecar ignored");
}

void test_load_textures_and_scan() {
    using namespace vise_vfs;

    const auto root = std::filesystem::temp_directory_path() / "vise_vfs_stream_textures_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    write_file(root / "addon" / "mycar.zft", "RSC8_CAR");
    write_file(root / "addon" / "mycar.zft.textures", "0xFFFAAF03D8994415\n0x24F99B4113561B3F\n");
    write_file(root / "prop.zdr", "RSC8_PROP");
    write_file(root / "prop.zdr.textures", "0x1122334455667788\n");
    write_file(root / "lod.zdd", "RSC8_LOD");
    write_file(root / "lod.zdd.textures", "0x8877665544332211\n");
    write_file(root / "dict.ztd", "RSC8_TEX");
    write_file(root / "dict.ztd.textures", "0x1111111111111111\n");  // wrong stream type
    write_file(root / "orphan.zft.textures", "0x2222222222222222\n");  // no stream file
    write_file(root / "bad.zft", "RSC8_BAD");
    write_file(root / "bad.zft.textures", "not_a_key\n");  // malformed

    StreamIndex index;
    const auto st = index.scan(root);
    check(st.file_count == 5u, "5 stream files scanned; .textures sidecars are not stream files");
    check(st.textures_sidecars.size() == 6u, "all 6 .textures sidecars discovered");

    std::vector<std::string> messages;
    const auto lists = load_textures(st.textures_sidecars, index.snapshot_entries(), messages);
    check(lists.size() == 3u && messages.size() == 3u,
          "zft, zdr, zdd sidecars loaded; ztd, orphan and malformed ignored with diagnostics");

    std::filesystem::remove_all(root, ec);
}

void test_merge_texture_keys() {
    using namespace vise_vfs;

    const std::vector<uint64_t> base = {0x10ull, 0x20ull, 0x30ull, 0x20ull, 0ull};
    const std::vector<uint64_t> extra = {0x20ull, 0x40ull, 0x50ull, 0x40ull, 0ull};
    std::size_t added = 0u;
    bool truncated = true;
    const auto merged = merge_texture_keys(base, extra, 16u, &added, &truncated);
    check(merged.size() == 5u && added == 2u && !truncated, "merges unique base + extra keys");
    if (merged.size() == 5u) {
        check(merged[0] == 0x10ull && merged[1] == 0x20ull && merged[2] == 0x30ull &&
                  merged[3] == 0x40ull && merged[4] == 0x50ull,
              "preserves base order followed by newly added keys");
    }

    // Cap enforcement.
    const auto capped = merge_texture_keys(base, extra, 4u, &added, &truncated);
    check(capped.size() == 4u && added == 1u && truncated, "cap enforced cleanly with truncated flag");
}

void test_custom_texture_view_abi() {
    using namespace vise_vfs;

    check(CustomTextureView::create({}) == nullptr, "empty key list returns null view");
    check(make_custom_texture_handle(42u) == 0xFFFF002Au, "synthetic handle tag encodes raw_idx");
    check(is_custom_texture_handle(0xFFFF002Au), "synthetic handle recognized");
    check(!is_custom_texture_handle(0xFFFFFFFFu), "0xFFFF low word rejected (matches cmp di, -1)");
    check(!is_custom_texture_handle(0x0004002Au), "stock packfile handle not mistaken for custom");

    const std::vector<uint64_t> keys = {
        0x1111222233334444ull,
        0x24F99B4113561B3Full,
        0xFFFAAF03D8994415ull,
        0xDEADBEEFCAFEBABEull,
    };
    auto view = CustomTextureView::create(keys);
    check(view != nullptr && view->collection_ptr() != nullptr && view->key_count() == 4u,
          "CustomTextureView constructed");
    if (!view) {
        return;
    }

    // Simulate GTA VI 1.0.2.1 exact vtable calls made by 0x518C3E0, 0x518C4C0, 0x4657A0, 0x528F2E0:
    const void* const col = view->collection_ptr();
    const void* const* vt = nullptr;
    std::memcpy(&vt, col, sizeof(vt));
    check(vt != nullptr, "vtable pointer present at +0x00");

    using GetTypeFn = int32_t (*)(const void*);
    using GetSectionFn = const void* (*)(const void*, uint16_t);
    using GetColumnFn = const void* (*)(const void*, uint64_t, uint32_t);

    GetTypeFn fn_type = nullptr;
    GetSectionFn fn_sec = nullptr;
    GetColumnFn fn_col = nullptr;
    std::memcpy(&fn_type, reinterpret_cast<const uint8_t*>(vt) + 0x1D8u, sizeof(fn_type));
    std::memcpy(&fn_sec, reinterpret_cast<const uint8_t*>(vt) + 0x3E8u, sizeof(fn_sec));
    std::memcpy(&fn_col, reinterpret_cast<const uint8_t*>(vt) + 0x3F8u, sizeof(fn_col));

    check(fn_type != nullptr && fn_type(col) == 9, "vtable[+0x1D8] returns archive type 9");
    check(fn_col != nullptr && fn_col(col, 0x12345678ull, 0xFFFF0001u) == nullptr,
          "vtable[+0x3F8] returns null for unrelated column hash");
    check(fn_sec != nullptr && fn_sec(col, 3u) == nullptr,
          "vtable[+0x3E8] returns null for unrelated section id");

    // Simulate 0x518C4C0 (count query):
    const auto* col_hdr = static_cast<const uint8_t*>(fn_col(col, kExternalTexturesColumnHash, 0xFFFF0001u));
    check(col_hdr != nullptr, "vtable[+0x3F8] returns column header for 0x97C27D974803FFEC");
    uint32_t rel_offset = 0u;
    uint32_t count_flags = 0u;
    std::memcpy(&rel_offset, col_hdr + 0u, 4u);
    std::memcpy(&count_flags, col_hdr + 4u, 4u);
    const uint32_t count = count_flags & 0x1FFFFFFFu;
    check(count == keys.size(), "0x518C4C0 extracts exact key count");

    // Simulate 0x4657A0 + 0x28CE450 + 0x28D4C10 (section 4 ExpandU32):
    const auto* sec4 = static_cast<const uint8_t*>(fn_sec(col, kExternalTexturesSectionId));
    check(sec4 != nullptr, "vtable[+0x3E8](4) returns section 4 header");
    uint32_t sec4_count = 0u;
    std::memcpy(&sec4_count, sec4 + 0u, 4u);
    const uint8_t index_width = sec4[4];
    check(sec4_count == keys.size() && index_width == 4u, "section 4 header count and u32 index width match");

    const uint8_t* key_table_bytes = sec4 + 8u;
    const uint8_t* indices_bytes = col_hdr + static_cast<std::size_t>(rel_offset);
    std::vector<uint64_t> expanded;
    expanded.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t idx = 0u;
        std::memcpy(&idx, indices_bytes + static_cast<std::size_t>(i) * 4u, 4u);
        check(idx < sec4_count, "index within section 4 key table bounds");
        uint64_t k = 0u;
        std::memcpy(&k, key_table_bytes + static_cast<std::size_t>(idx) * 8u, 8u);
        expanded.push_back(k);
    }
    check(expanded == keys, "ExpandU32 reproduces every 64-bit texture key in exact order");
}

}  // namespace

int main() {
    test_parse_textures();
    test_load_textures_and_scan();
    test_merge_texture_keys();
    test_custom_texture_view_abi();
    std::printf("vise_vfs_stream_textures_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
