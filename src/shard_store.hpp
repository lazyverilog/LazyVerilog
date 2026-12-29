#pragma once

#include "syntax_index.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

/// The index shard of one file, as it is held in memory.
struct StoredShard {
    std::string path;
    std::string uri;
    std::shared_ptr<const SyntaxIndex> index;
    /// Read from disk on its own with its own project's inputs, and a whole
    /// file read that way.  A listed file that is `include`d too has a shard
    /// in both maps; when both say this they are the same reading, and only
    /// the one in ShardStore::files() is kept.
    bool own_reading{false};
};

/// The index shards of the project, who `include`s whom among them, and what is to be
/// read again when a file changes.
///
/// It has no lock and no thread: Analyzer::map_mutex_ is held for every call.  A
/// header has to be claimed in the same critical section that commits a shard, and
/// HeaderTextCache's rule — never take its mutex under map_mutex_ — exists precisely
/// to avoid the nested-lock shape that a mutex here would reintroduce.
///
/// The analyzer installs through its put_*_shard_locked(), which count the files
/// that files_unpublished() waits for.
class ShardStore {
  public:
    using Map = std::unordered_map<std::string, StoredShard>;

    /// Of the files of the filelists, by URI.
    const Map& files() const { return files_; }
    /// Shards for `include`d headers, one per header rather than one per
    /// including file.
    ///
    /// A header's declarations are identical no matter
    /// which file pulled it in, so rebuilding them inside every dependent is pure
    /// duplication: 60 modules sharing two large headers measured 7.9 s and
    /// 1.8 GB where the unique work is ~2.0 s.  The first worker to parse a file
    /// that includes a header claims it, builds its shard from a parse of the
    /// header on its own, and every later dependent skips the header entirely.
    /// The warmup gate of the indexer is what makes "every later dependent" mean all
    /// of them rather than whichever ones the scheduler had not started yet.
    ///
    /// Cleared with the claims by a full reindex, so none is served from the
    /// previous configuration.
    const Map& headers() const { return headers_; }
    const StoredShard* file(const std::string& uri) const { return find(files_, uri); }
    const StoredShard* header(const std::string& uri) const { return find(headers_, uri); }
    /// The entries of a shard map in a fixed order.
    ///
    /// Both shard maps are unordered, and every consumer of the snapshots built
    /// from them resolves a name by taking the first match -- so without this
    /// the answer was decided by whichever bucket order the last rehash
    /// produced, and could change on any republish.  Path is the one key that
    /// is unique per shard, already held, and the same from one launch to the
    /// next.  Pointers, so nothing is copied.
    static std::vector<const StoredShard*> sorted_by_path(const Map& shards);

    /// Install, drop or empty the shards of files().  put_file() returns whether the
    /// file had none before.
    [[nodiscard]] bool put_file(const std::string& uri, StoredShard shard);
    void erase_file(const std::string& uri);
    void clear_files();
    /// Install one of headers(), unless files() has the same reading.  Returns whether
    /// it is installed and the header had none before.
    [[nodiscard]] bool put_header(const std::string& uri, StoredShard shard);
    /// Of another generation: drops headers(), and all that is known of headers.
    void clear_headers();

    /// Which of files() `include` @p uri, or null for none: by lookup, as this is asked
    /// at every edit.
    const std::unordered_set<std::string>* includers(const std::string& uri) const;
    /// Changes whenever a file could have started or stopped including another:
    /// a shard with a new `include list, or an open buffer's.  A header with no
    /// includer is looked for again only after it moves.
    uint64_t include_graph_generation() const { return include_graph_generation_; }
    /// An open buffer has another list of `include`s, or none.
    void open_includes_changed() { ++include_graph_generation_; }

    /// Whether @p uri was still free: who claims a header builds its shard.
    bool claim(const std::string& uri) { return claims_.insert(uri).second; }
    bool claimed(const std::string& uri) const { return claims_.contains(uri); }
    void drop_claim(const std::string& uri) { claims_.erase(uri); }
    /// Headers whose shard was built from a parse of the header on its own, so
    /// that shard is the authoritative record of their declarations.  Only those
    /// are safe to hand an open buffer as directives alone; see
    /// header_directives_only() and preload_open_parse_headers().  Cleared with
    /// the claims, so a re-indexed header re-earns its place.
    bool stands_alone(const std::string& uri) const { return standalone_.contains(uri); }
    void set_stands_alone(const std::string& uri) { standalone_.insert(uri); }
    /// Filelist entries whose own parse this generation stood alone (true) or
    /// did not (false), or nothing if it was not parsed in it.  A listed
    /// file another file `include`s is otherwise parsed twice per burst: once
    /// from the queue and once as a claimed header.  With this, an includer
    /// leaves a standalone one to its own shard and skips the standalone parse
    /// of a fragment; see Analyzer::commit_file_shard().
    std::optional<bool> own_parse_stands_alone(const std::string& uri, uint64_t generation) const;
    void set_own_parse_stands_alone(const std::string& uri, uint64_t generation, bool alone) {
        own_parses_[uri] = {generation, alone};
    }

    /// The text of @p uri is another in a buffer: the next file that `include`s it
    /// claims it again.  Its shard stays until the new one is there.
    void reclaim_header(const std::string& uri);
    /// Drop the shard of @p uri as a header and its claim: the next file that
    /// `include`s it builds it again.  Returns whether there was one.
    bool forget_as_header(const std::string& uri);
    struct ReadAgain {
        std::vector<std::string> paths; ///< of the files to parse again
        bool dropped{false};            ///< a shard went
    };
    /// The text of @p uri on disk is another now: every file that `include`s it is to
    /// be read again, and what their trees gave is forgotten.
    ReadAgain read_as_header_again(const std::string& uri);

    /// What came since the last time this was asked, for the next publish.
    struct Changes {
        /// A shard came, went or moved: all are to be gathered.
        bool layout{true};
        /// Those that replaced one in place: uri, and whether it is one of headers().
        std::set<std::pair<std::string, bool>> replaced;
    };
    Changes take_changes() {
        return std::exchange(changes_, Changes{.layout = false, .replaced = {}});
    }
    /// What was taken did not lead to a snapshot.
    void gather_all_again() { changes_.layout = true; }

  private:
    static const StoredShard* find(const Map& map, const std::string& uri) {
        const auto it = map.find(uri);
        return it == map.end() ? nullptr : &it->second;
    }
    /// Record @p next replacing @p previous (null if none) under @p uri in files_ or
    /// (@p header) headers_.  Returns whether it is the first with an index.
    bool note_replaced(const std::string& uri, const StoredShard* previous,
                       const StoredShard& next, bool header);

    Map files_;
    Map headers_;
    /// Which shards `include a given file: header URI -> the URIs of the
    /// entries of `files_` that list it.
    ///
    /// Answering "does anything include this file" used to be a walk of every
    /// shard in the project, comparing against each one's dependency list.
    /// That ran on *every* didChange, from queue_include_dependents_locked(),
    /// under the lock every request handler and index worker contends for --
    /// and for an ordinary .sv file, which nothing includes, it ran to
    /// completion and found nothing every time.  It ran again per changed
    /// header in refresh_changed_extra_files().
    ///
    /// Only entries that `include something appear, so a design of plain
    /// sources costs nothing to keep, and maintaining it is one pass over a
    /// dependency list the caller already holds.
    std::unordered_map<std::string, std::unordered_set<std::string>> includers_;
    uint64_t include_graph_generation_{1};
    std::unordered_set<std::string> claims_;
    std::unordered_set<std::string> standalone_;
    std::unordered_map<std::string, std::pair<uint64_t, bool>> own_parses_;
    Changes changes_;
};
