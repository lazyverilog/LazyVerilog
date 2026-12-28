#include "index_cache_writer.hpp"
#include "cpu_budget.hpp"
#include <exception>
#include <iostream>

void IndexCacheWriter::reserve(size_t count) {
    if (count == 0)
        return;
    // Called with Analyzer::map_mutex_ held, which fixes the lock order against
    // loop(): that one first, then this.
    std::lock_guard<std::mutex> lock(mutex_);
    reserved_ += count;
}

bool IndexCacheWriter::inline_drain() {
    // On a one-CPU slice there is no other core to move the write to, and a
    // second runnable thread only adds context switches and holds the shard
    // alive while it queues.  Measured on a 5953-shard project: handing writes
    // to a thread is 25% off a cold start with every CPU available and 19%
    // *onto* it with one, and one is the slice a batch-scheduled node grants.
    // So the writer exists exactly when there is somewhere for it to run.
    static const bool use_writer_thread = available_cpu_count() > 1;
    return !use_writer_thread;
}

void IndexCacheWriter::drain() {
    for (;;) {
        PendingShardWrite write;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.empty())
                return;
            write = std::move(queue_.front());
            queue_.pop_front();
            ++writing_;
        }
        perform(std::move(write));
    }
}

void IndexCacheWriter::drain_if_inline() {
    if (inline_drain())
        drain();
}

void IndexCacheWriter::perform(PendingShardWrite write) {
    // `writing_` counts this write, and wait_until_idle() waits on it, so anything
    // thrown here would park that caller forever -- after taking the process down,
    // since both callers are thread functions (on a one-CPU slice this runs on the
    // indexing worker).  A write that fails is a cache miss next launch, which is
    // what a cache that cannot be written has always meant.
    try {
        perform_(write);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] index cache write failed: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[lazyverilog] index cache write failed\n";
    }

    // Drop the shard before reporting idle.  Destroyed on return instead, it
    // outlived wait_until_idle(), so a caller could still see a replaced shard
    // alive after the wait.
    write = PendingShardWrite{};
    std::lock_guard<std::mutex> lock(mutex_);
    --writing_;
    cv_.notify_all();
}

void IndexCacheWriter::queue(PendingShardWrite write) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Reservation to queue entry in one step: the wait counts both, so the
    // write is never invisible to it.
    if (reserved_ > 0)
        --reserved_;
    if (stop_) {
        cv_.notify_all();
        return;
    }
    // The queue is the same either way; what differs is who empties it.  With a
    // core to spare a thread takes it; on a one-CPU slice it is drained inline
    // once the burst has published its index -- see drain_if_inline().
    //
    // The one-CPU case used to write here, on the indexing worker, which put
    // serialization and a write() in the middle of the parse loop the user is
    // waiting on: measured at +21 to +28% on a cold launch against the same
    // build with the cache off.  The work is identical on one core; what
    // changes is that it happens after the index is usable rather than before.
    //
    // Queueing it costs no memory worth counting: the SyntaxIndex held here is
    // the same object extra_cache_ already points at.
    if (!inline_drain() && !thread_.joinable()) {
        thread_ = std::thread([this] {
            // Same courtesy the index workers extend: a cache write is the
            // least urgent thing this process does.
            apply_background_thread_nice(10);
            loop();
        });
    }
    queue_.push_back(std::move(write));
    cv_.notify_all();
}

void IndexCacheWriter::loop() {
    for (;;) {
        PendingShardWrite write;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty())
                return;
            write = std::move(queue_.front());
            queue_.pop_front();
            ++writing_;
        }
        perform(std::move(write));
    }
}

void IndexCacheWriter::wait_until_idle() {
    const bool inline_writes = inline_drain();

    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        cv_.wait(lock, [&] {
            if (reserved_ == 0 && queue_.empty() && writing_ == 0)
                return true;
            // With no writer thread behind the queue, waiting for it to empty
            // would be waiting on this thread to empty it.  Wake and do that.
            return inline_writes && !queue_.empty();
        });
        if (!inline_writes || queue_.empty())
            return;
        lock.unlock();
        drain();
        lock.lock();
    }
}

void IndexCacheWriter::stop() {
    // With no writer thread, the queue's only other drain point is the end of a
    // burst.  A process that goes away mid-burst would drop everything queued
    // since the last publish, which costs the next launch a reparse of exactly
    // the files this launch just did.  Write them out instead, before the stop
    // flag closes the queue.
    drain_if_inline();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}
