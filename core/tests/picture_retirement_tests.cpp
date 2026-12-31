// Reuse the established fake game ABI, including dictionary ownership and locks.
#define main game_ui_legacy_fixture_main
#include "../../hosts/test-host/game_ui_tests.cpp"
#undef main
#include <vise/sprite_budget.hpp>

int main()
{
    g_fake = {};
    g_fake.replace_pictures = true;
    GameUiRuntime runtime{};
    configure_runtime(runtime, nullptr);
    runtime.image_base = 0x140000000ull;
    const uint64_t vtable = runtime.image_base + 0x61CF7C0ull;
    std::memcpy(g_fake.store.data(), &vtable, sizeof(vtable));
    runtime.picture_ready = true;
    const auto* api = make_game_ui_api(runtime);
    const std::array<uint8_t, 4> pixels{1, 2, 3, 255};
    uint64_t key = 0u;
    const auto run = [&]() -> bool {
        CHECK(api->picture_rgba(api->ctx, "retire", 1u, 1u, pixels.data(), 4u, &key) == VISE_OK);
        void* const old_texture = runtime.pictures[0].texture;
        // A replace re-uploads into the same texture object (in place): no
        // texture creation, no retirement, the dictionary slot keeps its
        // pointer and nothing is released.
        CHECK(api->picture_rgba(api->ctx, "retire", 1u, 1u, pixels.data(), 4u, &key) == VISE_OK);
        CHECK(runtime.pictures[0].texture == old_texture && g_fake.dictionary_texture == old_texture);
        CHECK(g_fake.in_place_calls == 1);
        CHECK(runtime.retired_pictures.empty());
        CHECK(g_fake.texture_release_calls == 0 && g_fake.dict_dtor_calls == 0);
        // An in-place upload the game refuses frees the old texture; the
        // fresh texture takes the slot and the old one is not retired again.
        g_fake.refuse_in_place = true;
        CHECK(api->picture_rgba(api->ctx, "retire", 1u, 1u, pixels.data(), 4u, &key) == VISE_OK);
        g_fake.refuse_in_place = false;
        CHECK(runtime.pictures[0].texture != old_texture &&
              runtime.pictures[0].texture == g_fake.dictionary_texture);
        CHECK(runtime.retired_pictures.empty());
        CHECK(g_fake.texture_release_calls == 0);
        // Releasing a picture still retires its dictionary for the 30-frame
        // grace period; the dictionary owns the texture, so no separate
        // texture release is queued.
        CHECK(api->picture_release(api->ctx, key) == VISE_OK);
        CHECK(runtime.retired_pictures.size() == 1u);
        CHECK(runtime.retired_pictures[0].texture == nullptr &&
              runtime.retired_pictures[0].dictionary == g_fake.dictionary.data());
        CHECK(runtime.retired_pictures[0].frames_remaining == GameUiRuntime::picture_retirement_frames);
        CHECK(g_fake.remove_calls == 1 && g_fake.dict_dtor_calls == 0);
        for (uint32_t i = 1u; i < GameUiRuntime::picture_retirement_frames; ++i) {
            sprite_budget_roll(i);
            game_ui_game_thread_tick(runtime);
            game_ui_game_thread_tick(runtime); // duplicate visits in a frame do not age twice
            CHECK(g_fake.dict_dtor_calls == 0);
            CHECK(runtime.retired_pictures.size() == 1u);
        }
        sprite_budget_roll(GameUiRuntime::picture_retirement_frames);
        game_ui_game_thread_tick(runtime);
        CHECK(g_fake.dict_dtor_calls == 1 && runtime.retired_pictures.empty());
        CHECK(g_fake.texture_release_calls == 0);
        sprite_budget_reset_for_tests();
        game_ui_shutdown(runtime);
        CHECK(runtime.retired_pictures.empty());
        CHECK(g_fake.texture_release_calls == 0 && g_fake.dict_dtor_calls == 1);
        game_ui_shutdown(runtime);
        CHECK(g_fake.texture_release_calls == 0 && g_fake.dict_dtor_calls == 1);
        return true;
    };
    if (!run())
        return 1;
#ifdef _WIN32
    const auto atlas_fallback = []() -> bool {
        reset_fake();
        auto atlas_storage = std::make_unique<GameUiRuntime>();
        auto& atlas_runtime = *atlas_storage;
        setup_atlas_runtime(atlas_runtime, true);
        g_archives.list[1].name = "scaleform_general.rpf";
        const auto* atlas_api = make_game_ui_api(atlas_runtime);
        const vise_gameui_atlas* atlas = nullptr;
        const char* reason = nullptr;
        CHECK(atlas_api->game_atlas(atlas_api->ctx, &atlas, &reason) == VISE_OK);
        CHECK(atlas_api->game_atlas(atlas_api->ctx, &atlas, &reason) == VISE_OK);
        CHECK(atlas != nullptr && atlas->font_count > 0u);
        game_ui_shutdown(atlas_runtime);
        CHECK(test_atlas_uses_the_font_read_at_start_up());
        CHECK(test_atlas_reads_the_font_again_while_its_archive_is_open());
        CHECK(test_atlas_lets_a_closed_archive_go());
        reset_fake();
        auto disk_storage = std::make_unique<GameUiRuntime>();
        auto& disk_runtime = *disk_storage;
        setup_atlas_runtime(disk_runtime, true);
        const auto font_bytes = g_archives.list[1].bytes;
        g_archives.list.erase(g_archives.list.begin() + 1);
        const auto root = std::filesystem::current_path() / "atlas_disk_fixture";
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
        } cleanup{root};
        std::filesystem::create_directories(root / "pack");
        {
            std::ofstream file(root / "pack" / "scaleform_fontlib.rpf", std::ios::binary);
            const std::array<char, 16> prefix{};
            file.write(prefix.data(), static_cast<std::streamsize>(prefix.size()));
            file.write(reinterpret_cast<const char*>(font_bytes.data()),
                       static_cast<std::streamsize>(font_bytes.size()));
        }
        const auto scripts = (root / "scripts").u8string();
        disk_runtime.scripts_dir.assign(scripts.begin(), scripts.end());
        const auto* disk_api = make_game_ui_api(disk_runtime);
        atlas = nullptr;
        CHECK(disk_api->game_atlas(disk_api->ctx, &atlas, &reason) == VISE_OK);
        CHECK(disk_api->game_atlas(disk_api->ctx, &atlas, &reason) == VISE_OK);
        CHECK(atlas != nullptr && atlas->font_count > 0u);
        game_ui_shutdown(disk_runtime);
        return true;
    };
    return atlas_fallback() ? 0 : 1;
#else
    return 0;
#endif
}
