#pragma once

#include "include_resolution.hpp"
#include "project_root.hpp"
#include "syntax_index.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// On-disk cache of per-file `SyntaxIndex` shards.
///
/// Every launch otherwise reparses a project that has not changed.  The parse
/// is the cost: on a UVM design, preprocessing `uvm_macros.svh` once per file,
/// expanding its macros, and walking the expansion is work no amount of
/// in-process sharing can remove, because `include` semantics make it
/// genuinely per-file.  What *can* be removed is doing it again on the next
/// launch.
///
/// The model follows clangd's background index (`clang-tools-extra/clangd/
/// index/Background.cpp`), including the decision that matters most here:
///
///   * a shard is keyed on the **content digest** of the file it was built
///     from, never on mtime.  On the shared filesystems this server is aimed
///     at, mtime is the one input you cannot trust — clock skew between nodes,
///     NFS attribute caching, and a fresh checkout or rsync resetting stamps
///     all produce both false hits and false misses.  Hashing costs one read
///     of a file that is about to be read anyway;
///   * every header the parse pulled in is keyed the same way, so editing a
///     shared header invalidates exactly its includers;
///   * a stale or unreadable shard is never an error.  It is a miss, and a
///     miss is the behaviour this server had before the cache existed.
class IndexCache {
public:
    /// Which of a file's two indexes a shard holds.  One URI can have both in
    /// one burst, and they differ:
    ///
    ///     pkg.sv     `define FN(n) function void n(); endfunction
    ///                package p; `include "frag.sv" endpackage
    ///     frag.sv    typedef enum {RED} c_t;  `FN(f)      (also in the filelist)
    ///
    /// frag.sv's own parse knows no `FN` and no package, so its own shard has
    /// `c_t` at file scope; the shard built for pkg.sv's `include` has `c_t`
    /// and `f` in package `p`.  The index keeps both.  Stored under one name,
    /// the second write replaced the first, and a warm launch served what was
    /// left in both roles: answers a cold launch gave were gone after a
    /// restart.  So each role has a file of its own.
    enum class ShardRole : uint8_t {
        /// A filelist entry's own parse, with its own project's inputs.
        Own,
        /// The shard a file gets as an `include`d header, built for an
        /// includer with that includer's inputs -- parsed on its own when it
        /// stands alone, derived from the includer's tree when it does not.
        /// Keyed on the includer's config, which is what the parse read, and
        /// one file per config: two projects that include one header with
        /// other defines each keep theirs, where one file let each launch
        /// replace the other's and parse its includers again.
        Header,
    };

    /// 128-bit content digest.  Two independent 64-bit streams rather than one:
    /// a project has O(10^4) files and O(10^9) launches over its life, and a
    /// silent collision here serves a wrong index with no way for the user to
    /// tell.  The extra 8 bytes per shard buy that away entirely.
    struct Digest {
        uint64_t lo{0};
        uint64_t hi{0};
        constexpr bool operator==(const Digest&) const = default;
        constexpr bool empty() const { return lo == 0 && hi == 0; }
        /// Both halves as hex, for use as a map key.
        std::string hex() const;
    };

    /// What a stored shard was built from.  A shard is usable only when every
    /// one of these still matches the working tree.
    struct Key {
        /// URI of the file this shard indexes.
        ///
        /// The shard is named from a hash of it, which is one-way, so without
        /// this a sweep cannot tell which file a shard belongs to -- and a
        /// shard whose file no longer exists is the one thing that makes this
        /// directory grow without bound.  Set by store().
        std::string uri;
        /// Bytes of the file the shard indexes.
        Digest content;
        /// Defines and include directories, which change what a parse means
        /// without changing any file.
        Digest config;
        /// Every file the parse pulled in through `include`, and what it
        /// hashed to.  Stored as normalized file:// URIs, matching
        /// SyntaxIndex::include_dependencies.
        std::vector<std::pair<std::string, Digest>> dependencies;
        /// How each `include` in this file resolved.  Digests answer "did the
        /// file I read change"; this answers "would I read the same file", and
        /// nothing else in the key can: creating a header that satisfies an
        /// `include` for the first time, or shadowing one from a directory
        /// earlier in the search order, changes no file anyone hashed.  See
        /// IncludeResolution.
        std::vector<IncludeResolution> include_resolutions;
    };

    struct Loaded {
        SyntaxIndex index;
        Key key;
        /// Whether this shard came from parsing the file on its own.  Only
        /// meaningful for an `include`d header, where it decides whether the
        /// rest of a burst may be served the header's directives alone.  A
        /// restored shard that forgot this would still be correct, but every
        /// open buffer including the header would go back to re-reading it
        /// whole on each keystroke -- see build_header_shards().
        bool stands_alone{false};
    };

    static Digest digest_bytes(std::string_view bytes);
    /// Digest of a buffer slang loaded, which is the file plus a terminator.
    ///
    /// SourceManager appends a '\0' to every buffer it reads or is handed, so
    /// hashing getSourceText() directly never equals digest_file() of the same
    /// file -- and a shard keyed that way can never be reused.  The one trailing
    /// terminator comes off; a source file that genuinely ends in a NUL byte is
    /// left to hash differently and simply never hit, which is a miss and not a
    /// wrong answer.
    static Digest digest_source_buffer(std::string_view buffer);
    /// Digest of a file's contents, or nullopt when it cannot be read.  An
    /// unreadable file is deliberately not a zero digest: that would compare
    /// equal to another unreadable file and turn two different misses into a
    /// hit.
    static std::optional<Digest> digest_file(const std::filesystem::path& path);
    static Digest config_digest(const std::vector<std::string>& defines,
                                const std::vector<std::filesystem::path>& include_dirs);

    /// Open (creating if needed) the cache for @p project_root, or nullopt when
    /// the directory cannot be created — a read-only checkout is a normal
    /// condition, not a failure, and the server runs uncached.
    static std::optional<IndexCache> open(const std::filesystem::path& project_root);

    /// Open the cache for files that belong to no project, under the user's own
    /// cache directory (`user_cache_directory()/lazyverilog/index`).
    ///
    /// clangd's fallback, and for its reason: a file with no config above it
    /// still deserves a warm second launch, but writing `.cache/` beside
    /// whatever file was opened litters directories the user never pointed at —
    /// and on a one-file-in-/tmp session, somewhere they will never look for it
    /// again.  No `.gitignore` is written here: nothing in the user's cache
    /// directory is inside a repository.
    static std::optional<IndexCache> open_fallback();

    /// Open the cache for the implicit project at @p root:
    /// `user_cache_directory()/lazyverilog/i/<16 hex of the root>`, with the
    /// root's path in a `root.txt` beside the shards for a human.  An implicit
    /// project is a tree the user never configured, so nothing is written into
    /// it; and one directory per root is what lets the server delete exactly
    /// that root's shards once a lazyverilog.toml takes it over.  Short names,
    /// because Windows paths stop at 260 characters.
    static std::optional<IndexCache> open_implicit(const std::filesystem::path& root);
    /// Where open_implicit() keeps @p root's shards, or nullopt with no user cache.
    static std::optional<std::filesystem::path>
    implicit_directory_for(const std::filesystem::path& root);

    /// Directory shards live in: `<project_root>/.cache/lazyverilog/index`.
    /// Mirrors clangd's `<project_root>/.cache/clangd/index`, including the
    /// `.gitignore` written beside them.
    static std::filesystem::path directory_for(const std::filesystem::path& project_root);

    /// Read the shard stored for @p uri.  Returns nullopt when there is none,
    /// when it was written by a different format version, or when it is
    /// truncated or corrupt.  Validating the returned key against the working
    /// tree is the caller's job: it can memoize digests across shards, and a
    /// header shared by hundreds of files must not be hashed once per shard.
    ///
    /// A Header shard is found by the config it was parsed with (@p config,
    /// the includer's); an Own shard ignores it.
    std::optional<Loaded> load(std::string_view uri, ShardRole role,
                               const Digest& config) const;
    std::optional<Loaded> load(std::string_view uri) const {
        return load(uri, ShardRole::Own, Digest{});
    }

    /// Write @p index for @p uri.  Written to a temporary and renamed, so a
    /// reader either sees the previous shard or this one, never a half-written
    /// file, and two workers racing on the same shard cannot interleave.
    /// Failures are silent by design; a cache that cannot be written is a
    /// cache that misses.  A Header shard is named from @p key's config.
    void store(std::string_view uri, const Key& key, const SyntaxIndex& index,
               bool stands_alone = false, ShardRole role = ShardRole::Own) const;

    /// Delete every shard whose source file no longer exists, and every shard
    /// this build's format cannot read.
    ///
    /// Shards are named from the file's URI, so an edit rewrites one in place
    /// and the directory only grows when a file is deleted or renamed.  Nothing
    /// else is removed: a file that is merely out of the project today is
    /// legitimately reusable when it comes back.  Returns how many it removed.
    ///
    /// @param live_uris  files the caller already knows are there -- the
    ///        project's own list and the headers it validated.  Their shards
    ///        are skipped by name, which on an unchanged project is every one
    ///        of them: without it the sweep opens all of them to read back a
    ///        URI it was in a position to derive.  Passing a URI that is *not*
    ///        live only keeps a shard that could have gone.
    ///
    /// A live file's Header shards of other configs are kept too -- another
    /// project may be the one that reads them -- but only the
    /// kHeaderConfigsKept most recently written, so a define that keeps
    /// changing does not grow the directory without bound.
    ///
    /// Reads only the header of the shards it does look at, not the body.
    size_t prune_missing_sources(const std::unordered_set<std::string>& live_uris = {}) const;

    const std::filesystem::path& directory() const { return directory_; }

private:
    explicit IndexCache(std::filesystem::path directory) : directory_(std::move(directory)) {}
    std::filesystem::path shard_path(std::string_view uri, ShardRole role,
                                     const Digest& config) const;
    /// A Header shard's name up to its config: the same for every config.
    std::string header_shard_prefix(std::string_view uri) const;

    std::filesystem::path directory_;
};

/// Picks the shard directory for each file, so one index can serve files from
/// several projects at once.
///
/// This is clangd's `DiskBackedIndexStorageManager`: one background index, but
/// storage chosen per file from that file's own project —
///
///     llvm::SmallString<128> StorageDir(FallbackDir);
///     if (auto PI = GetProjectInfo(File)) {
///       StorageDir = PI->SourceRoot;
///       llvm::sys::path::append(StorageDir, ".cache", "clangd", "index");
///     }
///
/// Keeping the *storage* per file rather than the *indexer* is what makes
/// multi-project support cheap: a second project adds a directory, not another
/// set of worker threads, another source manager and another copy of the
/// project index.
///
/// Thread-safe.  Index workers resolve and store shards concurrently.
class IndexCacheStorage {
public:
    /// @p resolver decides each file's project.  Shared because the server
    /// resolves the same files for config lookups.
    explicit IndexCacheStorage(std::shared_ptr<const ProjectRootResolver> resolver);

    /// Storage that puts every file's shards under @p project_root, whatever
    /// the file's own ancestors hold.
    ///
    /// For callers that already know the project because they were told it:
    /// `index-bench --cache-root`, and tests that build a tree without writing
    /// a config into it.  Unlike ProjectRootResolver::set_forced_root(), no
    /// marker file is required — the caller naming a directory outright is the
    /// authority here, not a search.
    static std::shared_ptr<IndexCacheStorage> for_root(std::filesystem::path project_root);

    /// Cache @p uri's shard belongs in, or nullptr when none could be opened.
    ///
    /// The returned cache is owned by this object and stays valid for its
    /// lifetime: entries are added, never replaced or removed, so a pointer
    /// handed to a worker cannot dangle under it.
    const IndexCache* for_uri(std::string_view uri) const;

    /// Every cache opened so far.  The sweep runs over each of them, and a test
    /// that wants to know where a shard landed asks here.
    std::vector<const IndexCache*> opened() const;

private:
    /// Key for the fallback cache, which no project root can collide with:
    /// project roots are absolute paths and this is not one.
    static constexpr const char* kFallbackKey = "<fallback>";

    std::shared_ptr<const ProjectRootResolver> resolver_;
    /// Set by for_root(): every file answers with this root and no walk runs.
    std::optional<std::filesystem::path> fixed_root_;
    mutable std::mutex mutex_;
    /// Stable addresses: a worker holds the pointer across a parse, and
    /// rehashing a map of values would move what it holds.  nullopt records a
    /// directory that could not be created, so a read-only project is not
    /// retried once per file.
    mutable std::unordered_map<std::string, std::unique_ptr<std::optional<IndexCache>>>
        caches_;
};

/// Serialize / deserialize without touching the filesystem.  Exposed for tests,
/// which round-trip a hand-built index rather than a parsed one.
std::string serialize_index_shard(const IndexCache::Key& key, const SyntaxIndex& index,
                                  bool stands_alone = false);
std::optional<IndexCache::Loaded> deserialize_index_shard(std::string_view bytes);
