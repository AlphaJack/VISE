#include <vise/save_blob.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

using namespace vise::core;

void test_loaded_callback_lifecycle()
{
    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();

    struct Recorder {
        int calls = 0;
        std::uint64_t last_gen = 0u;
        std::string read_data;
        bool read_present = false;
        bool read_known = false;
        SaveBlobStatus read_status = SaveBlobStatus::bad_name;
        SaveBlobStatus set_status = SaveBlobStatus::bad_name;
        bool try_write = false;
    } rec;

    const auto on_loaded = [](void* user, std::uint64_t generation) {
        auto& r = *static_cast<Recorder*>(user);
        ++r.calls;
        r.last_gen = generation;
        // Reentrant save_blob_current / save_blob_set inside callback must not deadlock.
        std::uint64_t gen = 0u;
        r.read_status = save_blob_current("epilogue.note", gen, r.read_data, r.read_present, r.read_known);
        if (r.try_write && r.read_status == SaveBlobStatus::ok && gen == generation) {
            constexpr char updated[] = "updated-in-cb";
            r.set_status = save_blob_set("epilogue.note", gen, updated, sizeof(updated) - 1u);
        }
    };

    CHECK(save_blob_register_loaded_callback(nullptr, &rec) == 0u);
    CHECK(!save_blob_unregister_loaded_callback(0u));
    CHECK(!save_blob_unregister_loaded_callback(999999u));

    const std::uint64_t id = save_blob_register_loaded_callback(on_loaded, &rec);
    CHECK(id != 0u);

    // Pre-register blob name before first load.
    std::uint64_t gen0 = 99u;
    std::string data;
    bool present = true;
    bool known = false;
    CHECK(save_blob_current("epilogue.note", gen0, data, present, known) == SaveBlobStatus::ok);
    CHECK(gen0 == 0u && !present && known);

    // Fresh load fires callback synchronously with new generation and updated payload.
    save_blob_state::SaveBlobRead read1{{"epilogue.note", std::string("home-42")}};
    CHECK(save_blob_state::loaded("SARC0001", read1, 1000u));
    CHECK(rec.calls == 1);
    CHECK(rec.last_gen == 1u);
    CHECK(rec.read_status == SaveBlobStatus::ok);
    CHECK(rec.read_present && rec.read_known && rec.read_data == "home-42");

    // Duplicate read of the same load within same_load_ms must NOT fire callback.
    CHECK(!save_blob_state::loaded("SARC0001", read1, 5000u));
    CHECK(rec.calls == 1);

    // Next distinct load fires again and allows save_blob_set inside callback.
    rec.try_write = true;
    save_blob_state::SaveBlobRead read2{{"epilogue.note", std::string("home-99")}};
    CHECK(save_blob_state::loaded("SARC0002", read2, 6000u));
    CHECK(rec.calls == 2);
    CHECK(rec.last_gen == 2u);
    CHECK(rec.read_data == "home-99");
    CHECK(rec.set_status == SaveBlobStatus::ok);

    // Confirm payload written inside callback persisted for generation 2.
    std::uint64_t gen2 = 0u;
    CHECK(save_blob_current("epilogue.note", gen2, data, present, known) == SaveBlobStatus::ok);
    CHECK(gen2 == 2u && present && known && data == "updated-in-cb");

    // Unregister stops future notifications.
    CHECK(save_blob_unregister_loaded_callback(id));
    CHECK(!save_blob_unregister_loaded_callback(id));
    save_blob_state::SaveBlobRead read3{{"epilogue.note", std::string("home-100")}};
    CHECK(save_blob_state::loaded("SARC0003", read3, 7000u));
    CHECK(rec.calls == 2);

    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();
}

void test_unregister_waits_for_in_flight_and_reentrant_unregister()
{
    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();

    struct SyncState {
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        std::atomic<bool> exited{false};
    } sync;

    const auto blocking_cb = [](void* user, std::uint64_t) {
        auto& s = *static_cast<SyncState*>(user);
        s.entered.store(true, std::memory_order_release);
        while (!s.release.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        s.exited.store(true, std::memory_order_release);
    };

    const std::uint64_t id = save_blob_register_loaded_callback(blocking_cb, &sync);
    CHECK(id != 0u);

    std::thread loader([] {
        save_blob_state::SaveBlobRead r{};
        (void)save_blob_state::loaded("SARC0001", r, 1000u);
    });
    while (!sync.entered.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::atomic<bool> unreg_returned{false};
    std::thread unregistrar([&] {
        CHECK(save_blob_unregister_loaded_callback(id));
        CHECK(sync.exited.load(std::memory_order_acquire));
        unreg_returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    CHECK(!unreg_returned.load(std::memory_order_acquire));
    sync.release.store(true, std::memory_order_release);
    unregistrar.join();
    loader.join();
    CHECK(unreg_returned.load(std::memory_order_acquire));

    // Reentrant unregister from inside the callback must not deadlock.
    struct SelfUnreg {
        std::uint64_t id = 0u;
        bool removed = false;
    } self_unreg;
    self_unreg.id = save_blob_register_loaded_callback(
        [](void* user, std::uint64_t) {
            auto& su = *static_cast<SelfUnreg*>(user);
            su.removed = save_blob_unregister_loaded_callback(su.id);
        },
        &self_unreg);
    CHECK(self_unreg.id != 0u);
    save_blob_state::SaveBlobRead r2{};
    CHECK(save_blob_state::loaded("SARC0002", r2, 2000u));
    CHECK(self_unreg.removed);

    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();
}

void test_callback_cap_and_concurrent_reads()
{
    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();

    std::vector<std::uint64_t> ids;
    const auto noop = [](void*, std::uint64_t) {};
    for (std::size_t i = 0u; i < save_blob_max_loaded_callbacks; ++i) {
        const auto id = save_blob_register_loaded_callback(noop, nullptr);
        CHECK(id != 0u);
        ids.push_back(id);
    }
    CHECK(save_blob_register_loaded_callback(noop, nullptr) == 0u);
    for (const auto id : ids)
        CHECK(save_blob_unregister_loaded_callback(id));

    // Off-script-thread concurrent save_blob_current reads alongside save_blob_state::loaded().
    std::uint64_t init_gen = 0u;
    std::string init_data;
    bool init_present = false;
    bool init_known = false;
    CHECK(save_blob_current("worker.note", init_gen, init_data, init_present, init_known) ==
          SaveBlobStatus::ok);

    std::atomic<bool> stop{false};
    std::atomic<int> reader_errors{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                std::uint64_t g = 0u;
                std::string d;
                bool p = false;
                bool k = false;
                if (save_blob_current("worker.note", g, d, p, k) != SaveBlobStatus::ok)
                    reader_errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 1; i <= 25; ++i) {
        save_blob_state::read_begins();
        save_blob_state::SaveBlobRead r{{"worker.note", "payload-" + std::to_string(i)}};
        CHECK(save_blob_state::loaded("SARC000" + std::to_string(i), r,
                                      static_cast<std::uint64_t>(i) * 1000u));
    }
    stop.store(true, std::memory_order_release);
    for (auto& th : readers)
        th.join();
    CHECK(reader_errors.load() == 0);

    save_blob_state::clear_loaded_callbacks();
    save_blob_state::reset();
}

} // namespace

int main()
{
    test_loaded_callback_lifecycle();
    test_unregister_waits_for_in_flight_and_reentrant_unregister();
    test_callback_cap_and_concurrent_reads();
    if (g_failures != 0) {
        std::fprintf(stderr, "vise_save_blob_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("vise_save_blob_tests ok\n");
    return 0;
}
