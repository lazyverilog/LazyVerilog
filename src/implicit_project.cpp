#include "implicit_project.hpp"

#include "filelist.hpp"
#include "project_root.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <fstream>
#include <memory>
#include <set>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

std::optional<ImplicitProjectMode> parse_implicit_project_mode(std::string_view text) {
    if (text == "off")
        return ImplicitProjectMode::Off;
    if (text == "workspace")
        return ImplicitProjectMode::Workspace;
    if (text == "auto")
        return ImplicitProjectMode::Auto;
    return std::nullopt;
}

std::string_view implicit_project_mode_name(ImplicitProjectMode mode) {
    switch (mode) {
    case ImplicitProjectMode::Off:
        return "off";
    case ImplicitProjectMode::Workspace:
        return "workspace";
    case ImplicitProjectMode::Auto:
        return "auto";
    }
    return "auto";
}

bool implicit_glob_match(std::string_view pattern, std::string_view path) {
    if (pattern.empty())
        return path.empty();
    if (pattern.starts_with("**")) {
        auto rest = pattern.substr(2);
        if (rest.starts_with('/')) {
            // `**/x` matches `x` itself as well as `a/b/x`.
            rest.remove_prefix(1);
            if (implicit_glob_match(rest, path))
                return true;
            for (size_t i = 0; i < path.size(); ++i) {
                if (path[i] == '/' && implicit_glob_match(rest, path.substr(i + 1)))
                    return true;
            }
            return false;
        }
        for (size_t i = 0; i <= path.size(); ++i) {
            if (implicit_glob_match(rest, path.substr(i)))
                return true;
        }
        return false;
    }
    if (pattern[0] == '*') {
        for (size_t i = 0; i <= path.size(); ++i) {
            if (implicit_glob_match(pattern.substr(1), path.substr(i)))
                return true;
            if (i < path.size() && path[i] == '/')
                break;
        }
        return false;
    }
    if (path.empty())
        return false;
    if (pattern[0] == '?')
        return path[0] != '/' && implicit_glob_match(pattern.substr(1), path.substr(1));
    return pattern[0] == path[0] && implicit_glob_match(pattern.substr(1), path.substr(1));
}

namespace {

/// Directories no design keeps its sources in: tool output, caches, and every
/// simulator's work library.  Checked by name at every depth.
bool is_skipped_directory_name(std::string_view name) {
    static constexpr std::string_view kNames[] = {
        "node_modules", "out", "work", "sim_build", "obj_dir", "xcelium.d",
        "INCA_libs", "simv.daidir", "csrc",
    };
    static constexpr std::string_view kSuffixes[] = {".runs", ".cache", ".sim", ".gen"};
    if (name.starts_with('.') || name.starts_with("build"))
        return true;
    if (std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames))
        return true;
    return std::any_of(std::begin(kSuffixes), std::end(kSuffixes),
                       [&](std::string_view suffix) { return name.ends_with(suffix); });
}

bool is_excluded(const std::vector<std::string>& exclude, std::string_view relative) {
    return std::any_of(exclude.begin(), exclude.end(), [&](const std::string& pattern) {
        return implicit_glob_match(pattern, relative);
    });
}

/// Whether the directory @p relative, a path under the root, is left out by name.
bool is_skipped_directory(const std::string& relative, const std::vector<std::string>& exclude) {
    const auto name = std::string_view(relative).substr(relative.rfind('/') + 1);
    return is_skipped_directory_name(name) || is_excluded(exclude, relative) ||
           is_excluded(exclude, relative + "/");
}

/// What @p path is by its name.  No toml: the built-in [design] extensions.
HdlFileKind kind_of(const fs::path& path, const DesignConfig* design = nullptr) {
    static const DesignConfig defaults;
    return classify_hdl_path(path, design ? *design : defaults);
}

bool is_other_hdl(const fs::path& path) {
    static const std::vector<std::string> extensions{".inc", ".vp", ".svp"};
    const auto kind = kind_of(path);
    return kind == HdlFileKind::Source || kind == HdlFileKind::Header ||
           has_any_extension(path, extensions);
}

/// What the `.gitignore` files from the root down to one directory exclude.
struct IgnoreRules {
    /// Directory names excluded at any depth below the `.gitignore`.
    std::vector<std::string> dir_names;
    /// File extensions (with the dot) excluded at any depth below it.
    std::vector<std::string> extensions;
};

bool contains(const std::vector<std::string>& values, std::string_view value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

/// @p inherited plus what @p gitignore says.  Anchored names (`/gen`) apply
/// only to the directory holding the file, so they are returned separately.
///
/// shortcut: a .gitignore subset (plain and anchored names, applied to
/// directories, and `*.ext`); negation, path patterns and globs are ignored.
/// Upgrade if users report generated RTL being indexed.
std::shared_ptr<const IgnoreRules> read_gitignore(const IgnoreRules& inherited,
                                                  const fs::path& gitignore,
                                                  std::vector<std::string>& anchored) {
    auto rules = std::make_shared<IgnoreRules>(inherited);
    const auto text = read_file_text_optional(gitignore);
    if (!text)
        return rules;
    size_t pos = 0;
    while (pos <= text->size()) {
        auto end = text->find('\n', pos);
        if (end == std::string::npos)
            end = text->size();
        std::string_view line(text->data() + pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        if (line.empty() || line.front() == '#' || line.front() == '!')
            continue;
        const bool is_anchored = line.front() == '/';
        if (is_anchored)
            line.remove_prefix(1);
        const bool dir_only = !line.empty() && line.back() == '/';
        if (dir_only)
            line.remove_suffix(1);
        if (line.empty() || line.find('/') != std::string_view::npos)
            continue;
        const bool has_glob = line.find_first_of("*?[") != std::string_view::npos;
        if (!has_glob) {
            (is_anchored ? anchored : rules->dir_names).emplace_back(line);
        } else if (!is_anchored && !dir_only && line.starts_with("*.") &&
                   line.substr(2).find_first_of("*?[.") == std::string_view::npos) {
            // One extension only, so the suffix match below is the extension's.
            rules->extensions.emplace_back(line.substr(1));
        }
    }
    return rules;
}

} // namespace

bool implicit_scan_skips(std::string_view relative, const std::vector<std::string>& exclude) {
    for (auto slash = relative.find('/'); slash != std::string_view::npos;
         slash = relative.find('/', slash + 1))
        if (is_skipped_directory(std::string(relative.substr(0, slash)), exclude))
            return true;
    const auto kind = kind_of(fs::path(relative));
    return (kind != HdlFileKind::Source && kind != HdlFileKind::Header) ||
           is_excluded(exclude, relative);
}

bool ImplicitScan::lists(const std::string& path) const {
    return std::binary_search(files.begin(), files.end(), path) ||
           std::binary_search(headers.begin(), headers.end(), path);
}

bool ImplicitScan::same_project(const ImplicitScan& other) const {
    return files == other.files && headers == other.headers && include_dirs == other.include_dirs;
}

ImplicitScan scan_implicit_root(const fs::path& root, const std::vector<std::string>& exclude,
                                const ImplicitScanLimits& limits) {
    const auto start = std::chrono::steady_clock::now();
    const auto give_up = [](std::string reason) {
        ImplicitScan scan;
        scan.over_limit = true;
        scan.over_limit_reason = std::move(reason);
        return scan;
    };

    struct Pending {
        fs::path dir;
        std::string relative; ///< '/'-separated, empty for the root
        std::shared_ptr<const IgnoreRules> rules;
    };
    std::vector<Pending> stack{{normalize_filesystem_path(root), {},
                                std::make_shared<const IgnoreRules>()}};
    std::vector<std::pair<std::string, uintmax_t>> sources;
    std::vector<std::string> headers, others;
    std::set<std::string> header_dirs;
    std::string unreadable, denied;
    size_t entries = 0;
    // Directories already listed, by directory_identity().  A link is not
    // followed (below), but MinGW's libstdc++ reports a symlink or junction as
    // a plain directory, so one back to an ancestor would otherwise repeat the
    // tree under a longer spelling at every level until the path limit.
    std::set<std::pair<uint64_t, uint64_t>> listed;

    while (!stack.empty()) {
        if (limits.cancel && limits.cancel->load())
            return give_up("cancelled");
        auto current = std::move(stack.back());
        stack.pop_back();
        const auto identity = directory_identity(current.dir);
        if (!identity || !listed.insert(*identity).second)
            continue;

        // The whole directory is listed before anything in it is kept: a
        // lazyverilog.toml anywhere in the listing makes the directory an
        // explicit project, and a .gitignore applies to its siblings.
        std::vector<fs::directory_entry> subdirs;
        std::vector<fs::directory_entry> files;
        bool has_marker = false;
        bool has_gitignore = false;
        std::error_code ec;
        fs::directory_iterator it(current.dir, ec);
        const fs::directory_iterator done;
        for (; !ec && it != done; it.increment(ec)) {
            if (++entries > limits.max_dir_entries && !limits.unbounded)
                return give_up("more than " + std::to_string(limits.max_dir_entries) +
                               " directory entries");
            if ((entries & 1023) == 0 && !limits.unbounded &&
                std::chrono::steady_clock::now() - start > limits.max_time)
                return give_up("scanning took longer than " +
                               std::to_string(limits.max_time.count()) + " ms");
            const auto& entry = *it;
            std::error_code kind_ec;
            if (entry.is_symlink(kind_ec)) {
                // Not followed into: a link can leave the root or loop.  A
                // linked file is still a file in this tree.
                if (entry.is_regular_file(kind_ec))
                    files.push_back(entry);
                continue;
            }
            if (entry.is_directory(kind_ec)) {
                subdirs.push_back(entry);
                continue;
            }
            if (!entry.is_regular_file(kind_ec))
                continue;
            const auto name = entry.path().filename();
            if (name == ProjectRootResolver::kMarker)
                has_marker = true;
            else if (name == ".gitignore")
                has_gitignore = true;
            else
                files.push_back(entry);
        }
        // One that is gone by now holds nothing; any other error hides files.
        if (ec == std::errc::permission_denied)
            denied = current.dir.string();
        else if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            unreadable = current.dir.string();
        if (has_marker && !(limits.explicit_root && current.relative.empty()))
            continue;

        std::vector<std::string> anchored;
        auto rules = has_gitignore ? read_gitignore(*current.rules, current.dir / ".gitignore",
                                                    anchored)
                                   : current.rules;
        const auto relative_of = [&](const fs::directory_entry& entry) {
            const auto name = entry.path().filename().generic_string();
            return current.relative.empty() ? name : current.relative + "/" + name;
        };

        for (const auto& entry : files) {
            const auto kind = kind_of(entry.path(), limits.explicit_root);
            const bool source = kind == HdlFileKind::Source;
            const bool other = kind == HdlFileKind::Other && is_other_hdl(entry.path());
            if (!source && !other && kind != HdlFileKind::Header)
                continue;
            // Case-folded on Windows, as classify_hdl_path is.
            if (has_any_extension(entry.path(), rules->extensions) ||
                is_excluded(exclude, relative_of(entry)))
                continue;
            if (other) {
                others.push_back(normalize_filesystem_path(entry.path()).string());
                continue;
            }
            if (!source) {
                headers.push_back(normalize_filesystem_path(entry.path()).string());
                header_dirs.insert(normalize_filesystem_path(current.dir).string());
                continue;
            }
            std::error_code size_ec;
            const auto size = entry.file_size(size_ec);
            sources.emplace_back(normalize_filesystem_path(entry.path()).string(),
                                 size_ec ? 0 : size);
            if (sources.size() > limits.max_source_files && !limits.unbounded)
                return give_up("more than " + std::to_string(limits.max_source_files) +
                               " source files");
        }

        if (limits.top_only)
            break;
        for (const auto& entry : subdirs) {
            const auto name = entry.path().filename().string();
            auto relative = relative_of(entry);
            if (is_skipped_directory(relative, exclude) || contains(rules->dir_names, name) ||
                contains(anchored, name))
                continue;
            stack.push_back(Pending{entry.path(), std::move(relative), rules});
        }
    }

    // Sorted, whatever order the directories were listed in: fold order and the
    // include path's order both reach a digest, and neither may depend on it.
    std::sort(sources.begin(), sources.end());
    std::sort(headers.begin(), headers.end());
    std::sort(others.begin(), others.end());
    ImplicitScan scan;
    scan.others = std::move(others);
    scan.headers = std::move(headers);
    scan.unreadable = std::move(unreadable);
    scan.denied = std::move(denied);
    scan.files.reserve(sources.size());
    scan.file_sizes.reserve(sources.size());
    for (auto& [path, size] : sources) {
        scan.files.push_back(std::move(path));
        scan.file_sizes.push_back(size);
    }
    scan.include_dirs.assign(header_dirs.begin(), header_dirs.end());
    if (scan.include_dirs.size() > limits.max_include_dirs)
        scan.include_dirs.resize(limits.max_include_dirs);
    return scan;
}

std::optional<bool> ImplicitScanConsent::answer(const std::string& root) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = answers_.find(root);
    return it == answers_.end() ? std::nullopt : std::optional<bool>(it->second);
}

void ImplicitScanConsent::remember(const std::string& root, bool go_on) {
    std::lock_guard<std::mutex> lock(mutex_);
    answers_[root] = go_on;
}

ImplicitScan scan_implicit_root_with_consent(const fs::path& root, const std::vector<std::string>& exclude,
                                             const ImplicitScanLimits& limits,
                                             ImplicitScanConsent& consent, const ImplicitScanAsk& ask) {
    const std::string key = normalize_filesystem_path(root).string();
    ImplicitScanLimits unbounded = limits;
    unbounded.unbounded = true;
    const auto answered = consent.answer(key);
    if (answered == true)
        return scan_implicit_root(root, exclude, unbounded);
    ImplicitScan scan = scan_implicit_root(root, exclude, limits);
    if (!scan.over_limit || answered == false)
        return scan;
    const auto go_on = ask(scan.over_limit_reason);
    if (!go_on)
        return scan;
    consent.remember(key, *go_on);
    return *go_on ? scan_implicit_root(root, exclude, unbounded) : scan;
}
