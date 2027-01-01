#pragma once

// VISE::_SET_OUTFIT_CONTENT_TAG, VISE::_IS_OUTFIT_CONTENT_TAG_ON, and
// VISE::_GET_OUTFIT_ITEM_CONTENT_TAG (#618).
//
// Stock MISC::_ADD_CONTENT_TAG / _REMOVE_CONTENT_TAG target a different global
// tag table (0x09E40D80) than the outfit-layer content tag set (0x078A94D8 on
// 1.0.2.1). These natives operate on the outfit content-tag set directly,
// verified byte-for-byte against game_scarlett_master.exe, and automatically
// turn off any tags enabled by scripts on unload/shutdown.

#include <vise.h>
#include <vise/fault_guard.hpp>
#include <vise/native_registry.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace vise::core {

inline constexpr uint64_t set_outfit_content_tag_native_hash = 0x564953454F435431ull;      // "VISEOCT1"
inline constexpr const char* set_outfit_content_tag_native_name = "VISE::_SET_OUTFIT_CONTENT_TAG";
inline constexpr uint32_t set_outfit_content_tag_native_args = 2u;

inline constexpr uint64_t is_outfit_content_tag_on_native_hash = 0x564953454F435432ull;    // "VISEOCT2"
inline constexpr const char* is_outfit_content_tag_on_native_name = "VISE::_IS_OUTFIT_CONTENT_TAG_ON";
inline constexpr uint32_t is_outfit_content_tag_on_native_args = 1u;

inline constexpr uint64_t get_outfit_item_content_tag_native_hash = 0x564953454F435433ull; // "VISEOCT3"
inline constexpr const char* get_outfit_item_content_tag_native_name = "VISE::_GET_OUTFIT_ITEM_CONTENT_TAG";
inline constexpr uint32_t get_outfit_item_content_tag_native_args = 2u;

// Verified GTA VI Xbox 1.0.2.1 RVAs and prologues (game_scarlett_master.exe).
inline constexpr uint32_t kOutfitContentTagAddRva = 0x02776A40u;
inline constexpr uint32_t kOutfitContentTagRemoveRva = 0x027745D0u;
inline constexpr uint32_t kOutfitContentTagSetRva = 0x078A94D8u;
inline constexpr uint32_t kOutfitItemLookupRva = 0x03E49960u;

inline constexpr std::size_t kOutfitContentTagCountOffset = 0x04u;
inline constexpr std::size_t kOutfitContentTagArrayOffset = 0x08u;
inline constexpr std::size_t kOutfitItemRecordTagOffset = 0x08u;
inline constexpr uint32_t kOutfitContentTagMaxCount = 4096u;

inline constexpr std::array<uint8_t, 18> kOutfitContentTagAddPrologue_1_0_2_1 = {
    0x41u, 0x57u, 0x41u, 0x56u, 0x56u, 0x57u, 0x53u, 0x48u, 0x83u,
    0xECu, 0x20u, 0x48u, 0x8Bu, 0x05u, 0x8Eu, 0x2Au, 0x13u, 0x05u,
};
inline constexpr std::array<uint8_t, 16> kOutfitContentTagRemovePrologue_1_0_2_1 = {
    0x56u, 0x48u, 0x83u, 0xECu, 0x20u, 0x8Bu, 0x35u, 0x01u,
    0x4Fu, 0x13u, 0x05u, 0x48u, 0x85u, 0xF6u, 0x74u, 0x3Au,
};
inline constexpr std::array<uint8_t, 16> kOutfitItemLookupPrologue_1_0_2_1 = {
    0x56u, 0x57u, 0x53u, 0x48u, 0x83u, 0xECu, 0x20u, 0x89u,
    0xD6u, 0x89u, 0xCAu, 0x44u, 0x89u, 0xC3u, 0x44u, 0x89u,
};

struct OutfitContentTagsGame {
    void (*add_tag)(uint64_t tag) = nullptr;
    void (*remove_tag)(uint64_t tag) = nullptr;
    const void* (*lookup_item)(uint32_t item_hash, uint32_t variant, uint32_t zero) = nullptr;
    const void* tag_set = nullptr;
};

struct OutfitContentTagsNative {
    OutfitContentTagsGame game{};
    bool (*thread_ready)() noexcept = nullptr;
    void (*on_fault)(const char* step, const void* target, const FaultReport& report) noexcept = nullptr;
    std::atomic<bool> disabled{false};
    std::atomic<bool>* fault_latch = nullptr;
    std::mutex owned_mutex{};
    std::vector<uint64_t> owned_tags{};
};

// Verifies the three 1.0.2.1 prologues and tag-set bounds in the mapped image.
// Returns nullptr on success, or a short reason string when refused.
const char* resolve_outfit_content_tags_1_0_2_1(uintptr_t image_base,
                                                uint32_t image_size,
                                                OutfitContentTagsGame& out) noexcept;

vise_status_t register_outfit_content_tag_natives(NativeRegistry& registry,
                                                  OutfitContentTagsNative& state);

// Turns off any tags that VISE scripts enabled (guarded; safe to call on unload).
void cleanup_outfit_content_tags(OutfitContentTagsNative& state) noexcept;

vise_status_t set_outfit_content_tag_native(void* user, NativeCallContext& ctx) noexcept;
vise_status_t is_outfit_content_tag_on_native(void* user, NativeCallContext& ctx) noexcept;
vise_status_t get_outfit_item_content_tag_native(void* user, NativeCallContext& ctx) noexcept;

} // namespace vise::core
