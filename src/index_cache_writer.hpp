#pragma once

#include "include_resolution.hpp"
#include "index_cache.hpp"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

/// One shard to store, or a sweep.
struct PendingShardWrite {
    /// No shard to write: a request to sweep the cache directory, which the
    /// preload queues once per burst.  A launch that reuses everything
    /// writes nothing, and that is exactly the launch a stale shard
    /// survives -- so the sweep cannot hang off a write.
    bool prune_only{false};
    std::string uri;
    std::shared_ptr<const SyntaxIndex> index;
    std::vector<IncludeResolution> include_resolutions;
    /// Files the shard was built from besides the ones it includes: for a
    /// header derived from its includer's tree, the includer and every
    /// file that tree read.
    std::vector<std::string> extra_dependency_uris;
    bool stands_alone{false};
    /// A header shard is stored apart from the file's own; see ShardRole.
    IndexCache::ShardRole role{IndexCache::ShardRole::Own};
    /// ParseInputs::config_digest of the parse the shard is from; of a
    /// header shard, the includer's.  Taken with the parse and never looked
    /// up again: a reload changes the inputs before it starts a new burst.
    IndexCache::Digest config;
    uint64_t generation{0};
    /// Files the preload knows are on disk, for prune_only entries: their
    /// shards are skipped by name instead of opened to read one back.
    std::unordered_set<std::string> live_uris;
};

/// Shard writes, drained by one dedicated thread.  Has a lock of its own, which is
/// taken after Analyzer::map_mutex_ and never held while a write is done.
///
/// A cache write is an optimization for the *next* launch, so it must never
/// delay this one.  Done inline in the worker it did exactly that: on a
/// 5953-shard project the serializing and writing of 116 MB sat between the
/// last parse and the publish, and cost 44% of a cold start.  Workers now
/// hand the finished shard over -- a shared_ptr and two strings -- and go
/// back to parsing.
class IndexCacheWriter {
  public:
    /// Writes that will be queued, and that wait_until_idle() waits for until they
    /// are: each queue() takes one off, and those that never come end with this.
    class Reservation {
      public:
        Reservation() = default;
        Reservation(Reservation&& other) noexcept
            : writer_(std::exchange(other.writer_, nullptr)),
              count_(std::exchange(other.count_, 0)) {}
        Reservation& operator=(Reservation&& other) noexcept {
            std::swap(writer_, other.writer_);
            std::swap(count_, other.count_);
            return *this;
        }
        ~Reservation();

      private:
        friend class IndexCacheWriter;
        Reservation(IndexCacheWriter& writer, size_t count) : writer_(&writer), count_(count) {}
        IndexCacheWriter* writer_{nullptr};
        size_t count_{0};
    };

    /// @p perform does one write, without the lock.  It decides whether the write is
    /// still wanted: a shard of an old burst is not.
    /// @p own_thread: whether a thread does the writes; see has_core_to_spare().
    explicit IndexCacheWriter(std::function<void(const PendingShardWrite&)> perform,
                              bool own_thread = has_core_to_spare())
        : perform_(std::move(perform)), own_thread_(own_thread) {}

    /// Says that @p count writes will be queued; see `reserved_`.
    [[nodiscard]] Reservation reserve(size_t count);
    /// @p reservation: what this write was announced with.
    void queue(PendingShardWrite write, Reservation& reservation);
    /// Perform every queued shard write on the calling thread, when there is no writer
    /// thread, which is the one-CPU case: see queue().  Called once a burst has
    /// published its index.
    void drain_if_inline();
    /// Block until every write that is reserved or queued is done.
    void wait_until_idle();
    /// Takes nothing more, does what is queued and joins the thread.
    void stop();

  private:
    static bool has_core_to_spare();
    void loop();
    /// Whether the caller, with @p lock, is to call write_queued().
    bool inline_work_waits() const { return !own_thread_ && !writing_ && !queue_.empty(); }
    /// Does the queued writes until there are none.  Called and returns with @p lock,
    /// which is released for each write, and only while nobody else is `writing_`.
    void write_queued(std::unique_lock<std::mutex>& lock);
    void perform(const PendingShardWrite& write) const;

    const std::function<void(const PendingShardWrite&)> perform_;
    const bool own_thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<PendingShardWrite> queue_;
    std::thread thread_;
    bool stop_{false};
    /// Whether somebody is in write_queued().  One at a time: with no writer thread
    /// the indexing worker and whoever waits both come to write, and a sweep must not
    /// run beside a write.
    bool writing_{false};
    /// Shards a worker has committed and will hand over, but has not yet.
    ///
    /// A worker finishes a file inside map_mutex_ -- decrementing the active
    /// count and waking wait_for_background_index_idle() -- and only then, with
    /// the lock released, queues that file's shards.  Without this counter the
    /// two waits in sequence are not a barrier: the first returns as the last
    /// worker leaves the lock, and the second looks at a queue the worker has
    /// not reached yet, finds it empty, and reports the cache flushed.  The
    /// reservation is taken while the worker still holds map_mutex_, so
    /// "drained" cannot be observed in between.
    size_t reserved_{0};
};
