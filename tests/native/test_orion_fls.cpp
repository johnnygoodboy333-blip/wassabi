#include "core/runtime/orion_fls.hpp"

#include "tests/native/check.hpp"

#include <atomic>
#include <string>
#include <thread>

static std::atomic<int> g_destroy_count{0};
struct Tracked
{
    Tracked() = default;
    ~Tracked()
    {
        ++g_destroy_count;
    }
    int value = 0;
};

int main()
{
    using namespace OrionFls;

    // Index failure on a fresh process (before the FLS index exists).
    Testing::FailAllocations(Testing::kFailIndex);
    CHECK((GetOrCreate<std::string, Slot::SchedulerLastError>() == nullptr));
    CHECK((GetOrCreate<std::string, Slot::SchedulerLastError>() == nullptr));
    Testing::ClearFailures();

    // Block failure on a fresh thread.
    std::thread block_fail(
        []
        {
            Testing::FailAllocations(Testing::kFailBlock);
            CHECK((GetOrCreate<std::string, Slot::RbxlClassCache>() == nullptr));
            Testing::ClearFailures();
            CHECK((GetOrCreate<std::string, Slot::RbxlClassCache>([] { return std::string("ok"); }) != nullptr));
        });
    block_fail.join();

    // Slot failure on a fresh thread.
    std::thread slot_fail(
        []
        {
            Testing::FailAllocations(Testing::kFailSlot);
            CHECK((GetOrCreate<std::string, Slot::VersionGuardDescribe>() == nullptr));
            CHECK(GetRaw(Slot::VersionGuardDescribe) == nullptr);
            Testing::ClearFailures();
            CHECK((GetOrCreate<std::string, Slot::VersionGuardDescribe>([] { return std::string("v"); }) != nullptr));
        });
    slot_fail.join();

    // Thread isolation + exit destructor.
    g_destroy_count = 0;
    std::thread a(
        []
        {
            Tracked* slot = GetOrCreate<Tracked, Slot::GraphicsPixels>([] { return Tracked{}; });
            CHECK(slot != nullptr);
            for (int i = 0; i < 3; ++i)
            {
                slot->value = i;
                CHECK((Get<Tracked, Slot::GraphicsPixels>() == slot));
            }
            std::string* text =
                GetOrCreate<std::string, Slot::SchedulerLastError>([] { return std::string("thread-a"); });
            CHECK(text != nullptr && *text == "thread-a");
        });
    a.join();
    CHECK(g_destroy_count == 1);
    CHECK((Get<std::string, Slot::SchedulerLastError>() == nullptr));

    std::thread b(
        []
        {
            CHECK((Get<std::string, Slot::SchedulerLastError>() == nullptr));
            std::string* text =
                GetOrCreate<std::string, Slot::SchedulerLastError>([] { return std::string("thread-b"); });
            CHECK(text != nullptr && *text == "thread-b");
        });
    b.join();

    // Cleanup destroys only constructed slots (2 of 3).
    g_destroy_count = 0;
    std::thread c(
        []
        {
            CHECK((GetOrCreate<Tracked, Slot::GraphicsWicFactory>([] { return Tracked{}; }) != nullptr));
            CHECK((GetOrCreate<Tracked, Slot::LuauiWindow>([] { return Tracked{}; }) != nullptr));
        });
    c.join();
    CHECK(g_destroy_count == 2);

    // Init exception returns null and leaves slot empty; retry succeeds.
    std::thread e(
        []
        {
            CHECK(
                (GetOrCreate<std::string, Slot::DisasmStringPreviewMax>([]() -> std::string { throw 1; }) == nullptr));
            CHECK(GetRaw(Slot::DisasmStringPreviewMax) == nullptr);
            std::string* ok = GetOrCreate<std::string, Slot::DisasmStringPreviewMax>([] { return std::string("ok"); });
            CHECK(ok != nullptr && *ok == "ok");
        });
    e.join();

    // Hot slot reuse returns stable pointer.
    std::thread f(
        []
        {
            auto* first = GetOrCreate<unsigned long long, Slot::RaknetPacketDispatch>([] { return 42ull; });
            auto* second = Get<unsigned long long, Slot::RaknetPacketDispatch>();
            CHECK(first != nullptr && first == second && *first == 42ull);
        });
    f.join();

    std::printf("test_orion_fls PASS\n");
    return 0;
}
