#include "index_cache_writer.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void queue_one(IndexCacheWriter& writer, PendingShardWrite write) {
    auto reservation = writer.reserve(1);
    writer.queue(std::move(write), reservation);
}
} // namespace

TEST_CASE("index cache writer: a reserved write that never comes is not waited for",
          "[index-cache]") {
    for (const bool own_thread : {true, false}) {
        std::atomic<int> written{0};
        IndexCacheWriter writer([&](const auto&) { ++written; }, own_thread);
        try {
            auto reservation = writer.reserve(2);
            writer.queue({.uri = "a"}, reservation);
            throw std::runtime_error("between two writes");
        } catch (const std::runtime_error&) {
        }
        writer.wait_until_idle(); // used to wait for ever
        CHECK(written == 1);
        writer.stop();
    }
}

TEST_CASE("index cache writer: a reservation is waited for until its last write",
          "[index-cache]") {
    std::atomic<int> written{0};
    IndexCacheWriter writer([&](const auto&) { ++written; }, /*own_thread=*/true);
    auto reservation = writer.reserve(2);
    IndexCacheWriter::Reservation moved = std::move(reservation);
    std::thread worker([&writer, held = std::move(moved)]() mutable {
        writer.queue({.uri = "a"}, held);
        std::this_thread::yield();
        writer.queue({.uri = "b"}, held);
    });
    writer.wait_until_idle();
    CHECK(written == 2);
    worker.join();
    writer.stop();
}

TEST_CASE("index cache writer: with no thread, two that come to write take turns",
          "[index-cache]") {
    std::atomic<int> inside{0};
    std::atomic<int> written{0};
    std::atomic<bool> beside{false};
    std::latch sweeping(1);
    std::latch other_came(1);
    IndexCacheWriter writer(
        [&](const PendingShardWrite& write) {
            if (++inside > 1)
                beside = true;
            if (write.prune_only) {
                sweeping.count_down();
                other_came.wait();
            }
            --inside;
            ++written;
        },
        /*own_thread=*/false);
    queue_one(writer, {.prune_only = true});
    std::thread indexer([&] { writer.drain_if_inline(); });
    sweeping.wait();
    queue_one(writer, {.uri = "a"});
    writer.drain_if_inline(); // the sweep is not over
    other_came.count_down();
    writer.wait_until_idle();
    indexer.join();
    CHECK_FALSE(beside);
    CHECK(written == 2);
}

TEST_CASE("index cache writer: what is taken before the stop is written", "[index-cache]") {
    for (const bool own_thread : {true, false}) {
        for (int round = 0; round < (own_thread ? 200 : 2000); ++round) {
            std::weak_ptr<const SyntaxIndex> shard;
            std::atomic<bool> ready{false};
            IndexCacheWriter writer([](const auto&) {}, own_thread);
            std::thread worker([&] {
                auto index = std::make_shared<const SyntaxIndex>();
                shard = index;
                ready = true;
                queue_one(writer, {.uri = "a", .index = std::move(index)});
            });
            while (!ready)
                std::this_thread::yield();
            writer.stop();
            worker.join();
            // Written or refused, but not left on the queue.
            REQUIRE(shard.expired());
        }
    }
}
