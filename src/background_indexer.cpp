#include "background_indexer.hpp"

#include "cpu_budget.hpp"
#include "string_utils.hpp"
#include <algorithm>

namespace {
constexpr unsigned kMaxBackgroundIndexThreads = 8;
} // namespace

BackgroundIndexer::Next BackgroundIndexer::next(std::unique_lock<std::mutex>& lock, Turn& turn) {
    cv_.wait(lock, [&] {
        return stop_.load() || !pending_.empty() || publish_requested_ || expansion_requested_;
    });
    if (stop_.load())
        return Next::Again;

    if (publish_requested_ && pending_.empty()) {
        if (!publish_due(lock))
            return Next::Again;
        publish_requested_ = false;
        ++building_;
        return Next::Publish;
    }
    if (expansion_requested_ && pending_.empty()) {
        // Counted as building, for a waiter to find it done.
        expansion_requested_ = false;
        ++building_;
        return Next::ExpandNames;
    }

    // Cache-preload gate.  One worker asks the on-disk cache which
    // files are unchanged and installs their shards; the rest wait,
    // because a worker that starts parsing a file the preload was about
    // to satisfy has already spent what the cache exists to save.
    if (preload_ && preload_generation_ != generation_) {
        if (preload_running_) {
            cv_.wait(lock, [&] {
                return stop_.load() || !preload_running_ || preload_generation_ == generation_;
            });
            return Next::Again;
        }
        preload_running_ = true;
        return Next::Preload;
    }
    if (!pass_warmup_gate(lock, turn))
        return Next::Again;

    turn.path = std::move(pending_.front());
    pending_.pop_front();
    // Drop membership before parsing, not after committing: an edit that
    // lands while this parse is in flight must be able to re-queue the
    // file rather than be swallowed as a duplicate.
    pending_set_.erase(turn.path);
    turn.path = normalize_filesystem_path(turn.path).string();
    active_.push_back(turn.path);
    turn.counted_active = true;
    turn.generation = generation_;
    return Next::File;
}

bool BackgroundIndexer::publish_due(std::unique_lock<std::mutex>& lock) {
    if (publish_due_time_ > Clock::now()) {
        const auto due = publish_due_time_; // read unlocked while waiting
        cv_.wait_until(lock, due, [&] {
            return stop_.load() || !pending_.empty() || publish_due_time_ <= Clock::now();
        });
        return false;
    }
    return true;
}

bool BackgroundIndexer::pass_warmup_gate(std::unique_lock<std::mutex>& lock, Turn& turn) {
    // Warmup gate: one worker takes the first file of a burst alone, so
    // whatever it `include`s has a shard and a directives-only
    // projection before the rest of the queue is released.  Without it
    // the number of files that re-parse the whole header is whatever the
    // scheduler allows -- measured on a 4-core box as 1 file on a
    // single-core slice, 9-12 idle and 35 of 60 under load.
    //
    // The cost is bounded at exactly one file: a worker never waits for
    // a second one, so a project whose first file `include`s nothing
    // pays one file's parse of lost parallelism and no more.  On a
    // single-worker slice -- the HPC target -- there is nothing to gate
    // and the wait is never entered.
    if (warmup_generation_ != generation_) {
        if (warmup_running_) {
            cv_.wait(lock, [&] {
                return stop_.load() || !warmup_running_ || warmup_generation_ == generation_;
            });
            return false;
        }
        warmup_running_ = true;
        turn.warmup_owner = true;
    }
    return true;
}

void BackgroundIndexer::end_building() {
    --building_;
    cv_.notify_all();
}

void BackgroundIndexer::end_preload(uint64_t generation) {
    preload_running_ = false;
    preload_generation_ = generation;
    cv_.notify_all();
}

void BackgroundIndexer::finish(Turn& turn) {
    release_warmup(turn);
    release_active(turn);
    cv_.notify_all();
}

void BackgroundIndexer::release_active(Turn& turn) {
    if (!turn.counted_active)
        return;
    turn.counted_active = false;
    active_.erase(std::find(active_.begin(), active_.end(), turn.path));
    // ProjectIndex is an immutable view derived from per-file shards.
    // Do not publish after every single file while the initial .f cache
    // is warming: that would repeatedly notify downstream features for
    // partially warmed snapshots.  Request one debounced publish only
    // after the queue drains so [design].project_index_publish_debounce_ms
    // applies consistently to disk-backed reindex and live edit paths.
    // With several workers draining the queue, "drained" also requires
    // that no sibling worker is still parsing a file.  Decided here,
    // however this file ended: the last one may be one that is not there.
    if (pending_.empty() && active_.empty())
        request_publish();
}

void BackgroundIndexer::release_warmup(Turn& turn) {
    if (!turn.warmup_owner)
        return;
    turn.warmup_owner = false;
    warmup_running_ = false;
    warmup_generation_ = turn.generation;
}

void BackgroundIndexer::queue(std::string path, bool front) {
    if (!pending_set_.insert(path).second)
        return;
    if (front)
        pending_.push_front(std::move(path));
    else
        pending_.push_back(std::move(path));
}

bool BackgroundIndexer::unqueue(const std::string& path) {
    if (pending_set_.erase(path) == 0)
        return false;
    std::erase(pending_, path);
    return true;
}

void BackgroundIndexer::unqueue(const std::vector<std::string>& paths) {
    for (const auto& path : paths)
        pending_set_.erase(path);
    // Rebuild the queue from what is left rather than erasing from the middle
    // of a deque once per hit.
    std::deque<std::string> remaining;
    for (auto& path : pending_) {
        if (pending_set_.count(path))
            remaining.push_back(std::move(path));
    }
    pending_ = std::move(remaining);
}

void BackgroundIndexer::wake() {
    // Those that wait are told in any case.
    cv_.notify_all();
    // Not once request_stop() was called: nothing would join it.
    if (stop_.load())
        return;

    // Project indexing is CPU-bound and embarrassingly parallel: every
    // configured file is parsed and indexed from its own SourceManager, and an
    // include-heavy design re-preprocesses the same headers once per file.  A
    // single worker made a cold start scale linearly with the filelist, so fan
    // the queue out over a small pool.
    //
    // available_cpu_count() reports the slice this process may actually use
    // rather than the size of the machine, which matters on batch-scheduled and
    // containerised nodes.  It is sampled once: re-reading it per schedule would
    // make the pool size depend on when indexing happened to be triggered.
    static const unsigned cpu_budget =
        std::clamp(available_cpu_count(), 1u, kMaxBackgroundIndexThreads);

    // Never spawn more workers than there is queued work.  Closing one buffer
    // queues a single reparse and should not start a whole pool.  The pool only
    // ever grows, so a later full reindex still reaches the CPU budget.
    const auto queued = std::max<size_t>(pending_.size(), 1);
    const auto desired = static_cast<size_t>(std::min<size_t>(cpu_budget, queued));
    if (workers_.size() >= desired)
        return;

    workers_.reserve(desired);
    while (workers_.size() < desired)
        workers_.emplace_back(worker_);
}

void BackgroundIndexer::restart() {
    ++generation_;
    pending_.clear();
    pending_set_.clear();
    // This burst carries the whole filelist, so its preload is in a position to
    // say which shards are still referenced.  Only such a burst may sweep the
    // shard directory; see full_reindex_generation_.
    full_reindex_generation_ = generation_;
}

void BackgroundIndexer::request_publish() {
    publish_requested_ = true;
    publish_due_time_ =
        Clock::now() + std::chrono::milliseconds(readers_ > 0 ? 0 : publish_debounce_ms_);
    wake();
}

void BackgroundIndexer::publish_now() {
    if (!publish_requested_)
        return;
    publish_due_time_ = Clock::now();
    cv_.notify_all();
}

void BackgroundIndexer::request_expansion() {
    expansion_requested_ = true;
    wake();
}

bool BackgroundIndexer::busy() const {
    return !pending_.empty() || !active_.empty() || publish_requested_ || expansion_requested_ ||
           building_ != 0;
}

void BackgroundIndexer::request_stop() {
    stop_.store(true);
    cv_.notify_all();
}

void BackgroundIndexer::join() {
    for (auto& worker : workers_)
        worker.join();
}
