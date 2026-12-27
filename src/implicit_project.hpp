#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct DesignConfig;

/// The implicit project: what a folder with no lazyverilog.toml is indexed as.
///
/// A file no lazyverilog.toml governs still sits in a tree the user opened --
/// a workspace folder, or failing that a version-controlled checkout.  Scanning
/// that tree for SystemVerilog sources and indexing them is what lets
/// go-to-definition, hover and the RTL tree reach a closed file without the
/// user writing a config first.
///
/// What it does not do is guess anything the "no config, never guess" rule
/// protects: an implicit project is served built-in defaults, parses with no
/// defines, writes its shards to the user's cache rather than into the tree,
/// and is never compiled.  A lazyverilog.toml anywhere at or above a file
/// always wins over it.
enum class ImplicitProjectMode {
    Off,       ///< No implicit projects; files under no toml stay in none.
    Workspace, ///< Client workspace folders only.
    Auto,      ///< Workspace folders, else the nearest VCS root of an open file.
};

/// "off" / "workspace" / "auto", or nullopt for anything else.
std::optional<ImplicitProjectMode> parse_implicit_project_mode(std::string_view text);
std::string_view implicit_project_mode_name(ImplicitProjectMode mode);

/// Bounds on one scan.  Crossing any of them gives up on the whole root rather
/// than indexing a truncated set: a project that finds some files and not
/// others, depending on directory order, is worse than one that finds none and
/// says so.
struct ImplicitScanLimits {
    /// opentitan's whole tree (about 4000 sources) fits, at roughly 1 GB peak
    /// while it indexes cold.
    size_t max_source_files = 5000;
    /// Every directory entry looked at, sources or not.
    size_t max_dir_entries = 300000;
    std::chrono::milliseconds max_time{5000};
    /// Directories on the include path.  Every `include slang cannot find next
    /// to its includer is looked for in each of them, so this one truncates
    /// (in sorted order) rather than giving up; tests/rtl's seven designs
    /// together have 182.
    size_t max_include_dirs = 256;
    /// No limit on files, entries or time: the user said to go on past them
    /// (ImplicitScanConsent).  The include path still truncates.
    bool unbounded = false;
    /// Set from another thread to stop the scan (the server is exiting); the
    /// scan then gives up whatever the other limits say.
    const std::atomic<bool>* cancel = nullptr;
    /// The root has a lazyverilog.toml with this [design]: its own marker does
    /// not end the scan, and its extensions say what a file is.
    const DesignConfig* explicit_root = nullptr;
    /// Only what is in the root itself, not in the folders under it.
    bool top_only = false;
};

struct ImplicitScan {
    /// `.sv` / `.v` sources, normalized and sorted by path.
    std::vector<std::string> files;
    /// Byte size of each entry in `files`; a scheduling hint, as for a filelist.
    std::vector<uintmax_t> file_sizes;
    /// `.svh` / `.vh` / `.svi` headers, normalized and sorted by path.  Not
    /// indexed by themselves; one that appears can be what an `include in a
    /// source already names.
    std::vector<std::string> headers;
    /// Files that can hold SystemVerilog and are not indexed for their name:
    /// `.inc`, `.vp`, `.svp`, and the default extensions the root's [design] leaves
    /// out.  Sorted.  What a rename has to look at.
    std::vector<std::string> others;
    /// Every directory holding a `.svh` / `.vh` / `.svi`, sorted.  The include
    /// path this project parses with.
    std::vector<std::string> include_dirs;
    /// Set when a limit was crossed; `files` and `include_dirs` are then empty.
    bool over_limit = false;
    /// Which limit, for the message the user sees.
    std::string over_limit_reason;
    /// A directory that could not be read to its end, if any: what is under it
    /// is not known, so a file missing here may still exist.
    std::string unreadable;
    /// One this user may not read, if any.  No later scan can either.
    std::string denied;

    /// Whether @p path, normalized, is one of `files` or `headers`.
    bool lists(const std::string& path) const;
    /// Whether both scans found the same project: a second one that did
    /// changes nothing.  Sizes are a hint and do not count.
    bool same_project(const ImplicitScan& other) const;
};

/// Scan @p root for SystemVerilog sources.
///
/// Skipped: directories whose name starts with '.', the build and simulator
/// output directories every flow litters a checkout with, symlinked
/// directories, any subtree holding its own lazyverilog.toml (that subtree is
/// an explicit project), directory names and `*.ext` patterns from
/// `.gitignore` files, and paths matching @p exclude (globs relative to
/// @p root, `*`, `?` and `**`).
ImplicitScan scan_implicit_root(const std::filesystem::path& root,
                                const std::vector<std::string>& exclude = {},
                                const ImplicitScanLimits& limits = {});

/// Whether scan_implicit_root() leaves out @p relative, a file's '/'-separated
/// path under the root, by its name or a directory's alone.  Only the disk says
/// the rest (`.gitignore`, a lazyverilog.toml, links), so false means "scan and
/// see".
bool implicit_scan_skips(std::string_view relative, const std::vector<std::string>& exclude);

/// The user's answer to "index this root past its limits?", by normalized
/// root, for the session: asked once, never written to disk.  Thread-safe:
/// scan workers of different roots share it.
class ImplicitScanConsent {
public:
    /// true: go on without limits; false: give up; nullopt: not asked yet.
    std::optional<bool> answer(const std::string& root) const;
    void remember(const std::string& root, bool go_on);

private:
    mutable std::mutex mutex_;
    std::map<std::string, bool> answers_;
};

/// Asks the user whether to index a root past the limit @p reason names.
/// nullopt when no answer can be had (the server is shutting down): that is
/// not remembered, and the scan gives up this time.
using ImplicitScanAsk = std::function<std::optional<bool>(const std::string& reason)>;

/// scan_implicit_root(), and when it crosses a limit, ask (once per root per
/// session) whether to go on: yes scans again with no limits, as every later
/// scan of the root does; no gives up as scan_implicit_root() does.
ImplicitScan scan_implicit_root_with_consent(const std::filesystem::path& root,
                                             const std::vector<std::string>& exclude,
                                             const ImplicitScanLimits& limits,
                                             ImplicitScanConsent& consent, const ImplicitScanAsk& ask);

/// Glob match of @p path (relative, '/'-separated) against @p pattern: `*` and
/// `?` stop at '/', `**` crosses it.
bool implicit_glob_match(std::string_view pattern, std::string_view path);
