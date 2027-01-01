#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "thread_pool.hpp"

using namespace proxy;
using namespace std::chrono_literals;

TEST(ThreadPool, RunsAllTasks) {
    std::atomic<int> n{0};
    {
        ThreadPool pool(4, 100);
        for (int i = 0; i < 50; ++i) ASSERT_TRUE(pool.try_submit([&] { ++n; }));
        pool.shutdown();
    }
    EXPECT_EQ(n, 50);
}

TEST(ThreadPool, BoundedQueueRejectsWhenFull) {
    std::atomic<bool> release{false};
    ThreadPool pool(1, 2);
    ASSERT_TRUE(pool.try_submit([&] { while (!release) std::this_thread::sleep_for(1ms); }));
    std::this_thread::sleep_for(50ms);  // the worker has picked it up
    EXPECT_TRUE(pool.try_submit([] {}));
    EXPECT_TRUE(pool.try_submit([] {}));
    EXPECT_FALSE(pool.try_submit([] {}));
    release = true;
    pool.shutdown();
}

TEST(ThreadPool, RejectsAfterShutdownAndShutdownIsIdempotent) {
    ThreadPool pool(2, 10);
    pool.shutdown();
    pool.shutdown();
    EXPECT_FALSE(pool.try_submit([] {}));
}

TEST(ThreadPool, SurvivesThrowingTask) {
    std::atomic<int> n{0};
    ThreadPool pool(1, 10);
    pool.try_submit([] { throw std::runtime_error("boom"); });
    pool.try_submit([&] { ++n; });
    pool.shutdown();
    EXPECT_EQ(n, 1);
}

TEST(Workers, RunsJobsAndNeverBlocksDestruction) {
    std::atomic<int> n{0};
    {
        Workers w(2);
        for (int i = 0; i < 10; ++i) ASSERT_TRUE(w.submit([&n] { ++n; }));
        std::this_thread::sleep_for(100ms);
    }
    EXPECT_EQ(n, 10);
    const auto t0 = std::chrono::steady_clock::now();
    {
        Workers slow(1);
        slow.submit([] { std::this_thread::sleep_for(800ms); });
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 400ms);  // the slow job was detached, not joined
}
