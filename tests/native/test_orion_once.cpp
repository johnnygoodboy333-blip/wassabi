#include "core/runtime/orion_once.hpp"

#include "tests/native/check.hpp"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

static void test_single_thread()
{
    OrionOnce once;
    int count = 0;
    for (int i = 0; i < 3; ++i)
    {
        CHECK(once.CallOnce([&] { ++count; }));
    }
    CHECK(count == 1);
    CHECK(once.Done());
}

static void test_concurrent()
{
    static OrionOnce once;
    static std::atomic<int> count{0};
    std::vector<std::thread> threads;
    std::atomic<int> ok{0};
    for (int i = 0; i < 16; ++i)
    {
        threads.emplace_back(
            [&]
            {
                bool result = once.CallOnce(
                    []
                    {
                        ++count;
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    });
                if (result)
                {
                    ++ok;
                }
            });
    }
    for (auto& t : threads)
    {
        t.join();
    }
    CHECK(count == 1);
    CHECK(ok == 16);
}

static void test_exception()
{
    OrionOnce once;
    int count = 0;
    bool first = once.CallOnce(
        [&]
        {
            ++count;
            throw std::runtime_error("fail");
        });
    CHECK(!first);
    CHECK(!once.Done());
    bool second = once.CallOnce([&] { ++count; });
    CHECK(second);
    CHECK(once.Done());
    CHECK(count == 2);
}

static void test_done_false()
{
    OrionOnce once;
    CHECK(!once.Done());
    int ran = 0;
    CHECK(once.CallOnce([&] { ++ran; }));
    CHECK(ran == 1);
}

int main()
{
    test_single_thread();
    test_concurrent();
    test_exception();
    test_done_false();
    std::printf("test_orion_once PASS\n");
    return 0;
}
