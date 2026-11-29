#pragma once

#include "config.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct VcodeResult {
    std::vector<std::string> files;
    /// Byte size of each entry in `files`, in the same order, as seen while the
    /// filelist was read.  Zero for a path that could not be stat'd -- which is
    /// the same set the loader warns about.
    ///
    /// Carried out of the filelist pass so the background index queue can be
    /// ordered largest-first without a second metadata call per file.  It is a
    /// scheduling hint, not a fact anything depends on staying current.
    std::vector<uintmax_t> file_sizes;
    std::vector<std::string> include_dirs;
    /// Every filelist actually read, including the ones reached through `-f`,
    /// as normalized absolute paths.
    ///
    /// The client is asked to watch `.f` and `.vf`, so it reports a filelist
    /// edited by a branch switch or a generator -- and nothing used to know
    /// which paths those were, so the report was dropped and the project went
    /// on indexing the list as it stood at launch.  The loader already tracks
    /// this set to break `-f` cycles; carrying it out costs the copy.
    std::vector<std::string> filelists;
};

/// What a path is to the server, by its file name's suffix (#215).
enum class HdlFileKind { Other, Source, Header, Filelist };

/// Filelists are recognized by these whatever a project configures.
inline const std::vector<std::string> kFilelistExtensions{".f", ".vf"};

/// Whether @p path ends in one of @p extensions (each with its dot, and the
/// file name has to be longer than the extension: "rtl/.sv" is not a source).  Case-insensitive on Windows
/// only, as filelist wildcards are.  No allocation: it runs per watcher event
/// and per cached header.
bool has_any_extension(std::string_view path, const std::vector<std::string>& extensions);
bool has_any_extension(const std::filesystem::path& path,
                       const std::vector<std::string>& extensions);

/// The one source-vs-header-vs-filelist decision, from @p design's
/// source_extensions / header_extensions.  Pass the file's project config
/// (config_for(uri)->design); a file in no project, or in an implicit one,
/// gets DesignConfig{}'s defaults.
template <class Path>
HdlFileKind classify_hdl_path(const Path& path, const DesignConfig& design) {
    if (has_any_extension(path, design.source_extensions))
        return HdlFileKind::Source;
    if (has_any_extension(path, design.header_extensions))
        return HdlFileKind::Header;
    if (has_any_extension(path, kFilelistExtensions))
        return HdlFileKind::Filelist;
    return HdlFileKind::Other;
}

/// What the client is asked to watch: @p project_extensions (every project's
/// source and header extensions), the defaults and the filelists'.  Sorted and
/// unique, so two unions compare equal exactly when they watch the same globs.
std::vector<std::string> watched_extensions(std::set<std::string> project_extensions = {});

/// Which directory @p dir is, however it is spelled: (volume, file index) on
/// Windows, (st_dev, st_ino) elsewhere.  Every link to it -- a symlink, a bind
/// mount, or a Windows junction, which MinGW's libstdc++ reports as a plain
/// directory and fs::canonical() does not resolve -- has the same identity, so
/// a walk keyed by it ends where a link leads back to an ancestor.  nullopt when
/// @p dir cannot be opened.  One handle open (Windows) or stat() per call, the
/// same order as the fs::canonical() it replaces.
std::optional<std::pair<uint64_t, uint64_t>> directory_identity(const std::filesystem::path& dir);

std::string resolve_vcode_path(const std::filesystem::path& root, const Config& config);
VcodeResult load_vcode(const std::filesystem::path& root, const Config& config);

