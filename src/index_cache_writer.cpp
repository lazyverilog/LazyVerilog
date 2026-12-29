#include "index_cache_writer.hpp"
#include "cpu_budget.hpp"
#include <exception>
#include <iostream>

IndexCacheWriter::Reservation::~Reservation() {
    if (count_ == 0)
        return;
    std::lock_guard<std::mutex> lock(writer_->mutex_);
    writer_->reserved_ -= count_;
    writer_->cv_.notify_all();
}

IndexCacheWriter::Reservation IndexCacheWriter::reserve(size_t count) {
    // Called with Analyzer::map_mutex_ held, which fixes the lock order against
    // write_queued(): that one first, then this.
    std::lock_guard<std::mutex> lock(mutex_);
    reserved_ += count;
    return Reservation(*this, count);
}

bool IndexCacheWriter::has_core_to_spare() {
    // On a one-CPU slice there is no other core to move the write to, and a
    // second runnable thread only adds context switches and holds the shard
    // alive while it queues.  Measured on a 5953-shard project: handing writes
    // to a thread is 25% off a cold start with every CPU available and 19%
    // *onto* it with one, and one is the slice a batch-scheduled node grants.
    // So the writer exists exactly when there is somewhere for it to run.
    static const bool use_writer_thread = available_cpu_count() > 1;
    return use_writer_thread;
}

void IndexCacheWriter::write_queued(std::unique_lock<std::mutex>& lock) {
    writing_ = true;
    while (!queue_.empty()) {
        {
            const auto write = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            perform(write);
            // The shard is dropped here, before anybody is told that this is idle:
            // a caller of wait_until_idle() must not see a replaced shard alive.
        }
        lock.lock();
    }
    writing_ = false;
    cv_.notify_all();
}

void IndexCacheWriter::drain_if_inline() {
    std::unique_lock<std::mutex> lock(mutex_);
    // Whoever is writing already does what was queued since, too.
    if (inline_work_waits())
        write_queued(lock);
}

void IndexCacheWriter::perform(const PendingShardWrite& write) const {
    // wait_until_idle() waits for this write, so anything thrown here would park
    // that caller forever -- after taking the process down, since both callers are
    // thread functions (on a one-CPU slice this runs on the indexing worker).  A
    // write that fails is a cache miss next launch, which is what a cache that
    // cannot be written has always meant.
    try {
        perform_(write);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] index cache write failed: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[lazyverilog] index cache write failed\n";
    }
}

void IndexCacheWriter::queue(PendingShardWrite write, Reservation& reservation) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Reservation to queue entry in one step: the wait counts both, so the
    // write is never invisible to it.  Last: if something here throws, the
    // write is still the reservation's, which tells who waits when it ends.
    const auto take_off_reservation = [&] {
        if (reservation.count_ > 0) {
            --reservation.count_;
            --reserved_;
        }
        cv_.notify_all();
    };
    if (stop_) {
        take_off_reservation();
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
    // the same object ShardStore already points at.
    if (own_thread_ && !thread_.joinable()) {
        thread_ = std::thread([this] {
            // Same courtesy the index workers extend: a cache write is the
            // least urgent thing this process does.
            apply_background_thread_nice(10);
            loop();
        });
    }
    queue_.push_back(std::move(write));
    take_off_reservation();
}

void IndexCacheWriter::loop() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
        if (queue_.empty())
            return;
        write_queued(lock);
    }
}

void IndexCacheWriter::wait_until_idle() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        // With no writer thread behind the queue, waiting for it to empty
        // would be waiting on this thread to empty it.  Wake and do that.
        cv_.wait(lock, [&] {
            return (reserved_ == 0 && queue_.empty() && !writing_) || inline_work_waits();
        });
        if (queue_.empty())
            return;
        write_queued(lock);
    }
}

void IndexCacheWriter::stop() {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        // First: what is queued from here on is refused, so nothing comes after the
        // last look at the queue.
        stop_ = true;
        cv_.notify_all();
        // With no writer thread, the queue's only other drain point is the end of a
        // burst.  A process that goes away mid-burst would drop everything queued
        // since the last publish, which costs the next launch a reparse of exactly
        // the files this launch just did.  Write them out instead.
        if (!own_thread_) {
            cv_.wait(lock, [&] { return !writing_; });
            write_queued(lock);
        }
    }
    if (thread_.joinable())
        thread_.join();
}
