#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

/// Which files are to be indexed, whose turn it is, when the index is to be published,
/// and the threads that do it.  What is done in a turn is the analyzer's.
///
/// It has no lock of its own: Analyzer::map_mutex_, which also protects the
/// foreground document shards, is held for every call but stopping() and join().  A
/// worker takes a turn, releases the mutex while slang parses the file, then
/// reacquires it only to commit the result.  This keeps the LSP request path from
/// blocking behind a full .f parse.
class BackgroundIndexer {
  public:
    using Clock = std::chrono::steady_clock;

    /// @p worker is what each thread runs: a loop over next() until stopping().
    /// @p readers counts the requests that wait for the index: while there are any,
    /// a publish is not debounced.
    BackgroundIndexer(std::function<void()> worker, const std::atomic<int>& readers)
        : worker_(std::move(worker)), readers_(readers) {}

    /// One file taken off the queue by a worker, and what is owed for it.
    struct Turn {
        std::string path; ///< to stay as it is until finish()
        uint64_t generation = 0;
        /// Whether something is still owed; see finish().
        bool owes_release() const { return warmup_owner || counted_active; }

      private:
        friend class BackgroundIndexer;
        /// Whether this worker took the burst's warmup file; see
        /// `warmup_generation_`.
        bool warmup_owner = false;
        /// Whether this worker's file is still in `active_`.
        bool counted_active = false;
    };

    /// What a worker is to do.
    enum class Next {
        Again,       ///< nothing: ask again, unless stopping()
        File,        ///< read the file of the turn, then finish() it
        Publish,     ///< publish the index, then end_building()
        ExpandNames, ///< what request_expansion() asked for, then end_building()
        Preload,     ///< ask the on-disk cache, then end_preload()
    };
    /// Waits, with @p lock, until there is something.  Returns locked.
    Next next(std::unique_lock<std::mutex>& lock, Turn& turn);
    void end_building();
    /// @p generation: the one the preload was begun in.
    void end_preload(uint64_t generation);
    /// Both releases, and the wake.
    void finish(Turn& turn);
    /// Give the active-file count back, at most once.  Paired with the
    /// warmup release rather than folded into it: the shard-write reservation
    /// of commit_header_shards() has to be countable *before* the decrement's
    /// wake, so the two do not always happen at the same point.
    void release_active(Turn& turn);
    /// Release the warmup gate.  Must run on every path that ends a turn,
    /// or the workers waiting in pass_warmup_gate() never wake.  Recording this
    /// worker's own generation rather than the current one is deliberate: if the
    /// generation moved on while this file was parsing, the gate stays armed for
    /// the new burst.
    void release_warmup(Turn& turn);

    /// Append @p path to the queue unless it is already waiting.
    /// @p front puts it ahead of the cold-start filelist backlog, which is what
    /// edit-driven refreshes want.
    void queue(std::string path, bool front);
    /// Takes files off the queue again.  The first says whether it was there.
    bool unqueue(const std::string& path);
    void unqueue(const std::vector<std::string>& paths);
    /// Starts the threads that what is queued needs, and wakes them.
    void wake();
    /// Changes whenever what a parse read may be another now.  A result is committed
    /// only in the generation its turn began in.
    uint64_t generation() const { return generation_; }
    void new_generation() { ++generation_; }
    /// A new generation, with an empty queue that the whole filelist is to go into.
    void restart();
    uint64_t full_reindex_generation() const { return full_reindex_generation_; }
    /// Whether there is an on-disk cache to ask at the start of a burst.
    void set_preload(bool preload) { preload_ = preload; }

    void request_publish();
    /// One that is requested is not to wait any longer.
    void publish_now();
    void set_publish_debounce_ms(int debounce_ms) { publish_debounce_ms_ = debounce_ms; }
    /// Expand::Known left files out; see Analyzer::project_names().
    void request_expansion();

    const std::deque<std::string>& queued() const { return pending_; }
    const std::vector<std::string>& active() const { return active_; }
    /// Whether anything is queued, being read, or requested and not yet done.
    bool busy() const;
    /// For who waits until busy() ends, or for what the analyzer adds to it: that is
    /// told with notify().
    template <typename Done> void wait(std::unique_lock<std::mutex>& lock, const Done& done) {
        cv_.wait(lock, done);
    }
    std::cv_status wait_until(std::unique_lock<std::mutex>& lock, Clock::time_point deadline) {
        return cv_.wait_until(lock, deadline);
    }
    void notify() { cv_.notify_all(); }

    /// No thread is started from here on, and next() returns.
    void request_stop();
    bool stopping() const { return stop_.load(); }
    /// Called without the lock, after request_stop().
    void join();

  private:
    /// Whether the publish that is requested is due; if not, waits for it.
    bool publish_due(std::unique_lock<std::mutex>& lock);
    /// Whether the worker may go on to take a file; if not, it is to look again.
    bool pass_warmup_gate(std::unique_lock<std::mutex>& lock, Turn& turn);

    const std::function<void()> worker_;
    const std::atomic<int>& readers_;
    std::condition_variable_any cv_;
    std::deque<std::string> pending_;
    // Membership mirror for pending_.  Include fanout queues
    // one entry per dependent file per commit, so editing a widely included
    // header would otherwise append the same path once per keystroke.  A path
    // leaves the set when a worker pops it, so an edit that lands mid-parse
    // still re-queues the file.
    std::unordered_set<std::string> pending_set_;
    // The files the workers are parsing now, one entry per worker: a file
    // queued again meanwhile can be here twice.
    std::vector<std::string> active_;
    bool publish_requested_{false};
    Clock::time_point publish_due_time_{};
    int publish_debounce_ms_{0};
    bool expansion_requested_{false};
    // Publishes building their snapshot with map_mutex_ released; idle waits
    // for them, so a waiter reads the snapshot they install and no longer
    // finds the one it replaced alive.
    int building_{0};
    uint64_t generation_{0};
    // Cold-burst warmup gate.
    //
    // A shared header is only discovered by parsing a file that `include`s it,
    // and its directives-only projection is only installed once its own shard
    // exists (see build_header_shards).  Every worker that starts a file before
    // that lands re-parses the whole header, so how much the projection saves is
    // decided by how many files slip through that window -- a scheduling race,
    // not a bound.  Letting one worker take the first file of a burst by itself
    // closes the window: the others wait exactly the time they would otherwise
    // have spent each re-reading the same header.
    //
    // Keyed by generation rather than a flag, so the gate re-arms wherever the
    // generation is bumped.  That is what a changed header needs: it drops the
    // header's shard and re-queues every includer, so the projection has to be
    // rebuilt before that fan-out is released.
    uint64_t warmup_generation_{std::numeric_limits<uint64_t>::max()};
    bool warmup_running_{false};
    // Cache-preload gate, ahead of the warmup gate and shaped the same way.
    //
    // A burst first asks the on-disk cache which of its files are unchanged
    // since the last launch, installs those shards, and drops them from the
    // queue; only what is left is parsed.  One worker does it while the others
    // wait, for the same reason the warmup gate exists -- a worker that starts
    // parsing a file the preload was about to satisfy has already paid the cost
    // the cache is there to avoid.
    //
    // Keyed by generation, so a config reload re-runs it: new defines or
    // include directories change what every shard's key hashes to.
    uint64_t preload_generation_{std::numeric_limits<uint64_t>::max()};
    bool preload_running_{false};
    bool preload_{false};
    // The generation of the last burst that queued the *whole* filelist.
    //
    // Only such a burst can say which shards are live: its preload walks every
    // configured file, so a shard the sweep does not see named is genuinely
    // unreferenced.  An incremental burst -- the one or two includers an edited
    // header re-queues -- knows about those files and nothing else, so its
    // "live" set is two entries out of thousands and a sweep run against it
    // reads and stats every other shard in the directory to prove it should
    // keep them.  That is one full directory sweep per keystroke on a shared
    // header; see Analyzer::preload_cached_shards().
    uint64_t full_reindex_generation_{std::numeric_limits<uint64_t>::max()};
    std::vector<std::thread> workers_;
    std::atomic<bool> stop_{false};
};
