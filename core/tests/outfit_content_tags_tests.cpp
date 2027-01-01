#include <vise/outfit_content_tags.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

namespace {

struct FakeTagSet {
    uint32_t reserved = 0u;
    uint32_t count = 0u;
    const uint64_t* items = nullptr;
};

struct FakeItemRecord {
    uint64_t header = 0u;
    uint64_t content_tag = 0u;
};

std::vector<uint64_t> g_tags;
FakeTagSet g_set{};
FakeItemRecord g_item{};
bool g_thread_ok = true;

void sync_set()
{
    g_set.count = static_cast<uint32_t>(g_tags.size());
    g_set.items = g_tags.empty() ? nullptr : g_tags.data();
}

void fake_add_tag(uint64_t tag)
{
    if (std::find(g_tags.begin(), g_tags.end(), tag) == g_tags.end())
        g_tags.push_back(tag);
    sync_set();
}

void fake_remove_tag(uint64_t tag)
{
    g_tags.erase(std::remove(g_tags.begin(), g_tags.end(), tag), g_tags.end());
    sync_set();
}

const void* fake_lookup_item(uint32_t hash, uint32_t variant, uint32_t zero)
{
    if (zero != 0u)
        return nullptr;
    if (hash == 0x11223344u && variant == 2u) {
        g_item.content_tag = 0xE70F1EC058679A99ull;
        return &g_item;
    }
    return nullptr;
}

bool fake_thread_ready() noexcept
{
    return g_thread_ok;
}

bool test_toggle_query_lookup_and_cleanup()
{
    constexpr uint64_t kLowerBodyTag = 0xE70F1EC058679A99ull;
    constexpr uint64_t kPreExistingTag = 0x123456789ABCDEF0ull;

    g_tags = {kPreExistingTag};
    sync_set();
    g_thread_ok = true;

    vise::core::OutfitContentTagsNative state{};
    state.game.add_tag = &fake_add_tag;
    state.game.remove_tag = &fake_remove_tag;
    state.game.lookup_item = &fake_lookup_item;
    state.game.tag_set = &g_set;
    state.thread_ready = &fake_thread_ready;

    vise::core::NativeRegistry reg;
    CHECK(vise::core::register_outfit_content_tag_natives(reg, state) == VISE_OK);

    const auto call_native = [&](uint64_t hash, std::initializer_list<uint64_t> arg_list,
                                 uint64_t& out_ret) {
        vise::core::NativeCallContext ctx{};
        std::size_t idx = 0u;
        for (uint64_t v : arg_list)
            ctx.args[idx++] = v;
        ctx.arg_count = static_cast<uint32_t>(arg_list.size());
        const vise_status_t st = reg.invoke(hash, ctx);
        out_ret = ctx.returns[0];
        return st;
    };

    // Query existing vs absent tag.
    uint64_t ret = 0u;
    CHECK(call_native(vise::core::is_outfit_content_tag_on_native_hash, {kLowerBodyTag}, ret) == VISE_OK);
    CHECK(ret == 0u);
    CHECK(call_native(vise::core::is_outfit_content_tag_on_native_hash, {kPreExistingTag}, ret) == VISE_OK);
    CHECK(ret == 1u);

    // Turn on lower-body tag and re-query.
    CHECK(call_native(vise::core::set_outfit_content_tag_native_hash, {kLowerBodyTag, 1u}, ret) == VISE_OK);
    CHECK(ret == 1u);
    CHECK(call_native(vise::core::is_outfit_content_tag_on_native_hash, {kLowerBodyTag}, ret) == VISE_OK);
    CHECK(ret == 1u);

    // Lookup outfit item tag.
    CHECK(call_native(vise::core::get_outfit_item_content_tag_native_hash, {0x11223344u, 2u}, ret) == VISE_OK);
    CHECK(ret == kLowerBodyTag);
    ret = 99u;
    CHECK(call_native(vise::core::get_outfit_item_content_tag_native_hash, {0xDEADBEEFu, 0u}, ret) == VISE_OK);
    CHECK(ret == 0u);

    // Off-thread refusal.
    g_thread_ok = false;
    CHECK(call_native(vise::core::set_outfit_content_tag_native_hash, {kLowerBodyTag, 0u}, ret) == VISE_ERR_UNAVAILABLE);
    g_thread_ok = true;

    // Cleanup removes script-enabled tags without touching pre-existing game tags.
    vise::core::cleanup_outfit_content_tags(state);
    CHECK(g_tags.size() == 1u);
    CHECK(g_tags[0] == kPreExistingTag);
    return true;
}

} // namespace

int main()
{
    if (!test_toggle_query_lookup_and_cleanup())
        return 1;
    std::puts("VISE outfit content tag tests passed");
    return 0;
}
