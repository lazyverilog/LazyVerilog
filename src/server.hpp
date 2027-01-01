#pragma once
#include "analyzer.hpp"
#include "config.hpp"
#include "cancelled_requests.hpp"
#include "edit_watermark.hpp"
#include "implicit_project.hpp"
#include "index_cache.hpp"
#include "project_root.hpp"
#include "thread.hpp"
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Forward declarations to avoid pulling in LspCpp headers here
class RemoteEndPoint;
class BackgroundCompiler;

class LazyVerilogServer {
  public:
    /// @p implicit_mode is the `--implicit-project=` flag; the client's
    /// `initializationOptions` override it.
    explicit LazyVerilogServer(ImplicitProjectMode implicit_mode = ImplicitProjectMode::Auto);
    ~LazyVerilogServer();

    /// Block until server exits (stdin closed or exit notification received).
    void run();

  private:
    void register_handlers();
    /// Move @p method's handler off the thread that reads messages.
    ///
    /// clangd's shape: one thread reads and dispatches, so notifications stay in
    /// the order they arrived and a document update is applied before anything
    /// behind it; the *work* of a read-only request is handed to a pool, and the
    /// reply goes back from whichever thread finished it, serialized by the
    /// transport's own send mutex.  See `ClangdLSPServer::MessageHandler` and
    /// its `ReplyOnce`.
    ///
    /// Only for requests that are pure functions of an immutable document
    /// snapshot.  Anything that mutates server state, or whose order relative to
    /// a notification matters, stays on the dispatch thread.
    void answer_off_the_dispatch_thread(const char* method);
    /// Wrap the transport's per-method JSON converters so a request whose
    /// params do not fit their fields is still answered.  See the comment at
    /// the definition; must run after every handler is registered, because the
    /// converters are what registering one installs.
    void harden_request_parsing();
    void publish_diagnostics(const std::string& uri);
    void clear_published_diagnostics_for_owner(const std::string& owner_uri);
    /// The diagnostic of the lazyverilog.toml at @p uri; null takes it down.
    void publish_config_diagnostic(const std::string& uri, const ConfigWarning* warning);
    /// Says what is wrong with each known project's lazyverilog.toml, once per
    /// problem, and takes down what no longer is.  After every fold and reload,
    /// so it does not matter which notification led there.
    void report_config_warnings();
    void request_inlay_hint_refresh();
    /// One refresh once the parse queue goes idle (at once if it already is);
    /// any number of calls before then share it.
    void schedule_inlay_hint_refresh();
    /// Whether any open project asks for semantic compilation.
    bool any_project_compiles() const;
    /// @p uri's semantic diagnostics, or none when @p config -- that file's own,
    /// never the session's -- does not ask for compilation.
    ///
    /// `[compilation]` is per project, so every consumer has to gate on the
    /// asking file's answer.  Spelled at the call sites instead, it drifted the
    /// first time it changed: one of the two was left reading a session-wide
    /// config while the other moved to the file's, two lines apart.
    std::vector<ParseDiagInfo> semantic_diagnostics_for(const std::string& uri,
                                                        const Config& config) const;
    void configure_background_compiler();
    void schedule_background_compilation();

    /// Decides which project any file belongs to, and therefore which config it
    /// is served with and where its shards live.  Shared with the storage the
    /// analyzer holds, so both answer from one cache of one walk.
    std::shared_ptr<ProjectRootResolver> root_resolver_ =
        std::make_shared<ProjectRootResolver>();

    /// One storage for the session, not one per call.
    ///
    /// This used to be an accessor that built a fresh `IndexCacheStorage` on
    /// every invocation, and `apply_project_inputs()` calls it on initialize,
    /// on every didOpen that discovers a project, and on every config reload.
    /// Each new instance started with an empty per-root cache, so the next file
    /// to land in a project re-ran `IndexCache::open()` for it --
    /// `create_directories`, `is_directory`, and an `exists` for the
    /// `.gitignore` -- for a directory that was opened moments earlier.
    ///
    /// Nothing wanted that.  The storage's only input is the resolver, which
    /// lives as long as the server, and its entries are keyed on the resolved
    /// root, so a project that appears or moves simply adds one.
    std::shared_ptr<IndexCacheStorage> index_cache_storage_ =
        std::make_shared<IndexCacheStorage>(root_resolver_);

    /// The config governing @p uri: the nearest lazyverilog.toml above it, or
    /// built-in defaults when there is none.
    ///
    /// Never null, and immutable once returned -- a handler running on the
    /// worker pool holds it across its whole reply while a didChangeConfiguration
    /// replaces the cache entry underneath.  This is why it is a
    /// shared_ptr<const Config> and not a reference into a map.
    ///
    /// Cached per root, because inlay hints and folding ranges are answered at
    /// keystroke rate and parsing TOML there would be absurd.
    std::shared_ptr<const Config> config_for(std::string_view uri) const;

    /// The config at @p source_root, or built-in defaults for an empty path.
    /// Shares config_for()'s cache; that is the same lookup once the file has
    /// been resolved to a project.
    std::shared_ptr<const Config> config_for_root(const std::filesystem::path& source_root) const;

    /// Drop the per-root config cache and the resolver's decisions.  Called
    /// when a lazyverilog.toml is saved: which file it governs is the
    /// resolver's answer, and the answer can now be different.
    void invalidate_config_cache();

    /// Fold @p uri's project into the analyzer's parse inputs, if it has one
    /// this session has not seen.
    ///
    /// clangd discovers a project the same way -- from a file, not from the
    /// client -- and broadcasts it so the background index picks up its files.
    /// Here the discovery has to *merge*, because there is one Analyzer with
    /// one set of parse inputs, not one per project.  Returns whether anything
    /// changed.
    bool discover_project_for(std::string_view uri);

    /// Fold one project's config and filelist into the session accumulators,
    /// and register how its files preprocess.  Does not apply them to the
    /// analyzer: callers batch that, so folding several projects schedules one
    /// reindex generation rather than one each.  False when @p source_root was
    /// already known or holds no config.
    bool fold_project_root(const std::filesystem::path& source_root);

    /// Push the accumulated project inputs into the analyzer and restart
    /// background compilation.  The one place that transaction happens.
    void apply_project_inputs();

    /// Rebuild every known project from disk after a config was saved.
    ///
    /// Reloading only the config that changed is not enough: it can add or
    /// remove filelist entries, and a newly created lazyverilog.toml changes
    /// which project files *under* it belong to, including files already open.
    void reload_all_projects();

    /// Scan @p root as an implicit project on a worker thread, unless it was
    /// considered before, is refused (home, filesystem root, our cache), or a
    /// lazyverilog.toml governs it.  The result is applied by
    /// apply_implicit_scan().
    void consider_implicit_root(const std::filesystem::path& root);
    /// `auto` mode: consider the VCS root above @p uri's file, which no toml
    /// and no implicit root governs.
    void consider_vcs_root_for(std::string_view uri);
    /// Scan @p root, a normalized path that consider_implicit_root() took, on
    /// its worker.  A scan that finds the project it had changes nothing,
    /// unless @p rebuild.  Returns what `ScanWorker::served` reaches when a scan
    /// that began after this call was applied.
    uint64_t request_implicit_scan(const std::string& root, bool rebuild);
    /// Scan again the implicit projects that one of @p paths, normalized, came
    /// to or went from.  What the client says happened is not asked: the file is
    /// there or not.  While a scan runs it may have passed the file already, so
    /// then there is always one more.
    void rescan_for_files(const std::vector<std::filesystem::path>& paths);
    /// Bring the implicit projects' file lists up to date with the disk and wait
    /// for it, for a rename from @p path: a file the lists miss is one it would
    /// leave behind.  Not every client reports new files (Neovim on Linux
    /// reports none).  Throws RenameRefused when that cannot be had now.  A file
    /// of a project with a lazyverilog.toml has its filelist and waits for none.
    void refresh_implicit_projects_for_rename(const std::filesystem::path& path);
    /// The files under every project's root that a rename has to look at because
    /// the index may not hold them: headers nothing `include`s, and in a project
    /// with a lazyverilog.toml, listed anew here, those its filelist leaves out.
    /// Without what an implicit scan skips (`build`, `.gitignore`).
    Analyzer::NotIndexed not_indexed_for_rename(const std::filesystem::path& path);
    /// Register a finished scan and rebuild the projects.  Runs on the scan
    /// worker; over the limits it warns once and registers nothing.
    void apply_implicit_scan(const std::string& root, ImplicitScan scan, bool rebuild);
    /// The implicit half of reload_all_projects(): add each scan's files to the
    /// index and register its include path.  No defines, no compilation.
    void fold_implicit_root(const std::string& root, const ImplicitScan& scan);
    /// Ask the user, with window/showMessageRequest, whether to index @p root
    /// though a scan crossed the limit @p reason names.  Blocks the scan
    /// worker until the answer; nullopt once the server is stopping.  A
    /// client that cannot ask gets the old warning, and the answer is no.
    std::optional<bool> ask_to_index_past_limit(const std::string& root, const std::string& reason);
    /// window/showMessage at warning level, from any thread.
    void show_warning(const std::string& message);
    /// client/registerCapability for workspace/didChangeWatchedFiles;
    /// @p replace unregisters the previous one first.
    void register_file_watchers(bool replace);

    /// Project roots already folded in by discover_project_for(), so a burst of
    /// didOpens in one project reloads its filelist once rather than per file.
    ///
    /// Ordered, not hashed: reload_all_projects() re-folds this set, and the
    /// order it folds in decides the order of the merged defines and `+incdir+`
    /// entries that become the analyzer's defaults.  A hash order would make
    /// that -- and therefore the digest keying every shard of a file under no
    /// project -- differ from one save to the next.  There are a handful of
    /// entries, so the lookup cost is not a consideration either way.
    std::set<std::string> discovered_roots_;
    /// Parse inputs accumulated across every discovered project, so that
    /// reloading one does not drop another's.
    std::vector<std::string> project_defines_;
    std::vector<std::string> project_include_dirs_;
    std::vector<std::string> project_files_;
    std::vector<uintmax_t> project_file_sizes_;
    /// Membership of `project_files_`, kept in step with it.
    ///
    /// The dedup is a set rather than a linear scan because a filelist is
    /// thousands of entries on a real design.  It lives here rather than inside
    /// fold_project_root() because that function is called once per project and
    /// rebuilding the set per call made *reloading* quadratic in project count:
    /// a saved config re-folds every known root, so the k-th fold rehashed
    /// everything the first k-1 had accumulated.  Twenty projects of five
    /// thousand files each is ~1M string constructions per save.
    std::unordered_set<std::string> project_file_set_;
    /// Each project's *own* filelist and its `[compilation]` answer, kept
    /// alongside the union above rather than folded into it.
    ///
    /// The union is the right unit for indexing -- a name only one project
    /// declares should still be reachable from the other -- but it is the wrong
    /// one for semantic compilation, which builds a slang Compilation with one
    /// preprocessor and one flat module namespace.  What a `.f` names is the set
    /// of files an instantiation binds over, so it is what a Compilation should
    /// be built from.  Appended in fold order, which reload_all_projects() keeps
    /// deterministic.
    std::vector<ProjectCompilationInputs> project_compilation_inputs_;
    /// Every filelist read while folding the projects above, `-f` chains
    /// included, as normalized absolute paths.  What
    /// workspace/didChangeWatchedFiles compares a reported `.f` against.
    std::set<std::string> project_filelists_;
    /// Every folded project's source and header extensions; with the defaults
    /// they make `watched_extensions_`, recomputed in apply_project_inputs().
    std::set<std::string> project_extensions_;
    /// What the file watcher registration and OpenParseHeaderCache use.  Kept
    /// here so a reload re-registers only when the union actually changed.
    std::vector<std::string> watched_extensions_ = watched_extensions();
    /// Set once `initialized` registered the watchers; before that a change
    /// in the union only updates the list the first registration reads.
    bool file_watchers_registered_ = false;

    /// Implicit projects; see implicit_project.hpp.  Mode and excludes are
    /// settled at initialize.
    ImplicitProjectMode implicit_mode_;
    std::vector<std::string> implicit_exclude_;
    /// Every root considered for an implicit project, scanned or not, so each
    /// is decided once per session.  `lazyverilog.rescan` clears it.
    std::set<std::string> implicit_considered_;
    /// The scans that succeeded, by root.  Ordered: reload folds them in this
    /// order, after every explicit project.
    std::map<std::string, ImplicitScan> implicit_scans_;
    /// Roots that crossed a limit and are not indexed, with which one.
    std::map<std::string, std::string> implicit_over_limit_;
    /// The user's answers to "index this root past its limits?", for the
    /// session.  Survives `lazyverilog.rescan`.
    ImplicitScanConsent implicit_consent_;
    /// Directories whose VCS root `auto` mode has already looked for.
    std::set<std::string> vcs_checked_dirs_;
    /// At most one scan worker per root.  A request that arrives while one runs
    /// raises `requested` instead of starting another, and the worker goes on
    /// until `served` is there; a finished one sets `done` and the next
    /// request_implicit_scan() joins and drops it, so repeated requests do not
    /// pile up threads until shutdown.
    struct ScanWorker {
        Thread thread;
        uint64_t requested = 0;
        uint64_t served = 0;
        bool rebuild = false; ///< the next scan's, see request_implicit_scan()
        bool asking = false;  ///< waits for the user, however long
        std::string unreadable; ///< of the last scan, see ImplicitScan
        bool done = false;
    };
    std::map<std::string, ScanWorker> scan_workers_;
    /// Numbers the requests of all roots, so that one is never served by a
    /// worker of the same root that ended before it.
    uint64_t scan_requests_ = 0;
    /// Under projects_mutex_: a worker's `served` or `asking` changed.
    std::condition_variable_any scan_cv_;
    std::atomic<bool> stopping_{false};
    /// Guards every project accumulator above.  They were the dispatch
    /// thread's alone until a scan worker started applying its result; the
    /// dispatch thread cannot be posted to, so both lock.  Recursive because
    /// discover/reload/apply nest.
    std::recursive_mutex projects_mutex_;
    /// any_project_compiles(), published for the parse workers that ask it
    /// without the lock.
    std::atomic<bool> any_project_compiles_{false};

    mutable std::mutex config_cache_mutex_;
    /// Keyed by project root; the empty key is "no project", served defaults.
    struct LoadedConfig {
        Config config;
        ConfigWarning warning; ///< its message is empty when nothing is wrong
    };
    mutable std::unordered_map<std::string, std::shared_ptr<const LoadedConfig>> config_cache_;

    /// The client's `rootUri`/`rootPath`, or the working directory when it
    /// sends neither.  A prefetch hint only: it names a project to fold at
    /// initialize so the index burst does not wait for the first didOpen, and
    /// it fixes the head of reload_all_projects()' fold order.  Nothing is read
    /// from it -- every per-file answer goes through `root_resolver_`.
    std::filesystem::path root_;
    /// What report_config_warnings() last said, per lazyverilog.toml.
    std::map<std::string, std::string> reported_config_warnings_;


    Analyzer analyzer_;
    std::unique_ptr<BackgroundCompiler> background_compiler_;
    // Last observed textDocument version per open URI.  The server does not
    // predict WorkspaceEdits; it waits for the client to apply them and report
    // the resulting text through normal didChange notifications.
    std::unordered_map<std::string, int> document_versions_;
    // Edits the transport has read against edits this thread has run.  Fed from
    // the reader thread through RemoteEndPoint's message preview hook, which is
    // the only place a newer keystroke is visible while an older request is
    // still being answered.  See EditWatermark.
    EditWatermark edit_watermark_;
    // Request ids the client has withdrawn, noted from the reader thread so a
    // cancel that overtakes its request still catches it.  See CancelledRequests.
    CancelledRequests cancelled_requests_;
    // The folds last computed for each open buffer.
    //
    // When an edit is already in flight behind a foldingRange request, the folds
    // this request would compute are obsolete before they are serialized, and
    // the client has a request for the new text queued right behind it.  The
    // protocol's own guidance for that case is that a result computed on an
    // older state is still useful while an error is not -- see the note on
    // lsErrorCodes::ContentModified, which a server is explicitly told NOT to
    // send for a change it spots in its own unprocessed messages.  So the
    // superseded request is answered from here instead of recomputing.
    //
    // Guarded: the whole-file read-only requests are answered on a worker pool
    // (see answer_off_the_dispatch_thread()), so a fold reply can be stored
    // while didClose is erasing the entry on the dispatch thread.
    mutable std::mutex last_folding_result_mutex_;
    std::unordered_map<std::string, std::shared_ptr<const std::vector<FoldingRange>>>
        last_folding_result_;
    // The buffers didClose has not yet taken back, under the same lock.
    //
    // The mutex alone stops the two threads corrupting the map; it does not stop
    // a fold reply *landing after* the erase, which strands that buffer's folds
    // for the life of the process.  Storing only for a URI still in here, in the
    // same critical section the erase takes, closes that: a reply that beats
    // didClose is erased by it, and one that loses finds no entry to write to.
    std::unordered_set<std::string> folding_result_live_uris_;
    std::unordered_map<std::string, std::unordered_set<std::string>> diagnostic_uris_by_owner_;

    // The lint diagnostics publish_diagnostics() computed per URI and the
    // state they came from, so a code action reuses them instead of linting
    // on the request path.  weak_ptr: never keeps an old AST alive, and an
    // expired one never matches a new state at a reused address.
    struct PublishedLint {
        std::weak_ptr<const DocumentState> state;
        std::shared_ptr<const std::vector<ParseDiagInfo>> diags;
    };
    std::mutex published_lint_mutex_;
    std::unordered_map<std::string, PublishedLint> published_lint_;

    // Background project indexing and optional semantic compilation can request
    // diagnostic / refresh notifications from worker threads, while normal LSP
    // didOpen/didChange handlers publish from the endpoint thread.  LspCpp
    // endpoint sends and diagnostic ownership bookkeeping are not treated as
    // concurrently mutable server state, so serialize those outbound paths here.
    std::mutex outbound_mutex_;

    // The client's `workspace.inlayHint.refreshSupport`, read off the wire
    // before `initialize` is queued.  Without it the server never sends
    // workspace/inlayHint/refresh and inlayHint waits for the parse instead.
    std::atomic<bool> inlay_hint_refresh_supported_{false};
    // An inlayHint was answered from a tree older than the text: refresh once
    // the parse queue goes idle (Analyzer::set_parse_idle_callback()).
    std::atomic<bool> inlay_hint_refresh_pending_{false};

    struct Impl;
    std::unique_ptr<Impl> impl_;
};
