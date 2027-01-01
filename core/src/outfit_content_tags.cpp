#include <vise/outfit_content_tags.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <span>

namespace vise::core {
namespace {

bool in_image(uint32_t rva, std::size_t len, uintptr_t image_base, uint32_t image_size) noexcept
{
    if (image_base == 0u || rva == 0u || len == 0u || rva >= image_size || len > image_size - rva)
        return false;
    return rva <= std::numeric_limits<uintptr_t>::max() - image_base;
}

struct PrologueCheck {
    const void* address = nullptr;
    std::span<const uint8_t> expected{};
    bool matched = false;
};

void prologue_check_thunk(void* raw)
{
    auto& req = *static_cast<PrologueCheck*>(raw);
    req.matched = std::memcmp(req.address, req.expected.data(), req.expected.size()) == 0;
}

bool verify_prologue(uintptr_t image_base, uint32_t image_size, uint32_t rva,
                     std::span<const uint8_t> expected) noexcept
{
    if (!in_image(rva, expected.size(), image_base, image_size))
        return false;
    PrologueCheck req{reinterpret_cast<const void*>(image_base + rva), expected, false};
    const FaultReport report = invoke_guarded(&prologue_check_thunk, &req);
    return !report.faulted && req.matched;
}

bool is_disabled(const OutfitContentTagsNative& native) noexcept
{
    return native.disabled.load(std::memory_order_acquire) ||
           (native.fault_latch && native.fault_latch->load(std::memory_order_acquire));
}

vise_status_t trip_fault(OutfitContentTagsNative& native, const char* step,
                         const void* target, const FaultReport& report) noexcept
{
    native.disabled.store(true, std::memory_order_release);
    if (native.fault_latch)
        native.fault_latch->store(true, std::memory_order_release);
    if (native.on_fault)
        native.on_fault(step, target, report);
    return VISE_ERR_INTERNAL;
}

struct QueryTagCall {
    const void* tag_set = nullptr;
    uint64_t tag = 0u;
    bool found = false;
};

void query_tag_thunk(void* raw)
{
    auto& call = *static_cast<QueryTagCall*>(raw);
    const auto* const base = static_cast<const uint8_t*>(call.tag_set);
    uint32_t count = 0u;
    const uint64_t* items = nullptr;
    std::memcpy(&count, base + kOutfitContentTagCountOffset, sizeof(count));
    std::memcpy(&items, base + kOutfitContentTagArrayOffset, sizeof(items));
    if (items == nullptr || count == 0u || count > kOutfitContentTagMaxCount)
        return;
    for (uint32_t i = 0u; i < count; ++i) {
        if (items[i] == call.tag) {
            call.found = true;
            return;
        }
    }
}

struct MutateTagCall {
    void (*fn)(uint64_t tag) = nullptr;
    uint64_t tag = 0u;
};

void mutate_tag_thunk(void* raw)
{
    const auto& call = *static_cast<MutateTagCall*>(raw);
    call.fn(call.tag);
}

struct LookupItemCall {
    const void* (*lookup)(uint32_t, uint32_t, uint32_t) = nullptr;
    uint32_t hash = 0u;
    uint32_t variant = 0u;
    uint64_t tag = 0u;
};

void lookup_item_thunk(void* raw)
{
    auto& call = *static_cast<LookupItemCall*>(raw);
    const auto* const record = static_cast<const uint8_t*>(call.lookup(call.hash, call.variant, 0u));
    if (record == nullptr)
        return;
    std::memcpy(&call.tag, record + kOutfitItemRecordTagOffset, sizeof(call.tag));
}

} // namespace

const char* resolve_outfit_content_tags_1_0_2_1(uintptr_t image_base,
                                                uint32_t image_size,
                                                OutfitContentTagsGame& out) noexcept
{
    out = {};
    if (!in_image(kOutfitContentTagSetRva, 16u, image_base, image_size))
        return "outfit content-tag set RVA outside image";
    if (!verify_prologue(image_base, image_size, kOutfitContentTagAddRva,
                         kOutfitContentTagAddPrologue_1_0_2_1))
        return "outfit content-tag add prologue mismatch";
    if (!verify_prologue(image_base, image_size, kOutfitContentTagRemoveRva,
                         kOutfitContentTagRemovePrologue_1_0_2_1))
        return "outfit content-tag remove prologue mismatch";
    if (!verify_prologue(image_base, image_size, kOutfitItemLookupRva,
                         kOutfitItemLookupPrologue_1_0_2_1))
        return "outfit item lookup prologue mismatch";

    out.add_tag = reinterpret_cast<void (*)(uint64_t)>(image_base + kOutfitContentTagAddRva);
    out.remove_tag = reinterpret_cast<void (*)(uint64_t)>(image_base + kOutfitContentTagRemoveRva);
    out.lookup_item = reinterpret_cast<const void* (*)(uint32_t, uint32_t, uint32_t)>(
        image_base + kOutfitItemLookupRva);
    out.tag_set = reinterpret_cast<const void*>(image_base + kOutfitContentTagSetRva);
    return nullptr;
}

vise_status_t register_outfit_content_tag_natives(NativeRegistry& registry,
                                                  OutfitContentTagsNative& state)
{
    if (const vise_status_t st = registry.register_native(
            set_outfit_content_tag_native_hash, &set_outfit_content_tag_native, &state,
            set_outfit_content_tag_native_name);
        st != VISE_OK && st != VISE_ERR_ALREADY_REGISTERED)
        return st;
    if (const vise_status_t st = registry.register_native(
            is_outfit_content_tag_on_native_hash, &is_outfit_content_tag_on_native, &state,
            is_outfit_content_tag_on_native_name);
        st != VISE_OK && st != VISE_ERR_ALREADY_REGISTERED)
        return st;
    if (const vise_status_t st = registry.register_native(
            get_outfit_item_content_tag_native_hash, &get_outfit_item_content_tag_native, &state,
            get_outfit_item_content_tag_native_name);
        st != VISE_OK && st != VISE_ERR_ALREADY_REGISTERED)
        return st;
    return VISE_OK;
}

vise_status_t set_outfit_content_tag_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const native = static_cast<OutfitContentTagsNative*>(user);
    if (!native || !native->thread_ready || !native->game.add_tag ||
        !native->game.remove_tag || !native->game.tag_set)
        return VISE_ERR_INTERNAL;
    if (is_disabled(*native))
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count != set_outfit_content_tag_native_args)
        return VISE_ERR_INVALID_ARG;
    if (!native->thread_ready())
        return VISE_ERR_UNAVAILABLE;

    const uint64_t tag = ctx.arg_u64(0);
    const bool turn_on = ctx.arg_u64(1) != 0u;
    if (tag == 0u) {
        ctx.set_return_i32(0);
        return VISE_OK;
    }

    QueryTagCall before{native->game.tag_set, tag, false};
    const FaultReport q0 = invoke_guarded(&query_tag_thunk, &before);
    if (q0.faulted)
        return trip_fault(*native, "query_before", native->game.tag_set, q0);

    MutateTagCall mutate{turn_on ? native->game.add_tag : native->game.remove_tag, tag};
    const FaultReport m = invoke_guarded(&mutate_tag_thunk, &mutate);
    if (m.faulted) {
        return trip_fault(*native, turn_on ? "add_tag" : "remove_tag",
                          reinterpret_cast<const void*>(mutate.fn), m);
    }

    QueryTagCall after{native->game.tag_set, tag, false};
    const FaultReport q1 = invoke_guarded(&query_tag_thunk, &after);
    if (q1.faulted)
        return trip_fault(*native, "query_after", native->game.tag_set, q1);

    try {
        std::lock_guard<std::mutex> lock(native->owned_mutex);
        auto it = std::find(native->owned_tags.begin(), native->owned_tags.end(), tag);
        if (turn_on) {
            if (!before.found && after.found && it == native->owned_tags.end())
                native->owned_tags.push_back(tag);
        } else if (it != native->owned_tags.end()) {
            native->owned_tags.erase(it);
        }
    } catch (...) {
    }

    ctx.set_return_i32(after.found == turn_on ? 1 : 0);
    return VISE_OK;
}

vise_status_t is_outfit_content_tag_on_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const native = static_cast<OutfitContentTagsNative*>(user);
    if (!native || !native->thread_ready || !native->game.tag_set)
        return VISE_ERR_INTERNAL;
    if (is_disabled(*native))
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count != is_outfit_content_tag_on_native_args)
        return VISE_ERR_INVALID_ARG;
    if (!native->thread_ready())
        return VISE_ERR_UNAVAILABLE;

    const uint64_t tag = ctx.arg_u64(0);
    if (tag == 0u) {
        ctx.set_return_i32(0);
        return VISE_OK;
    }

    QueryTagCall call{native->game.tag_set, tag, false};
    const FaultReport r = invoke_guarded(&query_tag_thunk, &call);
    if (r.faulted)
        return trip_fault(*native, "query", native->game.tag_set, r);

    ctx.set_return_i32(call.found ? 1 : 0);
    return VISE_OK;
}

vise_status_t get_outfit_item_content_tag_native(void* user, NativeCallContext& ctx) noexcept
{
    auto* const native = static_cast<OutfitContentTagsNative*>(user);
    if (!native || !native->thread_ready || !native->game.lookup_item)
        return VISE_ERR_INTERNAL;
    if (is_disabled(*native))
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count != get_outfit_item_content_tag_native_args)
        return VISE_ERR_INVALID_ARG;
    if (!native->thread_ready())
        return VISE_ERR_UNAVAILABLE;

    const uint32_t item_hash = static_cast<uint32_t>(ctx.arg_u64(0));
    const uint32_t variant = static_cast<uint32_t>(ctx.arg_u64(1));
    if (item_hash == 0u) {
        ctx.set_return_u64(0u, 0u);
        return VISE_OK;
    }

    LookupItemCall call{native->game.lookup_item, item_hash, variant, 0u};
    const FaultReport r = invoke_guarded(&lookup_item_thunk, &call);
    if (r.faulted) {
        return trip_fault(*native, "lookup_item",
                          reinterpret_cast<const void*>(native->game.lookup_item), r);
    }

    ctx.set_return_u64(call.tag, 0u);
    return VISE_OK;
}

void cleanup_outfit_content_tags(OutfitContentTagsNative& state) noexcept
{
    std::vector<uint64_t> to_remove;
    try {
        std::lock_guard<std::mutex> lock(state.owned_mutex);
        to_remove.swap(state.owned_tags);
    } catch (...) {
        return;
    }
    if (to_remove.empty() || is_disabled(state) || !state.game.remove_tag)
        return;
    for (const uint64_t tag : to_remove) {
        MutateTagCall call{state.game.remove_tag, tag};
        const FaultReport r = invoke_guarded(&mutate_tag_thunk, &call);
        if (r.faulted) {
            (void)trip_fault(state, "cleanup_remove_tag",
                             reinterpret_cast<const void*>(state.game.remove_tag), r);
            break;
        }
    }
}

} // namespace vise::core
