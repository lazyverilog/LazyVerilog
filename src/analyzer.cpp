#include "analyzer.hpp"
#include "name_graph.hpp"
#include "include_search.hpp"
#include "unread_names.hpp"
#include "parse_inputs.hpp"
#include "lsp_position.hpp"
#include "cpu_budget.hpp"
#include "dynamic_file_index.hpp"
#include "formal_arguments.hpp"
#include "syntax_index_shared.hpp"
#include "string_utils.hpp"
#include "diagnostic_code.hpp"
#include "features/fix_slang.hpp"
#include <deque>
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <map>
#include <set>
#include <slang/diagnostics/DiagnosticEngine.h>
#include <slang/diagnostics/PreprocessorDiags.h>
#include <slang/parsing/Preprocessor.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/Glob.h>
#include <slang/text/SourceManager.h>
#include <unordered_map>
#include <unordered_set>

namespace {

bool perf_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("LAZYVERILOG_TRACE_PERF");
        return value && *value && std::string_view(value) != "0";
    }();
    return enabled;
}

using Clock = std::chrono::steady_clock;

constexpr size_t kMaxRtlTreeDepth = 256;

// How long the parse queue must stay empty before the parse worker rebuilds the
// live project shard of a buffer it has just reparsed.  Short enough that a user
// who stops typing sees project-wide features catch up immediately, long enough
// that it never runs twice inside one burst of keystrokes.
constexpr auto kLiveShardIdleDelay = std::chrono::milliseconds(150);

// How long the parse queue must stay empty (after any live shard rebuild) before
// a request_parse_idle_notification() caller hears about it.  Longer than the
// gap between keystrokes, so a typing burst gets one notification, not one per
// reparse that happened to finish before the next key.
constexpr auto kParseIdleNotifyDelay = std::chrono::milliseconds(300);

// Smallest header an open buffer's parse is willing to see as directives alone.
//
// The projection trades exactness of the buffer's own tree -- the header's
// declarations stop appearing in it, and features answer for them from the
// header's shard instead -- for not re-parsing the header on every keystroke.
// That trade is only worth making where the bulk is actually felt: a header this
// size costs milliseconds per character typed, while a small one costs
// microseconds and is worth keeping exact.
constexpr size_t kDirectivesOnlySeedBytes = 64u << 10;

// Milder than the background compiler's default of 10.  Project index warmup
// gates when cross-file features start answering, so it should yield to
// interactive work without being starved outright.
constexpr int kBackgroundIndexNiceValue = 5;


void log_perf(std::string_view label, Clock::time_point start) {
    if (!perf_trace_enabled())
        return;
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    std::cerr << "[lazyverilog][perf] " << label << ": " << elapsed.count() << "us\n";
}

} // namespace

/// Resolve the URI a location belongs to, falling back to the owning document
/// when the location is not backed by a real file (macro internals, memory
/// buffers).
static std::string location_to_uri(const slang::SourceManager& sm, slang::SourceLocation location,
                                   const std::string& fallback_uri) {
    auto uri = uri_from_source_location(sm, location);
    return uri.empty() ? fallback_uri : uri;
}

static int saturating_lsp_int(size_t value) {
    constexpr auto max_int = static_cast<size_t>(std::numeric_limits<int>::max());
    return value > max_int ? std::numeric_limits<int>::max() : static_cast<int>(value);
}


static void cache_document_end_position(DocumentState& state) {
    size_t line = 0;
    size_t line_start = 0;
    for (size_t i = 0; i < state.text.size(); ++i) {
        if (state.text[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    const size_t col = lsp_columns_until_newline(state.text, line_start);
    state.end_line = saturating_lsp_int(line);
    state.end_character = saturating_lsp_int(col);
}

// resolve_include_dirs() moved to parse_inputs.cpp: the globbed directories are
// now part of a project's ParseInputs, computed once per project rather than
// once per analyzer.

static void collect_parse_diagnostics(DocumentState& state, const std::string& fallback_uri) {
    if (!state.tree)
        return;

    // Format diagnostics immediately while the SyntaxTree arena is alive.
    // Do NOT copy slang::Diagnostic objects — their ConstantValue args can
    // contain internal pointers that are not safely copyable.
    const auto& diags = state.tree->diagnostics();
    auto& sm = state.tree->sourceManager();
    slang::DiagnosticEngine engine(sm);
    SlangFixContext fix_context;
    for (const auto& d : diags) {
        if (slang_diagnostic_hidden(d.code))
            continue;
        ParseDiagInfo info;
        try {
            auto loc = d.location.valid() ? sm.getFullyExpandedLoc(d.location) : d.location;
            info.uri = location_to_uri(sm, loc, fallback_uri);
            if (loc.valid() && sm.isFileLoc(loc)) {
                size_t ln = sm.getFileLineNumber(loc);
                info.line = ln > 0 ? (int)ln - 1 : 0;
                info.col = lsp_column(sm, loc);
            }
        } catch (...) {
        }
        info.code = slang_diagnostic_code(engine, d.code);
        info.fixes = slang_fixes(sm, d, fix_context);
        auto sev = slang_diagnostic_severity(d.code);
        if (sev == slang::DiagnosticSeverity::Error || sev == slang::DiagnosticSeverity::Fatal)
            info.severity = 1;
        else if (sev == slang::DiagnosticSeverity::Warning)
            info.severity = 2;
        else
            info.severity = 3;
        try {
            info.message = valid_utf8(engine.formatMessage(d));
        } catch (...) {
            info.message = "(diagnostic format error)";
        }
        state.parse_diagnostics.push_back(std::move(info));
    }
}

struct OpenTextOverlay {
    std::string uri;
    std::string path;
    // Keep the immutable open-buffer snapshot alive instead of copying its full
    // text into every overlay vector.  didChange swaps DocumentState instances,
    // so this shared_ptr gives SourceManager a stable view for the duration of
    // the parse without retaining any closed/project ASTs beyond the open-buffer
    // operation that already needed them.
    std::shared_ptr<const DocumentState> state;
};

static void preload_open_text_overlays(slang::SourceManager& sm,
                                       const std::vector<OpenTextOverlay>& overlays,
                                       const std::string& excluded_path = {}) {
    for (const auto& overlay : overlays) {
        if (overlay.path.empty() || overlay.path == excluded_path)
            continue;
        // Seed SourceManager's file cache with unsaved open-buffer text before
        // slang resolves `include directives.  This lets a dependent file such
        // as memory.sv see an unsaved rename in params.svh without polling or
        // reading every project file.  Only already-open buffers are copied.
        if (!overlay.state)
            continue;
        sm.assignText(std::string_view(overlay.path), std::string_view(overlay.state->text));
    }
}

/// Paths that the header text cache must not touch, in either direction.
///
/// The file being parsed belongs here because it must come from disk — a
/// filelist entry can also be a header somewhere else.  Open-buffer paths belong
/// here for two reasons: SourceManager throws if the same path is assigned
/// twice, and unsaved editor text must win over anything cached.
///
/// Excluding overlays from *storing* as well keeps the invariant simple: the
/// cache only ever holds on-disk text.  Caching unsaved text would otherwise
/// survive the buffer being closed, since closing a file that is not itself a
/// filelist entry does not bump the background generation.
static std::unordered_set<std::string_view>
header_cache_excluded_paths(const std::vector<OpenTextOverlay>& open_overlays,
                            const std::string& own_path) {
    std::unordered_set<std::string_view> excluded;
    excluded.reserve(open_overlays.size() + 1);
    excluded.insert(own_path);
    for (const auto& overlay : open_overlays) {
        if (!overlay.path.empty())
            excluded.insert(overlay.path);
    }
    return excluded;
}

/// Seed already-known header text so slang resolves `include from its own cache
/// instead of the filesystem.  See HeaderTextCache for why this is scoped to one
/// indexing burst, and why only headers the burst widely shares are offered.
///
/// The exclusion check is not redundant with store_header_texts() skipping open
/// buffers: a file can be opened *during* a burst, and didOpen does not bump the
/// background generation, so the cache can still hold that path's disk text when
/// the next file in the same burst is parsed.
/// @param seeded  receives every path this assigned, mapped to the digest of
///        the header as first read.  A seeded buffer holds whatever the cache
///        had -- for a widely shared header, its directives alone -- so hashing
///        what slang ends up with would key a shard on a reduction of its own
///        dependency.  The cache carries the real digest for exactly this
///        reason; see HeaderTextCache::Entry::digest.
static void preload_cached_header_texts(slang::SourceManager& sm, HeaderTextCache& cache,
                                        uint64_t generation,
                                        const std::unordered_set<std::string_view>& excluded,
                                        std::unordered_map<std::string, IndexCache::Digest>& seeded) {
    for (const auto& candidate : cache.seed_candidates(generation)) {
        if (!candidate.text || excluded.contains(candidate.path))
            continue;
        sm.assignText(std::string_view(candidate.path), std::string_view(*candidate.text));
        seeded.emplace(candidate.path, candidate.digest);
    }
}

static std::string header_directives_only(std::string_view text);

/// Whether the `` `include `` a CouldNotOpenIncludeFile diagnostic points at was
/// written with angle brackets.
///
/// The diagnostic's own argument cannot answer this.  slang strips the
/// delimiters before it formats the message (Preprocessor::
/// handleIncludeDirective, patched in CMakeLists.txt to keep the last character
/// of an unterminated name) -- so an unresolved
/// `` `include <x.svh> `` and `` `include "x.svh" `` both arrive here spelled
/// `x.svh`, and a first-character test on that string is false for every
/// include there is.
///
/// The diagnostic is raised on the file-name token's range and
/// `Diagnostics::add(code, range)` keeps `range.start()` as the location, so the
/// location addresses the delimiter itself.  Read it from the buffer rather than
/// from the rendered message.
static bool include_diagnostic_is_system(const slang::SourceManager& sm,
                                         slang::SourceLocation location) {
    if (!location.valid())
        return false;
    const auto buffer = sm.getSourceText(location.buffer());
    const auto offset = location.offset();
    return offset < buffer.size() && buffer[offset] == '<';
}

/// Record how every `include in @p tree resolved, so a later launch can tell
/// whether the same directive would now find something else.
///
/// slang reports the ones that succeeded through the tree's include metadata,
/// and the ones that found nothing only as a diagnostic -- which is the half
/// that matters most here, because an unresolved `include leaves no file behind
/// for the shard key to hash.  See IncludeResolution.
static std::vector<IncludeResolution> collect_include_resolutions(
    slang::syntax::SyntaxTree& tree, slang::SourceManager& sm, const std::string& own_uri) {
    std::vector<IncludeResolution> resolutions;

    // The file a directive is written in, which is the directory slang searches
    // first.  A directive inside an `include`d header belongs to that header.
    const auto directive_origin = [&](slang::SourceLocation loc) {
        const auto expanded = sm.getFullyExpandedLoc(loc);
        const auto& full_path = sm.getFullPath(expanded.buffer());
        return full_path.empty() ? own_uri : uri_from_path(full_path);
    };

    // A directive with no buffer either failed (and says so in a diagnostic at
    // its file name) or named a header-guarded file slang had already read and
    // skipped.  slang does not record which file a skipped one found -- the
    // earlier read may have come through another header or another spelling --
    // so ask the same search again; the header is cached, so nothing is reread.
    std::vector<slang::SourceLocation> failed;
    for (const auto& diagnostic : tree.diagnostics())
        if (diagnostic.code == slang::diag::CouldNotOpenIncludeFile ||
            diagnostic.code == slang::diag::ExceededMaxIncludeDepth)
            failed.push_back(diagnostic.location);
    const auto& include_paths =
        tree.options().getOrDefault<slang::parsing::PreprocessorOptions>().additionalIncludePaths;

    for (const auto& include : tree.getIncludeDirectives()) {
        if (!include.syntax)
            continue;
        auto buffer = include.buffer.id;
        if (!buffer.valid() &&
            std::ranges::find(failed, include.syntax->fileName.location()) == failed.end()) {
            const auto from = include.syntax->directive.location();
            if (const auto found = sm.readHeader(include.path, from, sm.getLibraryFor(from.buffer()),
                                                 include.isSystem, include_paths))
                buffer = found->id;
        }
        std::string resolved;
        if (buffer.valid()) {
            const auto& full_path = sm.getFullPath(buffer);
            if (!full_path.empty())
                resolved = uri_from_path(full_path);
        }
        resolutions.push_back(IncludeResolution{
            .from_uri = directive_origin(include.syntax->getFirstToken().location()),
            .spelling = std::string(include.path),
            .is_system = include.isSystem,
            .resolved_uri = std::move(resolved),
        });
    }

    for (const auto& diagnostic : tree.diagnostics()) {
        if (diagnostic.code != slang::diag::CouldNotOpenIncludeFile)
            continue;
        // The formatter renders "'<path>': <reason>"; the path is the first
        // argument, kept as a string by the emitter above.
        if (diagnostic.args.empty())
            continue;
        const auto* spelling = std::get_if<std::string>(&diagnostic.args.front());
        if (!spelling || spelling->empty())
            continue;
        resolutions.push_back(IncludeResolution{
            .from_uri = directive_origin(diagnostic.location),
            .spelling = *spelling,
            // A system include that found nothing is recorded as one: the
            // search it would re-run is a different search.  Taken from the
            // source, not from `spelling` -- see include_diagnostic_is_system().
            .is_system = include_diagnostic_is_system(sm, diagnostic.location),
            .resolved_uri = {},
        });
    }

    std::sort(resolutions.begin(), resolutions.end(),
              [](const IncludeResolution& a, const IncludeResolution& b) {
                  return std::tie(a.from_uri, a.spelling, a.is_system) <
                         std::tie(b.from_uri, b.spelling, b.is_system);
              });
    resolutions.erase(std::unique(resolutions.begin(), resolutions.end()), resolutions.end());
    return resolutions;
}

/// The `include`s written in @p uri itself.
///
/// A parse records every directive in its tree, headers included.  A shard is
/// per file, so it carries only its own: a nested header's directives belong to
/// that header's shard, and the preload requires that shard to be a hit before
/// it will reuse anything that included it, so the two compose.
static std::vector<IncludeResolution>
resolutions_written_in(const std::vector<IncludeResolution>& all, const std::string& uri) {
    std::vector<IncludeResolution> own;
    for (const auto& resolution : all) {
        if (resolution.from_uri == uri)
            own.push_back(resolution);
    }
    return own;
}

/// Digest the bytes this parse read, so the shard cache can key a shard on what
/// it was actually built from rather than on a later re-read of the file.
///
/// Only buffers slang loaded itself are digested: the file's own, and every
/// header it pulled in that was not seeded from the burst's text cache.  A
/// seeded buffer is whatever that cache held, which for a widely shared header
/// is its directives alone -- a digest of that would never match the file on
/// disk, and every shard depending on it would miss forever.  The parse that
/// first read such a header in full is the one that records it.
static void record_parsed_digests(
    DocumentState& state, std::string_view own_source,
    const std::unordered_map<std::string, IndexCache::Digest>& seeded) {
    if (!own_source.empty())
        state.parsed_texts.emplace(state.uri, own_source);
    if (!state.source_manager)
        return;
    for (const auto buffer : state.source_manager->getAllBuffers()) {
        const auto& full_path = state.source_manager->getFullPath(buffer);
        if (full_path.empty())
            continue;
        auto dependency_uri = uri_from_path(full_path);
        if (!state.include_dependency_set.contains(dependency_uri))
            continue;
        // A seeded header's digest is the one the cache carries for it, taken
        // when it was read in full; hashing the buffer would hash the
        // projection instead.  Everything else slang read itself, and is left
        // as text for the memo to hash at most once.
        if (const auto it = seeded.find(full_path.string()); it != seeded.end()) {
            state.parsed_digests.emplace(std::move(dependency_uri),
                                         std::make_pair(it->second.lo, it->second.hi));
            continue;
        }
        state.parsed_texts.emplace(std::move(dependency_uri),
                                   state.source_manager->getSourceText(buffer));
    }
}

/// Seed the headers the previous parse of this same buffer `include`d.
///
/// The candidate list is that parse's dependency set rather than everything the
/// cache holds: assignText() copies, so offering every open buffer's headers to
/// every keystroke would trade one read for several copies.  A header that
/// changed on disk was already dropped by the watcher path
/// (refresh_changed_extra_files), so nothing here needs to check the filesystem.
///
/// A header big enough for its bulk to be felt per keystroke is seeded as its
/// directives alone, provided its own shard was built from a parse of it on its
/// own.  See kDirectivesOnlySeedBytes for why size gates this.
static void preload_open_parse_headers(slang::SourceManager& sm, OpenParseHeaderCache& cache,
                                       const std::vector<std::string>& previous_dependencies,
                                       const std::unordered_set<std::string_view>& excluded,
                                       const std::unordered_set<std::string>& standalone_uris) {
    for (const auto& dependency_uri : previous_dependencies) {
        const auto path = normalize_filesystem_path(path_from_file_uri(dependency_uri)).string();
        if (path.empty() || excluded.contains(path))
            continue;
        auto text = cache.get(path);
        if (!text)
            continue;
        if (text->size() >= kDirectivesOnlySeedBytes && standalone_uris.contains(dependency_uri)) {
            if (auto directives = cache.get_directives(path, header_directives_only))
                text = std::move(directives);
        }
        sm.assignText(std::string_view(path), std::string_view(*text));
    }
}

/// Record the headers an open buffer's parse pulled in, so the next keystroke
/// can seed them instead of reading them again.
static void store_open_parse_headers(const slang::SourceManager& sm, const DocumentState& state,
                                     OpenParseHeaderCache& cache,
                                     const std::unordered_set<std::string_view>& excluded) {
    for (const auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (full_path.empty())
            continue;
        // Normalize before using this as a cache key: preload_open_parse_headers()
        // looks entries up by normalize_filesystem_path(path_from_file_uri(...)),
        // and slang's own resolved path does not go through that normalization.
        // On a filesystem where the project path crosses a symlink or a short
        // (8.3) name the two spellings differ, so storing under the raw path
        // left get() unable to ever find what was just stored.
        const auto path_string = normalize_filesystem_path(full_path).string();
        if (excluded.contains(path_string))
            continue;
        // Same reasoning as store_header_texts(): the dependency set is what
        // separates genuine `include targets from seeded buffers and overlays.
        if (!state.include_dependency_set.contains(uri_from_path(full_path)))
            continue;
        cache.store(path_string, sm.getSourceText(buffer));
    }
}

/// Record the headers this parse pulled in, so sibling files in the same burst
/// can be seeded from memory instead of re-reading them.
static void store_header_texts(const slang::SourceManager& sm, const DocumentState& state,
                               HeaderTextCache& cache, uint64_t generation,
                               const std::unordered_set<std::string_view>& excluded,
                               bool count_as_burst_parse) {
    std::vector<HeaderTextCache::ParsedHeader> headers;
    for (const auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (full_path.empty())
            continue;
        auto path_string = full_path.string();
        if (excluded.contains(path_string))
            continue;
        // Only genuine `include dependencies of this parse.  Seeded buffers and
        // open-buffer overlays also live in this SourceManager, and the
        // dependency set is what distinguishes them.
        if (!state.include_dependency_set.contains(uri_from_path(full_path)))
            continue;
        headers.emplace_back(std::move(path_string), sm.getSourceText(buffer));
    }
    // Handed over in one call on purpose: this parse and the headers it wanted
    // have to enter the cache together or a concurrent seed_candidates() reads a
    // half-updated popularity ratio.  See HeaderTextCache::record_parse().
    cache.record_parse(generation, headers, count_as_burst_parse);
}

/// Source text of the buffer @p uri was loaded into.
///
/// getAllBuffers() is documented as not thread safe; this is safe only because
/// every background worker owns its SourceManager.
static std::string_view header_source_text(const slang::SourceManager& sm,
                                           const std::string& uri) {
    for (const auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (full_path.empty())
            continue;
        if (uri_from_path(full_path) == uri)
            return sm.getSourceText(buffer);
    }
    return {};
}

/// The key store_header_texts() files @p uri's text under.
///
/// Taken from the SourceManager rather than derived from the URI so it is the
/// same spelling store_header_texts() used; slang's resolved path does not go
/// through normalize_filesystem_path(), and a key that differs by a symlink or a
/// short name would replace nothing.
static std::string header_cache_key(const slang::SourceManager& sm, const std::string& uri) {
    for (const auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (!full_path.empty() && uri_from_path(full_path) == uri)
            return full_path.string();
    }
    return {};
}

/// Where a line's block comments begin and end, for the projection below.
struct LineCommentSpan {
    /// End of a block comment that was already open when the line started and
    /// closed on it -- so the text before this offset belongs to that comment.
    /// Zero when the line did not start inside one.
    size_t lead_end{0};
    /// Start of a block comment still open when the line ended, or the line's
    /// length when none is.  Text from here on is the beginning of a comment
    /// whose closing `*/` is on a line the projection drops.
    size_t open_start{0};
    /// The first character that is neither whitespace nor a comment.
    size_t text_start{0};
};

/// Whether @p line's first thing that is neither whitespace nor a comment is a
/// backtick, updating @p in_block_comment for the line that follows and
/// reporting @p span so the caller can emit the line without its comments.
///
/// The comment state has to be carried whether or not the answer is already
/// known, or a dropped line that opens a block comment would leave a later
/// `define inside it looking like a directive.
static bool line_starts_directive(std::string_view line, bool& in_block_comment,
                                  LineCommentSpan& span) {
    span = LineCommentSpan{0, line.size(), 0};
    // Whether the comment currently open was opened on this line, which is what
    // separates a lead-in the caller must blank from a tail it must cut.
    bool opened_here = false;
    bool starts = false;
    bool decided = false;
    for (size_t i = 0; i < line.size();) {
        if (in_block_comment) {
            if (line.compare(i, 2, "*/") == 0) {
                in_block_comment = false;
                i += 2;
                if (opened_here) {
                    opened_here = false;
                    span.open_start = line.size(); // closed again; nothing hangs over
                } else {
                    span.lead_end = i;
                }
            } else {
                ++i;
            }
            continue;
        }
        if (line.compare(i, 2, "//") == 0)
            break;
        if (line.compare(i, 2, "/*") == 0) {
            in_block_comment = true;
            opened_here = true;
            span.open_start = i;
            i += 2;
            continue;
        }
        if (line[i] == '"') {
            // Skipped rather than scanned: a backtick or a /* inside a string
            // literal is neither a directive nor a comment.
            ++i;
            while (i < line.size() && line[i] != '"') {
                if (line[i] == '\\' && i + 1 < line.size())
                    ++i;
                ++i;
            }
            ++i;
            decided = true;
            continue;
        }
        if (!decided && std::isspace(static_cast<unsigned char>(line[i])) == 0) {
            starts = line[i] == '`';
            span.text_start = i;
            decided = true;
        }
        ++i;
    }
    return starts;
}

/// Whether the backtick at @p tick of @p line is of a directive, and not of a
/// call of a macro.
static bool is_real_directive(std::string_view line, size_t tick) {
    auto end = tick + 1;
    while (end < line.size() && syntax_fragment_edge_is_wordlike(line[end]))
        ++end;
    return slang::parsing::LexerFacts::getDirectiveKind(line.substr(tick + 1, end - tick - 1),
                                                        true) !=
           slang::syntax::SyntaxKind::MacroUsage;
}

/// @p text with everything but its preprocessor directives blanked out.
///
/// A call of a macro is not kept: what it stands for is a declaration or a
/// statement, which the header's own shard has, and kept it stands alone, where
/// it is a syntax error (or, called over several lines, never ends).
///
/// What an includer needs from a header is what the preprocessor does with it.
/// A `define is genuinely per-includer — its body means whatever it expands to
/// where it is used — so every file has to see it again.  A declaration is not:
/// since shard scoping the header's own shard is where its declarations live and
/// what every other file resolves against, so re-reading the header's bulk once
/// per includer buys nothing and costs O(files x header), which on an HPC design
/// is the largest file in the project multiplied by its includer count.
///
/// Dropped lines become empty rather than disappearing, so every directive keeps
/// the line number it is written on: a macro expansion carries the location of
/// its definition, and anything that resolves one back to the header would
/// otherwise report the wrong line.
///
/// A kept line is emitted without any block comment that crosses a line
/// boundary, because the other end of such a comment is on a line this drops.
/// Both directions lost macros before they were handled:
///
///   * a directive whose trailing `/*` closed on a later line was kept with the
///     comment left open, so everything after it -- every later `define in the
///     header -- was swallowed, and the includer got "block comment unclosed at
///     end of file" on a header that parses cleanly on its own;
///   * a directive written after a `*/` that closed a comment opened earlier was
///     dropped outright, because the line *started* inside a comment even though
///     the directive did not.
///
/// So the comment text is cut and the lead-in blanked, which leaves the
/// directive itself and its columns untouched and can never emit half a comment.
static std::string header_directives_only(std::string_view text) {
    std::string projected;
    projected.reserve(text.size() / 8 + 64);

    bool in_block_comment = false;
    bool continuing = false;
    size_t pos = 0;
    while (pos < text.size()) {
        const auto eol = text.find('\n', pos);
        const auto line_end = eol == std::string_view::npos ? text.size() : eol;
        const auto line = text.substr(pos, line_end - pos);

        LineCommentSpan span;
        const bool directive = line_starts_directive(line, in_block_comment, span) &&
                               is_real_directive(line, span.text_start);
        const bool keep = continuing || directive;

        // Everything the directive needs sits between the comment that ended on
        // this line and the one that starts on it; both ends belong to lines
        // that are dropped, so neither can be emitted.
        std::string_view body = line.substr(span.lead_end, span.open_start - span.lead_end);
        if (keep) {
            // Blanked rather than removed: a directive keeps the column it is
            // written in, for the same reason a dropped line keeps its place.
            projected.append(span.lead_end, ' ');
            projected.append(body);
        }

        while (!body.empty() && (body.back() == '\r' || body.back() == '\n'))
            body.remove_suffix(1);
        // Read off what was emitted, not off the original: a backslash inside a
        // comment this cut is not a line continuation of the text that remains.
        continuing = keep && !body.empty() && body.back() == '\\';

        if (eol == std::string_view::npos)
            break;
        projected.push_back('\n');
        pos = eol + 1;
    }
    return projected;
}

/// Serve the rest of the burst @p header_uri's directives alone, now that a
/// shard records its declarations.  @p includer_sm is a parse that read it.
static void project_standalone_header(HeaderTextCache& header_texts,
                                      const slang::SourceManager& includer_sm,
                                      const std::string& header_uri, uint64_t generation) {
    if (const auto key = header_cache_key(includer_sm, header_uri); !key.empty())
        header_texts.project(generation, key,
                             header_directives_only(header_source_text(includer_sm, header_uri)));
}

/// Fills SyntaxIndex::unlisted_names and macro_words of @p index, the shard of the file at
/// @p uri whose whole text is @p text.
static void list_unlisted_names(SyntaxIndex& index, std::string_view text) {
    std::vector<std::string> names;
    if (index.names)
        for (const auto& each : names::unread_names(text, *index.names))
            names.emplace_back(each.name);
    std::ranges::sort(names);
    names.erase(std::ranges::unique(names).begin(), names.end());
    index.unlisted_names = std::move(names);
    index.lists_unlisted_names = true;
    index.macro_words = names::macro_words(text);
    index.includes_named = names::includes_in(text);
    const auto digest = IndexCache::digest_source_buffer(text);
    index.text_digest = {digest.lo, digest.hi};
}

/// Whether a file parsed on its own is read there as where it is `include`d, so
/// that the shard of that parse is the file: it has no error, and skips nothing
/// that the macros of an includer may have it read.
static bool reads_alone(slang::syntax::SyntaxTree& tree, const SyntaxIndex& index) {
    return index.unlisted_names.empty() &&
           std::ranges::none_of(tree.diagnostics(), [](const slang::Diagnostic& diag) {
               const auto severity = slang_diagnostic_severity(diag.code);
               return severity == slang::DiagnosticSeverity::Error ||
                      severity == slang::DiagnosticSeverity::Fatal;
           });
}

struct BuiltHeaderShard {
    std::string uri;
    std::shared_ptr<const SyntaxIndex> index;
    /// Built from a parse of the header by itself, so the shard is the
    /// authoritative record of its declarations — the condition for serving an
    /// includer its directives alone.  See ShardStore::stands_alone().
    bool stands_alone{false};
    /// Built from an editor buffer's unsaved text rather than from the file.
    ///
    /// Such a shard must never be written to the on-disk cache.  A shard is
    /// keyed on a digest of the bytes the parse read, and the digest recorded
    /// for this header in this burst is the *disk* one -- some includer read it
    /// from disk before the buffer was opened.  Writing this index under that
    /// key is a hit that is wrong on every future launch, which is the one
    /// failure mode the cache has no way to detect.
    bool from_open_buffer{false};
    /// The header's parse on its own, kept when the header is also a filelist
    /// entry this burst adopted (ListedHeader::Adopted): that parse is the one
    /// the filelist queue would have made, so it serves as the file's shard too.
    std::shared_ptr<const SyntaxIndex> own_index;
    /// How that parse resolved its `include`s: it can take one that the
    /// includer's reading of the file skips.
    std::vector<IncludeResolution> own_include_resolutions;
};

/// How a claimed header that is also a filelist entry, parsed with the same
/// inputs, is built.  Either way the file is parsed once per burst, not twice.
enum class ListedHeader {
    /// Taken off the queue: the header's own parse is the file's parse.
    Adopted,
    /// The file's own parse already found it does not stand alone, so the
    /// standalone parse would only fail again; go straight to the includer.
    KnownFragment,
};

static std::vector<BuiltHeaderShard>
build_header_shards(const std::vector<std::string>& headers_to_build, const DocumentState& includer,
                    const std::vector<std::string>& defines,
                    const std::vector<std::filesystem::path>& include_dirs,
                    const std::vector<OpenTextOverlay>& open_overlays,
                    HeaderTextCache& header_texts, uint64_t generation,
                    DocumentState* parsed_digest_sink = nullptr,
                    const std::unordered_map<std::string, ListedHeader>* listed = nullptr);

static std::shared_ptr<DocumentState>
make_file_state_with_options(const std::filesystem::path& path,
                             const std::vector<std::string>& defines,
                             const std::vector<std::filesystem::path>& include_dirs,
                             const std::vector<OpenTextOverlay>& open_overlays = {},
                             bool retain_text = false,
                             HeaderTextCache* header_texts = nullptr,
                             uint64_t generation = 0,
                             bool collect_diagnostics = true,
                             bool restrict_index_to_own_file = false,
                             bool count_as_burst_parse = true) {
    const auto start = Clock::now();
    const auto norm = normalize_filesystem_path(path);
    const std::string norm_string = norm.string();
    const std::string uri = uri_from_path(norm);

    auto sm = make_lsp_source_manager();
    std::unordered_set<std::string_view> header_cache_excluded;
    std::unordered_map<std::string, IndexCache::Digest> seeded_header_paths;
    if (header_texts) {
        header_cache_excluded = header_cache_excluded_paths(open_overlays, norm_string);
        preload_cached_header_texts(*sm, *header_texts, generation, header_cache_excluded,
                                    seeded_header_paths);
    }
    preload_open_text_overlays(*sm, open_overlays, norm_string);
    slang::parsing::PreprocessorOptions ppo;
    ppo.predefines = defines;
    ppo.additionalIncludePaths = include_dirs;
    slang::Bag bag;
    // Moved in, not copied.  `Bag::set` takes its argument by const reference
    // when it can, and stores it in a `std::any` by value -- so binding an
    // lvalue here made a second copy of PreprocessorOptions, which carries the
    // whole `+incdir+` list and the define list.  A design with a few hundred
    // include directories therefore paid two vector copies per parse: per
    // keystroke on the edit path, and per file during an indexing burst.
    // Nothing reads `ppo` afterwards.
    bag.set(std::move(ppo));

    auto tree_or_error = slang::syntax::SyntaxTree::fromFile(norm.string(), *sm, bag);
    if (!tree_or_error)
        return nullptr;

    // fromFile already loaded source into SourceManager; read text from there
    // instead of opening the file a second time.  On NFS this avoids an extra
    // open + stat + read per indexed file.
    // The buffer the tree was parsed from, not the one its root node starts in:
    // a file whose first line is an `include has its first token in the header,
    // so the root-node spelling hands back the *header's* text as if it were
    // this file's.  See SyntaxIndex::build(), which scopes on the same identity.
    std::string_view sm_source;
    if (const auto& t = *tree_or_error; t) {
        if (const auto own_buffers = t->getSourceBufferIds(); !own_buffers.empty())
            sm_source = sm->getSourceText(own_buffers.front());
    }

    auto state = std::make_shared<DocumentState>(uri, retain_text ? std::string(sm_source)
                                                                  : std::string{},
                                                 nullptr);
    state->normalized_path = norm.string();
    if (retain_text)
        cache_document_end_position(*state);
    state->source_manager = std::move(sm);
    state->tree = std::move(*tree_or_error);
    state->include_dependencies = collect_include_dependency_uris(*state->source_manager, uri);
    state->include_dependency_set.insert(state->include_dependencies.begin(),
                                         state->include_dependencies.end());
    record_parsed_digests(*state, sm_source, seeded_header_paths);
    if (state->tree)
        state->include_resolutions =
            collect_include_resolutions(*state->tree, *state->source_manager, uri);
    if (header_texts)
        store_header_texts(*state->source_manager, *state, *header_texts, generation,
                           header_cache_excluded, count_as_burst_parse);
    if (state->tree) {
        // A restricted build indexes only this file's own declarations;
        // whatever it `include`s becomes one shard per header,
        // built once per indexing burst by build_claimed_headers().
        state->index = SyntaxIndex::build(
            *state->tree, sm_source, IndexDepth::Declarations,
            restrict_index_to_own_file ? std::string_view(uri) : std::string_view{});
        state->index.include_dependencies = state->include_dependencies;
        state->index.names = names::build(*state->tree, std::span(&uri, 1)).front().graph;
        list_unlisted_names(state->index, sm_source);
    }
    // Formatting a diagnostic renders its message and resolves its line, and the
    // background index path throws the result away: only the shard is committed.
    // A project that parses with errors would pay that per file for nothing.
    if (collect_diagnostics)
        collect_parse_diagnostics(*state, uri);
    log_perf("make_file_state_with_options " + uri, start);
    return state;
}

/// Build one shard per claimed header, using @p includer as the parse that
/// pulled them in.  Runs outside map_mutex_: it parses.
///
/// The caller's claim is what keeps two workers off the same header.  @p includer
/// may be an open buffer's snapshot — its text is unsaved, but a header's own
/// shard is built from the header, so an open includer can claim just as well as
/// a closed one.
static std::vector<BuiltHeaderShard>
build_header_shards(const std::vector<std::string>& headers_to_build, const DocumentState& includer,
                    const std::vector<std::string>& defines,
                    const std::vector<std::filesystem::path>& include_dirs,
                    const std::vector<OpenTextOverlay>& open_overlays,
                    HeaderTextCache& header_texts, uint64_t generation,
                    DocumentState* parsed_digest_sink,
                    const std::unordered_map<std::string, ListedHeader>* listed) {
    std::vector<BuiltHeaderShard> built;
    built.reserve(headers_to_build.size());
    // Headers that did not parse standalone, in the order they were claimed.
    // They are sharded together after this loop, from one walk of the
    // includer's tree; see below.
    std::vector<std::string> derived_uris;
    for (const auto& header_uri : headers_to_build) {
        // Parse the header on its own.  Deriving its shard from an includer's
        // tree cannot express "the header's declarations": the restriction
        // meant to do that does not filter, because
        // SourceFileIdResolver::wants_declaration() keeps every declaration
        // when no mentions provider is set.  What landed under the header's
        // URI was therefore a copy of whichever includer claimed it first —
        // its modules and ports, scoped to its module, and none of the
        // header's own declarations when the `include sits at file scope.
        std::shared_ptr<SyntaxIndex> header_index;

        // A header that is itself an open buffer is served from that buffer,
        // not from the file.  make_file_state_with_options() reaches the header
        // through SyntaxTree::fromFile(), and preload_open_text_overlays()
        // deliberately skips the overlay for the path being parsed -- so the
        // one file whose unsaved text matters most here was the one file that
        // could not supply it, and the header's own shard went on describing
        // what was last saved.  Every includer reparsed in the same burst sees
        // the new text through the overlay, so the index ends up holding both
        // answers at once and which one a lookup finds depends on the order it
        // walks the shards in.
        const DocumentState* open_header = nullptr;
        for (const auto& overlay : open_overlays) {
            if (!overlay.state || !overlay.state->tree)
                continue;
            if (overlay.uri == header_uri) {
                open_header = overlay.state.get();
                break;
            }
        }
        if (open_header) {
            // The same build the disk path does, over the buffer's own tree:
            // make_state() parsed it as a whole file, which is what "the header
            // on its own" means here too.
            auto index = SyntaxIndex::build(*open_header->tree, std::string_view(open_header->text),
                                            IndexDepth::Declarations, std::string_view(header_uri));
            index.include_dependencies = open_header->include_dependencies;
            index.names = names::build(*open_header->tree, std::span(&header_uri, 1)).front().graph;
            list_unlisted_names(index, open_header->text);
            if (reads_alone(*open_header->tree, index)) {
                built.push_back(BuiltHeaderShard{
                    .uri = header_uri,
                    .index = std::make_shared<SyntaxIndex>(std::move(index)),
                    .stands_alone = true,
                    .from_open_buffer = true,
                });
            } else {
                // A fragment -- a port list, a class body -- has no tree of its
                // own either way, so it is derived from the includer below.
                // That tree already carries this buffer's unsaved text: the
                // overlay is skipped only for the file being parsed, and here
                // that file is the includer, not the header.
                derived_uris.push_back(header_uri);
                built.push_back(BuiltHeaderShard{
                    .uri = header_uri,
                    .stands_alone = false,
                    .from_open_buffer = true,
                });
            }
            // No projection either way: the burst's header-text cache only ever
            // holds on-disk text, see header_cache_excluded_paths().
            continue;
        }

        std::optional<ListedHeader> role;
        if (listed) {
            if (const auto it = listed->find(header_uri); it != listed->end())
                role = it->second;
        }
        const bool adopted = role == ListedHeader::Adopted;
        if (role == ListedHeader::KnownFragment) {
            derived_uris.push_back(header_uri);
            built.push_back(BuiltHeaderShard{.uri = header_uri, .stands_alone = false});
            continue;
        }

        auto header_state = make_file_state_with_options(
            path_from_file_uri(header_uri), defines, include_dirs, open_overlays,
            /*retain_text=*/false, &header_texts, generation,
            /*collect_diagnostics=*/true, /*restrict_index_to_own_file=*/true,
            // Burst bookkeeping, not a file of the project: counting it would
            // make the header look less shared than every file that includes it
            // proves it is.  See HeaderTextCache::record_parse().
            /*count_as_burst_parse=*/false);
        // A header parsed on its own read its own bytes, which is the one
        // reading of it the shard cache can key its shard on: the includer's
        // parse may have been served the burst's directives-only projection
        // instead.  See DocumentState::parsed_digests.
        if (parsed_digest_sink && header_state) {
            for (const auto& [digest_uri, digest] : header_state->parsed_digests)
                parsed_digest_sink->parsed_digests.try_emplace(digest_uri, digest);
            // The text points into header_state's SourceManager, which this
            // shard's DocumentState does not own -- so it is hashed now, while
            // that manager is still alive, rather than carried as a view.
            for (const auto& [text_uri, text] : header_state->parsed_texts) {
                if (parsed_digest_sink->parsed_digests.contains(text_uri))
                    continue;
                const auto digest = IndexCache::digest_source_buffer(text);
                parsed_digest_sink->parsed_digests.try_emplace(text_uri,
                                                               std::make_pair(digest.lo,
                                                                              digest.hi));
            }
        }
        const bool stands_alone = header_state && header_state->tree &&
                                  reads_alone(*header_state->tree, header_state->index);
        std::shared_ptr<const SyntaxIndex> own_index;
        if (adopted && header_state && header_state->tree && !stands_alone)
            own_index = std::make_shared<const SyntaxIndex>(std::move(header_state->index));
        if (stands_alone) {
            header_index = std::make_shared<SyntaxIndex>(std::move(header_state->index));
            if (adopted)
                own_index = header_index;

            // Its declarations are now recorded, so the rest of the burst
            // only needs its directives.  Serving the projection through the
            // same cache the full text came from is what makes the saving
            // reach the files still queued: at most one file per worker can
            // already be reading the header when this runs, and every file
            // after them is seeded from here.  A header open in the editor
            // was never stored, so it is never projected.
            project_standalone_header(header_texts, *includer.source_manager, header_uri,
                                      generation);
        } else {
            // A header that is a textual fragment — a port list, a module
            // opened in one file and closed in another, a class body a package
            // `include`s — has no tree of its own to index, so its shard has to
            // come from the includer that pulled it in.  Deferred: one walk of
            // that tree serves all of them (see below).
            derived_uris.push_back(header_uri);
        }
        std::vector<IncludeResolution> own_resolutions;
        if (own_index)
            own_resolutions = std::move(header_state->include_resolutions);
        built.push_back(BuiltHeaderShard{
            .uri = header_uri,
            .index = std::move(header_index),
            .stands_alone = stands_alone,
            .own_index = std::move(own_index),
            .own_include_resolutions = std::move(own_resolutions),
        });
    }

    if (!derived_uris.empty() && includer.tree) {
        // One walk, then split, rather than one walk per header.  Restricting
        // the build to a single header does not make the walk any cheaper — it
        // still visits every node of the includer's tree and only discards what
        // it finds — so N headers cost N x the includer.  A package that
        // `include`s its whole library is exactly that shape: UVM's uvm_pkg.sv
        // pulls in 116 fragments across 86k lines, and re-walking it once per
        // fragment was 11.3 s of a 12.5 s project index.
        //
        // The walk is unrestricted so every fragment's declarations are found
        // in it, and split_by_source_file() then keeps each entry with the file
        // it came from.  That also fixes what the per-header build could not
        // express: with no mentions provider set, its restriction did not
        // filter declarations at all, so each fragment's shard was a copy of
        // the whole includer's — 116 copies of UVM, which is where the start-up
        // memory went.
        //
        // No source text is passed: this build is not restricted to a file.
        auto derived = SyntaxIndex::build(*includer.tree, {}, IndexDepth::Declarations)
                           .split_by_source_file(derived_uris);
        // Both lists were appended to in the loop above, so the nth shard that
        // did not stand alone is the nth entry of derived_uris.
        auto graphs = names::build(*includer.tree, derived_uris);
        for (size_t i = 0; i < derived.size(); ++i)
            derived[i].names = std::move(graphs[i].graph);
        size_t next = 0;
        for (auto& shard : built) {
            if (shard.stands_alone)
                continue;
            auto& index = derived[next++];
            // No `include_dependencies`: this parse read all of them for the includer,
            // whose own list has them.
            if (const auto text = header_source_text(*includer.source_manager, shard.uri);
                !text.empty())
                list_unlisted_names(index, text);
            shard.index = std::make_shared<SyntaxIndex>(std::move(index));
        }
    }
    return built;
}

Analyzer::~Analyzer() { stop(); }

void Analyzer::stop() {
    if (stopped_.exchange(true))
        return;

    // First: it holds shared_ptrs into the shards the rest of teardown is about to
    // drop, and it takes map_mutex_ to check its generation.
    index_cache_writer_.stop();

    // Both flags before either join, and whether or not a thread is there to
    // stop: each closes, under the mutex its threads are started under, the
    // door the other threads could still start one through (an indexer's
    // publish asks an open header to parse again).  From here on neither
    // parse_worker_ nor the indexer's threads change.
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_stop_.store(true);
    }
    parse_cv_.notify_all();
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        indexer_.request_stop();
    }

    if (parse_worker_.joinable())
        parse_worker_.join();
    indexer_.join();
}

/// A file that `include`s the buffer being parsed, or one of those.
struct IncluderFile {
    std::string path;
    /// Its open buffer, or null to read it from disk.
    std::shared_ptr<const DocumentState> open_state;
    std::string uri;
};

/// A file that `include`s the buffer being parsed.
struct IncluderCandidate : IncluderFile {
    /// Files that `include` this one: it is a step on their way to the buffer
    /// (pkg.sv -> seq_list.sv -> this), so they are asked through it first.
    std::vector<IncluderFile> outers;
};

/// The macro names @p text uses and defines, by a token scan with no parse:
/// `name, `ifdef/`ifndef/`elsif name, and `name`` (a paste, whose full name is
/// only known at expansion) as a prefix.  Comments are not skipped; a name
/// written in one only costs an extra macro.
struct MacroNameScan {
    std::set<std::string, std::less<>> uses;
    std::set<std::string, std::less<>> prefixes;
    /// Names the text (re)defines or `undef's for certain, which its includer's
    /// value must not shadow: everything except a default, below.
    std::set<std::string, std::less<>> defines;
};

static void scan_macro_names(std::string_view text, MacroNameScan& scan) {
    const auto ident_at = [&](size_t at) {
        size_t end = at;
        while (end < text.size() &&
               (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' ||
                (end > at && text[end] == '$')))
            ++end;
        if (end == at || std::isdigit(static_cast<unsigned char>(text[at])))
            return std::string_view{};
        return text.substr(at, end - at);
    };
    // A `define directly inside `ifndef NAME for the same NAME is a default
    // (`ifndef W `define W 32 `endif): the includer's W must still win.  Unless
    // that `ifndef is the file's include guard, wrapping the whole text.
    struct Frame {
        std::string_view name;
        bool ifndef;
        size_t index;
    };
    std::vector<Frame> frames;
    std::vector<std::string_view> guard_defines;  // defaults directly inside frame 0
    size_t frames_opened = 0;
    bool first_is_guard_candidate = false;
    size_t first_closed_at = std::string_view::npos;
    size_t last_directive = 0;
    bool seen_directive = false;
    for (auto at = text.find('`'); at != std::string_view::npos; at = text.find('`', at + 1)) {
        const auto name = ident_at(at + 1);
        if (name.empty())
            continue;
        const size_t end = at + 1 + name.size();
        const auto arg_at = text.find_first_not_of(" \t", end);
        const auto arg = arg_at == std::string_view::npos ? std::string_view{} : ident_at(arg_at);
        if (name == "ifdef" || name == "ifndef") {
            if (!seen_directive && frames_opened == 0)
                first_is_guard_candidate = name == "ifndef";
            frames.push_back({arg, name == "ifndef", frames_opened++});
            if (!arg.empty())
                scan.uses.emplace(arg);
        } else if (name == "elsif" || name == "else") {
            if (!frames.empty())
                frames.back().ifndef = false;
            if (name == "elsif" && !arg.empty())
                scan.uses.emplace(arg);
        } else if (name == "endif") {
            if (!frames.empty()) {
                if (frames.back().index == 0)
                    first_closed_at = at;
                frames.pop_back();
            }
        } else if (name == "define" || name == "undef") {
            if (!arg.empty()) {
                const bool is_default = name == "define" && !frames.empty() &&
                                        frames.back().ifndef && frames.back().name == arg;
                if (!is_default)
                    scan.defines.emplace(arg);
                else if (frames.back().index == 0)
                    guard_defines.push_back(arg);
            }
        } else if (text.substr(end, 2) == "``") {
            scan.prefixes.emplace(name);
        } else {
            scan.uses.emplace(name);
        }
        seen_directive = true;
        last_directive = at;
        at = end - 1;
    }
    // Frame 0 is the guard when it is the first directive and its `endif the last.
    if (first_is_guard_candidate && first_closed_at == last_directive)
        scan.defines.insert(guard_defines.begin(), guard_defines.end());
}

/// Where the `include at @p spelled from @p includer_path resolves: slang's
/// search order, the first directory that has the name.  Empty when none does.
static std::string resolve_include_text_path(const std::filesystem::path& spelled,
                                             const std::string& includer_path,
                                             const std::vector<std::filesystem::path>& include_dirs) {
    namespace fs = std::filesystem;
    std::vector<fs::path> search{fs::path(includer_path).parent_path() / spelled};
    for (const auto& dir : include_dirs)
        search.push_back(dir / spelled);
    for (const auto& candidate : search) {
        const auto normalized = normalize_filesystem_path(candidate);
        std::error_code ec;
        if (fs::exists(normalized, ec))
            return normalized.string();
    }
    return {};
}

static std::optional<std::string> overlay_or_disk_text(const std::string& path,
                                                       const std::vector<OpenTextOverlay>& overlays) {
    for (const auto& overlay : overlays) {
        if (overlay.path == path && overlay.state)
            return overlay.state->text;
    }
    return read_file_text_optional(path);
}

using IncluderMacroTable = std::map<std::string, std::shared_ptr<const IncluderMacro>, std::less<>>;

/// One slang predefine holding @p macros.  One rather than one per macro:
/// slang copies its whole macro table per predefine, which for UVM's few
/// hundred macros is quadratic.  predefine() prepends "`define " and makes the
/// first '=' the separator, so the text leads with a sentinel it `undef's.
static std::string includer_predefine_text(std::span<const std::shared_ptr<const IncluderMacro>> macros) {
    constexpr std::string_view sentinel = "__lazyverilog_includer_context__";
    std::string text = std::string(sentinel) + "=1";
    for (const auto& macro : macros)
        text.append(macro->definition);
    return text.append("\n`undef ").append(sentinel);
}

/// @p def as its includer wrote it; null for one that spans buffers.
static std::shared_ptr<const IncluderMacro>
includer_macro_of(const slang::SourceManager& sm, const slang::syntax::DefineDirectiveSyntax& def) {
    const auto start = def.directive.location();
    const auto end = def.sourceRange().end();
    if (!start.valid() || !sm.isFileLoc(start) || end.buffer() != start.buffer())
        return nullptr;
    IncluderMacro macro;
    macro.name = std::string(def.name.valueText());
    const auto body =
        sm.getSourceText(start.buffer()).substr(start.offset(), end.offset() - start.offset());
    // A `line naming the file and an indent to the same column, so go to
    // definition, hover and anything declared by an expansion land where the
    // macro is really written rather than in the predefine buffer.
    macro.definition.append("\n`line ")
        .append(std::to_string(sm.getFileLineNumber(start)))
        .append(" \"")
        .append(uri_from_path(sm.getFullPath(start.buffer())))
        .append("\" 0\n")
        .append(sm.getColumnNumber(start) - 1, ' ')
        .append(body);
    MacroNameScan scan;
    scan_macro_names(body, scan);
    scan.uses.erase(macro.name);
    macro.uses.assign(scan.uses.begin(), scan.uses.end());
    macro.prefix_uses.assign(scan.prefixes.begin(), scan.prefixes.end());
    return std::make_shared<const IncluderMacro>(std::move(macro));
}

/// Adds to @p table the macros @p prefix (the start of @p path, up to an
/// `include) defines, preprocessed after the ones already in the table.  One the
/// prefix `undef's leaves the table.
static void collect_prefix_macros(std::string_view prefix, const std::string& path,
                                  const ParseInputs& inputs,
                                  const std::vector<OpenTextOverlay>& overlays,
                                  IncluderMacroTable& table) {
    auto sm = make_lsp_source_manager();
    preload_open_text_overlays(*sm, overlays, path);
    slang::parsing::PreprocessorOptions ppo;
    ppo.predefines = inputs.defines;
    if (!table.empty()) {
        IncluderMacros inherited;
        for (const auto& [name, macro] : table)
            inherited.push_back(macro);
        ppo.predefines.push_back(includer_predefine_text(inherited));
    }
    ppo.additionalIncludePaths = inputs.include_dir_paths;
    slang::Bag bag;
    bag.set(std::move(ppo));
    const auto tree = slang::syntax::SyntaxTree::fromText(prefix, *sm, std::string_view(path),
                                                          std::string_view(path), bag);
    const auto own_buffers = tree->getSourceBufferIds();
    // Sorted by name; an inherited macro missing from it was `undef'd.
    const auto defined = tree->getDefinedMacros();
    std::erase_if(table, [&](const auto& entry) {
        return !std::ranges::binary_search(
            defined, std::string_view(entry.first), {},
            [](const slang::syntax::DefineDirectiveSyntax* def) { return def->name.valueText(); });
    });
    for (const auto* def : defined) {
        // What the includer and its headers wrote.  Predefines -- the table
        // itself among them -- and built-ins are not.
        const auto start = def->directive.location();
        if (!start.valid() || !sm->isFileLoc(start) ||
            (!sm->getIncludedFrom(start.buffer()).valid() &&
             std::ranges::find(own_buffers, start.buffer()) == own_buffers.end()))
            continue;
        if (auto macro = includer_macro_of(*sm, *def))
            table.insert_or_assign(macro->name, std::move(macro));
    }
}

/// Fills @p table with the macros defined where @p text (the file at @p path)
/// first reaches @p header_path: directly, or through up to @p depth levels of
/// headers it includes (pkg.sv -> agent.svh -> drv.svh).  False when it never
/// does.  Include order decides, so the first inclusion -- the one a guard
/// lets through -- is the one that counts.
static bool macros_where_included(const std::string& header_path, const std::string& path,
                                  std::string_view text, const ParseInputs& inputs,
                                  const std::vector<OpenTextOverlay>& overlays,
                                  IncluderMacroTable& table, int depth) {
    namespace fs = std::filesystem;
    const auto header_name = fs::path(header_path).filename().string();
    constexpr std::string_view directive = "`include";
    for (auto at = text.find(directive); at != std::string_view::npos;
         at = text.find(directive, at + 1)) {
        const auto open = text.find_first_not_of(" \t", at + directive.size());
        if (open == std::string_view::npos || (text[open] != '"' && text[open] != '<'))
            continue;
        const auto close = text.find_first_of(text[open] == '"' ? "\"\n" : ">\n", open + 1);
        // An unterminated name is skipped although slang (patched) opens it:
        // it exists only while the closing quote is being typed.
        if (close == std::string_view::npos || text[close] == '\n')
            continue;
        fs::path spelled;
        try {
            spelled = fs::path(text.substr(open + 1, close - open - 1));
        } catch (const std::exception&) {
            continue;  // Windows: a name that does not convert names no file
        }
        const bool direct = spelled.filename() == header_name;
        if (!direct && depth == 0)
            continue;
        const auto resolved = resolve_include_text_path(spelled, path, inputs.include_dir_paths);
        if (resolved.empty() || resolved == path)
            continue;
        if (resolved == header_path) {
            collect_prefix_macros(text.substr(0, at), path, inputs, overlays, table);
            return true;
        }
        if (depth == 0)
            continue;
        const auto nested = overlay_or_disk_text(resolved, overlays);
        if (!nested || nested->find(header_name) == std::string::npos)
            continue;
        IncluderMacroTable inner = table;
        collect_prefix_macros(text.substr(0, at), path, inputs, overlays, inner);
        if (macros_where_included(header_path, resolved, *nested, inputs, overlays, inner,
                                  depth - 1)) {
            table = std::move(inner);
            return true;
        }
    }
    return false;
}

/// One file preprocessed to its end, and which macros exist at every `include on
/// the way.  A package `include`s a hundred class files, and each of them, read
/// alone, needs the macros defined before it.
struct IncluderWalk {
    struct Event {
        enum Kind { Define, Undef, UndefAll } kind;
        std::shared_ptr<const IncluderMacro> macro; ///< Define
        std::string name;                           ///< Undef
    };
    struct Inclusion {
        std::string path;
        size_t parent;       ///< into `inclusions`, or npos for the file itself
        size_t events_before;
    };
    static constexpr size_t npos = size_t(-1);

    std::vector<Event> events;
    std::vector<Inclusion> inclusions;
    /// Every file read, and directive_lines_hash() of what was read.
    std::unordered_map<std::string, size_t> paths;
    /// The file names its `include`s ask for, found or not.
    std::unordered_set<std::string> names;

    /// The first inclusion of @p path, inside @p within unless that is npos.
    size_t find(const std::string& path, size_t within = npos) const {
        if (!paths.contains(path))
            return npos;
        for (size_t i = within == npos ? 0 : within + 1; i < inclusions.size(); ++i) {
            if (inclusions[i].path != path)
                continue;
            auto around = inclusions[i].parent;
            while (around != within && around != npos)
                around = inclusions[around].parent;
            if (around == within)
                return i;
        }
        return npos;
    }

    std::shared_ptr<const IncluderMacros> macros_at(size_t inclusion) const {
        std::map<std::string_view, const std::shared_ptr<const IncluderMacro>*> defined;
        for (size_t i = 0; i < inclusions[inclusion].events_before; ++i) {
            const auto& event = events[i];
            if (event.kind == Event::Define)
                defined.insert_or_assign(event.macro->name, &event.macro);
            else if (event.kind == Event::Undef)
                defined.erase(event.name);
            else
                defined.clear();
        }
        IncluderMacros macros;
        macros.reserve(defined.size());
        for (const auto& [name, macro] : defined)
            macros.push_back(*macro);
        return std::make_shared<const IncluderMacros>(std::move(macros));
    }
};

/// What @p text writes that another file's macros can depend on: every line with
/// a directive or a macro use, where it stands, and what comments out others.
static size_t directive_lines_hash(std::string_view text) {
    size_t hash = 0;
    const auto mix = [&](size_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    bool continued = false;
    size_t line = 0;
    for (size_t at = 0; at < text.size(); ++line) {
        const auto end = std::min(text.find('\n', at), text.size());
        auto here = text.substr(at, end - at);
        if (here.ends_with('\r'))
            here.remove_suffix(1);
        if (continued || here.find('`') != std::string_view::npos ||
            here.find("/*") != std::string_view::npos || here.find("*/") != std::string_view::npos) {
            mix(line);
            mix(std::hash<std::string_view>{}(here));
            continued = here.ends_with('\\');
        }
        at = end + 1;
    }
    return hash;
}

static std::shared_ptr<const IncluderWalk> walk_includer(std::string_view text,
                                                         const std::string& path,
                                                         const ParseInputs& inputs,
                                                         const std::vector<OpenTextOverlay>& overlays) {
    auto sm = make_lsp_source_manager();
    preload_open_text_overlays(*sm, overlays, path);
    slang::parsing::PreprocessorOptions ppo;
    ppo.predefines = inputs.defines;
    ppo.additionalIncludePaths = inputs.include_dir_paths;
    slang::Bag bag;
    bag.set(std::move(ppo));
    slang::BumpAllocator alloc;
    slang::Diagnostics diagnostics;
    slang::parsing::Preprocessor preprocessor(*sm, alloc, diagnostics, bag);
    const auto root = sm->assignText(std::string_view(path), text);
    preprocessor.pushSource(root);

    auto walk = std::make_shared<IncluderWalk>();
    // The buffer of each `include, which the directive itself does not know.
    std::vector<std::pair<const slang::syntax::SyntaxNode*, size_t>> includes;
    for (;;) {
        const auto token = preprocessor.next();
        for (const auto& trivia : token.trivia()) {
            if (trivia.kind != slang::parsing::TriviaKind::Directive)
                continue;
            const auto* node = trivia.syntax();
            if (const auto* define = node->as_if<slang::syntax::DefineDirectiveSyntax>()) {
                if (define->name.isMissing() || define->name.valueText().empty())
                    continue;
                if (auto macro = includer_macro_of(*sm, *define))
                    walk->events.push_back({IncluderWalk::Event::Define, std::move(macro), {}});
            } else if (const auto* undef = node->as_if<slang::syntax::UndefDirectiveSyntax>()) {
                walk->events.push_back(
                    {IncluderWalk::Event::Undef, nullptr, std::string(undef->name.valueText())});
            } else if (node->kind == slang::syntax::SyntaxKind::UndefineAllDirective) {
                walk->events.push_back({IncluderWalk::Event::UndefAll, nullptr, {}});
            } else if (node->kind == slang::syntax::SyntaxKind::IncludeDirective) {
                includes.emplace_back(node, walk->events.size());
            }
        }
        if (token.kind == slang::parsing::TokenKind::EndOfFile)
            break;
    }

    const auto metadata = preprocessor.getMetadata();
    std::unordered_map<const slang::syntax::SyntaxNode*, slang::BufferID> buffers;
    for (const auto& include : metadata.includeDirectives)
        if (include.buffer.id.valid())
            buffers.emplace(include.syntax, include.buffer.id);
    std::unordered_map<uint32_t, size_t> inclusion_of;
    for (const auto& [node, events_before] : includes) {
        const auto buffer = buffers.find(node);
        // Absent also for a file its guard skipped: that was not the first time.
        if (buffer == buffers.end() || inclusion_of.contains(buffer->second.getId()))
            continue;
        const auto parent = inclusion_of.find(sm->getIncludedFrom(buffer->second).buffer().getId());
        inclusion_of.emplace(buffer->second.getId(), walk->inclusions.size());
        walk->inclusions.push_back(
            {normalize_filesystem_path(sm->getFullPath(buffer->second)).string(),
             parent == inclusion_of.end() ? IncluderWalk::npos : parent->second, events_before});
        if (const auto& read = walk->inclusions.back().path; !walk->paths.contains(read))
            walk->paths.emplace(read, directive_lines_hash(sm->getSourceText(buffer->second)));
    }
    walk->paths.insert_or_assign(path, directive_lines_hash(text));
    for (const auto& include : metadata.includeDirectives) {
        const auto slash = include.path.find_last_of("/\\");
        walk->names.emplace(include.path.substr(slash == std::string_view::npos ? 0 : slash + 1));
    }
    return walk;
}

/// The walks of the includers asked about last.  A closed file's text is
/// revalidated by the watcher alone, as OpenParseHeaderCache's is; an open one's
/// by its directives.
class IncluderWalkCache {
  public:
    std::shared_ptr<const IncluderWalk>
    get(const std::string& path, std::string_view text,
        const std::shared_ptr<const ProjectParseInputs>& inputs,
        const std::vector<OpenTextOverlay>& open) {
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto& slot = entries_[path];
            if (!slot)
                slot = std::make_shared<Entry>();
            entry = slot;
            entry->used = ++clock_;
            if (entries_.size() > kMaxWalks)
                entries_.erase(std::ranges::min_element(entries_, {}, [](const auto& each) {
                    return each.second->used;
                }));
        }
        // Whoever else wants this one waits for it, and nobody for another.
        std::lock_guard<std::mutex> lock(entry->mutex);
        if (entry->walk && entry->inputs == inputs && still_as_read(*entry, path, text, open))
            return entry->walk;
        entry->inputs = inputs;
        entry->walk = walk_includer(text, path, inputs->for_path(path), open);
        entry->open.clear();
        for (const auto& overlay : open)
            if (overlay.state && entry->walk->paths.contains(overlay.path))
                entry->open.emplace(overlay.path, overlay.state);
        return entry->walk;
    }

    /// The file at @p path was written, created or deleted.
    void invalidate(const std::string& path) {
        const auto name = path.substr(path.find_last_of("/\\") + 1);
        std::lock_guard<std::mutex> lock(mutex_);
        std::erase_if(entries_, [&](const auto& each) {
            // One being walked right now may have read the old text.
            std::unique_lock<std::mutex> walking(each.second->mutex, std::try_to_lock);
            // By name also: a new file can stand before the one that was read.
            return !walking || !each.second->walk || each.second->walk->paths.contains(path) ||
                   each.second->walk->names.contains(name);
        });
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

  private:
    struct Entry {
        std::mutex mutex;
        std::shared_ptr<const ProjectParseInputs> inputs;
        std::shared_ptr<const IncluderWalk> walk;
        /// The buffers read from, or known to have the same directives.
        std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open;
        uint64_t used{0}; ///< guarded by the cache's mutex
    };

    static bool still_as_read(Entry& entry, const std::string& path, std::string_view text,
                              const std::vector<OpenTextOverlay>& open) {
        const auto& paths = entry.walk->paths;
        std::unordered_map<std::string, std::shared_ptr<const DocumentState>> now;
        for (const auto& overlay : open) {
            const auto read = paths.find(overlay.path);
            if (!overlay.state || read == paths.end())
                continue;
            const auto known = entry.open.find(overlay.path);
            if ((known == entry.open.end() || known->second != overlay.state) &&
                directive_lines_hash(overlay.state->text) != read->second)
                return false;
            now.emplace(overlay.path, overlay.state);
        }
        // Closed since: maybe without saving.
        for (const auto& [was_open, state] : entry.open)
            if (!now.contains(was_open)) {
                const auto disk = read_file_text_optional(was_open);
                if (!disk || directive_lines_hash(*disk) != paths.at(was_open))
                    return false;
            }
        if (!now.contains(path) && directive_lines_hash(text) != paths.at(path))
            return false;
        entry.open = std::move(now);
        return true;
    }

    static constexpr size_t kMaxWalks = 32;
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Entry>> entries_;
    uint64_t clock_{0};
};

Analyzer::Analyzer() : includer_walks_(std::make_shared<IncluderWalkCache>()) {}

/// How many headers deep an includer is followed.  UVM agents are one or two.
constexpr int kIncluderNestingDepth = 3;

/// The macros of the first of @p includers that reaches @p header_path,
/// nearest first and by path -- the order find_module() ranks same-name
/// modules in, so the choice is the same on every run.  A candidate other
/// files include is a step on their way here, so it is asked through them
/// first (nearest first too), and on its own only when none of them reaches
/// it.  Empty, not null, when none does: the caller keeps it so it is not
/// looked for again.  @p outer_from is set to the candidate they came from
/// when nothing included it: one that later turns out to be included is asked
/// again (see includer_gained_outer_locked()).
static std::shared_ptr<const IncluderMacros>
find_includer_macros(const std::string& header_path, std::vector<IncluderCandidate> includers,
                     const std::shared_ptr<const ProjectParseInputs>& all_inputs,
                     const std::vector<OpenTextOverlay>& overlays,
                     const std::vector<OpenTextOverlay>& all_open, IncluderWalkCache& walks,
                     std::string& outer_from) {
    const auto& inputs = *all_inputs;
    const auto nearest_first = [&](const IncluderFile& a, const IncluderFile& b) {
        const auto score_a = path_proximity_score(header_path, a.path);
        const auto score_b = path_proximity_score(header_path, b.path);
        return score_a == score_b ? a.path < b.path : score_a > score_b;
    };
    std::ranges::sort(includers, nearest_first);
    const auto text_of = [](const IncluderFile& file, std::optional<std::string>& disk)
        -> std::optional<std::string_view> {
        if (file.open_state)
            return std::string_view(file.open_state->text);
        if (!(disk = read_file_text_optional(file.path)))
            return std::nullopt;
        return std::string_view(*disk);
    };
    const auto found = [](IncluderMacroTable& table) {
        IncluderMacros macros;
        macros.reserve(table.size());
        for (auto& [name, macro] : table)
            macros.push_back(macro);
        return std::make_shared<const IncluderMacros>(std::move(macros));
    };
    for (auto& includer : includers) {
        std::optional<std::string> disk;
        const auto text = text_of(includer, disk);
        if (!text)
            continue;
        // pkg.sv -> seq_list.sv -> this: the macros seq_list.sv sees are the
        // ones pkg.sv defined before reaching it, and then its own.  The walk
        // goes to the candidate, not to this header: an outer file that also
        // includes this header bare, before the package, gives the package's.
        std::ranges::sort(includer.outers, nearest_first);
        for (const auto& outer : includer.outers) {
            std::optional<std::string> outer_disk;
            const auto outer_text = text_of(outer, outer_disk);
            if (!outer_text)
                continue;
            const auto walk = walks.get(outer.path, *outer_text, all_inputs, all_open);
            if (const auto through = walk->find(includer.path); through != IncluderWalk::npos)
                if (const auto at = walk->find(header_path, through); at != IncluderWalk::npos)
                    return walk->macros_at(at);
            // Not on the way slang takes: switched off, or an `include that is
            // being typed.  The text still says where it stands.
            const auto& outer_inputs = inputs.for_path(outer.path);
            IncluderMacroTable table;
            if (macros_where_included(includer.path, outer.path, *outer_text, outer_inputs,
                                      overlays, table, kIncluderNestingDepth) &&
                macros_where_included(header_path, includer.path, *text, outer_inputs, overlays,
                                      table, kIncluderNestingDepth))
                return found(table);
        }
        if (const auto walk = walks.get(includer.path, *text, all_inputs, all_open);
            walk->find(header_path) != IncluderWalk::npos) {
            if (includer.outers.empty())
                outer_from = includer.uri;
            return walk->macros_at(walk->find(header_path));
        }
        IncluderMacroTable table;
        if (macros_where_included(header_path, includer.path, *text, inputs.for_path(includer.path),
                                  overlays, table, kIncluderNestingDepth)) {
            if (includer.outers.empty())
                outer_from = includer.uri;
            return found(table);
        }
    }
    return std::make_shared<const IncluderMacros>();
}

/// The names of the macros in @p all that @p text uses, directly or through
/// the bodies of the ones it uses, plus @p extras; sorted.  A macro @p text
/// defines itself is never one -- its include guard, or a redefinition slang
/// would otherwise lose to the predefine -- nor is one in @p hidden (sorted),
/// which the files @p text includes define.
static std::vector<std::string> used_includer_macros(const IncluderMacros& all, std::string_view text,
                                                     const std::vector<std::string>& extras,
                                                     const std::vector<std::string>& hidden) {
    MacroNameScan scan;
    scan_macro_names(text, scan);
    std::vector<std::string_view> pending(scan.uses.begin(), scan.uses.end());
    pending.insert(pending.end(), extras.begin(), extras.end());
    const auto name_of = [](const auto& macro) -> std::string_view { return macro->name; };
    const auto add_prefix = [&](std::string_view prefix) {
        for (auto it = std::ranges::lower_bound(all, prefix, {}, name_of);
             it != all.end() && (*it)->name.starts_with(prefix); ++it)
            pending.push_back((*it)->name);
    };
    for (const auto& prefix : scan.prefixes)
        add_prefix(prefix);
    std::set<std::string_view> picked;
    while (!pending.empty()) {
        const auto name = pending.back();
        pending.pop_back();
        if (scan.defines.contains(name) || picked.contains(name) ||
            std::ranges::binary_search(hidden, name))
            continue;
        const auto it = std::ranges::lower_bound(all, name, {}, name_of);
        if (it == all.end() || (*it)->name != name)
            continue;
        const auto& macro = **it;
        picked.insert(macro.name);
        pending.insert(pending.end(), macro.uses.begin(), macro.uses.end());
        for (const auto& prefix : macro.prefix_uses)
            add_prefix(prefix);
    }
    return {picked.begin(), picked.end()};
}

static std::shared_ptr<const std::string> includer_predefine_for(const IncluderMacros& all,
                                                                const std::vector<std::string>& names) {
    if (names.empty())
        return nullptr;
    IncluderMacros macros;
    for (const auto& name : names) {
        const auto it = std::ranges::lower_bound(
            all, name, {}, [](const auto& macro) -> const std::string& { return macro->name; });
        if (it != all.end() && (*it)->name == name)
            macros.push_back(*it);
    }
    return std::make_shared<const std::string>(includer_predefine_text(macros));
}

std::shared_ptr<DocumentState> Analyzer::make_state(const std::string& uri,
                                                    const std::string& text) const {
    const auto start = Clock::now();
    // Pass URI as name (display label) and stripped filesystem path as path
    // (used by SourceManager::assignText for include resolution relative to
    // the file's directory, not the server CWD).
    std::string path = path_from_file_uri(uri);
    // Fresh SourceManager per document snapshot: avoids "path already assigned"
    // errors when the same file is re-parsed on didChange, and prevents the
    // static singleton from accumulating stale buffers across edits.
    std::vector<std::string> defines;
    std::vector<std::filesystem::path> include_dirs;
    std::vector<OpenTextOverlay> open_overlays;
    std::vector<OpenTextOverlay> all_open;
    std::vector<std::string> previous_dependencies;
    std::unordered_set<std::string> standalone_headers;
    std::shared_ptr<const IncluderMacros> includer_macros;
    std::vector<std::string> previous_macro_names;
    std::vector<std::string> macro_extras;
    std::vector<std::string> macro_hidden;
    std::shared_ptr<const std::string> includer_predefine;
    uint64_t graph_generation = 0;
    std::string includer_outer_from;
    std::vector<IncluderCandidate> includers;
    const auto normalized_current_path = normalize_filesystem_path(path).string();
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        // A pointer copy, resolved below.  for_path() walks up to the nearest
        // config, which stats directories: on a shared filesystem that is a
        // round trip, and doing it here would hold the lock every request
        // handler contends for across it, once per keystroke.  Every other
        // parse-input lookup takes the pointer under the lock for this reason.
        parse_inputs = parse_inputs_;
        // What this buffer included last time is the candidate set for header
        // seeding below.  On didOpen there is no previous snapshot, so the first
        // parse reads from disk and every keystroke after it does not.
        graph_generation = shards_.include_graph_generation();
        if (const auto it = docs_.find(uri); it != docs_.end() && it->second) {
            const auto& previous = *it->second;
            previous_dependencies = previous.include_dependencies;
            // "No includer" holds until the include graph changes, and so do
            // macros from an includer nothing has since turned out to include.
            if (previous.includer_macros &&
                (previous.includer_graph_generation == graph_generation ||
                 (!previous.includer_macros->empty() &&
                  !includer_gained_outer_locked(previous.includer_macros_outer_from, uri)))) {
                includer_macros = previous.includer_macros;
                includer_outer_from = previous.includer_macros_outer_from;
                previous_macro_names = previous.includer_macro_names;
                macro_extras = previous.includer_macro_extras;
                macro_hidden = previous.includer_macro_hidden;
                includer_predefine = previous.includer_predefine;
            }
        }
        if (!includer_macros) {
            // Open includers are in the loop below; closed ones are their shards.
            if (const auto* closed = shards_.includers(uri)) {
                for (const auto& includer_uri : *closed) {
                    const auto* shard = shards_.file(includer_uri);
                    if (includer_uri != uri && !docs_.contains(includer_uri) && shard &&
                        shard->path != normalized_current_path)
                        includers.push_back({{shard->path, nullptr, includer_uri}, {}});
                }
            }
        }
        // Only the ones this buffer includes: the set is project-wide, and
        // copying all of it per keystroke would grow with the design.
        for (const auto& dependency_uri : previous_dependencies) {
            if (shards_.stands_alone(dependency_uri))
                standalone_headers.insert(dependency_uri);
        }
        open_overlays.reserve(docs_.size());
        for (const auto& [open_uri, open_state] : docs_) {
            // A walk is shared with the headers after this one, so it reads this
            // one as it is open too.
            if (open_state && !includer_macros)
                all_open.push_back({open_uri, open_state->normalized_path, open_state});
            if (!open_state || open_uri == uri)
                continue;
            if (open_state->normalized_path == normalized_current_path)
                continue;
            if (!includer_macros && open_state->include_dependency_set.contains(uri))
                includers.push_back({{open_state->normalized_path, open_state, open_uri}, {}});
            open_overlays.push_back(OpenTextOverlay{
                .uri = open_uri,
                .path = open_state->normalized_path,
                .state = open_state,
            });
        }

        // A candidate other files `include` is a step on their way to this
        // header: pkg.sv -> seq_list.sv -> this.  seq_list.sv is listed in a
        // flat filelist, so it has a shard that names this header too -- and,
        // being in the header's directory, it ranks nearest, but its macros on
        // their own are none: pkg.sv defines them before reaching it.  So each
        // candidate carries the files that include it, to be asked through it
        // first.  By the candidate's own includers, not by comparing every
        // candidate with every other: a header with 4000 includers paid that
        // square under this lock on each open and each keystroke after the
        // include graph moved.  An open file that includes a candidate also
        // reaches this header, so it is one of the candidates itself.
        std::vector<IncluderFile> open_includers;
        for (const auto& candidate : includers) {
            if (candidate.open_state)
                open_includers.push_back(candidate);
        }
        for (auto& candidate : includers) {
            if (const auto* closed = shards_.includers(candidate.uri)) {
                for (const auto& outer_uri : *closed) {
                    const auto* shard = shards_.file(outer_uri);
                    if (outer_uri != candidate.uri && outer_uri != uri &&
                        !docs_.contains(outer_uri) && shard &&
                        shard->path != normalized_current_path)
                        candidate.outers.push_back({shard->path, nullptr, outer_uri});
                }
            }
            for (const auto& open : open_includers) {
                if (open.uri != candidate.uri &&
                    open.open_state->include_dependency_set.contains(candidate.uri))
                    candidate.outers.push_back(open);
            }
        }
    }

    {
        // This file's project, not the session's.  A buffer open from another
        // project is preprocessed with that project's defines and include
        // directories, which is the whole point of looking them up per file.
        const auto& inputs = parse_inputs->for_path(normalized_current_path);
        defines = inputs.defines;
        include_dirs = inputs.include_dir_paths;
    }
    // A header is only meaningful where it is included: UVM class files use the
    // macros their package `include`d first.  Parsed alone, every one of those
    // is an "unknown macro" error and the code in its arguments is never parsed.
    // shortcut: looked for once per open, not when the includer or its headers
    // are edited later; recompute on their change if that staleness matters.
    if (!includer_macros)
        includer_macros = includers.empty()
                              ? std::make_shared<const IncluderMacros>()
                              : find_includer_macros(normalized_current_path, std::move(includers),
                                                     parse_inputs, open_overlays, all_open,
                                                     *includer_walks_, includer_outer_from);
    // Only the ones this text uses: all of UVM is ~280 KB to lex per keystroke.
    std::vector<std::string> macro_names;
    if (!includer_macros->empty())
        macro_names = used_includer_macros(*includer_macros, text, macro_extras, macro_hidden);
    if (macro_names != previous_macro_names || (!macro_names.empty() && !includer_predefine))
        includer_predefine = includer_predefine_for(*includer_macros, macro_names);

    const auto header_cache_excluded =
        header_cache_excluded_paths(open_overlays, normalized_current_path);
    std::unique_ptr<slang::SourceManager> sm;
    const auto parse = [&] {
        sm = make_lsp_source_manager();
        preload_open_parse_headers(*sm, open_parse_header_texts_, previous_dependencies,
                                   header_cache_excluded, standalone_headers);
        preload_open_text_overlays(*sm, open_overlays, normalized_current_path);
        slang::parsing::PreprocessorOptions ppo;
        ppo.predefines = defines;
        if (includer_predefine)
            ppo.predefines.push_back(*includer_predefine);
        ppo.additionalIncludePaths = std::move(include_dirs);
        slang::Bag bag;
        // Moved in, not copied.  `Bag::set` takes its argument by const reference
        // when it can, and stores it in a `std::any` by value -- so binding an
        // lvalue here made a second copy of PreprocessorOptions, which carries the
        // whole `+incdir+` list and the define list.  A design with a few hundred
        // include directories therefore paid two vector copies per parse: per
        // keystroke on the edit path, and per file during an indexing burst.
        // Nothing reads `ppo` afterwards.
        bag.set(std::move(ppo));
        // Pass the normalized path, not the raw one path_from_file_uri() produced:
        // this SourceManager has disableProximatePaths set, so it resolves a
        // relative `include against this path verbatim, with no canonicalization
        // of its own.  If this were the raw path, an include's resolved full path
        // would carry whatever symlink or short (8.3) name the client's spelling
        // had, which does not match the normalized path preload/store_open_parse_headers()
        // key their cache with — a permanent cache miss on any filesystem where
        // that spelling differs (macOS /tmp, Windows short names).
        return slang::syntax::SyntaxTree::fromText(std::string_view(text), *sm, std::string_view(uri),
                                                   std::string_view(normalized_current_path), bag);
    };
    auto tree = parse();
    if (!includer_macros->empty()) {
        // What the scan of this text cannot see: names the files it includes
        // test or define (`ifdef FEATURE in a sub-header), and names a body
        // builds by pasting (`FUNCTION``_op), which slang reports as unknown.
        // Kept, so later keystrokes have them from the start and parse once.
        MacroNameScan included;
        for (const auto& include : tree->getIncludeDirectives()) {
            if (include.buffer.id.valid())
                scan_macro_names(sm->getSourceText(include.buffer.id), included);
        }
        macro_hidden.assign(included.defines.begin(), included.defines.end());
        macro_extras.insert(macro_extras.end(), included.uses.begin(), included.uses.end());
        for (const auto& diagnostic : tree->diagnostics()) {
            if (diagnostic.code != slang::diag::UnknownDirective || diagnostic.args.empty())
                continue;
            if (const auto* spelled = std::get_if<std::string>(&diagnostic.args[0]))
                macro_extras.push_back(spelled->starts_with('`') ? spelled->substr(1) : *spelled);
        }
        std::erase_if(macro_extras, [&](const std::string& name) {
            return !std::ranges::binary_search(
                *includer_macros, name, {},
                [](const auto& macro) -> const std::string& { return macro->name; });
        });
        std::ranges::sort(macro_extras);
        macro_extras.erase(std::unique(macro_extras.begin(), macro_extras.end()), macro_extras.end());
        // At most one more parse, and only when the set changed: a name this
        // text defines itself stays out however often slang reports it.
        auto names = used_includer_macros(*includer_macros, text, macro_extras, macro_hidden);
        if (names != macro_names) {
            macro_names = std::move(names);
            includer_predefine = includer_predefine_for(*includer_macros, macro_names);
            include_dirs = parse_inputs->for_path(normalized_current_path).include_dir_paths;
            tree = parse();
        }
    }
    auto state = std::make_shared<DocumentState>(uri, text, nullptr);
    state->normalized_path = normalized_current_path;
    state->includer_macros = std::move(includer_macros);
    state->includer_graph_generation = graph_generation;
    state->includer_macros_outer_from = std::move(includer_outer_from);
    state->includer_macro_names = std::move(macro_names);
    state->includer_macro_extras = std::move(macro_extras);
    state->includer_macro_hidden = std::move(macro_hidden);
    state->includer_predefine = std::move(includer_predefine);
    cache_document_end_position(*state);
    state->source_manager = std::move(sm);
    state->tree = std::move(tree);
    state->include_dependencies = collect_include_dependency_uris(*state->source_manager, uri);
    state->include_dependency_set.insert(state->include_dependencies.begin(),
                                         state->include_dependencies.end());
    store_open_parse_headers(*state->source_manager, *state, open_parse_header_texts_,
                             header_cache_excluded);
    // clangd-style current-file layer:
    //
    // Do not materialize any current-file SyntaxIndex on didOpen/didChange.
    // The live SyntaxTree is the current-file representation.  Features derive
    // narrow AST facts on demand, and project/background files keep the indexed
    // shard representation.
    collect_parse_diagnostics(*state, uri);
    state->parse_time = Clock::now() - start;
    log_perf("make_state " + uri, start);
    return state;
}

void Analyzer::drop_announcement_locked(const std::string& uri) const {
    if (docs_.drop_announcement(uri))
        indexer_.notify(); // wait_until_read() may wait for just that
}

void Analyzer::set_parsed_locked(const std::string& uri,
                                 std::shared_ptr<const DocumentState> state) const {
    docs_.set_parsed(uri, std::move(state));
    invalidate_open_file_snapshot_locked(uri);
    // Wake any handler parked in get_parsed_state() for this file, and
    // wait_until_read().  Broadcast: several requests can be waiting on the
    // same parse.
    parse_committed_cv_.notify_all();
}

bool Analyzer::commit_parse_locked(const std::shared_ptr<const DocumentState>& from,
                                   std::shared_ptr<DocumentState> state) const {
    const auto& uri = from->uri;
    if (const auto it = docs_.find(uri); it == docs_.end() || it->second != from)
        return false; // closed, edited or parsed meanwhile
    state->doc_version = from->doc_version;
    const bool was_pending = !from->tree;
    // What a request waiting on this edit would have waited: queueing and
    // the worker's other jobs included, not just make_state().
    if (was_pending)
        state->parse_time = Clock::now() - from->enqueued_at;

    // One keystroke produces two snapshots of the same text: the text-only
    // placeholder enqueue_parse() installed, and this one.  Folds are
    // derived from the text and from nothing else, so the answer cannot
    // differ between them -- but the slot that holds it lives on the
    // snapshot, so without this the identical whole-file computation is
    // paid twice per edit.  Measured on a 57 890-line buffer before the
    // fold passes were made linear: 254 ms in the reparse window and 248 ms
    // again once the parse landed, against 5 ms for a warm slot.
    //
    // Share the slot rather than copy the result out of it.  The editor
    // asks from the notification itself, so the request thread is usually
    // still computing on the placeholder when this runs -- a copy taken
    // here finds it empty and both computations happen anyway.  Sharing
    // lets whichever finishes first answer for both.
    //
    // The text check is not defensive about `make_state()`, which is handed
    // exactly `from->text`; it states the invariant the share relies
    // on.  Nothing has published this state yet, so the assignment needs no
    // synchronization of its own.
    if (state->text == from->text)
        state->share_folding_cache_with(*from);

    set_parsed_locked(uri, std::move(state));
    // An edit has its first parse: the parse worker tells everybody.  A parse of
    // a text that had one changes nothing for the others.
    if (was_pending)
        docs_.set_unannounced(uri);
    return true;
}

void Analyzer::open(const std::string& uri, const std::string& text) {
    auto state = make_state(uri, text);

    const auto path_string = state->normalized_path;

    bool listed_extra_file = false;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        set_parsed_locked(uri, state);
        drop_announcement_locked(uri);
        listed_extra_file = extra_file_set_.contains(path_string);
    }

    // Building a dynamic/open-buffer SyntaxIndex may walk the full AST. Do that
    // outside map_mutex_ so a large listed file opened in the editor does not
    // block unrelated request handlers behind global analyzer state.
    if (listed_extra_file) {
        auto index = get_dynamic_index(*state);
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (const auto it = docs_.find(uri); it != docs_.end() && it->second == state)
            update_extra_cache_for_live_state_locked(state, std::move(index));
    }
}

void Analyzer::change(const std::string& uri, const std::string& text) {
    auto state = make_state(uri, text);

    const auto path_string = state->normalized_path;

    bool listed_extra_file = false;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        docs_.mark_edited(uri);
        set_parsed_locked(uri, state);
        drop_announcement_locked(uri);
        listed_extra_file = extra_file_set_.contains(path_string);

        if (queue_include_dependents_locked(uri)) {
            indexer_.new_generation();
            indexer_.wake();
        }
    }

    // See Analyzer::open(): current-buffer shard building is intentionally
    // outside map_mutex_ to keep the edit path responsive on large RTL files.
    if (listed_extra_file) {
        auto index = get_dynamic_index(*state);
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (const auto it = docs_.find(uri); it != docs_.end() && it->second == state)
            update_extra_cache_for_live_state_locked(state, std::move(index));
    }

}

uint64_t Analyzer::enqueue_parse(const std::string& uri, std::string text) {
    return enqueue_parse_if_current(uri, std::move(text), nullptr);
}

void Analyzer::reparse_open_documents_under(const std::filesystem::path& root) {
    std::vector<std::shared_ptr<const DocumentState>> picked;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, state] : docs_) {
            if (!state)
                continue;
            const std::filesystem::path path(state->normalized_path);
            if (std::mismatch(root.begin(), root.end(), path.begin(), path.end()).first ==
                root.end())
                picked.push_back(state);
        }
    }
    for (const auto& state : picked)
        enqueue_parse_if_current(state->uri, state->text, state.get());
}

bool Analyzer::has_includer_locked(const std::string& uri, const std::string& normalized_path) const {
    // The same candidates make_state() looks through, so a file this calls
    // "included" is one make_state() can find an includer for.
    if (const auto* includers = shards_.includers(uri)) {
        for (const auto& includer_uri : *includers) {
            const auto* shard = shards_.file(includer_uri);
            if (includer_uri != uri && shard && shard->path != normalized_path)
                return true;
        }
    }
    return std::ranges::any_of(docs_, [&](const auto& open) {
        return open.second && open.first != uri && open.second->normalized_path != normalized_path &&
               open.second->include_dependency_set.contains(uri);
    });
}

bool Analyzer::includer_gained_outer_locked(const std::string& from,
                                            const std::string& header_uri) const {
    if (from.empty())
        return false;
    if (const auto* includers = shards_.includers(from)) {
        for (const auto& outer_uri : *includers) {
            if (outer_uri != from && outer_uri != header_uri && shards_.file(outer_uri))
                return true;
        }
    }
    return std::ranges::any_of(docs_, [&](const auto& open) {
        return open.second && open.first != from && open.first != header_uri &&
               open.second->include_dependency_set.contains(from);
    });
}

void Analyzer::reparse_open_headers_missing_includer() {
    std::vector<std::shared_ptr<const DocumentState>> picked;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        // Once per include graph change, not per parse: a file nothing includes
        // is looked at again only when something could have started to.
        if (includer_scan_generation_ == shards_.include_graph_generation())
            return;
        includer_scan_generation_ = shards_.include_graph_generation();
        for (const auto& [uri, state] : docs_) {
            if (!state || (state->includer_macros &&
                           state->includer_graph_generation == shards_.include_graph_generation()))
                continue;
            // Macros from an includer that another file now includes are
            // looked for again: that one's shard arrived after this parse.
            const bool missing = !state->includer_macros || state->includer_macros->empty();
            if (missing ? has_includer_locked(uri, state->normalized_path)
                        : includer_gained_outer_locked(state->includer_macros_outer_from, uri))
                picked.push_back(state);
        }
    }
    for (const auto& state : picked)
        enqueue_parse_if_current(state->uri, state->text, state.get());
}

uint64_t Analyzer::enqueue_parse_if_current(const std::string& uri, std::string text,
                                            const DocumentState* expected) {
    uint64_t version = ++version_counter_;

    std::string path = path_from_file_uri(uri);
    auto state = std::make_shared<DocumentState>(uri, std::move(text), nullptr);
    state->normalized_path = normalize_filesystem_path(path).string();
    cache_document_end_position(*state);
    state->doc_version = version;
    state->enqueued_at = Clock::now();

    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        // A reparse of the text a buffer already has must not overwrite an edit
        // that landed since that text was read.  By the text, not by the
        // snapshot: a parse that ended since then started before whatever this
        // one is asked for changed.
        if (expected) {
            const auto it = docs_.find(uri);
            if (it == docs_.end() || !it->second ||
                (it->second.get() != expected && it->second->text != expected->text))
                return 0;
        }
        // This placeholder replaces the parsed snapshot before the worker has
        // produced a new one, so carry its `include list forward.  What a file
        // included one keystroke ago is the best available answer until the
        // reparse lands, and leaving it empty would tell make_state() that this
        // buffer includes nothing — which is exactly when its headers should be
        // seeded from cache instead of read again.
        if (const auto it = docs_.find(uri); it != docs_.end() && it->second) {
            state->include_dependencies = it->second->include_dependencies;
            state->include_dependency_set = it->second->include_dependency_set;
            // An edit keeps it; a reparse of unchanged text is asked for when
            // the inputs changed, so it looks again.
            if (!expected) {
                const auto& previous = *it->second;
                state->includer_macros = previous.includer_macros;
                state->includer_graph_generation = previous.includer_graph_generation;
                state->includer_macros_outer_from = previous.includer_macros_outer_from;
                state->includer_macro_names = previous.includer_macro_names;
                state->includer_macro_extras = previous.includer_macro_extras;
                state->includer_macro_hidden = previous.includer_macro_hidden;
                state->includer_predefine = previous.includer_predefine;
            }
            // Keep the last snapshot that actually parsed, so an AST-shaped
            // request arriving in this window has something true to answer
            // from.  Taking the predecessor's own predecessor when it is
            // itself a placeholder keeps the chain exactly one deep, however
            // many keystrokes arrive before a parse commits.
            state->previous_parsed =
                it->second->tree ? it->second : it->second->previous_parsed;
            // Likewise the clock: it starts at the oldest edit no parse has
            // caught up with, so a worker that keeps falling behind shows.
            if (!it->second->tree && it->second->enqueued_at != Clock::time_point{})
                state->enqueued_at = it->second->enqueued_at;
        }
        docs_.set_unparsed(uri, std::move(state));
        drop_announcement_locked(uri); // the parse of this text will be
        invalidate_open_file_snapshot_locked(uri);
    }
    if (parse_enqueue_hook_)
        parse_enqueue_hook_();
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_queue_.insert(uri);
        // Not once stop() began: nothing would join it.
        if (!parse_worker_.joinable() && !parse_stop_.load())
            parse_worker_ = Thread([this] { parse_worker_loop(); });
    }
    parse_cv_.notify_one();
    return version;
}

void Analyzer::set_parse_complete_callback(
    std::function<void(const std::string& uri)> cb) {
    parse_complete_cb_ = std::move(cb);
}

void Analyzer::set_parse_idle_callback(std::function<void()> cb) {
    parse_idle_cb_ = std::move(cb);
}

void Analyzer::request_parse_idle_notification() {
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_idle_wanted_.store(true);
    }
    parse_cv_.notify_all();
}

void Analyzer::set_parse_enqueue_hook_for_testing(std::function<void()> hook) {
    parse_enqueue_hook_ = std::move(hook);
}

void Analyzer::set_parse_paused(bool paused) {
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_paused_.store(paused);
    }
    // Taken under parse_mutex_ above so the worker cannot miss the change
    // between testing its predicate and going back to sleep.
    parse_cv_.notify_all();
}

void Analyzer::parse_worker_loop() {
    // Live shards whose owning buffer has been reparsed but whose rebuild is
    // waiting for the typing to stop.  See the deferral note below.
    // Each committed state, and whether it is a filelist entry.  A listed file's
    // shard replaces its filelist shard; an unlisted buffer's is built only so
    // that ranked_extra_files() finds it already cached.
    std::unordered_map<std::string, std::pair<std::shared_ptr<const DocumentState>, bool>>
        deferred_shards;
    // Reparsed buffers whose includers still have to be told, waiting for the
    // same moment.  See the fanout note below.
    std::unordered_set<std::string> deferred_dependents;
    // When the worker last finished a parse or a deferred rebuild.  An idle
    // notification asked for long after it -- a project publish while the user
    // is not typing -- fires at once instead of sitting out another full delay.
    Clock::time_point last_work{};

    while (true) {
        // A parse that throws must cost the keystroke that started it and
        // nothing else.  This is a thread function: an escaping exception is
        // std::terminate, which the user sees as the language server vanishing
        // mid-edit.  RequestPool and BackgroundCompiler already treat their own
        // work this way.
        try {
        std::string uri;
        bool have_job = false;
        bool notify_idle = false;
        {
            std::unique_lock<std::mutex> lock(parse_mutex_);
            const auto takeable = [&] {
                return parse_stop_.load() ||
                       (!parse_paused_.load() && !parse_queue_.empty());
            };
            const bool deferred = !deferred_shards.empty() || !deferred_dependents.empty();
            if (!deferred && !parse_idle_wanted_.load()) {
                parse_cv_.wait(lock, [&] { return takeable() || parse_idle_wanted_.load(); });
                // Woken only to time an idle period: the timed wait below does it.
                if (!takeable())
                    continue;
            } else if (deferred) {
                parse_cv_.wait_for(lock, kLiveShardIdleDelay,
                                   [&] { return takeable() || read_waiters_ > 0; });
            } else if (const auto idle_for = Clock::now() - last_work;
                       idle_for < kParseIdleNotifyDelay) {
                parse_cv_.wait_for(lock, kParseIdleNotifyDelay - idle_for, takeable);
            }
            if (parse_stop_.load())
                break;
            if (!parse_paused_.load() && !parse_queue_.empty()) {
                uri = std::move(parse_queue_.extract(parse_queue_.begin()).value());
                have_job = true;
            } else if (parse_queue_.empty() && !deferred) {
                notify_idle = parse_idle_wanted_.exchange(false);
            }
        }

        if (!have_job) {
            const bool deferred_work = !deferred_shards.empty() || !deferred_dependents.empty();
            // The queue stayed empty for kLiveShardIdleDelay, so the user has
            // stopped typing and the deferred shards are worth building.
            bool unlisted = false;
            for (const auto& [shard_uri, deferred] : std::exchange(deferred_shards, {})) {
                const auto& [shard_state, listed] = deferred;
                if (!listed) {
                    unlisted = true;
                    get_dynamic_index(*shard_state);
                    continue;
                }
                auto index = get_dynamic_index(*shard_state);
                std::lock_guard<std::mutex> lock(map_mutex_);
                if (const auto it = docs_.find(shard_uri);
                    it != docs_.end() && it->second == shard_state)
                    update_extra_cache_for_live_state_locked(shard_state, std::move(index));
            }

            // Tell the includers, once per burst.
            //
            // Editing a header included by hundreds of files used to queue all
            // of them on every keystroke, and each fanout bumped the background
            // generation.  That generation is what scopes HeaderTextCache and
            // the directives-only projection built from it, so every character
            // typed threw both away and made the resulting storm re-read and
            // re-preprocess the whole header once per includer — the
            // O(files x header) blowup the projection exists to prevent, paid
            // per keystroke and on the same CPU the buffer's own parse needs.
            //
            // The scan is not cheap either: it walks every project shard's
            // dependency list under map_mutex_, which every request handler
            // also needs.
            //
            // Deferring costs the includers a staleness window of one idle
            // delay after the last keystroke, the same trade already accepted
            // for the live shard above.
            if (deferred_work) {
                // What is left to do is queued then, so it counts from there on;
                // if queueing fails, nothing is left that would come.
                struct Shared {
                    Analyzer& analyzer;
                    ~Shared() {
                        std::lock_guard<std::mutex> lock(analyzer.map_mutex_);
                        analyzer.open_changes_unshared_ = false;
                        analyzer.indexer_.notify();
                    }
                } shared{*this};
                bool queued = false;
                {
                    std::lock_guard<std::mutex> lock(map_mutex_);
                    for (const auto& dependent_uri : std::exchange(deferred_dependents, {})) {
                        if (queue_include_dependents_locked(dependent_uri))
                            queued = true;
                    }
                    if (queued) {
                        indexer_.new_generation();
                        indexer_.wake();
                    }
                }
                // A publish reads the names of the project again; without one, for
                // a buffer the project does not list, it is done here.
                if (unlisted && !queued)
                    refresh_project_names();
            }
            if (deferred_work)
                last_work = Clock::now();
            if (notify_idle && parse_idle_cb_)
                parse_idle_cb_();
            continue;
        }

        // The placeholder enqueue_parse() installed.  docs_ holds the same
        // snapshot until the reparse lands, so the text exists once.
        std::shared_ptr<const DocumentState> pending;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            if (const auto it = docs_.find(uri);
                it != docs_.end() && parse_pending_locked(uri, it->second.get()))
                pending = it->second;
        }
        std::exception_ptr parse_error;
        if (pending) {
            try {
                auto state = make_state(uri, pending->text); // outside all locks
                std::lock_guard<std::mutex> lock(map_mutex_);
                commit_parse_locked(pending, std::move(state)); // else stale: discard
            } catch (...) {
                parse_error = std::current_exception();
                std::lock_guard<std::mutex> lock(map_mutex_);
                if (const auto it = docs_.find(uri); it != docs_.end() && it->second == pending)
                    docs_.set_parse_failed(uri, pending->doc_version);
                parse_committed_cv_.notify_all();
            }
        }

        // The buffer's edit has its parse, from here or from the background
        // indexer, which got there first: what follows from it is the same.
        std::shared_ptr<const DocumentState> state;
        bool listed_extra = false;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            if (docs_.drop_announcement(uri)) {
                state = docs_.at(uri);
                listed_extra = extra_file_set_.contains(state->normalized_path);
                // Its shard, the files that include it and an open header it
                // includes follow below.
                open_changes_unshared_ = true;
            }
        }

        if (state) {
            // Defer the shard rebuild until the typing stops.
            //
            // Only project-wide features read this shard, so it is allowed to
            // trail the buffer by a moment.  Building it walks everything the
            // file `include`s, which with one large shared header is the most
            // expensive thing on the edit path — and every keystroke throws the
            // previous result away.  Holding it until the parse queue has been
            // empty for kLiveShardIdleDelay makes a burst cost one rebuild
            // instead of one per character.  The cost of that is a shard which
            // trails the buffer by up to one delay after the last keystroke;
            // nothing that answers for the current file reads it.
            deferred_shards[uri] = {state, listed_extra};
            deferred_dependents.insert(uri);
            if (parse_complete_cb_)
                parse_complete_cb_(uri);
            // This parse may be the includer of a header opened before it.
            reparse_open_headers_missing_includer();
        }
        if (parse_error)
            std::rethrow_exception(parse_error);
        last_work = Clock::now();
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] parse worker error: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "[lazyverilog] parse worker error\n";
        }
    }
}

void Analyzer::close(const std::string& uri) {
    // A file open as a buffer is excluded from the open-parse header cache, so
    // whatever was cached for it predates the editing session.  Closing it makes
    // it cache-eligible again; drop the pre-session text rather than serve it.
    const auto path = normalize_filesystem_path(path_from_file_uri(uri)).string();
    open_parse_header_texts_.invalidate(path);
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        const bool edited = docs_.close(uri);
        invalidate_open_file_snapshot_locked(uri);
        drop_announcement_locked(uri);
        // A closed document never gets its parse, so release anyone waiting on
        // one instead of making them sit out the timeout.
        parse_committed_cv_.notify_all();
        // If the closed file is listed, its shard is to come from the disk again
        // -- or for the first time: one opened during its first read has none
        // until its live shard is built.  Keeping this asynchronous is important
        // for large buffers: closing a split should not synchronously parse an
        // include-heavy RTL file on the UI path.
        const bool listed = extra_file_set_.contains(path);
        if (listed)
            indexer_.queue(path, /*front=*/false);
        // What includes it has read the buffer, saved or not; a file that is
        // being read now may have, too, and nothing says so yet.  What the
        // buffer gave goes even if no file is there to read again.
        if (edited) {
            read_as_header_again_locked(uri);
            indexer_.new_generation();
            indexer_.request_publish();
        }
        if (listed || edited) {
            indexer_.wake();
        }
    }
}

std::vector<std::string> Analyzer::extra_files() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return extra_files_;
}

std::vector<std::shared_ptr<const DocumentState>> Analyzer::project_file_states_sync() const {
    const auto start = Clock::now();

    std::vector<std::string> paths;
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    std::vector<OpenTextOverlay> open_overlays;
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> live_by_path;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        paths = extra_files_;
        // The whole table, not one project's entries: `paths` is the merged
        // filelist and its files can be rooted in different projects.  Copying
        // a shared_ptr is what makes taking the lookup out of the loop free.
        parse_inputs = parse_inputs_;

        open_overlays.reserve(docs_.size());
        live_by_path.reserve(docs_.size());
        for (const auto& [open_uri, open_state] : docs_) {
            if (!open_state)
                continue;
            open_overlays.push_back(OpenTextOverlay{
                .uri = open_uri,
                .path = open_state->normalized_path,
                .state = open_state,
            });
            live_by_path.emplace(open_state->normalized_path, open_state);
        }
    }

    std::vector<std::shared_ptr<const DocumentState>> states;
    states.reserve(paths.size());
    std::unordered_set<std::string> seen_paths;
    seen_paths.reserve(paths.size());

    for (const auto& raw_path : paths) {
        const auto normalized_path = normalize_filesystem_path(raw_path).string();
        if (!seen_paths.insert(normalized_path).second)
            continue;

        if (const auto live = live_by_path.find(normalized_path); live != live_by_path.end()) {
            states.push_back(live->second);
            continue;
        }

        // Parse into a short-lived DocumentState so :LintAll can run the same
        // AST-based lint rules as an open buffer, then discard the AST after the
        // executeCommand response is built.  This deliberately does not update
        // shards_ or publish a ProjectIndexSnapshot; :LintAll is a manual
        // diagnostics command, not a hidden reindex operation.
        // This file's project decides how it preprocesses.  :LintAll walks the
        // merged filelist, which in a multi-project session spans them.
        const auto& inputs = parse_inputs->for_path(normalized_path);
        auto state = make_file_state_with_options(normalized_path, inputs.defines,
                                                  inputs.include_dir_paths, open_overlays, true);
        if (state)
            states.push_back(std::move(state));
    }

    log_perf("project_file_states_sync files=" + std::to_string(states.size()), start);
    return states;
}

std::shared_ptr<const DocumentState> Analyzer::get_state(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    auto it = docs_.find(uri);
    if (it == docs_.end())
        return nullptr;
    return it->second;
}

std::shared_ptr<const DocumentState>
Analyzer::get_parsed_state(const std::string& uri, std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(map_mutex_);
    const auto current = [&]() -> std::shared_ptr<const DocumentState> {
        const auto it = docs_.find(uri);
        return it == docs_.end() ? nullptr : it->second;
    };

    auto state = current();
    if (!state || state->tree)
        return state;

    // A reparse is in flight.  Wait for it rather than answer from a snapshot
    // the user has already typed past -- but only for as long as the request
    // thread can afford, since it answers one request at a time.  A zero
    // timeout skips the call: MinGW's timed wait sleeps a scheduler tick
    // (measured 4-20 ms) even when asked for none.
    if (timeout.count() > 0) {
        parse_committed_cv_.wait_for(lock, timeout,
                                     [&] { return !parse_pending_locked(uri, current().get()); });
    }

    state = current();
    if (!state || state->tree)
        return state;

    // Still no tree: the user is typing faster than this file parses, or the
    // parse failed.  One keystroke stale beats nothing at all.
    return state->previous_parsed ? state->previous_parsed : state;
}

struct IdentifierSpan {
    std::string text;
    int start_col{0};
    int end_col{0};
};

// Extract identifier at (0-based line, 0-based LSP column) from source text.
//
// `col` is measured the way the client measures it -- UTF-16 code units -- and
// the returned columns are too, because they are handed straight back to the
// client as a rename range.  Only the walk in between is in bytes.
static std::optional<IdentifierSpan> extract_ident_span(std::string_view src, int line, int col) {
    int cur = 0;
    size_t pos = 0;
    while (pos < src.size() && cur < line) {
        if (src[pos] == '\n')
            ++cur;
        ++pos;
    }
    if (cur < line)
        return std::nullopt;

    size_t ls = pos;
    size_t le = src.find('\n', pos);
    if (le == std::string_view::npos)
        le = src.size();

    if (col < 0)
        return std::nullopt;
    size_t ip = lsp_col_to_byte_offset(src, ls, col);
    if (ip >= le)
        return std::nullopt;

    auto is_id = [](char c) { return std::isalnum((unsigned char)c) || c == '_' || c == '$'; };
    if (!is_id(src[ip]))
        return std::nullopt;

    size_t start = ip;
    while (start > ls && is_id(src[start - 1]))
        --start;
    size_t end = ip;
    while (end < le && is_id(src[end]))
        ++end;

    return IdentifierSpan{std::string(src.substr(start, end - start)),
                          lsp_column_from_byte_offset(src, ls, start),
                          lsp_column_from_byte_offset(src, ls, end)};
}

static std::string extract_ident(std::string_view src, int line, int col) {
    auto span = extract_ident_span(src, line, col);
    return span ? span->text : std::string{};
}

// @p ident_start_col is an LSP column, matching what extract_ident_span() and
// identifier_at() report; it becomes a byte offset here and nowhere else.
static bool is_backtick_identifier(std::string_view src, int line, int ident_start_col) {
    int cur = 0;
    size_t pos = 0;
    while (pos < src.size() && cur < line) {
        if (src[pos] == '\n')
            ++cur;
        ++pos;
    }
    if (cur < line || ident_start_col <= 0)
        return false;

    size_t line_start = pos;
    size_t line_end = src.find('\n', pos);
    if (line_end == std::string_view::npos)
        line_end = src.size();
    const size_t ident_start = lsp_col_to_byte_offset(src, line_start, ident_start_col);
    if (ident_start <= line_start)
        return false;
    // One byte back, not one column: a backtick is ASCII wherever it appears.
    const size_t backtick = ident_start - 1;
    return backtick < line_end && src[backtick] == '`';
}

static bool is_define_identifier(std::string_view src, int line, int ident_start_col) {
    int cur = 0;
    size_t pos = 0;
    while (pos < src.size() && cur < line) {
        if (src[pos] == '\n')
            ++cur;
        ++pos;
    }
    if (cur < line || ident_start_col <= 0)
        return false;

    const size_t line_start = pos;
    const size_t ident_start = lsp_col_to_byte_offset(src, line_start, ident_start_col);
    if (ident_start > src.size())
        return false;

    std::string_view prefix = src.substr(line_start, ident_start - line_start);
    auto first = prefix.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return false;
    prefix.remove_prefix(first);
    return prefix.starts_with("`define") &&
           (prefix.size() == 7 || std::isspace((unsigned char)prefix[7]));
}

static int to_lsp_line(int one_based_line) { return one_based_line > 0 ? one_based_line - 1 : 0; }

static Location location_from_token_actual_uri(const slang::SourceManager& sm,
                                               const std::string& fallback_uri,
                                               const slang::parsing::Token& token);

static Location location_from_token(const slang::SourceManager& sm, const std::string& uri,
                                    const slang::parsing::Token& token) {
    // A macro argument -- or a literal written inside the macro body itself,
    // e.g. `type_id` in `uvm_object_utils_begin` -- has its own location point
    // into the expansion buffer, which has no lines for getColumnNumber() to
    // walk back through -- it answers 0, and the column comes out negative.
    // Report where the user actually typed it.
    const auto location = sm.isMacroLoc(token.location())
                              ? sm.getFullyOriginalLoc(token.location())
                              : token.location();
    const int line = to_lsp_line((int)sm.getFileLineNumber(location));
    const int col = lsp_column(sm, location);
    return Location{uri, line, col, line,
                    col + lsp_column_width(token.valueText())};
}

static Location location_from_token_actual_uri(const slang::SourceManager& sm,
                                               const std::string& fallback_uri,
                                               const slang::parsing::Token& token) {
    // The URI must come from the same resolved location that
    // location_from_token() uses for line/col below -- deriving it from the
    // raw (unresolved) token location instead mixes getFullyExpandedLoc()'s
    // buffer with getFullyOriginalLoc()'s line/col, which point at different
    // files for a token written inside a macro body (e.g. `type_id` in
    // `uvm_object_utils_begin`).
    const auto location = sm.isMacroLoc(token.location())
                              ? sm.getFullyOriginalLoc(token.location())
                              : token.location();
    auto loc = location_from_token(sm, location_to_uri(sm, location, fallback_uri), token);
    return loc;
}

static bool macro_has_user_source_location(const slang::SourceManager& sm,
                                           const slang::parsing::Token& name) {
    // slang built-in macros are represented with SourceLocation::NoLocation.
    // Returning an LSP definition for those tokens forces us to invent a file
    // and line, which is why `SV_COV_ERROR previously jumped to line 1 of the
    // current buffer.  Treat no-location macros as invisible to user-facing
    // LSP features.
    return name && name.location().valid() && sm.isFileLoc(name.location());
}

static std::string render_hover_dimensions(
    const slang::SourceManager& sm,
    const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>& dimensions) {
    std::string text;
    for (const auto* dimension : dimensions) {
        if (!dimension)
            continue;

        const auto rendered = render_declaration_type_text(sm, *dimension);
        if (rendered.empty())
            continue;

        if (syntax_needs_space_between_fragments(text, rendered))
            text += ' ';
        text += rendered;
    }
    return text;
}

static std::string append_hover_suffix(std::string base, const std::string& suffix) {
    if (suffix.empty())
        return base;
    base += (base.empty() ? "" : " ") + suffix;
    return base;
}

static std::string format_ports_doc(const std::string& ports_text) {
    auto text = trim_copy(ports_text);
    if (text.size() < 2 || text.front() != '(' || text.back() != ')')
        return text;

    auto inner = trim_copy(text.substr(1, text.size() - 2));
    if (inner.empty())
        return "()";

    std::vector<std::string> ports;
    size_t start = 0;
    while (start <= inner.size()) {
        const size_t comma = inner.find(',', start);
        if (comma == std::string::npos) {
            ports.push_back(trim_copy(inner.substr(start)));
            break;
        }
        ports.push_back(trim_copy(inner.substr(start, comma - start)));
        start = comma + 1;
    }
    if (ports.size() <= 1)
        return "(" + inner + ")";

    std::string out = "(\n";
    for (size_t i = 0; i < ports.size(); ++i) {
        out += "    " + ports[i];
        if (i + 1 != ports.size())
            out += ",\n";
    }
    out += "\n)";
    return out;
}

static std::string module_doc_from_entry(const ModuleEntry& module) {
    if (module.ports.empty())
        return {};

    size_t max_dir = 0;
    size_t max_type = 0;
    for (const auto& port : module.ports) {
        max_dir = std::max(max_dir, port.direction.size());
        max_type = std::max(max_type, port.type.size());
    }

    std::string doc = "```\nmodule " + module.name;
    for (const auto& port : module.ports) {
        doc += "\n  " + port.direction;
        doc += std::string(max_dir - port.direction.size(), ' ');
        doc += "  " + port.type;
        doc += std::string(max_type - port.type.size(), ' ');
        doc += "  " + port.name;
    }
    doc += "\n```";
    return doc;
}

/// The `define of @p name a usage in @p tree would see last: the one still
/// defined at the end of the file or, for one the file `undef's again, the last
/// one it expanded.  Null for a built-in.
static const slang::syntax::DefineDirectiveSyntax*
find_macro_define(const slang::syntax::SyntaxTree& tree, std::string_view name) {
    const auto& sm = tree.sourceManager();
    for (const auto* macro : tree.getDefinedMacros()) {
        if (macro && macro->name.valueText() == name &&
            macro_has_user_source_location(sm, macro->name))
            return macro;
    }
    const auto refs = tree.getMacroRefs();
    for (auto it = refs.rbegin(); it != refs.rend(); ++it) {
        if (it->definition && it->definition->name.valueText() == name &&
            macro_has_user_source_location(sm, it->definition->name))
            return it->definition;
    }
    return nullptr;
}

struct MacroDefinition {
    std::optional<Location> at; ///< none of one that the configuration defines
    std::string body;
};

static MacroDefinition macro_definition_of(const slang::SourceManager& sm, const std::string& uri,
                                           const slang::syntax::DefineDirectiveSyntax& macro) {
    return {location_from_token_actual_uri(sm, uri, macro.name), macro_body_text(macro)};
}

/// The `define of @p name in effect at @p at, from what slang recorded: the
/// last `define of it before @p at that no `undef removed before @p at.  A
/// `define the file redefines later and never uses outside an argument is in
/// neither record, so null can also mean "not known here".
static const slang::syntax::DefineDirectiveSyntax*
macro_define_in_effect(const slang::syntax::SyntaxTree& tree, std::string_view name,
                       slang::SourceLocation at) {
    using namespace slang::syntax;
    const auto& sm = tree.sourceManager();
    // A location in another compilation unit (a predefine) comes first.
    const auto before = [&](slang::SourceLocation a, slang::SourceLocation b) {
        return sm.isBeforeInCompilationUnit(a, b).value_or(true);
    };
    const DefineDirectiveSyntax* best = nullptr;
    const auto consider = [&](const DefineDirectiveSyntax* def) {
        if (def && def->name.valueText() == name && before(def->name.location(), at) &&
            (!best || before(best->name.location(), def->name.location())))
            best = def;
    };
    for (const auto* def : tree.getDefinedMacros())
        consider(def);
    const auto refs = tree.getMacroRefs();
    for (const auto& ref : refs)
        consider(ref.definition);
    if (!best || !macro_has_user_source_location(sm, best->name))
        return nullptr;
    for (const auto& ref : refs) {
        if (ref.definition == best && ref.syntax->kind == SyntaxKind::UndefDirective &&
            before(ref.syntax->as<UndefDirectiveSyntax>().name.location(), at))
            return nullptr;
    }
    return best;
}

/// The `define slang expanded for the macro usage or `undef written in the
/// tree's own file at (@p line, @p col): the one in effect there, which a
/// redefine or `undef later in the file hides from getDefinedMacros().
/// Read off the preprocessor's record, so no walk.
static const slang::syntax::DefineDirectiveSyntax*
macro_definition_in_effect_at(const slang::syntax::SyntaxTree& tree, int line, int col) {
    using namespace slang::syntax;
    const auto& sm = tree.sourceManager();
    const auto covers = [&](slang::parsing::Token token) {
        const auto loc = token.location();
        if ((int)sm.getFileLineNumber(loc) != line + 1)
            return false;
        const int start = lsp_column(sm, loc);
        return col >= start && col < start + (int)token.rawText().size();
    };
    for (const auto& ref : tree.getMacroRefs()) {
        const auto token = ref.syntax->kind == SyntaxKind::UndefDirective
                               ? ref.syntax->as<UndefDirectiveSyntax>().name
                               : ref.syntax->as<MacroUsageSyntax>().directive;
        const auto loc = token.location();
        if (!loc.valid() || !sm.isFileLoc(loc) || sm.getIncludedFrom(loc.buffer()).valid())
            continue;
        // The file's own references come in source order.
        if ((int)sm.getFileLineNumber(loc) > line + 1)
            break;
        if (covers(token)) {
            return ref.definition && macro_has_user_source_location(sm, ref.definition->name)
                       ? ref.definition
                       : nullptr;
        }
        // A usage inside this one's arguments, which slang does not record: it
        // expanded the `define in effect at this usage.
        if (ref.syntax->kind != SyntaxKind::MacroUsage)
            continue;
        const auto& usage = ref.syntax->as<MacroUsageSyntax>();
        if (!usage.args || (usage.args->closeParen.location().valid() &&
                            (int)sm.getFileLineNumber(usage.args->closeParen.location()) < line + 1))
            continue;
        slang::parsing::Token inner;
        for_each_macro_usage_in_arguments(usage, [&](slang::parsing::Token t) {
            if (!inner && t.location().valid() && sm.isFileLoc(t.location()) && covers(t))
                inner = t;
        });
        if (inner)
            return macro_define_in_effect(tree, inner.valueText().substr(1), loc);
    }
    return nullptr;
}

/// `` `define `` of @p name recorded in a shard, of a file that has no live tree.
static std::optional<MacroDefinition>
find_macro_definition(const SyntaxIndex& index, const std::string& uri, const std::string& name) {
    for (const auto& macro : index.macros) {
        if (macro.name != name || macro.line <= 0)
            continue;
        const auto actual_uri = index.source_uri(macro.file_id);
        const int line = to_lsp_line(macro.line);
        return MacroDefinition{Location{actual_uri.empty() ? uri : actual_uri, line, macro.col,
                                        line, macro.col + lsp_column_width(macro.name)},
                               macro.body};
    }
    return std::nullopt;
}

/// A class declaration, with the package or outer class it belongs to even when
/// the file it stands in does not say, as a header does not.
struct ClassDecl {
    const ClassEntry* cls{nullptr};
    const SyntaxIndex* index{nullptr};
    std::string shard_uri;
    std::string uri; ///< file it is written in
    std::string scope;
    /// The class as the package that includes it has it, when this one is of a
    /// header.  A header parsed alone does not know the macros its package
    /// defines, so a member they write (`new`, `p_sequencer`) is only known there.
    const ClassEntry* listed{nullptr};
    const SyntaxIndex* listed_index{nullptr};
    std::string listed_uri;
};

/// The declared type of an object, as far as finding its class needs it.
struct ObjectType {
    std::string name;
    /// The package or outer class written before it: `pa` in `pa::drv`.
    std::string qualifier;
    /// What is written before that: `pa` in `pa::outer::node`.
    std::string outer;
    /// `#(...)` arguments as written, `name` empty for a positional one.
    std::vector<ClassParamEntry> args;
    /// The class whose body the type is written in, empty outside one: where a
    /// typedef or a type parameter of that name is looked for first.
    std::string scope_class;
    /// The package or outer class around that body.  Its own classes are what an
    /// unqualified name written there means before any other package's.
    std::string scope_qualifier;
    /// The package an unqualified name was found in through the imports in
    /// effect where it is written, empty when nobody looked.
    std::string found_in;
    /// `scope_class` with the arguments it is specialized with there: what its
    /// type parameters stand for.  Null when only the name is known.
    std::shared_ptr<const ObjectType> scope;
    /// Written before that body, in the class's `#(...)` or `extends`, where of
    /// the class only its parameters are visible.
    bool in_header{false};
    /// The class it is, once that has been found.
    std::optional<ClassDecl> decl;
};

/// @p text split at its commas outside any bracket or string.
static std::vector<std::string_view> split_type_arguments(std::string_view text) {
    std::vector<std::string_view> parts;
    int depth = 0;
    bool in_string = false;
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (c == ',' && depth == 0) {
            parts.push_back(text.substr(start, i - start));
            start = i + 1;
        }
    }
    parts.push_back(text.substr(start));
    return parts;
}

/// Reads `pkg::stack_c #(my_item, 4)`.  The name is what
/// canonical_type_name_from_text() gives, so everything that is not a class
/// (`logic [7:0]`, `AXI_BUS.Slave`) reads as it always has.
static ObjectType object_type_from_text(std::string_view text, std::string scope_class = {},
                                        std::string scope_qualifier = {}) {
    ObjectType type;
    type.scope_class = std::move(scope_class);
    type.scope_qualifier = std::move(scope_qualifier);
    const auto whole = text;
    for (;;) {
        const size_t start = whole.size() - text.size(); // behind a `::`, or 0
        const auto before = start < 2 ? std::string_view{} : whole.substr(0, start - 2);
        const size_t hash = text.find('#');
        const size_t scope = text.find("::");
        // `pkg::` / `outer_c #(4)::`: the qualifier, whose own arguments do not
        // matter to which class is meant.
        if (scope != std::string_view::npos && scope < hash) {
            type.qualifier = canonical_type_name_from_text(text.substr(0, scope));
            type.outer = before;
            text.remove_prefix(scope + 2);
            continue;
        }
        type.name = canonical_type_name_from_text(text);
        const size_t open = hash == std::string_view::npos ? hash : text.find('(', hash);
        if (open == std::string_view::npos)
            return type;
        int depth = 0;
        size_t close = open;
        for (; close < text.size(); ++close) {
            if (text[close] == '(')
                ++depth;
            else if (text[close] == ')' && --depth == 0)
                break;
        }
        const auto arguments = text.substr(open + 1, close - open - 1);
        text.remove_prefix(std::min(close + 1, text.size()));
        if (const size_t next = text.find_first_not_of(" \t\r\n");
            next != std::string_view::npos && text.compare(next, 2, "::") == 0) {
            type.qualifier = type.name;
            type.outer = before;
            text.remove_prefix(next + 2);
            continue;
        }
        for (const auto part : split_type_arguments(arguments)) {
            auto argument = trim_copy(std::string(part));
            const size_t paren = argument.find('(');
            if (!argument.empty() && argument.front() == '.' && paren != std::string::npos &&
                argument.back() == ')')
                type.args.push_back(
                    {trim_copy(argument.substr(1, paren - 1)),
                     trim_copy(argument.substr(paren + 1, argument.size() - paren - 2))});
            else
                type.args.push_back({{}, std::move(argument)});
        }
        return type;
    }
}

static const ClassEntry* find_class_entry(const SyntaxIndex& index, std::string_view class_name) {
    auto it = index.class_by_name.find(std::string(class_name));
    if (it == index.class_by_name.end() || it->second >= index.classes.size())
        return nullptr;
    return &index.classes[it->second];
}

/// One class declaration, and where it is.
struct ClassNode {
    const ClassEntry* cls;
    const SyntaxIndex* index;
    std::string shard_uri; ///< shard it was read from
    std::string uri;       ///< file that declares it
    std::string path;
    std::string base; ///< bare name of the class it extends, empty if none
};

/// Class declarations by name.
class ClassNodes {
  public:
    void add(const ClassEntry& cls, const SyntaxIndex& index, const std::string& shard_uri) {
        auto cls_uri = index.source_uri(cls.file_id);
        if (cls_uri.empty())
            cls_uri = shard_uri;
        auto cls_path = path_from_file_uri(cls_uri);
        nodes_.push_back({&cls, &index, shard_uri, std::move(cls_uri), std::move(cls_path),
                          base_class_lookup_name(cls.base_class)});
        by_name_[cls.name].push_back(&nodes_.back());
    }

    /// The declarations of @p name, in the order they were added.
    std::vector<const ClassNode*> named(const std::string& name) const {
        const auto it = by_name_.find(name);
        return it == by_name_.end() ? std::vector<const ClassNode*>{} : it->second;
    }

    /// The class @p name means when written in @p from_uri: one declared in that
    /// file, then one in the same package, then one the file imports, then the
    /// nearest by path, then the first by path -- sorted_by_path()'s order, so
    /// no tie depends on which buffers happen to be open.
    const ClassNode* resolve(const std::string& name, const std::string& from_uri,
                                     std::string_view from_path, std::string_view from_scope,
                                     const std::vector<ImportEntry>& imports) const {
        const auto candidates = named(name);
        if (candidates.empty())
            return nullptr;
        if (candidates.size() == 1)
            return candidates.front();
        const auto rank = [&](const ClassNode* c) {
            const auto scope = scope_of(*c);
            // An explicit `import p::drv` outranks a wildcard `import q::*`.
            int imported = 0;
            if (!scope.empty())
                for (const auto& i : imports)
                    if (i.package_name == scope)
                        imported = std::max(imported, i.symbol_name == name ? 2
                                                      : i.wildcard          ? 1
                                                                            : 0);
            return std::tuple(c->uri == from_uri, !scope.empty() && scope == from_scope, imported,
                              path_proximity_score(from_path, c->path));
        };
        const ClassNode* best = candidates.front();
        auto best_rank = rank(best);
        for (const auto* c : candidates) {
            const auto r = rank(c);
            bool better;
            if (std::get<0>(r) != std::get<0>(best_rank))
                better = std::get<0>(r);
            else if (std::get<1>(r) != std::get<1>(best_rank))
                better = std::get<1>(r);
            else if (std::get<2>(r) != std::get<2>(best_rank))
                better = std::get<2>(r) > std::get<2>(best_rank);
            else if (!(std::get<3>(r) == std::get<3>(best_rank)))
                better = std::get<3>(r) > std::get<3>(best_rank);
            else
                better = c->path < best->path;
            if (better) {
                best = c;
                best_rank = r;
            }
        }
        return best;
    }

    /// The class @p node extends, or null when no shard declares it.
    const ClassNode* base_of(const ClassNode& node) const {
        if (node.base.empty())
            return nullptr;
        return resolve(node.base, node.uri, node.path, scope_of(node), node.index->imports);
    }

    /// The package @p node is declared in.  A header opened on its own does
    /// not know it; the closed shard of the package that includes it does.
    std::string_view scope_of(const ClassNode& node) const {
        return scope_of(*node.cls, node.uri);
    }

  private:
    /// @p cls's own package, or for a header that does not know it, the
    /// package of the nearest shard that includes the header.
    std::string_view scope_of(const ClassEntry& cls, const std::string& uri) const {
        if (!cls.parent_scope.empty())
            return cls.parent_scope;
        const ClassNode* best = nullptr;
        PathProximityScore best_score{};
        for (const auto* other : named(cls.name)) {
            if (other->uri != uri || other->cls->parent_scope.empty())
                continue;
            const auto score = path_proximity_score(uri, other->shard_uri);
            if (!best || score > best_score) {
                best = other;
                best_score = score;
            }
        }
        return best ? std::string_view(best->cls->parent_scope) : std::string_view{};
    }

    std::deque<ClassNode> nodes_; ///< an entry stays where it is
    std::unordered_map<std::string, std::vector<const ClassNode*>> by_name_;
};

/// The open buffers' live indexes, which stand in for their own shards: for a
/// moment after an edit the published snapshot still holds the old ones.
struct LiveClassShards {
    std::shared_ptr<const std::vector<OpenIndexShard>> opened; ///< owns the indexes
    std::vector<std::pair<std::string, const SyntaxIndex*>> shards;
    std::unordered_set<std::string> uris;

    LiveClassShards() = default;
    explicit LiveClassShards(std::shared_ptr<const std::vector<OpenIndexShard>> open)
        : opened(std::move(open)) {
        for (const auto& shard : *opened) {
            // The last parse stands in for a buffer whose reparse is running.
            const auto* doc =
                shard.state->tree ? shard.state.get() : shard.state->previous_parsed.get();
            if (!doc)
                continue;
            shards.emplace_back(shard.uri, &get_dynamic_index(*doc));
            uris.insert(shard.uri);
            uris.insert(uri_from_path(doc->normalized_path));
        }
    }
};

/// Every declaration of the class names one request asks about, gathered a name
/// at a time through the snapshot's class_slots: no pass over the shards.  The
/// asking file and the @p live buffers stand in for their own shards.
class RequestClasses {
  public:
    RequestClasses(const SyntaxIndex& current, const std::string& uri,
                   const ProjectIndexSnapshot* snapshot, const LiveClassShards& live)
        : current_(current), uri_(uri), snapshot_(snapshot), live_(live) {}
    RequestClasses(const RequestClasses&) = delete;
    RequestClasses& operator=(const RequestClasses&) = delete;

    /// The declarations of @p name; the pointers stay valid.
    std::vector<const ClassNode*> named(const std::string& name) {
        if (added_.insert(name).second) {
            const auto add_all = [&](const SyntaxIndex& index, const std::string& uri) {
                if (find_class_entry(index, name))
                    for (const auto& cls : index.classes)
                        if (cls.name == name)
                            nodes_.add(cls, index, uri);
            };
            add_all(current_, uri_);
            if (snapshot_)
                if (const auto it = snapshot_->class_slots.find(name);
                    it != snapshot_->class_slots.end())
                    for (const auto& [slot, i] : it->second)
                        if (const auto& shard = snapshot_->shards[slot];
                            shard.uri != uri_ && i < shard.index->classes.size() &&
                            !live_.uris.contains(shard.uri))
                            nodes_.add(shard.index->classes[i], *shard.index, shard.uri);
            for (const auto& [uri, index] : live_.shards)
                add_all(*index, uri);
        }
        return nodes_.named(name);
    }

    /// A shard newer than the snapshot.
    void add_class(const ClassEntry& cls, const SyntaxIndex& index, const std::string& uri) {
        nodes_.add(cls, index, uri);
    }

    /// The class @p name declared in the package or class @p scope, empty for
    /// the file level: in @p uri itself, else the nearest to it.
    const ClassNode* in_scope(const std::string& name, std::string_view scope,
                                      const std::string& uri, std::string_view path) {
        const ClassNode* best = nullptr;
        std::pair<bool, PathProximityScore> best_rank;
        for (const auto* candidate : named(name)) {
            if (nodes_.scope_of(*candidate) != scope)
                continue;
            const std::pair rank{candidate->uri == uri,
                                 path_proximity_score(path, candidate->path)};
            if (!best || rank.first > best_rank.first ||
                (rank.first == best_rank.first && rank.second > best_rank.second)) {
                best = candidate;
                best_rank = rank;
            }
        }
        return best;
    }

    /// The class @p derived extends.  `class agent extends vend::agent`: the
    /// package written decides, or the class would be taken for its own base.
    const ClassNode* base_of(const ClassNode& derived) {
        if (derived.base.empty())
            return nullptr;
        named(derived.base);
        const auto qualifier = class_qualifier(derived.cls->base_class);
        if (qualifier)
            if (const auto* base =
                    in_scope(derived.base, *qualifier, derived.uri, derived.path))
                return base;
        return nodes_.base_of(derived);
    }

    /// What is written before the class name in @p written, `$unit` as the empty
    /// name of the file level; nothing when it is unqualified.
    static std::optional<std::string> class_qualifier(std::string_view written) {
        if (trim_copy(std::string(written.substr(0, written.find("::")))) == "$unit")
            return std::string{};
        auto qualifier = object_type_from_text(written).qualifier;
        return qualifier.empty() ? std::nullopt : std::optional(std::move(qualifier));
    }

    const ClassNodes& nodes() const { return nodes_; }

  private:
    const SyntaxIndex& current_;
    const std::string& uri_;
    const ProjectIndexSnapshot* snapshot_;
    const LiveClassShards& live_;
    std::unordered_set<std::string> added_;
    ClassNodes nodes_;
};

struct ClassFinder::Impl {
    const DocumentState& state;
    std::shared_ptr<const ProjectIndexSnapshot> snapshot;
    LiveClassShards live;
    RequestClasses classes;

    Impl(const DocumentState& state, std::shared_ptr<const ProjectIndexSnapshot> snapshot,
         std::shared_ptr<const std::vector<OpenIndexShard>> opened)
        : state(state), snapshot(std::move(snapshot)), live(std::move(opened)),
          classes(get_dynamic_index(state), state.uri, this->snapshot.get(), live) {}

    const ClassNode* node_of(const ClassEntry& cls) {
        for (const auto* node : classes.named(cls.name))
            if (node->cls == &cls)
                return node;
        return nullptr;
    }

    const ClassNode* imported(const std::string& name,
                                      const std::vector<ImportEntry>& imports,
                                      const std::string& uri, std::string_view path) {
        for (const bool wildcard : {false, true})
            for (const auto& import : imports)
                if (import.wildcard == wildcard && (wildcard || import.symbol_name == name))
                    if (const auto* node =
                            classes.in_scope(name, import.package_name, uri, path))
                        return node;
        return nullptr;
    }

    /// The class @p name means inside @p scopes, innermost first: declared in
    /// one of them, then imported there, then at file level, then what rename's
    /// ranking gives.
    const ClassNode* unqualified(const std::string& name,
                                         const std::vector<std::string>& scopes,
                                         const std::vector<ImportEntry>& imports,
                                         const std::string& uri, std::string_view path) {
        for (const auto& scope : scopes)
            if (const auto* node = scope.empty() ? nullptr : classes.in_scope(name, scope, uri, path))
                return node;
        if (!scopes.empty()) {
            if (const auto* node = imported(name, imports, uri, path))
                return node;
            if (const auto* node = classes.in_scope(name, {}, uri, path))
                return node;
        }
        return classes.nodes().resolve(name, uri, path, {}, imports);
    }

    /// The imports a class of the package or class @p scope sees.
    static std::vector<ImportEntry> imports_of(const ClassNode& node,
                                               std::string_view scope) {
        std::vector<ImportEntry> out;
        for (const auto& import : node.index->imports)
            if (import.parent_scope.empty() || import.parent_scope == scope)
                out.push_back(import);
        return out;
    }

    const ClassNode* find(std::string_view written, const std::vector<std::string>& scopes,
                                  const std::vector<ImportEntry>& imports, const std::string& uri,
                                  std::string_view path) {
        const auto name = object_type_from_text(written).name;
        if (name.empty() || classes.named(name).empty())
            return nullptr;
        if (const auto qualifier = RequestClasses::class_qualifier(written))
            return classes.in_scope(name, *qualifier, uri, path);
        return unqualified(name, scopes, imports, uri, path);
    }

    const ClassNode* base_of(const ClassNode& derived) {
        const std::string scope(classes.nodes().scope_of(derived));
        if (!derived.base.empty() && !scope.empty() &&
            !RequestClasses::class_qualifier(derived.cls->base_class))
            return find(derived.base, {scope}, imports_of(derived, scope), derived.uri,
                        derived.path);
        return classes.base_of(derived);
    }
};

ClassFinder::ClassFinder(const DocumentState& state,
                         std::shared_ptr<const ProjectIndexSnapshot> snapshot,
                         std::shared_ptr<const std::vector<OpenIndexShard>> opened)
    : impl_(std::make_unique<Impl>(state, std::move(snapshot), std::move(opened))) {}
ClassFinder::~ClassFinder() = default;

const ClassEntry* ClassFinder::at(std::string_view written, const std::vector<std::string>& scopes,
                                  int line, int col) {
    const auto& state = impl_->state;
    const auto* node = impl_->find(
        written, scopes, imports_in_effect_at(get_dynamic_index(state).imports, line, col),
        state.uri, state.normalized_path);
    return node ? node->cls : nullptr;
}

const ClassEntry* ClassFinder::in_class(std::string_view written, const ClassEntry& cls) {
    const auto* where = impl_->node_of(cls);
    if (!where)
        return nullptr;
    const std::string scope(impl_->classes.nodes().scope_of(*where));
    const auto* node = impl_->find(written, {cls.name, scope}, impl_->imports_of(*where, scope),
                                   where->uri, where->path);
    return node ? node->cls : nullptr;
}

std::vector<const ClassEntry*> ClassFinder::with_bases(const ClassEntry& cls) {
    std::vector<const ClassEntry*> chain;
    std::unordered_set<const ClassNode*> visited;
    for (const auto* node = impl_->node_of(cls); node && visited.insert(node).second;
         node = impl_->base_of(*node))
        chain.push_back(node->cls);
    return chain;
}

static bool token_at_location(const slang::SourceManager& sm, const slang::parsing::Token& token,
                              const Location& location) {
    if (!token || !token.location().valid())
        return false;
    const auto token_location = location_from_token_actual_uri(sm, location.uri, token);
    return token_location.uri == location.uri && token_location.line == location.line &&
           token_location.col == location.col;
}

static std::string token_text(const slang::parsing::Token& token) {
    return token ? std::string(token.valueText()) : std::string{};
}

static std::optional<SymbolInfo>
symbol_info_from_definition(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                            const std::string& name, const Location& definition,
                            const SyntaxIndex* prebuilt_index = nullptr,
                            const std::string& owner = {}) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        const std::string& name;
        const Location& definition;
        const SyntaxIndex& index;
        // Class named to the left of `::`, empty when the cursor was unqualified.
        const std::string& owner;
        std::vector<std::string> enclosing_class;
        std::optional<SymbolInfo> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri, const std::string& name,
                const Location& definition, const SyntaxIndex& index, const std::string& owner)
            : sm(sm), uri(uri), name(name), definition(definition), index(index), owner(owner) {}

        void set_from_token(const slang::parsing::Token& token, std::string kind,
                            std::string detail) {
            if (result || token.valueText() != name || !token_at_location(sm, token, definition))
                return;
            result = SymbolInfo{.name = name,
                                .kind = std::move(kind),
                                .detail = std::move(detail),
                                .line = definition.line,
                                .col = definition.col};
        }

        void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
            if (result || node.header->name.valueText() != name ||
                !token_at_location(sm, node.header->name, definition)) {
                visitDefault(node);
                return;
            }

            std::string doc;
            for (const auto& module : index.modules) {
                if (module.name == name) {
                    doc = module_doc_from_entry(module);
                    break;
                }
            }

            // ModuleDeclarationSyntax also covers interface, package, and
            // program declarations; reporting all of them as "module" mislabels
            // every interface in a testbench.
            const char* declaration_kind =
                node.kind == slang::syntax::SyntaxKind::InterfaceDeclaration ? "interface"
                : node.kind == slang::syntax::SyntaxKind::PackageDeclaration ? "package"
                : node.kind == slang::syntax::SyntaxKind::ProgramDeclaration ? "program"
                                                                             : "module";

            result = SymbolInfo{.name = name,
                                .kind = declaration_kind,
                                .detail = declaration_kind,
                                .doc = std::move(doc),
                                .line = definition.line,
                                .col = definition.col};
        }

        void handle(const slang::syntax::ClassDeclarationSyntax& node) {
            if (result || node.name.valueText() != name ||
                !token_at_location(sm, node.name, definition)) {
                enclosing_class.emplace_back(node.name.valueText());
                visitDefault(node);
                enclosing_class.pop_back();
                return;
            }

            result = SymbolInfo{.name = name,
                                .kind = "class",
                                .detail = "class",
                                .line = definition.line,
                                .col = definition.col};
        }

        void handle(const slang::syntax::ImplicitAnsiPortSyntax& node) {
            if (!node.declarator)
                return;
            std::string detail;
            if (node.header) {
                if (const auto* variable =
                        node.header->as_if<slang::syntax::VariablePortHeaderSyntax>()) {
                    detail = token_text(variable->direction);
                    auto type = render_declaration_type_text(sm, *variable->dataType);
                    if (!type.empty())
                        detail += (detail.empty() ? "" : " ") + type;
                } else if (const auto* net =
                               node.header->as_if<slang::syntax::NetPortHeaderSyntax>()) {
                    detail = token_text(net->direction);
                    auto type = render_declaration_type_text(sm, *net->dataType);
                    if (!type.empty())
                        detail += (detail.empty() ? "" : " ") + type;
                }
            }

            // ANSI ports have the same split-type shape as ordinary
            // declarations: the header owns the direction and shared packed
            // type, while the declarator owns any unpacked dimensions.
            //
            //     module m(input logic [1:0] i_data [7:0]);
            //              ^^^^^^^^^^^^^^^^^ shared header type
            //                                      ^^^^^ declarator dimension
            //
            // Hover should show the full object type, not just the header type.
            detail = append_hover_suffix(detail,
                                         render_hover_dimensions(sm, node.declarator->dimensions));
            set_from_token(node.declarator->name, "port", detail);
        }

        void handle(const slang::syntax::ExplicitAnsiPortSyntax& node) {
            set_from_token(node.name, "port", token_text(node.direction));
        }

        void handle(const slang::syntax::PortDeclarationSyntax& node) {
            std::string detail;
            if (const auto* variable =
                    node.header->as_if<slang::syntax::VariablePortHeaderSyntax>()) {
                detail = token_text(variable->direction);
                auto type = render_declaration_type_text(sm, *variable->dataType);
                if (!type.empty())
                    detail += (detail.empty() ? "" : " ") + type;
            } else if (const auto* net = node.header->as_if<slang::syntax::NetPortHeaderSyntax>()) {
                detail = token_text(net->direction);
                auto type = render_declaration_type_text(sm, *net->dataType);
                if (!type.empty())
                    detail += (detail.empty() ? "" : " ") + type;
            }
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;

                // Non-ANSI port declarations can also place unpacked
                // dimensions on individual declarators:
                //
                //     input logic [1:0] a [7:0], b [3:0];
                //
                // The header detail is shared, so copy it before appending each
                // declarator's dimensions.
                auto port_detail = detail;
                port_detail =
                    append_hover_suffix(port_detail,
                                        render_hover_dimensions(sm, declarator->dimensions));
                set_from_token(declarator->name, "port", port_detail);
            }
        }

        void handle(const slang::syntax::DataDeclarationSyntax& node) {
            // A data declaration's syntactic data type is shared by every
            // declarator in the declaration:
            //
            //     logic [7:0] a, b [4];
            //     ^^^^^^^^^^^ shared DataDeclarationSyntax::type
            //
            // SystemVerilog also allows each declarator to carry unpacked
            // dimensions.  Those dimensions are part of the declared object's
            // full type even though they are syntactically attached to the
            // declarator instead of the shared data type.  Hover should
            // therefore show:
            //
            //     a -> logic [7:0]
            //     b -> logic [7:0] [4]
            //
            // rather than the previous empty detail string, which made a
            // variable hover display only "**name** — *variable*".
            auto base_type = render_declaration_type_text(sm, *node.type);
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;

                auto detail = base_type;
                detail = append_hover_suffix(detail,
                                             render_hover_dimensions(sm, declarator->dimensions));
                set_from_token(declarator->name, "variable", detail);
            }
            // The members of a `struct {...} s;` that has no name of its own.
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::ForVariableDeclarationSyntax& node) {
            set_from_token(node.declarator->name, "variable",
                           node.type ? render_declaration_type_text(sm, *node.type) : "");
        }

        void handle(const slang::syntax::TypeAssignmentSyntax& node) {
            std::string detail = "type";
            if (node.assignment)
                detail += " = " + render_syntax_node_text(sm, *node.assignment->type);
            set_from_token(node.name, "parameter", detail);
            if (!result)
                visitDefault(node);
        }

        // Hover on a genvar: without these the token resolved to a location but
        // no declaration matched it, so hover degraded to the bare
        // "**gi** — *symbol*" fallback.
        void handle(const slang::syntax::GenvarDeclarationSyntax& node) {
            for (const auto* ident : node.identifiers)
                if (ident)
                    set_from_token(ident->identifier, "genvar", "genvar");
        }

        void handle(const slang::syntax::LoopGenerateSyntax& node) {
            if (node.genvar)
                set_from_token(node.identifier, "genvar", "genvar");
            visitDefault(node);
        }

        void handle(const slang::syntax::NetDeclarationSyntax& node) {
            auto detail = token_text(node.netType);
            auto type = render_declaration_type_text(sm, *node.type);
            if (!type.empty())
                detail += (detail.empty() ? "" : " ") + type;
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;

                auto net_detail = detail;
                net_detail = append_hover_suffix(net_detail,
                                                 render_hover_dimensions(sm, declarator->dimensions));
                set_from_token(declarator->name, "net", net_detail);
            }
        }

        void handle(const slang::syntax::StructUnionMemberSyntax& node) {
            // Struct / union fields are not DataDeclarationSyntax nodes.  They
            // have their own StructUnionMemberSyntax shape:
            //
            //     typedef struct {
            //         logic [7:0] addr;
            //         logic       valid;
            //     } packet_t;
            //
            // Generic definition lookup can correctly land on the field's
            // DeclaratorSyntax, but hover must still reconstruct the field's
            // declaration type from StructUnionMemberSyntax::type plus any
            // declarator-local unpacked dimensions.
            //
            // Rendered expanded: a struct declared inside a shared header's
            // macro body would otherwise report every field's type as the macro
            // invocation the user wrote, which is not a type at all.
            auto base_type = render_syntax_node_text_expanded(sm, *node.type);
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;

                auto detail = base_type;
                detail = append_hover_suffix(detail,
                                             render_hover_dimensions(sm, declarator->dimensions));
                set_from_token(declarator->name, "field", detail);
            }
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::LocalVariableDeclarationSyntax& node) {
            // Local declarations use a different syntax node from module/class
            // data declarations, but the hover policy is the same: show the
            // variable kind plus the declared data type.  Keep this in the
            // definition-to-symbol layer instead of the hover renderer so hover
            // formatting remains a pure presentation step over SymbolInfo.
            auto base_type = render_declaration_type_text(sm, *node.type);
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;

                auto detail = base_type;
                detail = append_hover_suffix(detail,
                                             render_hover_dimensions(sm, declarator->dimensions));
                set_from_token(declarator->name, "variable", detail);
            }
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::ParameterDeclarationSyntax& node) {
            auto detail = render_declaration_type_text(sm, *node.type);
            for (const auto* declarator : node.declarators) {
                if (!declarator)
                    continue;
                auto param_detail = detail;
                if (declarator->initializer)
                    param_detail += (param_detail.empty() ? "" : " ") + std::string("= ") +
                                    trim_copy(declarator->initializer->expr->toString());
                set_from_token(declarator->name, "parameter", param_detail);
            }
        }

        void handle(const slang::syntax::FunctionPortSyntax& node) {
            auto detail = token_text(node.direction);
            if (node.dataType) {
                auto type = render_declaration_type_text(sm, *node.dataType);
                if (!type.empty())
                    detail += (detail.empty() ? "" : " ") + type;
            }
            detail = append_hover_suffix(detail,
                                         render_hover_dimensions(sm, node.declarator->dimensions));
            set_from_token(node.declarator->name, "argument", detail);
        }

        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            if (const auto* identifier =
                    node.prototype->name->as_if<slang::syntax::IdentifierNameSyntax>()) {
                auto kind =
                    node.kind == slang::syntax::SyntaxKind::TaskDeclaration ? "task" : "function";
                std::string doc;
                std::string detail(kind);
                if (node.kind == slang::syntax::SyntaxKind::TaskDeclaration) {
                    auto ports =
                        node.prototype->portList ? node.prototype->portList->toString() : "";
                    doc = "```\ntask " + name + format_ports_doc(ports) + "\n```";
                } else {
                    auto return_type = render_syntax_node_text(sm, *node.prototype->returnType);
                    auto ports =
                        node.prototype->portList ? node.prototype->portList->toString() : "";
                    doc = "```\nfunction " + return_type + " " + name + format_ports_doc(ports) +
                          "\n```";
                }
                if (identifier->identifier.valueText() == name &&
                    token_at_location(sm, identifier->identifier, definition)) {
                    result = SymbolInfo{.name = name,
                                        .kind = kind,
                                        .detail = detail,
                                        .doc = std::move(doc),
                                        .line = definition.line,
                                        .col = definition.col};
                }
            }
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::TypedefDeclarationSyntax& node) {
            // A macro that declares a member expands once per class, and every
            // expansion reports the macro body's own location -- UVM's factory
            // macros give each registered class its own `type_id` this way.
            // Location alone therefore cannot tell them apart, so when the
            // cursor named an owner, only that owner's copy may answer.
            if (owner.empty() || (!enclosing_class.empty() && enclosing_class.back() == owner))
                set_from_token(node.name, "typedef", render_syntax_node_text(sm, *node.type));

            // An enum member's useful hover fact is the enum it belongs to, and
            // that name lives on the typedef, not on the member.  Without this
            // a member declared in the file being edited hovered as a bare
            // "symbol" with no body at all.
            if (!result) {
                if (const auto* enum_type =
                        node.type->as_if<slang::syntax::EnumTypeSyntax>()) {
                    const std::string enum_name(node.name.valueText());
                    for (const auto* member : enum_type->members) {
                        if (member)
                            set_from_token(member->name, "enum_member", enum_name);
                    }
                }
            }
            if (!result)
                visitDefault(node);
        }
    };

    // Hover/symbol info is a request-local AST query.  Older code built a full
    // SyntaxIndex here when the caller did not provide one, solely to enrich a
    // module hover document.  That recreated the exact anti-pattern we are
    // removing: a point query should not silently index the whole current file.
    SyntaxIndex empty_index;
    const auto& index = prebuilt_index ? *prebuilt_index : empty_index;
    Visitor visitor(tree.sourceManager(), uri, name, definition, index, owner);
    tree.root().visit(visitor);
    return visitor.result;
}

static slang::SourceRange visible_range_for_token(const slang::SourceManager& sm,
                                                  const slang::parsing::Token& token) {
    // Macro *argument* tokens are text the user typed at the call site, so they
    // occupy their own original range there.  Only tokens that come from the
    // macro body have no place of their own in the source and must fall back to
    // the whole invocation.
    if (sm.isMacroArgLoc(token.location())) {
        const auto start = sm.getFullyOriginalLoc(token.location());
        return slang::SourceRange(start, start + token.rawText().length());
    }
    if (sm.isMacroLoc(token.location()))
        return sm.getExpansionRange(token.location());
    return token.range();
}

static bool range_starts_in_uri(const slang::SourceManager& sm, slang::SourceRange range,
                                const std::string& uri) {
    if (!range.start().valid())
        return false;
    return location_to_uri(sm, range.start(), uri) == uri;
}

/// Indices [first, last) of the @p cursors (sorted (line, col) pairs) that
/// @p range contains, or none when the range does not start in @p uri.
static std::pair<size_t, size_t> cursor_span(const slang::SourceManager& sm,
                                             const std::vector<std::pair<int, int>>& cursors,
                                             slang::SourceRange range, const std::string& uri) {
    if (cursors.empty() || !range.start().valid() || !range.end().valid())
        return {0, 0};
    const std::pair<int, int> start{to_lsp_line((int)sm.getFileLineNumber(range.start())),
                                    lsp_column(sm, range.start())};
    const std::pair<int, int> end{to_lsp_line((int)sm.getFileLineNumber(range.end())),
                                  lsp_column(sm, range.end())};
    const auto first = std::lower_bound(cursors.begin(), cursors.end(), start);
    const auto last = std::lower_bound(first, cursors.end(), end);
    // Position first: deriving a URI converts the buffer's path.
    if (first == last || !range_starts_in_uri(sm, range, uri))
        return {0, 0};
    return {size_t(first - cursors.begin()), size_t(last - cursors.begin())};
}

/// Which subtrees a walk for the tokens at some cursors has to enter.
///
/// A cursor walk used to visit every node of the file to classify one token,
/// so hover and go-to-definition cost grew with the file: 40-120 ms on a
/// 42k-line register block.  Every token whose visible range
/// (visible_range_for_token()) can contain a cursor in @p uri lies, in source
/// order, between its subtree's first and last token -- a macro argument or
/// body maps into the invocation the subtree spells, and an `include`d file's
/// tokens sit in a buffer of their own.  So a subtree whose two ends are
/// ordinary tokens of one buffer can be skipped when that span holds no cursor.
/// Ends that are macro tokens, or in different buffers, prove nothing: such a
/// subtree is entered, and its children are asked again.
///
/// The exception is a cursor inside a `define of this file: a literal argument
/// to a nested macro, or a default argument value, is visible at its spelling
/// in the `define text, outside the subtree that expands it.  Such walks set
/// @c enabled to false (see cursors_in_define()) and visit everything.
class CursorSubtreeFilter {
public:
    CursorSubtreeFilter(const slang::SourceManager& sm, const std::string& uri)
        : sm(sm), uri(uri) {}

    bool enabled = true;

    /// Whether some cursor of the sorted @p cursors for which @p wanted(index)
    /// holds may be visible at a token under @p node.
    template <typename Wanted>
    bool may_hold(const slang::syntax::SyntaxNode& node,
                  const std::vector<std::pair<int, int>>& cursors, Wanted&& wanted) {
        if (!enabled)
            return true;
        const auto first = node.getFirstToken();
        const auto last = node.getLastToken();
        if (!first || !last)
            return false; // no tokens, nothing to find
        // What `coverpoint item.data` starts with: the type it omits, placed
        // after the expression.
        if (first.kind == slang::parsing::TokenKind::Placeholder)
            return true;
        const auto start = first.location();
        const auto end = last.range().end();
        if (!start.valid() || !end.valid() || sm.isMacroLoc(start) || sm.isMacroLoc(end) ||
            start.buffer() != end.buffer())
            return true;
        // The containment cursor_span() tests: start <= cursor < end.
        const std::pair<int, int> from{to_lsp_line((int)sm.getFileLineNumber(start)),
                                       lsp_column(sm, start)};
        const std::pair<int, int> to{to_lsp_line((int)sm.getFileLineNumber(end)), lsp_column(sm, end)};
        const auto first_cursor = std::lower_bound(cursors.begin(), cursors.end(), from);
        const auto last_cursor = std::lower_bound(first_cursor, cursors.end(), to);
        bool any = false;
        for (auto it = first_cursor; it != last_cursor && !any; ++it)
            any = wanted(size_t(it - cursors.begin()));
        // Position first, as cursor_span() does: deriving a URI converts a
        // path.  A subtree of another file's buffer cannot hold a match.
        return any && range_starts_in_uri(sm, slang::SourceRange(start, end), uri);
    }

private:
    const slang::SourceManager& sm;
    const std::string& uri;
};

/// The logical line of @p tree's own text that @p line is on -- with those it
/// continues, or that continue it, with a trailing `\` -- from its `define on;
/// empty when it has none.  From the text only, so a `define in a comment counts
/// too.  Lines are found through the source manager's line table, so the cost
/// does not grow with the file.
static std::string_view define_text_at(const slang::syntax::SyntaxTree& tree, int line) {
    // Its own text only: slang v12 also lists the `include`d buffers, after it.
    const auto buffers = tree.getSourceBufferIds();
    if (line < 0 || buffers.empty())
        return {};
    const auto& sm = tree.sourceManager();
    const auto buffer = buffers.front();
    const std::string_view text = sm.getSourceText(buffer);
    // First offset on (1-based) line `line + 1`.
    size_t start = 0;
    size_t past = text.size();
    while (start < past) {
        const size_t mid = start + (past - start) / 2;
        if (sm.getFileLineNumber(slang::SourceLocation(buffer, mid)) < size_t(line) + 1)
            start = mid + 1;
        else
            past = mid;
    }
    if (start >= text.size())
        return {};
    const size_t end = std::min(text.find('\n', start), text.size());
    // Back over the lines this one continues.
    while (start > 0) {
        size_t previous_end = start - 1; // its '\n'
        if (previous_end > 0 && text[previous_end - 1] == '\r')
            --previous_end;
        if (previous_end == 0 || text[previous_end - 1] != '\\')
            break;
        const size_t newline = text.rfind('\n', previous_end - 1);
        start = newline == std::string_view::npos ? 0 : newline + 1;
    }
    const auto here = text.substr(start, end - start);
    const auto at = here.find("`define");
    return at == here.npos ? std::string_view{} : here.substr(at);
}

/// Whether one of @p cursors is in a `define, which costs the full walk.
static bool cursors_in_define(const slang::syntax::SyntaxTree& tree,
                              const std::vector<std::pair<int, int>>& cursors) {
    return std::ranges::any_of(
        cursors, [&](const auto& cursor) { return !define_text_at(tree, cursor.first).empty(); });
}

std::string_view define_around(const DocumentState& state, int line) {
    if (!state.tree)
        return {};
    auto text = define_text_at(*state.tree, line);
    text.remove_prefix(std::min(text.size(), std::string_view("`define").size()));
    text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t")));
    const auto end = std::ranges::find_if(text, [](unsigned char c) {
        return !std::isalnum(c) && c != '_' && c != '$';
    });
    return text.substr(0, size_t(end - text.begin()));
}

static bool index_entry_location_matches(const SyntaxIndex& idx, SourceFileID file_id,
                                         int line_one_based, int col_zero_based,
                                         const Location& definition) {
    if (line_one_based <= 0)
        return false;

    // `Location` is LSP-shaped (0-based line) while SyntaxIndex entries keep
    // 1-based source lines.  Match both the normalized URI and token column so
    // same-spelled symbols in a closed file do not borrow wrong hover metadata.
    // If a shard cannot map the SourceFileID back to a URI, keep the comparison
    // permissive for legacy/in-memory shards and rely on line/column.
    const auto actual_uri = idx.source_uri(file_id);
    if (!actual_uri.empty() && actual_uri != definition.uri)
        return false;
    return to_lsp_line(line_one_based) == definition.line && col_zero_based == definition.col;
}

static SymbolInfo symbol_info_for_value_entry(const ValueEntry& value, const std::string& name,
                                             const Location& definition) {
    std::string doc;
    if ((value.kind == "function" || value.kind == "task") && !value.signature.empty())
        doc = value.signature;

    const bool is_subroutine = value.kind == "function" || value.kind == "task";
    std::string detail = is_subroutine ? value.kind : value.type;
    // Parameters render as `int = 8`, matching how PortEntry parameters are
    // already rendered in symbol_info_from_index().
    if (!is_subroutine && !value.default_value.empty() &&
        (value.kind == "parameter" || value.kind == "localparam"))
        detail += " = " + value.default_value;

    return SymbolInfo{.name = name,
                      .kind = value.kind.empty() ? "variable" : value.kind,
                      .detail = std::move(detail),
                      .doc = std::move(doc),
                      .line = definition.line,
                      .col = definition.col};
}

static SymbolInfo symbol_info_for_typedef_entry(const TypedefEntry& td, const std::string& name,
                                               const Location& definition) {
    std::string detail;
    if (td.is_enum) {
        detail = "enum " + td.resolved;
        if (!td.enum_members.empty()) {
            detail += " {";
            for (size_t i = 0; i < td.enum_members.size(); ++i) {
                if (i)
                    detail += ", ";
                detail += td.enum_members[i].name;
            }
            detail += "}";
        }
    } else if (td.is_struct) {
        // SyntaxIndex currently stores both struct and union typedef members in
        // the same compact shape.  Keep the historical display string here; the
        // important closed-file hover behavior is to surface fields instead of
        // falling back to the bare "symbol" kind.
        detail = "struct packed";
        if (!td.fields.empty()) {
            detail += " {";
            for (const auto& f : td.fields)
                detail += " " + f.type + " " + f.name + ";";
            detail += " }";
        }
    } else {
        detail = td.resolved;
    }

    return SymbolInfo{.name = name,
                      .kind = "typedef",
                      .detail = detail,
                      .line = definition.line,
                      .col = definition.col};
}

static std::string method_entry_hover_doc(const MethodEntry& method) {
    const std::string params = method.params.empty() ? "()" : method.params;
    return method.is_task ? ("```\ntask " + method.name + params + "\n```")
                          : ("```\nfunction " + method.return_type + " " + method.name + params +
                             "\n```");
}

static std::optional<SymbolInfo> symbol_info_from_index(const SyntaxIndex& idx,
                                                        const std::string& name,
                                                        const std::string& owner,
                                                        const Location& definition) {
    // A member spelled once per owner cannot be identified by location alone
    // when every owner's copy expands from the same macro body: UVM's factory
    // macros give each registered class its own `type_id`, and all of them
    // report the macro's own line.  The location scan below would hand back
    // whichever class was indexed first.  When the cursor named the owner
    // (`lv_full_item::type_id`), resolve under that owner instead.
    if (!owner.empty()) {
        const auto key = package_scoped_key(owner, name);
        if (auto it = idx.package_type_by_scoped_name.find(key);
            it != idx.package_type_by_scoped_name.end() && it->second < idx.typedefs.size())
            return symbol_info_for_typedef_entry(idx.typedefs[it->second], name, definition);
    }
    for (const auto& module : idx.modules) {
        if (index_entry_location_matches(idx, module.file_id, module.line, module.col, definition))
            return SymbolInfo{.name = module.name,
                              .kind = "module",
                              .detail = "module",
                              .doc = module_doc_from_entry(module),
                              .line = definition.line,
                              .col = definition.col};
        for (const auto& port : module.ports) {
            if (!index_entry_location_matches(idx, port.file_id, port.line, port.col, definition))
                continue;
            const bool is_parameter =
                port.direction == "parameter" || port.direction == "localparam";
            std::string detail =
                is_parameter ? port.type : (port.decl_type.empty() ? port.type : port.decl_type);
            if (is_parameter && !port.default_value.empty())
                detail += " = " + port.default_value;
            return SymbolInfo{.name = port.name,
                              .kind = is_parameter ? "parameter" : "port",
                              .detail = std::move(detail),
                              .line = definition.line,
                              .col = definition.col};
        }
    }
    for (const auto& value : idx.values) {
        if (index_entry_location_matches(idx, value.file_id, value.line, value.col, definition))
            return symbol_info_for_value_entry(value, value.name, definition);
    }
    for (const auto& td : idx.typedefs) {
        if (index_entry_location_matches(idx, td.file_id, td.line, td.col, definition))
            return symbol_info_for_typedef_entry(td, td.name, definition);
        for (const auto& field : td.fields) {
            // A struct or union member is a field, not a free-standing variable.
            if (index_entry_location_matches(idx, field.file_id, field.line, field.col, definition))
                return SymbolInfo{.name = field.name,
                                  .kind = "field",
                                  .detail = field.type,
                                  .line = definition.line,
                                  .col = definition.col};
        }
        for (const auto& member : td.enum_members) {
            // Naming the enum it belongs to is what makes this hover useful;
            // "enum member" repeated the kind label and said nothing else.
            if (index_entry_location_matches(idx, member.file_id, member.line, member.col, definition))
                return SymbolInfo{.name = member.name,
                                  .kind = "enum_member",
                                  .detail = td.name.empty() ? std::string("enum member") : td.name,
                                  .line = definition.line,
                                  .col = definition.col};
        }
    }
    for (const auto& cls : idx.classes) {
        if (index_entry_location_matches(idx, cls.file_id, cls.line, cls.col, definition))
            return SymbolInfo{.name = cls.name,
                              .kind = "class",
                              .detail = "class",
                              .line = definition.line,
                              .col = definition.col};
        for (const auto& field : cls.fields) {
            if (index_entry_location_matches(idx, field.file_id, field.line, field.col, definition))
                return SymbolInfo{.name = field.name,
                                  .kind = "variable",
                                  .detail = field.type,
                                  .line = definition.line,
                                  .col = definition.col};
        }
        for (const auto& method : cls.methods) {
            if (index_entry_location_matches(idx, method.file_id, method.line, method.col, definition))
                return SymbolInfo{.name = method.name,
                                  .kind = method.is_task ? "task" : "function",
                                  .detail = method.is_task ? "task" : "function",
                                  .doc = method_entry_hover_doc(method),
                                  .line = definition.line,
                                  .col = definition.col};
        }
    }

    return std::nullopt;
}

static std::optional<Location> include_target_at(const DocumentState& state, int line);

/// Type text of a declaration read back from its own source line.
///
/// A closed file's shard deliberately does not render the type of declarations
/// inside a generate block — doing that for every such declaration in a project
/// is the entire cost of indexing them, and they are indexed so a hierarchical
/// path can *find* them.  Hover needs the type for exactly one declaration, so
/// it reads the one line that holds it.
static std::string declaration_type_from_source_line(const std::string& path, int line0, int col0,
                                                     std::string_view name) {
    if (path.empty() || line0 < 0 || col0 <= 0)
        return {};
    std::ifstream input(path);
    if (!input)
        return {};
    std::string text;
    for (int i = 0; i <= line0; ++i) {
        if (!std::getline(input, text))
            return {};
    }
    if ((size_t)col0 > text.size())
        return {};
    // Confirm the name really starts here before trusting the prefix: a stale
    // shard would otherwise turn arbitrary source text into a "type".
    if (text.compare(col0, name.size(), name) != 0)
        return {};

    std::string prefix = trim_copy(text.substr(0, col0));
    // `logic [7:0] a, b;` — hovering `b` leaves `logic [7:0] a,` as the prefix.
    // Drop the earlier declarators so the type alone remains.
    while (!prefix.empty() && prefix.back() == ',') {
        prefix.pop_back();
        while (!prefix.empty() && std::isspace(static_cast<unsigned char>(prefix.back())))
            prefix.pop_back();
        while (!prefix.empty() && prefix.back() == ']') {
            const auto open = prefix.rfind('[');
            if (open == std::string::npos)
                return {};
            prefix.erase(open);
            while (!prefix.empty() && std::isspace(static_cast<unsigned char>(prefix.back())))
                prefix.pop_back();
        }
        while (!prefix.empty() && syntax_fragment_edge_is_wordlike(prefix.back()))
            prefix.pop_back();
        prefix = trim_copy(std::move(prefix));
    }
    return prefix;
}

/// The first candidate in @p ranked that answers @p probe, skipping @p skip_uri.
///
/// @p ranked arrives nearest-first (see by_path_proximity()), and that ordering
/// is the whole cross-project answer: SystemVerilog's module and package
/// namespaces are flat and global while this index is a union across every open
/// project, so which candidate is met first is what decides which project a name
/// resolves into.  @p probe decides what counts as an answer; the search is not
/// its business.
///
/// One function rather than a loop per caller, because the order is the part
/// that has to be right, and a scan that spells its own loop is a scan that can
/// be written without it -- which is how the defect came to be in nine places at
/// once, and how two of them came to be byte-identical copies of each other.
template <typename Info, typename Probe>
static auto first_ranked_answer(std::span<const Info* const> ranked, const std::string* skip_uri,
                                Probe&& probe) {
    decltype(probe(std::declval<const Info&>())) found{};
    for (const auto* extra : ranked) {
        if (skip_uri && extra->uri == *skip_uri)
            continue;
        if ((found = probe(*extra)))
            break;
    }
    return found;
}

/// @copydoc first_ranked_answer
///
/// Macros and subroutine arguments are preprocessor- and body-level facts that
/// the compact shards do not carry, so probes in this form answer from live
/// syntax trees and therefore see open buffers only.
template <typename Probe>
static auto first_ranked_tree_answer(std::span<const ExtraFileInfo* const> ranked,
                                     const std::string* skip_uri, Probe&& probe) {
    return first_ranked_answer<ExtraFileInfo>(ranked, skip_uri, [&](const ExtraFileInfo& extra) {
        using Result = decltype(probe(*extra.state->tree, extra.uri));
        if (!extra.state || !extra.state->tree)
            return Result{};
        return probe(*extra.state->tree, extra.uri);
    });
}

/// The definition of the macro @p name, written at that place of @p state: the one in
/// effect there, else the last of this tree, of an open buffer, of a closed file.
static std::optional<MacroDefinition>
macro_definition(const DocumentState& state, const std::string& uri,
                 const IdentifierAtPosition& name, std::span<const ExtraFileInfo* const> ranked) {
    const auto& tree = *state.tree;
    const auto& sm = tree.sourceManager();
    if (const auto* macro = macro_definition_in_effect_at(tree, name.line, name.col))
        return macro_definition_of(sm, uri, *macro);
    if (const auto* macro = find_macro_define(tree, name.name))
        return macro_definition_of(sm, uri, *macro);
    if (auto found = first_ranked_tree_answer(
            ranked, &uri,
            [&](const slang::syntax::SyntaxTree& other,
                const std::string& other_uri) -> std::optional<MacroDefinition> {
                if (const auto* macro = find_macro_define(other, name.name))
                    return macro_definition_of(other.sourceManager(), other_uri, *macro);
                return std::nullopt;
            }))
        return found;
    if (auto found = first_ranked_answer<ExtraFileInfo>(ranked, &uri, [&](const auto& extra) {
            return find_macro_definition(extra.index_ref(), extra.uri, name.name);
        }))
        return found;
    if (std::ranges::any_of(tree.getDefinedMacros(), [&](const auto* macro) {
            return macro && macro->name.valueText() == name.name;
        }))
        return MacroDefinition{};
    return std::nullopt;
}

/// The name written there, or the word there in the text of a `define.
static std::optional<IdentifierAtPosition> name_or_macro_word(const DocumentState& state,
                                                              const std::string& uri, int line,
                                                              int col) {
    if (auto name = name_in_state(state, uri, line, col))
        return name;
    if (const auto word = extract_ident_span(state.text, line, col);
        word && !define_around(state, line).empty())
        return IdentifierAtPosition{word->text, line, word->start_col, word->end_col};
    return std::nullopt;
}

/// What hover calls a declaration that nothing describes better.
static std::string_view kind_word(names::DeclKind kind) {
    using enum names::DeclKind;
    switch (kind) {
    case Module: return "module";
    case Interface: return "interface";
    case Package: return "package";
    case Class: return "class";
    case Typedef:
    case ForwardTypedef:
    case TypeParameter: return "typedef";
    case Parameter: return "parameter";
    case Variable:
    case Local: return "variable";
    case Port:
    case ModportPort: return "port";
    case Formal: return "argument";
    case Genvar: return "genvar";
    case EnumMember: return "enum_member";
    default: return "symbol";
    }
}

/// Whether @p kind is declared as `<type> <name>`.
static bool has_type_before(names::DeclKind kind) {
    using enum names::DeclKind;
    return kind == Variable || kind == Local || kind == Port || kind == Formal ||
           kind == Parameter;
}

/// What the tree of an open file, or else a shard, says about @p declaration.
static std::optional<SymbolInfo> described(const DocumentState& state, const std::string& uri,
                                           const std::vector<const ExtraFileInfo*>& ranked,
                                           const Analyzer::Declaration& declaration) {
    const auto& [definition, name, kind, owner] = declaration;
    // This tree first, whichever file the declaration is in: an `include`d file is a
    // part of it, and the match is by exact place.
    if (auto info = symbol_info_from_definition(*state.tree, uri, name, definition, nullptr, owner))
        return info;
    for (const auto* extra : ranked)
        if (extra->uri == definition.uri && extra->state && extra->state->tree)
            if (auto info = symbol_info_from_definition(*extra->state->tree, extra->uri, name,
                                                        definition, &extra->index_ref(), owner))
                return info;
    const auto from_shard = [&](const ExtraFileInfo& extra) {
        return symbol_info_from_index(extra.index_ref(), name, owner, definition);
    };
    for (const auto* extra : ranked)
        if (extra->uri == definition.uri)
            if (auto info = from_shard(*extra))
                return info;
    // A header is described by the shard of what includes it: UVM lists uvm_pkg.sv,
    // which includes every uvm_*.svh.
    return first_ranked_answer<ExtraFileInfo>(ranked, &definition.uri, from_shard);
}

std::optional<SymbolInfo> Analyzer::symbol_at(const std::string& uri, int line, int col) const {
    // The last snapshot that parsed, not simply the last one.  The editor
    // issues this request from the same notification that started the reparse,
    // so `get_state()` hands back a text-only placeholder and giving up there
    // answers *every* request made while the user types with nothing -- which
    // the client renders.  Measured on an unchanged file and position: 5 of 5
    // hovers null when issued alongside the didChange, 5 of 5 correct when
    // issued after the parse landed.
    //
    // get_parsed_state() waits for the reparse first, so the ordinary answer is
    // the current one; only a file that parses slower than the wait falls back
    // to the snapshot one keystroke old, which is what the user was looking at
    // a moment ago.  Inlay hints, sent on every keystroke, skip the wait.
    auto state = get_parsed_state(uri);
    if (!state || !state->tree)
        return std::nullopt;

    const auto ident = extract_ident(state->text, line, col);
    if (ident.empty())
        return std::nullopt;

    const auto written = name_or_macro_word(*state, uri, line, col);
    const auto extra_files = ranked_extra_files(*state);
    if (written && is_macro_name(*state, *written)) {
        const auto macro = macro_definition(*state, uri, *written, *extra_files);
        if (!macro)
            return SymbolInfo{.name = ident, .kind = "unknown", .line = line, .col = col};
        return SymbolInfo{.name = written->name,
                          .kind = "macro",
                          .detail = macro->body.empty() ? "(empty)" : macro->body,
                          .line = macro->at ? macro->at->line : line,
                          .col = macro->at ? macro->at->col : col};
    }

    if (const auto declaration = written ? declaration_of(state, *written) : std::nullopt) {
        const auto& [definition, name, kind, owner] = *declaration;
        auto info = described(*state, uri, *extra_files, *declaration);
        // What no tree and no shard describes (a shard leaves out the members of a
        // struct that has no name, and the types inside a generate block) is read
        // off its own line: one line read, for the one declaration asked about.
        if (!info)
            info = SymbolInfo{.name = name,
                              .kind = std::string(kind_word(kind)),
                              .line = definition.line,
                              .col = definition.col};
        if (info->detail.empty() && has_type_before(kind))
            info->detail = declaration_type_from_source_line(path_from_file_uri(definition.uri),
                                                             definition.line, definition.col, name);
        return info;
    }

    // `` `include "path" `` — the cursor sits inside a string literal, so
    // nothing above resolved a symbol.  Report the file the directive actually
    // pulled in, using the same already-resolved relation goto-definition uses.
    if (auto included = include_target_at(*state, line)) {
        const std::filesystem::path path = path_from_file_uri(included->uri);
        return SymbolInfo{.name = path.filename().string(),
                          .kind = "include",
                          .detail = path.string(),
                          .line = line,
                          .col = col};
    }

    return SymbolInfo{.name = ident, .kind = "unknown", .line = line, .col = col};
}

/// The Identifier token under each of a set of cursors; see identifier_tokens_at().
struct IdentifierTokenVisitor : public slang::syntax::SyntaxVisitor<IdentifierTokenVisitor> {
    const slang::syntax::SyntaxTree& tree;
    const slang::SourceManager& sm;
    const std::string& uri;
    const std::vector<std::pair<int, int>>& cursors;
    std::vector<std::optional<IdentifierAtPosition>> results;
    /// Names a macro makes of what is typed there (`E``_q`), for want of a use of it.
    std::vector<std::optional<IdentifierAtPosition>> made;
    std::optional<std::set<slang::SourceLocation>> wholes;
    size_t unanswered;
    CursorSubtreeFilter filter;

    IdentifierTokenVisitor(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                           const std::vector<std::pair<int, int>>& cursors)
        : tree(tree), sm(tree.sourceManager()), uri(uri), cursors(cursors),
          results(cursors.size()), made(cursors.size()),
          unanswered(cursors.size()), filter(sm, uri) {}

    /// Whether a macro put @p token together, which has the place of its first part.
    bool is_made(const slang::parsing::Token& token) {
        if (!sm.isMacroLoc(token.location()))
            return false;
        if (!wholes) {
            wholes.emplace();
            for (const auto& [part, whole, offset] : tree.getPreprocessorMetadata().pasted)
                wholes->insert(whole);
        }
        for (auto at = token.location();; at = sm.getOriginalLoc(at)) {
            if (wholes->contains(at))
                return true;
            if (!sm.isMacroArgLoc(at))
                return false;
        }
    }

    template <typename T>
    void visit(const T& node) {
        if (unanswered == 0 ||
            !filter.may_hold(node, cursors, [this](size_t i) { return !results[i]; }))
            return;
        SyntaxVisitor<IdentifierTokenVisitor>::visit(node);
    }

    void visitToken(slang::parsing::Token token) {
        if (unanswered == 0 || !token || token.kind != slang::parsing::TokenKind::Identifier)
            return;
        // A macro body token is preprocessor output with no position of its
        // own in the file, so the cursor can never really be on it.  Its
        // visible range is the whole invocation, which would otherwise make
        // the first identifier the body happens to contain answer for every
        // column of the call -- naming that instead of what the user wrote.
        // Arguments are typed at the call site and are hit normally.
        if (sm.isMacroLoc(token.location()) && !sm.isMacroArgLoc(token.location()))
            return;
        const auto range = visible_range_for_token(sm, token);
        const auto [first, last] = cursor_span(sm, cursors, range, uri);
        for (size_t i = first; i < last; ++i) {
            if (results[i])
                continue;
            const int token_line = to_lsp_line((int)sm.getFileLineNumber(range.start()));
            const int token_col = lsp_column(sm, range.start());
            const std::string name(token.valueText());
            const bool put_together = is_made(token);
            (put_together ? made : results)[i] = IdentifierAtPosition{
                .name = name,
                .line = token_line,
                .col = token_col,
                .end_col = token_col + lsp_column_width(name),
            };
            unanswered -= !put_together;
        }
    }
};

/// The Identifier token under each of @p cursors (sorted and unique), in one
/// walk.
static std::vector<std::optional<IdentifierAtPosition>>
identifier_tokens_at(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                     const std::vector<std::pair<int, int>>& cursors) {
    IdentifierTokenVisitor visitor(tree, uri, cursors);
    visitor.filter.enabled = !cursors_in_define(tree, cursors);
    tree.root().visit(visitor);
    for (size_t i = 0; i < cursors.size(); ++i)
        if (!visitor.results[i])
            visitor.results[i] = std::move(visitor.made[i]);
    return std::move(visitor.results);
}

/// A macro invocation leaves no Identifier token at the user's position -- the
/// preprocessor consumed the backtick and the name.  Read the name back out of
/// the source so `FOO, and a `define of it, stay renameable.
static std::optional<IdentifierAtPosition> macro_identifier_at(const std::string& text, int line,
                                                               int col) {
    if (auto ident = extract_ident_span(text, line, col);
        ident && (is_backtick_identifier(text, line, ident->start_col) ||
                  is_define_identifier(text, line, ident->start_col)))
        return IdentifierAtPosition{.name = ident->text,
                                    .line = line,
                                    .col = ident->start_col,
                                    .end_col = ident->end_col};
    // On the backtick of a usage, or behind an `ifdef or `undef.
    std::optional<IdentifierAtPosition> found;
    size_t start = 0;
    for (int left = line; left > 0; --left) {
        start = text.find('\n', start);
        if (start == text.npos)
            return std::nullopt;
        ++start;
    }
    const auto at = lsp_col_to_byte_offset(text, start, col);
    names::each_macro(text, [&](const names::MacroPlace& each) -> size_t {
        const size_t tick = each.offset > start && text[each.offset - 1] == '`';
        if (!each.made && each.offset >= start && each.offset - tick <= at &&
            at <= each.offset + each.name.size()) {
            const auto from = lsp_column_width(
                std::string_view(text).substr(start, each.offset - start));
            found = IdentifierAtPosition{.name = std::string(each.name),
                                         .line = line,
                                         .col = from,
                                         .end_col = from + lsp_column_width(each.name)};
        }
        return each.offset > at + 1 ? text.size() : 0;
    });
    return found;
}

/// The identifier at a position of this snapshot.  A request holding a snapshot
/// must ask this rather than Analyzer::identifier_at(), which reads the latest
/// document: an edit in between gives a column of a different text.
std::optional<IdentifierAtPosition>
identifier_in_state(const DocumentState& state, const std::string& uri, int line, int col) {
    if (!state.tree)
        return std::nullopt;
    if (auto found = identifier_tokens_at(*state.tree, uri, {{line, col}}).front())
        return found;
    return macro_identifier_at(state.text, line, col);
}

std::optional<IdentifierAtPosition> Analyzer::identifier_at(const std::string& uri, int line,
                                                            int col) const {
    // One that is parsed again has no names, but the last one parsed does.  Not
    // of another text: there the position is another place.
    const auto state = get_parsed_state(uri);
    const auto now = get_state(uri);
    if (!state || !now || (state != now && state->text != now->text))
        return std::nullopt;
    return name_in_state(*state, uri, line, col);
}

static std::optional<Location> include_target_at(const DocumentState& state, int line) {
    // The path in `` `include "..." `` is a string literal, so the identifier
    // lookup that drives every other definition target cannot see it.  Nothing
    // needs to be re-resolved though: slang already found the file while
    // parsing, and each included buffer records the source location of the
    // directive that pulled it in.  Mapping the cursor line through that
    // relation avoids re-running an include-path search and touches no
    // filesystem.
    if (!state.source_manager)
        return std::nullopt;
    const auto& sm = *state.source_manager;

    // Anchor on this document's own buffer.  Other open buffers are injected
    // into the same SourceManager through assignText(), so without this check
    // an overlay's includes would be attributed to this file.
    const std::string normalized_uri = uri_from_path(state.normalized_path);
    slang::BufferID owning_buffer;
    for (auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (!full_path.empty() && uri_from_path(full_path) == normalized_uri) {
            owning_buffer = buffer;
            break;
        }
    }
    if (!owning_buffer.valid())
        return std::nullopt;

    for (auto buffer : sm.getAllBuffers()) {
        // Only directives written in this file.  A nested include's directive
        // lives in the header that spells it, not here, so comparing the
        // immediate parent is what keeps the cursor line meaningful.
        const auto loc = sm.getIncludedFrom(buffer);
        if (!loc.valid() || loc.buffer() != owning_buffer)
            continue;
        if (static_cast<int>(sm.getFileLineNumber(loc)) - 1 != line)
            continue;

        const auto& full_path = sm.getFullPath(buffer);
        if (full_path.empty())
            continue;
        return Location{uri_from_path(full_path), 0, 0, 0, 0};
    }
    return std::nullopt;
}

std::optional<Location> Analyzer::definition_of(const std::string& uri, int line, int col) const {
    const auto start = Clock::now();
    // The last snapshot that parsed, not simply the last one.  The editor
    // issues this request from the same notification that started the reparse,
    // so `get_state()` hands back a text-only placeholder and giving up there
    // answers *every* request made while the user types with nothing -- which
    // the client renders.  Measured on an unchanged file and position: 5 of 5
    // hovers null when issued alongside the didChange, 5 of 5 correct when
    // issued after the parse landed.
    //
    // get_parsed_state() waits for the reparse first, so the ordinary answer is
    // the current one; only a file that parses slower than the wait falls back
    // to the snapshot one keystroke old, which is what the user was looking at
    // a moment ago.  Inlay hints, sent on every keystroke, skip the wait.
    auto state = get_parsed_state(uri);
    if (!state || !state->tree)
        return std::nullopt;

    const auto name = name_or_macro_word(*state, uri, line, col);
    std::optional<Location> result;
    if (name && is_macro_name(*state, *name)) {
        if (auto macro = macro_definition(*state, uri, *name, *ranked_extra_files(*state)))
            result = std::move(macro->at);
    } else if (name) {
        if (auto declaration = declaration_of(state, *name))
            result = std::move(declaration->at);
    }
    // The path of an `include is no name.
    if (!result)
        result = include_target_at(*state, line);
    log_perf("definition_of " + uri + ":" + std::to_string(line) + ":" + std::to_string(col),
             start);
    return result;
}

void Analyzer::set_project_index_publish_debounce_ms(int debounce_ms) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    indexer_.set_publish_debounce_ms(std::max(0, debounce_ms));
}

/// Replace the default inputs, keeping every registered project's.
///
/// The two legacy setters below write the defaults rather than a project,
/// because that is what they mean: a caller that hands the analyzer bare
/// defines has one project in mind and no way to name it.  Rebuilt rather than
/// mutated so that a worker holding the old pointer keeps a consistent view.
void Analyzer::replace_default_parse_inputs_locked(ParseInputs inputs) {
    auto next = std::make_shared<ProjectParseInputs>(*parse_inputs_);
    next->set_defaults(std::move(inputs));
    parse_inputs_ = std::move(next);
}

void Analyzer::set_project_compilation_inputs(std::vector<ProjectCompilationInputs> inputs) {
    // Normalized at this boundary, exactly as set_project_config() normalizes
    // the union's filelist, and for the same reason: compilation_snapshot()
    // looks each of these paths up in the table it builds from docs_ and
    // extra_files_, both of which hold normalized spellings.  A filelist entry
    // that spells the same file differently misses that lookup and is appended
    // to the snapshot a second time, with no text, and the group then holds
    // both entries: one Compilation is handed the bytes on disk *and* the open
    // buffer, which is the same module declared twice.  For a listed buffer
    // outside the project's root, where the open-buffer pass below would not
    // have added it either, what is compiled is the disk copy alone and the
    // unsaved edit is simply dropped.
    //
    // A `.f` on Windows routinely spells paths with forward slashes, which are
    // not the separator normalization returns, so every listed buffer missed
    // there; that is what reddened the Windows job while every other platform,
    // where an absolute filelist path normalizes to itself, stayed green.
    //
    // Before the lock, because normalize_filesystem_path() walks the
    // filesystem and map_mutex_ is the lock every request handler contends
    // for.  The walk is memoized by spelling and set_project_config() has
    // just resolved these same paths, so in practice this is a map lookup per
    // entry rather than a stat chain.
    //
    // `root` is left as given: it arrives from ProjectRootResolver, which
    // already normalizes, and it is the key ProjectParseInputs::by_root_ was
    // populated under -- rewriting it here would make for_root() miss.
    auto explicit_files = std::make_shared<ProjectParseInputs::ListedFiles>();
    for (auto& project : inputs) {
        const auto root = project.root.string();
        for (auto& file : project.files) {
            file = normalize_filesystem_path(file).string();
            auto& roots = (*explicit_files)[uri_from_path(file)];
            if (const auto at = std::ranges::lower_bound(roots, root);
                at == roots.end() || *at != root)
                roots.insert(at, root);
        }
    }

    auto shared = std::make_shared<const std::vector<ProjectCompilationInputs>>(std::move(inputs));
    std::lock_guard<std::mutex> lock(map_mutex_);
    project_compilation_inputs_ = std::move(shared);
    // Every explicit project registers here, and only explicit ones do, so this
    // is also the set ProjectParseInputs needs to keep a filelist entry inside
    // an implicit root on the defaults.
    auto next = std::make_shared<ProjectParseInputs>(*parse_inputs_);
    next->set_explicit_files(std::move(explicit_files));
    parse_inputs_ = std::move(next);
}

void Analyzer::set_project_root_resolver(std::shared_ptr<const ProjectRootResolver> resolver) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    auto next = std::make_shared<ProjectParseInputs>(*parse_inputs_);
    next->set_resolver(std::move(resolver));
    parse_inputs_ = std::move(next);
}

void Analyzer::set_parse_inputs_for_root(const std::filesystem::path& root,
                                         const std::vector<std::string>& defines,
                                         const std::vector<std::string>& include_dirs,
                                         Reindex reindex) {
    // Globbed and digested before the lock, like set_project_config(): this
    // walks the filesystem once per project.
    auto inputs = make_parse_inputs(defines, include_dirs);

    std::lock_guard<std::mutex> lock(map_mutex_);
    auto next = std::make_shared<ProjectParseInputs>(*parse_inputs_);
    next->set_for_root(root, std::move(inputs));
    parse_inputs_ = std::move(next);

    // A newly learned project changes how its files preprocess, so anything
    // parsed with the defaults before now has to be parsed again.  Same
    // treatment the legacy setters give a define change, and for the same
    // reason: a cached snapshot built under different inputs is wrong, not
    // stale.  Invalidating is cheap and is done either way; only the burst it
    // would start is what a batching caller defers.
    shards_.clear_files();
    invalidate_extra_snapshots_locked();
    clear_project_index_snapshot_locked();
    if (reindex == Reindex::Now && !extra_files_.empty())
        schedule_background_reindex_locked();
}

void Analyzer::set_include_dirs(const std::vector<std::string>& include_dirs) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    auto inputs = make_parse_inputs(parse_inputs_->defaults().defines, include_dirs);
    replace_default_parse_inputs_locked(std::move(inputs));

    // Include paths affect parsing every explicit filelist source.  Clear the
    // cache even if the filelist itself did not change, otherwise a newly added
    // UVM include directory would not be visible until the next source edit.
    shards_.clear_files();
    invalidate_extra_snapshots_locked();
    clear_project_index_snapshot_locked();
    if (!extra_files_.empty())
        schedule_background_reindex_locked();
}

/// The same paths, largest first, for filling the background index queue.
///
/// Indexing a file costs roughly what its size predicts, and a filelist is in
/// whatever order a design was assembled -- so a project's few dominating
/// generated files are as likely to be queued last as first.  Queued last, one
/// worker is left on a file nobody can help with while the rest idle.
///
/// Longest-first is the standard answer (and never worse than the ideal split
/// by more than a third of the largest file).  It costs one stat per file, once
/// per config load, and is computed here so it happens off map_mutex_.
///
/// **The first entry keeps its place.**  A burst opens behind the warmup gate,
/// where one worker takes the queue's first file alone so that whatever it
/// `include`s has a shard and a directives-only projection before the rest fan
/// out.  Sorting that slot too puts the project's largest file there and makes
/// every other worker wait through it: measured on 961 files whose largest is
/// 1.6 MB, sorting everything cost 386 -> 500 ms, a 30% regression, while
/// sorting all but the first is the win below.  The filelist's own first entry
/// is usually a top-level file that pulls the project's headers in, which is
/// exactly what the gate wants.
///
/// A path that cannot be stat'd sorts last: it is about to fail to parse, and
/// guessing a size for it would put that failure at the front of the queue.
/// Ties keep filelist order, so the queue is the same on every launch.
/// @param known_sizes  sizes already learned for @p paths, in the same order, or
///        empty when the caller has none.  The filelist loader stats every entry
///        it records anyway, so handing those numbers over saves a second pass
///        over the whole project; callers that pass an explicit path list (tests,
///        tools) leave it empty and the stats happen here as before.
std::vector<std::string> order_by_descending_size(const std::vector<std::string>& paths,
                                                  const std::vector<uintmax_t>& known_sizes) {
    if (paths.size() < 3)
        return paths;

    const bool have_sizes = known_sizes.size() == paths.size();

    // One worker drains the queue in whatever order it is given and finishes at
    // the same time either way, so the stats buy nothing there -- and the first
    // entry, which is the only slot with a job to do, keeps its place with or
    // without this.  That is the single-core slice a batch scheduler hands out,
    // which is also where a stat is least affordable: nothing else is running to
    // overlap it with.  Sizes already in hand cost nothing, so they still sort.
    if (!have_sizes && available_cpu_count() <= 1)
        return paths;

    std::vector<std::pair<uintmax_t, size_t>> keyed;
    keyed.reserve(paths.size() - 1);
    // The first entry keeps its place; see below.
    for (size_t i = 1; i < paths.size(); ++i) {
        if (have_sizes) {
            keyed.emplace_back(known_sizes[i], i);
            continue;
        }
        std::error_code ec;
        const auto size = std::filesystem::file_size(paths[i], ec);
        keyed.emplace_back(ec ? 0 : size, i);
    }
    std::stable_sort(keyed.begin(), keyed.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });

    std::vector<std::string> ordered;
    ordered.reserve(paths.size());
    ordered.push_back(paths.front());
    for (const auto& [size, index] : keyed)
        ordered.push_back(paths[index]);
    return ordered;
}

void Analyzer::set_extra_files(const std::vector<std::string>& paths,
                               const std::vector<uintmax_t>& file_sizes) {
    std::vector<std::string> normalized_paths;
    normalized_paths.reserve(paths.size());
    for (const auto& path : paths)
        normalized_paths.push_back(normalize_filesystem_path(path).string());

    // Normalization is 1:1 and order-preserving, so sizes learned for `paths`
    // still line up with the normalized spellings.
    auto by_size = order_by_descending_size(normalized_paths, file_sizes);

    std::lock_guard<std::mutex> lock(map_mutex_);
    extra_files_ = std::move(normalized_paths);
    extra_files_by_size_ = std::move(by_size);
    extra_file_set_.clear();
    extra_file_set_.reserve(extra_files_.size());
    for (const auto& path : extra_files_)
        extra_file_set_.insert(path);
    shards_.clear_files();
    invalidate_extra_snapshots_locked();
    clear_project_index_snapshot_locked();

    // Always index configured project files asynchronously, regardless of
    // whether they came from a .f file or an explicit path list.  This keeps
    // configuration reload / startup from synchronously parsing large designs.
    if (!extra_files_.empty())
        schedule_background_reindex_locked();
}

void Analyzer::set_project_config(const std::vector<std::string>& defines,
                                  const std::vector<std::string>& include_dirs,
                                  const std::vector<std::string>& extra_files,
                                  std::shared_ptr<IndexCacheStorage> cache_storage,
                                  const std::vector<uintmax_t>& extra_file_sizes) {
    std::vector<std::string> normalized_extra_files;
    normalized_extra_files.reserve(extra_files.size());
    for (const auto& path : extra_files)
        normalized_extra_files.push_back(normalize_filesystem_path(path).string());

    // Globbed and digested before the lock: both walk the filesystem, and
    // map_mutex_ is the lock every request handler contends for.
    auto default_inputs = make_parse_inputs(defines, include_dirs);

    // The storage opens each project's directory lazily, on the first file that
    // lands in it, and does that work outside map_mutex_ -- the lock every
    // request handler contends for.  create_directories() plus a .gitignore
    // write is a round trip on the shared filesystems this cache is aimed at,
    // and initialize and every config reload would otherwise hold the lock
    // across it.
    auto extra_files_by_size =
        order_by_descending_size(normalized_extra_files, extra_file_sizes);

    std::lock_guard<std::mutex> lock(map_mutex_);

    // Apply every parse-affecting project input under one lock.  A config reload
    // commonly changes several of these at once (for example a new .f file plus
    // +incdir+ entries and preprocessor defines).  Clearing and scheduling once
    // avoids creating redundant background generations that cannot commit but
    // can still burn CPU / shared-filesystem bandwidth while they parse.
    replace_default_parse_inputs_locked(std::move(default_inputs));

    extra_files_ = std::move(normalized_extra_files);
    extra_files_by_size_ = std::move(extra_files_by_size);
    extra_file_set_.clear();
    extra_file_set_.reserve(extra_files_.size());
    for (const auto& path : extra_files_)
        extra_file_set_.insert(path);

    // Installed before the burst is scheduled so the preload gate finds it
    // ready.  Each project's digest covers its defines and include directories
    // together: both change what a parse of an unchanged file means, and a
    // shard keyed on only one of them would be served after the other moved.
    index_cache_storage_ = std::move(cache_storage);
    indexer_.set_preload(index_cache_storage_ != nullptr);

    shards_.clear_files();
    invalidate_extra_snapshots_locked();
    clear_project_index_snapshot_locked();

    if (!extra_files_.empty())
        schedule_background_reindex_locked();
}

void Analyzer::prune_cache_once_per_generation(
    uint64_t generation, const std::unordered_set<std::string>& live_uris) const {
    std::shared_ptr<IndexCacheStorage> storage;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (!index_cache_storage_ || generation != indexer_.generation() ||
            index_cache_pruned_generation_ == generation)
            return;
        index_cache_pruned_generation_ = generation;
        storage = index_cache_storage_;
    }
    // On the writer thread, which already runs at the lowest priority this
    // process asks for, and after a shard has been written -- so it never sits
    // between a parse and the launch that wants it.  One stat per shard.
    //
    // Every directory this burst wrote into, not just one: with the storage
    // choosing per file, a project whose filelist reaches into a sibling has
    // shards in both, and sweeping only the first would let the other grow
    // without bound.  live_uris covers the whole burst, so a shard is kept by
    // any directory's sweep on the same grounds -- its source file still being
    // there.
    for (const IndexCache* cache : storage->opened())
        cache->prune_missing_sources(live_uris);
}

void Analyzer::perform_shard_write(const PendingShardWrite& write) const {
    if (write.index)
        store_shard_in_cache(write.uri, *write.index, write.generation, write.config,
                             write.include_resolutions, write.extra_dependency_uris,
                             write.stands_alone, write.role);
    if (write.prune_only)
        prune_cache_once_per_generation(write.generation, write.live_uris);
}

std::optional<IndexCache::Digest> Analyzer::cached_file_digest(const std::string& uri,
                                                               uint64_t generation) const {
    {
        std::lock_guard<std::mutex> lock(index_cache_digest_mutex_);
        if (adopt_digest_generation_locked(generation)) {
            // Nothing to serve yet: this generation's memo starts empty.
        }
        else if (index_cache_digest_generation_ == generation) {
            if (const auto it = index_cache_digests_.find(uri);
                it != index_cache_digests_.end())
                return it->second;
        }
        // Otherwise this caller is behind the memo's generation.  Its answer is
        // still wanted -- it is about a file on disk, which no generation
        // changes -- but it must not be written into a newer burst's memo.
    }

    // Read and hash with the memo unlocked: two workers racing on the same file
    // both hash it once, which is cheaper than either waiting for the other.
    auto digest = IndexCache::digest_file(path_from_file_uri(uri));

    std::lock_guard<std::mutex> lock(index_cache_digest_mutex_);
    if (index_cache_digest_generation_ == generation)
        index_cache_digests_.insert_or_assign(uri, digest);
    return digest;
}

bool Analyzer::adopt_digest_generation_locked(uint64_t generation) const {
    // The background generation only ever counts up, so the memo's must too.
    //
    // This used to be `!=`, which let a *stale* caller reset it backwards.  A
    // worker still parsing a file when the generation moved on reaches
    // remember_parsed_digests() before the check that would discard its result
    // -- the parse is the slow part, and editing an `include`d header bumps the
    // generation on every keystroke -- so the two callers took turns clearing
    // each other's memo and re-tagging it with their own generation.
    //
    // The cost was silent.  A cleared memo makes parsed_file_digest() answer
    // nullopt for a file whose digest was just recorded, and
    // store_shard_in_cache() reads that as "this burst never read the file in
    // full" and writes no shard at all -- so the burst indexes the project and
    // caches none of it, and the next launch is cold with nothing anywhere
    // saying why.  It also puts back the O(files x header) hashing the memo
    // exists to remove.
    constexpr auto kNoGeneration = std::numeric_limits<uint64_t>::max();
    if (index_cache_digest_generation_ == generation)
        return false;
    if (index_cache_digest_generation_ != kNoGeneration &&
        generation < index_cache_digest_generation_)
        return false; // stale caller; leave the newer burst's memo alone
    index_cache_digests_.clear();
    index_cache_parsed_digests_.clear();
    index_cache_digest_generation_ = generation;
    return true;
}

void Analyzer::remember_parsed_digests(const DocumentState& state, uint64_t generation) const {
    if (state.parsed_digests.empty() && state.parsed_texts.empty())
        return;
    std::lock_guard<std::mutex> lock(index_cache_digest_mutex_);
    adopt_digest_generation_locked(generation);
    if (index_cache_digest_generation_ != generation) {
        // This parse belongs to a burst that has already been superseded -- its
        // caller reaches here before the generation check that discards its
        // shard.  What it read is not what the current burst reads, so it has
        // nothing to contribute and must not clear what the current one has.
        return;
    }
    // First parse of a file wins.  Every parse in a burst reads the same bytes
    // -- that is what the header projection guarantees -- so a later one has
    // nothing to add.
    for (const auto& [uri, digest] : state.parsed_digests)
        index_cache_parsed_digests_.try_emplace(uri, IndexCache::Digest{digest.first,
                                                                        digest.second});
    // Hashed here rather than at the parse, and only when the memo does not
    // already hold the file.  A header every module includes is read once and
    // reached by every parse after it; hashing per parse is the O(files x
    // header) term this memo exists to remove.
    for (const auto& [uri, text] : state.parsed_texts) {
        if (index_cache_parsed_digests_.contains(uri))
            continue;
        index_cache_parsed_digests_.emplace(uri, IndexCache::digest_source_buffer(text));
    }
}

std::optional<IndexCache::Digest> Analyzer::parsed_file_digest(const std::string& uri,
                                                               uint64_t generation) const {
    std::lock_guard<std::mutex> lock(index_cache_digest_mutex_);
    if (index_cache_digest_generation_ != generation)
        return std::nullopt;
    const auto it = index_cache_parsed_digests_.find(uri);
    if (it == index_cache_parsed_digests_.end())
        return std::nullopt;
    return it->second;
}

void Analyzer::store_shard_in_cache(const std::string& uri, const SyntaxIndex& index,
                                    uint64_t generation, const IndexCache::Digest& config,
                                    const std::vector<IncludeResolution>& include_resolutions,
                                    const std::vector<std::string>& extra_dependency_uris,
                                    bool stands_alone, IndexCache::ShardRole role) const {
    std::shared_ptr<IndexCacheStorage> storage;
    {
        // A shard of an old burst is dropped: a file it was read from may have
        // changed since, and the digests kept are those of the current burst.
        // Costs one reparse next launch.
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (!index_cache_storage_ || generation != indexer_.generation())
            return;
        storage = index_cache_storage_;
    }

    // Resolved outside the lock: this file's project decides the directory, and
    // finding it stats directories.  First, so a file whose directory could not
    // be created costs one cached lookup and nothing else.
    const IndexCache* cache = storage->for_uri(uri);
    if (cache == nullptr)
        return;

    // Digests come from what the burst's parses read, never from a fresh read
    // of the file.  A shard keyed on bytes other than the ones it was built
    // from is a false hit forever after; see index_cache_parsed_digests_.  A
    // file with no recorded digest is one this burst did not read in full, so
    // there is nothing to key it on and the shard is not written -- one reparse
    // next launch, against a wrong answer on every launch.
    const auto content = parsed_file_digest(uri, generation);
    if (!content)
        return;

    IndexCache::Key key;
    key.content = *content;
    key.config = config;
    key.include_resolutions = include_resolutions;

    auto add_dependency = [&](const std::string& dependency_uri) {
        if (dependency_uri.empty() || dependency_uri == uri)
            return true;
        const auto digest = parsed_file_digest(dependency_uri, generation);
        if (!digest)
            return false;
        key.dependencies.emplace_back(dependency_uri, *digest);
        return true;
    };

    for (const auto& dependency : index.include_dependencies) {
        if (!add_dependency(dependency))
            return;
    }
    for (const auto& dependency : extra_dependency_uris) {
        if (!add_dependency(dependency))
            return;
    }

    cache->store(uri, key, index, stands_alone, role);
}

void Analyzer::preload_cached_shards(uint64_t generation) const {
    std::shared_ptr<IndexCacheStorage> storage;
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    std::vector<std::string> files;
    std::vector<std::shared_ptr<const DocumentState>> open;
    uint64_t full_reindex_generation = std::numeric_limits<uint64_t>::max();
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (!index_cache_storage_ || generation != indexer_.generation())
            return;
        storage = index_cache_storage_;
        full_reindex_generation = indexer_.full_reindex_generation();
        // Per file from here on.  The burst can span projects, and both the
        // config digest a shard is keyed on and the include directories a
        // header search walks belong to the file being checked, not to the
        // burst.
        parse_inputs = parse_inputs_;
        files.assign(indexer_.queued().begin(), indexer_.queued().end());
        for (const auto& [uri, state] : docs_)
            if (state)
                open.push_back(state);
    }

    // What a parse would read of an open file is the buffer, saved or not.
    std::unordered_map<std::string, IndexCache::Digest> open_digests;
    for (const auto& state : open)
        open_digests.emplace(uri_from_path(state->normalized_path),
                             IndexCache::digest_source_buffer(state->text));

    // One digest per file for the whole burst, shared with the store path: a
    // header shared by hundreds of modules is hashed once, whether it is being
    // validated on the way in or recorded on the way out.
    const auto digest_of = [&](const std::string& uri) {
        const auto it = open_digests.find(uri);
        return it != open_digests.end() ? std::optional(it->second)
                                        : cached_file_digest(uri, generation);
    };

    IncludeSearch search(parse_inputs);

    // A shard is usable only when everything it was built from still holds.
    // Content, config, and every `include`d file answer "did what I read
    // change"; the recorded resolutions answer "would I read the same thing",
    // which no digest can -- a header created for the first time, or one added
    // to a directory earlier in the search order, changes no file the key
    // hashes.
    // @p config_uri is the file whose config the shard must have been parsed
    // with: the file itself for its own shard, the includer for a header's.
    const auto still_valid = [&](const std::string& uri, const IndexCache::Key& key,
                                 const std::string& config_uri) {
        // This file's project's digest.  A burst can span projects, and keying
        // every shard on one of them would make every launch discard the other
        // project's shards as config-stale.
        if (!(key.config == parse_inputs->for_uri(config_uri).config_digest))
            return false;
        const auto content = digest_of(uri);
        if (!content || !(*content == key.content))
            return false;
        for (const auto& [dependency_uri, dependency_digest] : key.dependencies) {
            const auto current = digest_of(dependency_uri);
            if (!current || !(*current == dependency_digest))
                return false;
        }
        for (const auto& resolution : key.include_resolutions) {
            if (search.find(resolution) != resolution.resolved_uri)
                return false;
        }
        return true;
    };

    struct Hit {
        std::string path;
        std::string uri;
        std::shared_ptr<const SyntaxIndex> index;
        std::vector<std::tuple<std::string, std::shared_ptr<const SyntaxIndex>, bool>> headers;
        bool stands_alone{false};
        /// Per entry of `headers`: StoredShard::own_reading.
        std::vector<bool> header_is_own_reading;
        /// Headers it pulled in that have no shard for this file's config; see
        /// check_one().
        std::vector<std::string> missing_headers;
    };
    struct HeaderHit {
        std::shared_ptr<const SyntaxIndex> index;
        bool stands_alone{false};
    };
    std::mutex                                header_mutex;
    // Keyed by memo_key(): one file has two shards (ShardRole), and a header's
    // is valid only for an includer with the config it was parsed with.
    std::unordered_map<std::string, HeaderHit> header_hits;
    std::unordered_set<std::string> header_misses;
    // Every file whose shard was read and validated, for the sweep below.
    std::unordered_set<std::string> validated_uris;

    // Checking one file is independent of checking any other: read a shard,
    // hash what it was built from, and decide.  Nothing in it touches analyzer
    // state -- the digest memo has its own lock, and the two maps above are the
    // only other shared things -- so the whole sweep runs on as many threads as
    // the CPU slice allows.
    //
    // It is the warm start's entire cost, and it was serial: one worker ran
    // this while every other one waited on the cache-preload gate.  So a warm
    // launch did not get faster with more cores, it got *slower* -- measured on
    // a 1154-shard project at 99.8 / 114.5 / 128.7 ms for 1 / 2 / 4 CPUs, the
    // extra threads paying wakeups for work they were not allowed to do.
    //
    // Results go into a slot per file rather than a shared list, so the order
    // they are installed in does not depend on which thread finished first.
    // That matters beyond tidiness: installing a hit claims the header shards
    // it carries, first claim winning, so a shared list would make which
    // includer claims a shared header vary run to run.
    std::vector<std::optional<Hit>> results(files.size());

    // A shard read and validated once, whichever role asks first.  A filelist
    // entry that another file `include`s has one shard file serving both as
    // its own shard and as the header's, and reading it twice per launch was
    // a third of a warm start's shard opens on a glob-built filelist.
    const auto load_valid = [&](const std::string& uri, IndexCache::ShardRole role,
                                const std::string& config_uri) -> std::optional<HeaderHit> {
        std::string memo_key = role == IndexCache::ShardRole::Own
                                   ? std::string("o\n")
                                   : "h\n" + parse_inputs->for_uri(config_uri).config_digest.hex() +
                                         "\n";
        memo_key += uri;
        {
            std::lock_guard<std::mutex> header_lock(header_mutex);
            if (header_misses.count(memo_key))
                return std::nullopt;
            if (const auto known = header_hits.find(memo_key); known != header_hits.end())
                return known->second;
        }
        // Read and validate with the map unlocked; see the header loop below.
        const IndexCache* cache = storage->for_uri(uri);
        // A Header shard is one file per includer config: the one this
        // includer's parse would read.
        auto loaded = cache ? cache->load(uri, role, parse_inputs->for_uri(config_uri).config_digest)
                            : std::optional<IndexCache::Loaded>{};
        const bool usable = loaded && still_valid(uri, loaded->key, config_uri);
        std::lock_guard<std::mutex> header_lock(header_mutex);
        if (!usable) {
            header_misses.insert(memo_key);
            return std::nullopt;
        }
        validated_uris.insert(uri);
        return header_hits
            .try_emplace(memo_key,
                         HeaderHit{std::make_shared<const SyntaxIndex>(std::move(loaded->index)),
                                   loaded->stands_alone})
            .first->second;
    };

    // Filelist entries of this burst: the only headers that also have a shard
    // of their own the parse path could serve the header from.
    std::unordered_set<std::string> listed_uris;
    listed_uris.reserve(files.size());
    for (const auto& path : files)
        listed_uris.insert(uri_from_path(path));

    // A header's shard, as the parse path would have it for @p includer_uri.
    // A filelist entry parsed with the includer's inputs that stood alone is
    // its own header shard -- the parse path claims none for it -- so its own
    // shard answers; any other header has the shard built for an includer.
    const auto load_header = [&](const std::string& header_uri,
                                 const std::string& includer_uri) -> std::optional<HeaderHit> {
        if (listed_uris.contains(header_uri) &&
            parse_inputs->for_uri(header_uri).config_digest ==
                parse_inputs->for_uri(includer_uri).config_digest) {
            if (auto own = load_valid(header_uri, IndexCache::ShardRole::Own, header_uri);
                own && own->stands_alone)
                return own;
        }
        return load_valid(header_uri, IndexCache::ShardRole::Header, includer_uri);
    };

    const auto check_one = [&](size_t index) {
        const auto& path = files[index];
        const auto  uri  = uri_from_path(path);
        const auto own = load_valid(uri, IndexCache::ShardRole::Own, uri);
        if (!own)
            return;

        // A file's shard is only usable together with shards for the headers it
        // pulled in: skipping its parse skips the only thing that would have
        // built them.  If any header shard is missing or stale, this file has to
        // be parsed after all -- that parse is what produces them.
        Hit hit{.path = path, .uri = uri};
        for (const auto& dependency : own->index->include_dependencies) {
            // Two threads reaching the same header both read it, which is
            // cheaper than either waiting for the other -- the same trade
            // cached_file_digest() makes -- and the memo keeps whichever arrives
            // first, so every includer still ends up pointing at one shared
            // index.  A header's shard lives beside *its* project's config,
            // which need not be the includer's: a shared verification header
            // included from two designs is one file in one project, and looking
            // for its shard under the includer's root would miss it from one
            // side and write a second copy from the other.
            const auto header = load_header(dependency, uri);
            // A burst builds one shard per header, for whichever includer
            // claims it first, so an includer from a project with other
            // defines never has one of its own config.  Its parse would not
            // have built one either: what it needs is that some hit of this
            // launch brings the header, as some parse of a cold one did.
            // Settled below, once every file has been checked.
            if (!header) {
                hit.missing_headers.push_back(dependency);
                continue;
            }
            hit.headers.emplace_back(dependency, header->index, header->stands_alone);
        }

        hit.index      = own->index;
        hit.stands_alone = own->stands_alone;
        results[index] = std::move(hit);
    };

    const size_t worker_count =
        std::min<size_t>(std::max<size_t>(available_cpu_count(), 1), files.size());
    if (worker_count <= 1) {
        for (size_t i = 0; i < files.size(); ++i)
            check_one(i);
    } else {
        // Hand out indices one at a time rather than in blocks: a shard's cost
        // tracks the size of the file it indexes, and a filelist is not sorted
        // by size, so a static split strands one thread on the generated
        // register blocks while the rest finish.
        std::atomic<size_t>      next{0};
        std::vector<Thread>      workers;
        workers.reserve(worker_count - 1);
        const auto drain = [&] {
            for (size_t i = next.fetch_add(1, std::memory_order_relaxed); i < files.size();
                 i = next.fetch_add(1, std::memory_order_relaxed))
                check_one(i);
        };
        // Spawning can fail -- a thread limit, a memory limit -- and the
        // workers already running would then be destroyed joinable, which is
        // std::terminate.  Stop asking for more and let the ones that started,
        // plus this thread, drain the whole queue; the work is handed out per
        // index, so any number of them finishes it.
        for (size_t i = 0; i + 1 < worker_count; ++i) {
            try {
                workers.emplace_back(drain);
            } catch (const std::system_error& e) {
                std::cerr << "[lazyverilog] index cache preload worker: " << e.what() << "\n";
                break;
            }
        }
        // Joined whatever happens above, so a throwing check_one() cannot leave
        // a joinable thread to destroy.
        try {
            drain(); // this thread takes a share too
        } catch (...) {
            for (auto& worker : workers)
                if (worker.joinable())
                    worker.join();
            throw;
        }
        for (auto& worker : workers)
            worker.join();
    }

    // Headers the complete hits bring.  A hit missing one of its own config
    // stands only when one of those brings it; otherwise it is parsed, which
    // is what builds that header.  Two projects that include one header with
    // other defines (axi4_avip and core-v-verif sharing a UVM) parsed every
    // includer of the second project again on each warm start, and never
    // saved what it built.
    std::unordered_set<std::string> brought_headers;
    for (const auto& result : results) {
        if (result && result->missing_headers.empty()) {
            for (const auto& header : result->headers)
                brought_headers.insert(std::get<0>(header));
        }
    }
    std::vector<Hit> hits;
    hits.reserve(results.size());
    for (auto& result : results) {
        if (result && std::ranges::all_of(result->missing_headers, [&](const std::string& h) {
                return brought_headers.contains(h);
            }))
            hits.push_back(std::move(*result));
    }

    // Queued whatever the preload found, but only for a burst that queued the
    // whole filelist.  The sweep has to happen on the launch that reuses
    // everything just as much as on one that rebuilds, and that launch writes
    // no shards for it to hang off -- so it cannot hang off a shard write.
    //
    // It cannot hang off *any* burst either.  `live_uris` is only an answer to
    // "which shards are referenced" when `files` was every configured file; an
    // incremental burst carries the one or two includers an edited header
    // re-queued, and a sweep told that two of a project's shards are live opens
    // and stats every other one to decide it should keep them.  Editing a
    // shared header bumps the generation on every keystroke (see
    // queue_include_dependents_locked()), so that was one full sweep of the
    // shard directory per character typed: measured at 302 shard opens per
    // keystroke on a 301-shard project and 802 on an 801-shard one, plus a stat
    // of each shard's source, on the indexing worker itself when the CPU slice
    // leaves no room for the writer thread.
    //
    // Deferring to the next full reindex costs a deleted file's shard staying
    // on disk until then.  It is never *served* -- validating it hashes a file
    // that is not there -- so what it holds is disk space, which the next
    // launch reclaims.
    const bool sweep_is_answerable = generation == full_reindex_generation;
    if (sweep_is_answerable) {
        // Everything above was just proved to be on disk, so the sweep is told
        // and skips those shards by name.  On an unchanged project that is all
        // of them, which turns a read of every shard in the directory into a
        // set lookup -- the difference is most of a warm start on a one-CPU
        // slice, where the sweep has no second core to run on.
        std::unordered_set<std::string> live_uris;
        live_uris.reserve(files.size() + header_hits.size());
        for (const auto& path : files)
            live_uris.insert(uri_from_path(path));
        for (const auto& validated : validated_uris)
            live_uris.insert(validated);

        auto reservation = index_cache_writer_.reserve(1);
        index_cache_writer_.queue(PendingShardWrite{.prune_only = true,
                                                    .generation = generation,
                                                    .live_uris = std::move(live_uris)},
                                  reservation);
    }

    if (hits.empty())
        return;

    // Resolved before locking: finding a file's project stats.
    for (auto& hit : hits)
        for (const auto& [header_uri, header_index, stands_alone] : hit.headers)
            hit.header_is_own_reading.push_back(
                stands_alone && parse_inputs->for_uri(header_uri).config_digest ==
                                    parse_inputs->for_uri(hit.uri).config_digest);

    std::lock_guard<std::mutex> lock(map_mutex_);
    if (generation != indexer_.generation())
        return;

    std::vector<std::string> installed;
    for (auto& hit : hits) {
        // An open buffer is newer than anything on disk, exactly as in the
        // parse path: never let a cached shard replace one.
        if (const auto doc = docs_.find(hit.uri); doc != docs_.end() && doc->second)
            continue;
        put_file_shard_locked(hit.uri, StoredShard{
            .path = hit.path,
            .uri = hit.uri,
            .index = hit.index,
            .own_reading = hit.stands_alone,
        });
        if (hit.stands_alone)
            shards_.set_own_parse_stands_alone(hit.uri, generation, true);
        for (size_t i = 0; i < hit.headers.size(); ++i) {
            auto& [header_uri, header_index, stands_alone] = hit.headers[i];
            // Claimed as well as committed.  The claim is what stops a worker
            // that parses some other includer from rebuilding a header this
            // pass already has.
            if (!shards_.claim(header_uri))
                continue;
            // Restored too: it is what lets an open buffer be served this
            // header's directives alone instead of re-reading it per keystroke.
            if (stands_alone)
                shards_.set_stands_alone(header_uri);
            put_header_shard_locked(header_uri, StoredShard{
                .path = path_from_file_uri(header_uri),
                .uri = header_uri,
                .index = header_index,
                .own_reading = hit.header_is_own_reading[i],
            });
        }
        installed.push_back(std::move(hit.path));
    }

    if (installed.empty())
        return;

    indexer_.unqueue(installed);
    invalidate_extra_snapshots_locked();

    // The publish is otherwise requested only when a worker finishes parsing a
    // file, and a project that is entirely unchanged has no such worker: every
    // file was installed from disk.  Without this, a fully cached start-up
    // produces no ProjectIndexSnapshot at all -- shards loaded, and nothing
    // able to see them.
    indexer_.request_publish();
}

bool Analyzer::forget_as_header_locked(const std::string& uri) const {
    if (!shards_.forget_as_header(uri))
        return false;
    invalidate_extra_snapshots_locked();
    return true;
}

bool Analyzer::read_as_header_again_locked(const std::string& uri) const {
    const auto again = shards_.read_as_header_again(uri);
    for (const auto& path : again.paths)
        indexer_.queue(path, /*front=*/true);
    if (again.dropped)
        invalidate_extra_snapshots_locked();
    return !again.paths.empty();
}

void Analyzer::refresh_changed_extra_files(const std::vector<std::string>& changed_uris,
                                           const std::vector<std::string>& deleted_uris) {
    auto normalized_project_path = [](std::string uri) -> std::string {
        if (uri.starts_with("file://"))
            uri = path_from_file_uri(uri);
        if (uri.empty())
            return {};
        return normalize_filesystem_path(uri).string();
    };

    std::vector<std::string> deleted_paths;
    deleted_paths.reserve(deleted_uris.size());
    for (const auto& uri : deleted_uris)
        deleted_paths.push_back(normalized_project_path(uri));

    std::vector<std::string> changed_paths;
    changed_paths.reserve(changed_uris.size());
    for (const auto& uri : changed_uris)
        changed_paths.push_back(normalized_project_path(uri));

    // Open-buffer header text is kept across keystrokes with no revalidation, so
    // this notification is the only thing that can make it stale.  Drop it before
    // taking map_mutex_: OpenParseHeaderCache has its own mutex and the same rule
    // as HeaderTextCache — never take it under map_mutex_.
    for (const auto* paths : {&deleted_paths, &changed_paths})
        for (const auto& path : *paths) {
            open_parse_header_texts_.invalidate(path);
            includer_walks_->invalidate(path);
        }

    std::lock_guard<std::mutex> lock(map_mutex_);

    bool queued_changed_file = false;
    bool removed_deleted_file = false;
    std::unordered_set<std::string> seen_changed_paths;

    // The files that `include` a removed one keep what they read of it.  Often
    // it is back in a moment -- a branch switch, a tool that replaces files --
    // and one that was read without it would no longer be known to need it.
    for (const auto& path : deleted_paths) {
        if (path.empty())
            continue;
        if (forget_as_header_locked(uri_from_path(path)))
            removed_deleted_file = true;
        if (!extra_file_set_.contains(path))
            continue;
        shards_.erase_file(uri_from_path(path));
        invalidate_extra_snapshots_locked();
        removed_deleted_file = true;
    }

    for (const auto& path : changed_paths) {
        if (path.empty() || !seen_changed_paths.insert(path).second)
            continue;

        // The open buffers that `include` it have read the old text.  A header
        // that is open itself is read from its buffer, which did not change.
        if (const auto changed = uri_from_path(path); !docs_.contains(changed))
            for (const auto& [open_uri, open] : docs_)
                if (open && open->include_dependency_set.contains(changed)) {
                    indexer_.queue(open->normalized_path, /*front=*/true);
                    queued_changed_file = true;
                }

        if (extra_file_set_.contains(path)) {
            // Queue only the explicitly reported file.  This is the important HPC
            // property: a rename/workspace-edit notification does not trigger a
            // whole-design rescan and does not perform metadata checks for every
            // filelist entry.  The background worker will parse disk contents for a
            // closed file, or use the live DocumentState if the file is open.
            indexer_.queue(path, /*front=*/true);
            queued_changed_file = true;
        }
        // After the file itself, so ahead of it in the queue: an includer takes
        // a listed file off it and one parse serves both.
        if (read_as_header_again_locked(uri_from_path(path)))
            queued_changed_file = true;
    }

    if (!queued_changed_file && !removed_deleted_file)
        return;

    // Invalidate any in-flight parse that started before the client reported
    // these edits.  Pending unrelated files remain queued and will parse under
    // the new generation when the worker reaches them.
    indexer_.new_generation();

    if (removed_deleted_file)
        indexer_.request_publish();
    if (queued_changed_file) {
        indexer_.wake();
    }
}

void Analyzer::wait_for_background_index_idle() const {
    std::unique_lock<std::mutex> lock(map_mutex_);
    indexer_.wait(lock, [&] {
        // Once stopped, nobody takes what is queued.
        return indexer_.stopping() || !background_index_busy_locked();
    });
}

bool Analyzer::parse_failed(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return docs_.parse_failed(uri);
}

bool Analyzer::wait_until_read(std::chrono::milliseconds at_most) const {
    const auto deadline =
        std::chrono::steady_clock::now() + std::min(at_most, read_wait_limit_.load());
    // Somebody asks now: no reason to wait for more edits first.
    struct Waiter {
        explicit Waiter(std::atomic<int>& count) : count(count) { ++count; }
        ~Waiter() { --count; }
        std::atomic<int>& count;
    } waiter(read_waiters_);
    {
        // So that the parse worker cannot miss it on its way to sleep.
        std::lock_guard<std::mutex> lock(parse_mutex_);
    }
    parse_cv_.notify_all();
    std::unique_lock<std::mutex> lock(map_mutex_);
    indexer_.publish_now();
    while (true) {
        // Once stopped, nobody takes what is queued.
        if (indexer_.stopping())
            return false;
        // One look at everything: each kind of work can lead to the others.
        const bool parsing = std::any_of(docs_.begin(), docs_.end(), [&](const auto& doc) {
            return parse_pending_locked(doc.first, doc.second.get());
        });
        if (!parsing && !background_index_busy_locked())
            return true;
        const auto woken = parsing ? parse_committed_cv_.wait_until(lock, deadline)
                                   : indexer_.wait_until(lock, deadline);
        if (woken == std::cv_status::timeout)
            return false;
    }
}

bool Analyzer::parse_pending(const std::string& uri) const {
    return parse_pending(uri, get_state(uri).get());
}

bool Analyzer::parse_pending(const std::string& uri, const DocumentState* state) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return parse_pending_locked(uri, state);
}

bool Analyzer::parse_pending_locked(const std::string& uri, const DocumentState* state) const {
    return state && !state->tree && !docs_.parse_failed(uri);
}

bool Analyzer::background_index_busy_locked() const {
    return docs_.any_unannounced() || open_changes_unshared_ || indexer_.busy();
}

template <typename Missing> bool Analyzer::any_file_to_read_locked(const Missing& missing) const {
    const auto counts = [&](const std::string& path) {
        return extra_file_set_.contains(path) && missing(path);
    };
    // All who may still read one: a worker, the queue, the parse of its buffer.
    // While a project loads, one of the first files says so.
    return std::any_of(indexer_.active().begin(), indexer_.active().end(), counts) ||
           std::any_of(indexer_.queued().begin(), indexer_.queued().end(), counts) ||
           std::any_of(docs_.begin(), docs_.end(), [&](const auto& doc) {
               return parse_pending_locked(doc.first, doc.second.get()) &&
                      counts(doc.second->normalized_path);
           });
}

bool Analyzer::files_unread() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return any_file_to_read_locked([&](const std::string& path) {
        const auto uri = uri_from_path(path);
        const auto open = docs_.find(uri);
        const bool has_tree = open != docs_.end() && open->second && open->second->tree;
        return !has_tree && !shards_.file(uri);
    });
}

bool Analyzer::files_unpublished() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return project_index_files_stored_ != project_index_files_published_ ||
           any_file_to_read_locked([&](const std::string& path) {
               return !project_index_snapshot_cache_ ||
                      !project_index_snapshot_cache_->has_file(path);
           });
}

void Analyzer::invalidate_extra_snapshots_locked() const {
    // For a change to the *shards*: both snapshots summarize files() and
    // headers() of shards_, so both go.  Must only be called while
    // map_mutex_ is held by the mutating path.
    extra_file_snapshot_cache_.reset();
    extra_file_snapshot_stale_.clear();
    extra_index_snapshot_cache_.reset();
    // So does the ranking of the first, which would keep the replaced shards
    // alive until the next request; the order it computed stays.  Not waited
    // for: map_mutex_ is held here, and a request may be ranking right now.
    if (const std::unique_lock lock(ranked_extra_mutex_, std::try_to_lock); lock) {
        ranked_extra_source_.reset();
        ranked_extra_cache_.reset();
    }
}

void Analyzer::invalidate_open_file_snapshot_locked(const std::string& uri) const {
    // Every change of a snapshot in docs_ comes through here, which is what the include graph
    // generation needs to see.
    if (docs_.note_includes(uri))
        shards_.open_includes_changed();
    // For a change to docs_, which is a much narrower thing.
    //
    // Only the ExtraFileInfo snapshot consults docs_ at all -- it attaches the
    // live state to a project file that happens to be open -- and it only
    // mentions files it holds a shard for.  Editing any other buffer changes
    // neither snapshot, and the ExtraIndexInfo one never depends on docs_ under
    // any circumstances.
    //
    // Dropping both on every open, change, parse commit and close is what this
    // replaces.  Each rebuild copies a path and a URI per project file, under
    // map_mutex_, so the first hover, go-to-definition, RTL-tree or
    // workspace-symbol request after any keystroke anywhere paid 2N string
    // copies while holding the lock every request handler and index worker
    // contends for -- for a buffer the snapshots do not mention.
    //
    // Even for a file the snapshot does mention, only that entry's `state`
    // changed, and every keystroke in a listed file lands here twice (the
    // placeholder, then the parse).  Rebuilding re-sorted all N paths and
    // re-copied them, and the new snapshot pointer then made
    // ranked_extra_files() re-sort by proximity: 5-6 ms per keystroke on
    // OpenTitan's 4031 files, under map_mutex_.  Record the entry instead;
    // extra_file_snapshot_locked() patches just it on the next read.
    if (!shards_.file(uri) && !shards_.header(uri))
        return;
    if (extra_file_snapshot_cache_)
        extra_file_snapshot_stale_.insert(uri);
}

std::shared_ptr<const std::vector<ExtraFileInfo>> Analyzer::extra_file_snapshot_locked() const {
    if (extra_file_snapshot_cache_ && !extra_file_snapshot_stale_.empty()) {
        // Same entries in the same order, so the layout -- and the proximity
        // order ranked_extra_files() keeps for it -- carries over.
        auto patched = std::make_shared<std::vector<ExtraFileInfo>>(*extra_file_snapshot_cache_);
        size_t found = 0;
        for (auto& info : *patched) {
            if (!extra_file_snapshot_stale_.contains(info.uri))
                continue;
            ++found;
            const auto doc = docs_.find(info.uri);
            info.state = doc != docs_.end() ? doc->second : nullptr;
            // What build_extra_file_snapshot_locked() would read for it.
            if (const auto* shard = shards_.file(info.uri))
                info.index = shard->index;
            else if (const auto* header = shards_.header(info.uri))
                info.index = header->index;
        }
        // Every stale entry is one the snapshot holds (only a shard change
        // adds or drops entries, and that resets the snapshot); rebuild if not.
        extra_file_snapshot_cache_ =
            found == extra_file_snapshot_stale_.size() ? std::move(patched) : nullptr;
        extra_file_snapshot_stale_.clear();
    }
    if (!extra_file_snapshot_cache_) {
        extra_file_snapshot_cache_ = build_extra_file_snapshot_locked();
        ++extra_file_snapshot_layout_;
        extra_file_snapshot_stale_.clear();
    }
    return extra_file_snapshot_cache_;
}

std::shared_ptr<const std::vector<ExtraFileInfo>>
Analyzer::build_extra_file_snapshot_locked() const {
    auto result = std::make_shared<std::vector<ExtraFileInfo>>();
    result->reserve(shards_.files().size() + shards_.headers().size());
    // Header shards belong here for the same reason they belong in the index
    // snapshot: a file's shard no longer carries what it `include`d, and an open
    // buffer past kDirectivesOnlySeedBytes does not carry it either.  Without
    // this, definition and every other feature reading this snapshot could only
    // find a header's declarations through some includer that happened to be
    // parsed before the projection was installed.
    const auto append = [&](const StoredShard& entry) {
        // Closed project files intentionally have no DocumentState here.  They
        // are represented only by the compact SyntaxIndex shard.  If the file
        // is open, attach the live state so AST-only features can inspect
        // unsaved text without keeping closed project ASTs alive.
        //
        // Do not rebuild the open file's dynamic index here.  Open filelist
        // entries replace their shard in update_extra_cache_for_live_state_locked()
        // on didOpen/didChange, so entry.index is already the live-buffer shard.
        // Rebuilding while map_mutex_ is held would make hover/definition/RTL
        // requests serialize behind AST-derived indexing work.
        if (const auto it = docs_.find(entry.uri); it != docs_.end() && it->second) {
            result->push_back(ExtraFileInfo{
                .path = entry.path,
                .uri = entry.uri,
                .state = it->second,
                .index = entry.index,
            });
            return;
        }
        result->push_back(ExtraFileInfo{
            .path = entry.path,
            .uri = entry.uri,
            .state = nullptr,
            .index = entry.index,
        });
    };
    // By path within each group, because both maps are unordered.  Consumers
    // take the first match by name -- connect.cpp's find_module(), and the
    // by-name lookups definition and hover run over this vector -- so the
    // answer was decided by whichever bucket order the last rehash produced and
    // could change on any republish.  Same defect and same fix as
    // publish_project_index_snapshot_locked().
    //
    // The groups keep their order: a header that is also a filelist entry is
    // still represented by its filelist shard, and which of the two is
    // authoritative for a header's declarations is the project index
    // snapshot's question, not this one's.
    for (const auto* entry : ShardStore::sorted_by_path(shards_.files()))
        append(*entry);
    for (const auto* entry : ShardStore::sorted_by_path(shards_.headers())) {
        // A header that is also a filelist entry is already above; appending it
        // twice would give every by-name lookup two candidates for one file.
        if (!shards_.file(entry->uri))
            append(*entry);
    }
    return result;
}

std::shared_ptr<const std::vector<ExtraIndexInfo>>
Analyzer::build_extra_index_snapshot_locked() const {
    auto result = std::make_shared<std::vector<ExtraIndexInfo>>();
    result->reserve(shards_.files().size() + shards_.headers().size());
    const auto append = [&result](const StoredShard& entry) {
        result->push_back(ExtraIndexInfo{
            .path = entry.path,
            .uri = entry.uri,
            .index = entry.index,
        });
    };
    // By path within each group; see build_extra_file_snapshot_locked().
    for (const auto* entry : ShardStore::sorted_by_path(shards_.files()))
        append(*entry);
    // A file's shard no longer carries what it `include`d, so header shards have
    // to appear here too or header declarations become invisible to every
    // feature reading this snapshot.
    for (const auto* entry : ShardStore::sorted_by_path(shards_.headers()))
        append(*entry);
    return result;
}

std::shared_ptr<const std::vector<ExtraFileInfo>>
Analyzer::extra_file_snapshot_ptr() const {
    const auto start = Clock::now();
    std::lock_guard<std::mutex> lock(map_mutex_);
    // Do not poll the .f file mtime on request paths.  The filelist is treated
    // as configuration loaded at startup / config reload.  This avoids metadata
    // I/O in HPC environments and keeps edits to listed open buffers
    // incremental through update_extra_cache_for_live_state_locked().
    // Request paths must remain read-only with respect to parsing.  If the
    // cache is still warming or some configured files failed to parse, return
    // the shards currently available instead of synchronously parsing missing
    // files under map_mutex_.
    auto snapshot = extra_file_snapshot_locked();
    log_perf("extra_file_snapshot_ptr files=" + std::to_string(snapshot->size()), start);
    return snapshot;
}

std::shared_ptr<const std::vector<const ExtraFileInfo*>>
Analyzer::ranked_extra_files(const DocumentState& state) const {
    std::shared_ptr<const std::vector<ExtraFileInfo>> files;
    uint64_t layout = 0;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        files = extra_file_snapshot_locked();
        layout = extra_file_snapshot_layout_;
    }
    auto ranked = ranked_extra_files(files, layout, std::string_view(state.normalized_path));

    // Open buffers no filelist carries are candidates too, after every shard:
    // with no lazyverilog.toml that is every buffer, and with one it is a new
    // file not yet in the .f.  Without them go-to-definition between two open
    // buffers answered nothing while references between the same two worked.
    // Each one's index is the open-buffer shard its DocumentState caches (the
    // one opened_file_index_shards() hands out, and the parse worker builds
    // once typing stops), and the last parsed snapshot stands in for a buffer
    // whose reparse is still running.
    std::vector<std::shared_ptr<const DocumentState>> unlisted;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, doc] : docs_) {
            if (!doc || uri == state.uri || shards_.file(uri) ||
                shards_.header(uri))
                continue;
            if (auto parsed = doc->tree ? doc : doc->previous_parsed)
                unlisted.push_back(std::move(parsed));
        }
    }
    if (unlisted.empty())
        return ranked;

    struct Candidates {
        std::shared_ptr<const std::vector<const ExtraFileInfo*>> listed;
        std::vector<ExtraFileInfo> open;
        std::vector<const ExtraFileInfo*> ranked;
    };
    auto out = std::make_shared<Candidates>();
    out->listed = ranked;
    // By path first, because docs_ is unordered and by_path_proximity() keeps
    // ties in arrival order.
    std::sort(unlisted.begin(), unlisted.end(),
              [](const auto& a, const auto& b) { return a->normalized_path < b->normalized_path; });
    out->open.reserve(unlisted.size());
    for (auto& doc : unlisted) {
        const SyntaxIndex* index = &get_dynamic_index(*doc);
        out->open.push_back(ExtraFileInfo{
            .path = doc->normalized_path,
            .uri = doc->uri,
            .state = doc,
            .index = std::shared_ptr<const SyntaxIndex>(doc, index),
        });
    }
    out->ranked.reserve(ranked->size() + out->open.size());
    out->ranked.assign(ranked->begin(), ranked->end());
    for (const auto* info :
         by_path_proximity(std::span<const ExtraFileInfo>(out->open), state.normalized_path))
        out->ranked.push_back(info);
    return std::shared_ptr<const std::vector<const ExtraFileInfo*>>(out, &out->ranked);
}

std::shared_ptr<const std::vector<const ExtraFileInfo*>>
Analyzer::ranked_extra_files(const std::shared_ptr<const std::vector<ExtraFileInfo>>& files,
                             uint64_t layout, std::string_view from_path) const {
    if (!files)
        return std::make_shared<std::vector<const ExtraFileInfo*>>();

    std::lock_guard<std::mutex> lock(ranked_extra_mutex_);
    // Identity, not contents: the snapshot is immutable and replaced wholesale,
    // so the same pointer means the same files in the same order.  The held
    // reference below is what makes comparing addresses sound.
    if (ranked_extra_cache_ && ranked_extra_source_ == files && ranked_extra_from_ == from_path)
        return ranked_extra_cache_;

    // The answer owns the snapshot it points into: a shard replaced while a
    // request reads the old one drops it from the cache below.
    struct Ranking {
        std::shared_ptr<const std::vector<ExtraFileInfo>> files;
        std::vector<const ExtraFileInfo*> ranked;
    };
    auto ranking = std::make_shared<Ranking>();
    ranking->files = files;
    auto* const ranked = &ranking->ranked;
    if (layout != 0 && ranked_extra_layout_ == layout && ranked_extra_from_ == from_path &&
        ranked_extra_order_.size() == files->size()) {
        // A patched snapshot of the layout already ranked: same paths, same
        // order, so the same answer without sorting again.
        ranked->reserve(ranked_extra_order_.size());
        for (const auto i : ranked_extra_order_)
            ranked->push_back(&(*files)[i]);
    } else {
        *ranked = by_path_proximity(std::span<const ExtraFileInfo>(*files), from_path);
        ranked_extra_order_.clear();
        ranked_extra_order_.reserve(ranked->size());
        for (const auto* info : *ranked)
            ranked_extra_order_.push_back(static_cast<uint32_t>(info - files->data()));
        ranked_extra_layout_ = layout;
    }
    ranked_extra_source_ = files;
    ranked_extra_from_.assign(from_path);
    ranked_extra_cache_ = std::shared_ptr<const std::vector<const ExtraFileInfo*>>(ranking, ranked);
    return ranked_extra_cache_;
}

std::shared_ptr<const std::vector<ExtraIndexInfo>>
Analyzer::extra_index_snapshot_ptr() const {
    const auto start = Clock::now();
    std::lock_guard<std::mutex> lock(map_mutex_);
    if (!extra_index_snapshot_cache_)
        extra_index_snapshot_cache_ = build_extra_index_snapshot_locked();
    log_perf("extra_index_snapshot_ptr files=" + std::to_string(extra_index_snapshot_cache_->size()), start);
    return extra_index_snapshot_cache_;
}

std::shared_ptr<const ProjectParseInputs> Analyzer::parse_inputs() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return parse_inputs_;
}

std::shared_ptr<const ProjectIndexSnapshot> Analyzer::project_index_snapshot() const {
    const auto start = Clock::now();
    std::lock_guard<std::mutex> lock(map_mutex_);

    if (!project_index_snapshot_cache_)
        project_index_snapshot_cache_ = std::make_shared<ProjectIndexSnapshot>();
    log_perf("project_index_snapshot shards=" + std::to_string(project_index_snapshot_cache_->shards.size()), start);
    return project_index_snapshot_cache_;
}

void Analyzer::set_project_index_publish_callback(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    project_index_publish_callback_ = std::move(callback);
}

void Analyzer::set_background_index_hook_for_testing(
    std::function<void(const std::string& path, bool headers_built)> hook) {
    background_index_hook_ = std::move(hook);
}

void Analyzer::set_project_index_build_hook_for_testing(std::function<void()> hook) {
    project_index_build_hook_ = std::move(hook);
}

void Analyzer::set_project_index_install_hook_for_testing(std::function<void()> hook) {
    project_index_install_hook_ = std::move(hook);
}

bool Analyzer::has_filelist_shard_for_testing(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return shards_.file(uri) != nullptr;
}

std::shared_ptr<const std::vector<OpenIndexShard>>
Analyzer::opened_file_index_shards(const std::string& current_uri) const {
    std::vector<std::shared_ptr<const DocumentState>> states;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        states.reserve(docs_.size());
        for (const auto& [uri, state] : docs_) {
            if (uri == current_uri || !state)
                continue;
            states.push_back(state);
        }
    }

    // Build the per-file dynamic indexes outside map_mutex_.  get_dynamic_index()
    // may lazily walk the immutable DocumentState AST the first time a shard is
    // requested, but it returns a cache owned by that same DocumentState.  The
    // OpenIndexShard keeps the state alive so the raw index pointer remains
    // valid even if didChange concurrently swaps docs_[uri] to a newer state.
    auto result = std::make_shared<std::vector<OpenIndexShard>>();
    result->reserve(states.size());
    for (const auto& state : states) {
        if (!state)
            continue;
        result->push_back(OpenIndexShard{
            .uri = state->uri,
            .state = state,
            .index = &get_dynamic_index(*state),
        });
    }
    return result;
}

CompilationSnapshot Analyzer::compilation_snapshot() const {
    CompilationSnapshot snapshot;

    // map_mutex_ covers gathering what the analyzer knows -- the open buffers,
    // the merged filelist, the versions -- and nothing after it.  The grouping
    // below reads only locals and these two pointers, and it walks the
    // filesystem: deciding which project an unlisted buffer belongs to is an
    // upward search that stats a directory per level, which on a shared
    // filesystem is a round trip per level.  That is not work to do while every
    // request thread is waiting on this lock.
    std::unique_lock<std::mutex> lock(map_mutex_);
    snapshot.parse_inputs = parse_inputs_;
    const auto projects = project_compilation_inputs_;

    std::unordered_set<std::string> seen_uris;
    // Each file's index in snapshot.files, which is also the dedup set: the
    // groups below reference files by index, so the table that says "have I
    // seen this path" and the table that says "which entry is it" are one
    // container rather than two sized to the whole filelist on this lock.
    std::unordered_map<std::string, uint32_t> index_by_path;

    const auto add_file = [&](CompilationSourceFile file) {
        const auto index = static_cast<uint32_t>(snapshot.files.size());
        index_by_path.emplace(file.path, index);
        seen_uris.insert(file.uri);
        snapshot.files.push_back(std::move(file));
        return index;
    };

    for (const auto& [uri, state] : docs_) {
        if (!state)
            continue;

        add_file(CompilationSourceFile{
            .uri = uri,
            .path = state->normalized_path,
            .text = std::shared_ptr<const std::string>(state, &state->text),
        });
        snapshot.open_uris.push_back(uri);
        if (const auto version = docs_.version(uri))
            snapshot.uri_versions[uri] = *version;
    }

    for (const auto& path_string : extra_files_) {
        // extra_files_ is normalized at the configuration boundary by
        // set_extra_files() / set_project_config().  compilation_snapshot() is
        // called by the background compiler while holding map_mutex_, so avoid
        // repeating filesystem path normalization for every filelist entry here.
        // Keeping this path-to-URI conversion allocation-only prevents large
        // project snapshots from extending the analyzer critical section with
        // redundant per-file path work.
        auto uri = uri_from_path(path_string);
        if (seen_uris.contains(uri) || index_by_path.contains(path_string))
            continue;

        add_file(CompilationSourceFile{
            .uri = std::move(uri),
            .path = path_string,
            .text = nullptr,
        });
    }

    // Everything below reads only locals, `projects` and `snapshot.parse_inputs`.
    lock.unlock();

    // One group per project that asked for semantic compilation.
    //
    // Which declaration `fifo u_fifo ();` binds to is decided by the set of
    // files being compiled, and a `.f` is exactly that set -- so this is not an
    // approximation of what elaboration would say, it is the scope the language
    // binds over.  Compiling the union instead gave one elaboration two `fifo`s
    // and gave one project's `define` to the other project's parse.
    //
    // An open buffer joins the group of the project it is in, so unsaved text
    // reaches the compilation that cares about it.  A buffer under no project
    // joins nothing: there is no filelist that says which design it belongs to,
    // and guessing would put it in every one.
    //
    // Whether any project registered what it compiles is what picks between
    // this and the merged fallback below, and it is the only thing that may:
    // the two are answers to different questions, and a session where every
    // registered project has `[compilation]` off wants neither.  Choosing on
    // "did the loop above produce a group" instead is what let such a session
    // fall through to the fallback and compile the union anyway -- with one
    // project's defines over another project's files, publish_diagnostics()
    // then dropping every result, and nothing anywhere saying it had happened.
    if (!projects->empty()) {
        // The open buffers, sorted by path.  docs_ is a hash map and the order
        // files enter a Compilation decides which definition wins a tie, so
        // taking bucket order would let one run disagree with the next.
        std::vector<uint32_t> open_files;
        for (uint32_t i = 0; i < snapshot.files.size(); ++i) {
            if (snapshot.files[i].text)
                open_files.push_back(i);
        }
        std::sort(open_files.begin(), open_files.end(), [&](uint32_t a, uint32_t b) {
            return snapshot.files[a].path < snapshot.files[b].path;
        });

        // Which project each open buffer is in, resolved at most once and only
        // when asked.  Lazily, because the question only arises for a buffer no
        // project's filelist names: resolving every buffer up front costs an
        // upward directory walk each for the common session where every buffer
        // is listed and the answer is never needed.  Once each, because it is a
        // fact about the buffer, not about the project it is being compared
        // against.
        //
        // The laziness bounds how often the walk happens; running here, after
        // map_mutex_ is released, is what keeps it off the lock.  It used to
        // claim the first did the second.
        std::vector<std::optional<std::filesystem::path>> root_of_open(open_files.size());
        const auto open_root = [&](size_t slot) -> const std::filesystem::path& {
            if (!root_of_open[slot])
                root_of_open[slot] = snapshot.parse_inputs->project_root_for(
                    snapshot.files[open_files[slot]].path);
            return *root_of_open[slot];
        };

        for (const auto& project : *projects) {
            if (!project.background_compilation)
                continue;

            const auto& inputs = snapshot.parse_inputs->for_root(project.root);
            CompilationGroup group;
            group.root = project.root.string();
            group.defines = inputs.defines;
            group.include_dirs = inputs.include_dirs;

            std::unordered_set<uint32_t> in_group;
            group.files.reserve(project.files.size());
            const auto add_to_group = [&](uint32_t index) {
                if (in_group.insert(index).second)
                    group.files.push_back(index);
            };

            for (const auto& path_string : project.files) {
                // The entry the loops above already built -- an open buffer's
                // when there is one, so the compilation reads the text the user
                // is looking at rather than the file on disk.  A filelist entry
                // neither docs_ nor extra_files_ names is added to the snapshot
                // here, so it is still owned in exactly one place.
                const auto it = index_by_path.find(path_string);
                add_to_group(it != index_by_path.end()
                                 ? it->second
                                 : add_file(CompilationSourceFile{
                                       .uri = uri_from_path(path_string),
                                       .path = path_string,
                                       .text = nullptr,
                                   }));
            }

            // Open buffers this project's filelist does not name -- a file just
            // created, or one the user opened before adding it to the `.f`.
            for (size_t slot = 0; slot < open_files.size(); ++slot) {
                if (in_group.contains(open_files[slot]) || open_root(slot) != project.root)
                    continue;
                add_to_group(open_files[slot]);
            }

            if (!group.files.empty())
                snapshot.groups.push_back(std::move(group));
        }
    }
    // No project registered what it compiles -- a CLI tool, a test, or a client
    // that sent no rootUri.  Everything the analyzer knows about becomes one
    // group against the merged defaults, which is what this did before groups
    // existed.  Emitted here rather than reconstructed by the compiler, so
    // `groups` is the only answer to "what gets compiled" and the consumer needs
    // no branch to find it.
    else {
        CompilationGroup fallback;
        fallback.defines = snapshot.parse_inputs->defaults().defines;
        fallback.include_dirs = snapshot.parse_inputs->defaults().include_dirs;
        fallback.files.reserve(snapshot.files.size());
        for (uint32_t i = 0; i < snapshot.files.size(); ++i)
            fallback.files.push_back(i);
        if (!fallback.files.empty())
            snapshot.groups.push_back(std::move(fallback));
    }

    return snapshot;
}

void Analyzer::set_semantic_diagnostics(
    std::unordered_map<std::string, std::vector<ParseDiagInfo>> diagnostics,
    const std::unordered_map<std::string, uint64_t>& snapshot_versions) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    docs_.set_semantic_diagnostics(std::move(diagnostics), snapshot_versions);
}

void Analyzer::clear_semantic_diagnostics(const std::string& uri) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    docs_.clear_semantic_diagnostics(uri);
}

void Analyzer::clear_all_semantic_diagnostics() {
    std::lock_guard<std::mutex> lock(map_mutex_);
    docs_.clear_semantic_diagnostics();
}

std::vector<ParseDiagInfo> Analyzer::semantic_diagnostics(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return docs_.semantic_diagnostics(uri);
}

std::vector<std::string> Analyzer::semantic_diagnostic_uris() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return docs_.semantic_diagnostic_uris();
}

namespace {

struct RtlIndexedInstance {
    InstanceEntry entry;
    std::string uri;
};

struct RtlModuleLocation {
    std::string uri;
    int line{0};
    int col{0};
};

struct RtlIndexView {
    std::unordered_map<std::string, RtlModuleLocation> modules;
    std::vector<RtlIndexedInstance> instances;
    // parent module name -> indexes into `instances`.
    //
    // Forward RTL tree construction asks the same question at every hierarchy
    // node: "which instances are declared directly inside this module?"  The
    // old implementation answered that by scanning every indexed instance for
    // every visited module, which made tree building O(visited modules × total
    // instances).  Keep the instance vector as the canonical per-request
    // storage (reverse tree construction still benefits from a flat list), and
    // build this small adjacency table once after all open/project shards have
    // been merged into the request-local view.
    std::unordered_map<std::string, std::vector<size_t>> instances_by_parent;
};

void add_rtl_index_file(RtlIndexView& view, std::unordered_set<std::string>& seen_uris,
                        const std::string& uri, const SyntaxIndex& index) {
    if (!seen_uris.insert(uri).second)
        return;

    for (const auto& module : index.modules) {
        // First definition wins to preserve the historical RTL tree behavior
        // where duplicate module names resolve to the first indexed file.  Keep
        // the source location next to the URI so editor clients can jump to the
        // definition line without issuing a second definition request.
        view.modules.try_emplace(module.name, RtlModuleLocation{
            .uri = uri,
            .line = module.line,
            .col = module.col,
        });
    }

    for (const auto& instance : index.instances)
        view.instances.push_back(RtlIndexedInstance{.entry = instance, .uri = uri});
}

void build_rtl_parent_adjacency(RtlIndexView& view) {
    view.instances_by_parent.clear();

    for (size_t i = 0; i < view.instances.size(); ++i) {
        const auto& parent_module = view.instances[i].entry.parent_module;
        if (parent_module.empty())
            continue;
        view.instances_by_parent[parent_module].push_back(i);
    }
}

} // namespace

// Shared start of rtl_tree() and rtl_tree_reverse(): fill @p view from every
// open buffer and project shard, and name the first module declared in @p uri.
template <class View>
std::optional<std::string> Analyzer::rtl_view_for(const std::string& uri, View& view) const {
    auto state = get_state(uri);
    if (!state || !state->tree)
        return std::nullopt;
    // By reference, for the reason above.
    const auto& state_index = get_structural_index(*state);
    if (state_index.modules.empty())
        return std::nullopt;

    std::vector<std::pair<std::string, std::shared_ptr<const DocumentState>>> open_states;
    std::shared_ptr<const std::vector<ExtraFileInfo>> extra_snapshot;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        open_states.reserve(docs_.size());
        for (const auto& [state_uri, state_snapshot] : docs_)
            open_states.emplace_back(state_uri, state_snapshot);
        extra_snapshot = extra_file_snapshot_locked();
    }

    std::unordered_set<std::string> seen_uris;
    for (const auto& [state_uri, state_snapshot] : open_states) {
        if (state_snapshot && state_snapshot->tree)
            add_rtl_index_file(view, seen_uris, state_uri, get_structural_index(*state_snapshot));
    }
    for (const auto& extra : *extra_snapshot)
        add_rtl_index_file(view, seen_uris, extra.uri, extra.index_ref());

    const auto* root = &state_index.modules.front();
    for (const auto& module : state_index.modules) {
        if (module.line > 0 && (root->line <= 0 || module.line < root->line))
            root = &module;
    }
    return root->name;
}

std::optional<RtlTreeNode> Analyzer::rtl_tree(const std::string& uri) const {
    RtlIndexView view;
    const auto root_name = rtl_view_for(uri, view);
    if (!root_name)
        return std::nullopt;
    build_rtl_parent_adjacency(view);

    std::function<RtlTreeNode(const std::string&, size_t, std::unordered_set<std::string>&)> build =
        [&](const std::string& module_name, size_t depth,
            std::unordered_set<std::string>& seen) -> RtlTreeNode {
        auto module_it = view.modules.find(module_name);
        RtlTreeNode node{
            .name = module_name,
            .inst = {},
            .file = module_it != view.modules.end() ? module_it->second.uri : std::string{},
            .line = module_it != view.modules.end() ? module_it->second.line : 0,
            .col = module_it != view.modules.end() ? module_it->second.col : 0,
            .children = {},
            .recursive = seen.contains(module_name),
        };
        if (node.recursive || module_it == view.modules.end())
            return node;
        if (depth >= kMaxRtlTreeDepth) {
            node.truncated = true;
            return node;
        }

        seen.insert(module_name);
        const auto children = view.instances_by_parent.find(module_name);
        if (children == view.instances_by_parent.end()) {
            seen.erase(module_name);
            return node;
        }
        for (const size_t instance_index : children->second) {
            const auto& inst = view.instances[instance_index];
            if (inst.entry.module_name == module_name)
                continue;
            auto child = build(inst.entry.module_name, depth + 1, seen);
            child.inst = inst.entry.instance_name;
            node.children.push_back(std::move(child));
        }
        seen.erase(module_name);
        return node;
    };

    std::unordered_set<std::string> seen;
    return build(*root_name, 0, seen);
}

std::optional<RtlTreeNode> Analyzer::rtl_tree_reverse(const std::string& uri) const {
    RtlIndexView view;
    const auto target_name = rtl_view_for(uri, view);
    if (!target_name)
        return std::nullopt;

    struct ParentRef {
        std::string parent_module;
        std::string inst_name;
        std::string file_uri;
    };
    std::unordered_map<std::string, std::vector<ParentRef>> reverse_map;
    for (const auto& inst : view.instances) {
        if (inst.entry.parent_module.empty())
            continue;
        reverse_map[inst.entry.module_name].push_back(ParentRef{
            .parent_module = inst.entry.parent_module,
            .inst_name = inst.entry.instance_name,
            .file_uri = inst.uri,
        });
    }

    std::function<RtlTreeNode(const std::string&, size_t, std::unordered_set<std::string>&)> build =
        [&](const std::string& module_name, size_t depth,
            std::unordered_set<std::string>& seen) -> RtlTreeNode {
        auto module_it = view.modules.find(module_name);
        RtlTreeNode node{
            .name = module_name,
            .inst = {},
            .file = module_it != view.modules.end() ? module_it->second.uri : std::string{},
            .line = module_it != view.modules.end() ? module_it->second.line : 0,
            .col = module_it != view.modules.end() ? module_it->second.col : 0,
            .children = {},
            .recursive = seen.contains(module_name),
        };
        if (node.recursive)
            return node;
        if (depth >= kMaxRtlTreeDepth) {
            node.truncated = true;
            return node;
        }

        seen.insert(module_name);
        auto refs = reverse_map.find(module_name);
        if (refs == reverse_map.end()) {
            seen.erase(module_name);
            return node;
        }

        for (const auto& parent : refs->second) {
            auto child = build(parent.parent_module, depth + 1, seen);
            child.inst = parent.inst_name;
            if (child.file.empty())
                child.file = parent.file_uri;
            node.children.push_back(std::move(child));
        }
        seen.erase(module_name);
        return node;
    };

    std::unordered_set<std::string> seen;
    return build(*target_name, 0, seen);
}

bool Analyzer::queue_include_dependents_locked(const std::string& uri) const {
    bool queued = false;
    for (const auto& [other_uri, other_state] : docs_) {
        if (other_uri == uri || !other_state ||
            !other_state->include_dependency_set.contains(uri))
            continue;
        // Indirect include fanout belongs on the background path.  A common
        // header can be included by many open files; reparsing all of them
        // synchronously would violate the current-file AST / background-project-
        // index split and can lag badly on shared HPC filesystems.  The worker
        // reparses live open buffers from their in-memory text and open include
        // overlays.
        indexer_.queue(other_state->normalized_path, /*front=*/true);
        queued = true;
    }
    // Closed project files get one requeue between them, not one each.
    //
    // A header's declarations live in the header's own shard, and that shard is
    // rebuilt by whichever file claims the header — so a single includer is
    // enough to refresh what the project index answers about this header, from
    // the unsaved buffer via the open overlays.  Reparsing all of them instead
    // costs one parse per includer, hundreds for a common header, on every
    // typing burst; and saving asks for that same full fanout again through
    // refresh_changed_extra_files(), against the text that actually reached
    // disk.  A closed file's own shard is index-authoritative from disk anyway,
    // so what it loses here is a copy of header declarations the header's shard
    // already holds.
    //
    // Dropping the claim is what makes the requeue rebuild the header rather
    // than serve the shard claimed under the previous text.  The old shard stays
    // in place until the new one commits, so the project index never has a gap.
    shards_.reclaim_header(uri);

    // Straight to the shards that include this file.  This used to walk every
    // shard in the project and compare against each one's dependency list, on
    // *every* didChange and under the lock every request handler and index
    // worker contends for -- so an ordinary .sv file, which nothing includes,
    // paid a full scan per keystroke to be told so.  ShardStore::includers()
    // answers the same question by lookup.
    if (const auto* includers = shards_.includers(uri)) {
        // The smallest path among them, not whichever the set yields first.
        // Only one closed includer is re-queued, and which one decides which
        // shard carries this header's declarations afterwards -- so leaving it
        // to hash order makes the project index differ between two runs over an
        // identical tree.  One pass over the includers of this one header, not
        // over the project.
        const StoredShard* chosen = nullptr;
        for (const auto& includer_uri : *includers) {
            if (docs_.contains(includer_uri))
                continue;
            const auto* shard = shards_.file(includer_uri);
            if (!shard)
                continue;
            if (!chosen || shard->path < chosen->path)
                chosen = shard;
        }
        if (chosen) {
            indexer_.queue(chosen->path, /*front=*/true);
            queued = true;
        }
    }
    return queued;
}

void Analyzer::schedule_background_reindex_locked() const {
    // A new generation invalidates parse results from older define/include/file
    // configurations.  The worker checks the generation again just before
    // committing each shard, so a slow parse can never overwrite newer project
    // state.
    indexer_.restart();
    // Include directories may have moved, so a path the previous parse resolved
    // an `include to is no longer evidence of what the same directive resolves
    // to now.  Size and mtime cannot catch that; only dropping the cache can.
    open_parse_header_texts_.clear();
    includer_walks_->clear();
    // Header shards belong to the generation that built them.  A changed header,
    // a changed define set and a changed filelist all land here, so dropping
    // them all is what guarantees a header is re-indexed rather than served
    // from the previous configuration.
    shards_.clear_headers();
    // Largest first; see extra_files_by_size_.  Falls back to filelist order for
    // a caller that set extra_files_ without it.
    const auto& queue_order =
        extra_files_by_size_.size() == extra_files_.size() ? extra_files_by_size_ : extra_files_;
    for (const auto& path : queue_order)
        indexer_.queue(path, /*front=*/false);
    indexer_.wake();
}

/// One file taken off the queue by a worker, and what is owed for it.
struct Analyzer::IndexJob : BackgroundIndexer::Turn {
    std::string uri;
    std::vector<OpenTextOverlay> open_overlays;
    /// The buffer, when the file is open.
    std::shared_ptr<const DocumentState> live_doc;
    /// Held across the parse.
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    /// Filelist entries this worker took off the queue to parse as headers;
    /// see ListedHeader::Adopted.  Emptied once they are committed, so any
    /// left at the end were discarded and go back on the queue.
    std::vector<std::string> adopted_paths;
};

/// What the parse of a closed file gave, handed from stage to stage.
struct Analyzer::ParsedProjectFile {
    const ParseInputs* inputs = nullptr; ///< in IndexJob::parse_inputs
    std::shared_ptr<DocumentState> state;
    std::shared_ptr<const SyntaxIndex> index;
    bool stands_alone = false;
    std::vector<std::pair<std::string, std::string>> listed_dependencies; ///< uri, path
    /// Listed headers whose own shard already carries their declarations, so
    /// nothing is built for them; only their projection is installed.
    std::vector<std::string> served_by_own_shard;
    std::unordered_map<std::string, ListedHeader> listed_headers;
    std::vector<std::string> headers_to_build; ///< claimed

    /// Shards to write to the on-disk cache once map_mutex_ is released:
    /// storing hashes every file the shard depends on, which must not happen
    /// under the lock every request handler contends for.
    std::shared_ptr<const SyntaxIndex> shard_to_cache;
    std::vector<std::tuple<std::string, std::shared_ptr<const SyntaxIndex>, bool>>
        headers_to_cache;
    /// Adopted filelist entries' own shards, to write once the lock is gone.
    std::vector<PendingShardWrite> adopted_to_cache;
    /// For the writes above, until queue_shard_writes() has queued them all or something threw.
    IndexCacheWriter::Reservation reserved_writes;
};

void Analyzer::background_index_loop() const {
    apply_background_thread_nice(kBackgroundIndexNiceValue);
    while (!indexer_.stopping()) {
        IndexJob job;
        if (!take_index_job(job))
            continue;

        // Everything from here on parses.  slang can throw, an allocation for a
        // generated register block can throw, and a filesystem that goes away
        // under the shard cache can throw -- and this is a thread function, so
        // anything that escapes is std::terminate with no diagnostic, taking
        // the editor's whole language server with it.  One file that cannot be
        // indexed must cost that file and nothing else, the way RequestPool
        // and BackgroundCompiler already treat their own work.
        //
        // The releases below are idempotent, so the handler can run them
        // without knowing how far the body got.  Skipping them is what would
        // wedge the pool: the warmup gate would stay armed and the active count
        // would never reach zero, so no worker wakes and no index is published.
        try {
            if (job.live_doc)
                index_open_buffer(job);
            else
                index_project_file(job);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] background index of " << job.path
                      << " failed: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "[lazyverilog] background index of " << job.path << " failed\n";
        }

        if (job.owes_release() || !job.adopted_paths.empty()) {
            std::lock_guard<std::mutex> lock(map_mutex_);
            requeue_adopted_locked(job);
            indexer_.finish(job);
        }
    }
}

bool Analyzer::take_index_job(IndexJob& job) const {
    std::unique_lock<std::mutex> lock(map_mutex_);
    switch (indexer_.next(lock, job)) {
    case BackgroundIndexer::Next::Again:
        return false;
    case BackgroundIndexer::Next::Publish:
        publish_project_index(lock);
        return false;
    case BackgroundIndexer::Next::ExpandNames:
        expand_project_names(lock);
        return false;
    case BackgroundIndexer::Next::Preload: {
        const auto preload_generation = indexer_.generation();
        lock.unlock();
        // The gate is armed, so anything thrown out of here would leave
        // every other worker parked in BackgroundIndexer::next()
        // forever -- and, on the way, take the process down: this is a
        // thread function with nothing above it to catch.  A preload
        // that fails is a cache miss, which is the behaviour this
        // server had before the cache existed.
        try {
            preload_cached_shards(preload_generation);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] index cache preload failed: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "[lazyverilog] index cache preload failed\n";
        }
        lock.lock();
        indexer_.end_preload(preload_generation);
        // The preload may have emptied the queue outright, which is the whole
        // point on an unchanged project.
        return false;
    }
    case BackgroundIndexer::Next::File:
        break;
    }

    job.uri = uri_from_path(job.path);
    // A pointer copy, not two vector copies: this is the lock every request
    // handler contends for.  The job keeps one table for its whole parse.
    job.parse_inputs = parse_inputs_;
    job.open_overlays.reserve(docs_.size());
    for (const auto& [open_uri, open_state] : docs_) {
        if (!open_state || open_uri == job.uri)
            continue;
        if (open_state->normalized_path == job.path)
            continue;
        job.open_overlays.push_back(OpenTextOverlay{
            .uri = open_uri,
            .path = open_state->normalized_path,
            .state = open_state,
        });
    }

    // Open buffers are already parsed from unsaved text by didOpen /
    // didChange.  Avoid reparsing stale disk contents, but also avoid
    // building the dynamic shard while map_mutex_ is held: that AST walk
    // can be noticeable for large RTL files and would otherwise block
    // unrelated request handlers.
    if (const auto doc = docs_.find(job.uri); doc != docs_.end() && doc->second) {
        job.live_doc = doc->second;
    }
    return true;
}

void Analyzer::publish_project_index(std::unique_lock<std::mutex>& lock) const {
    // Only the shard list is gathered under map_mutex_.  The maps
    // are built from it with the lock released: they cost O(all
    // shards) per publish -- 16-20 ms at 7400 shards, once per
    // keystroke burst in a listed file -- and every request
    // handler contends for this lock.  The shards are immutable,
    // so the build needs nothing else.
    const auto gather_start = Clock::now();
    auto input = project_index_publish_input_locked();
    const auto epoch = ++project_index_snapshot_epoch_;
    const auto files_stored = input.files_stored;
    log_perf(std::string("project_index_publish_locked ") +
                 (input.base ? "patches=" + std::to_string(input.patches.size())
                             : "shards=" + std::to_string(input.shards.size())),
             gather_start);
    lock.unlock();
    if (project_index_build_hook_)
        project_index_build_hook_();
    const auto build_start = Clock::now();
    auto snapshot = build_project_index_snapshot(std::move(input));
    if (snapshot)
        log_perf("project_index_publish shards=" +
                     std::to_string(snapshot->shards.size()),
                 build_start);
    lock.lock();
    std::function<void()> publish_callback;
    bool installed = false;
    if (!snapshot) {
        shards_.gather_all_again();
        indexer_.request_publish();
    } else if (epoch == project_index_snapshot_epoch_) {
        // Otherwise a later publish or a clear moved the epoch while
        // this one built: installing it would put back what the
        // clear dropped, or replace a newer snapshot with an older
        // one.  Swapped, so the old snapshot dies below, off the lock.
        project_index_snapshot_cache_.swap(snapshot);
        project_index_installed_epoch_ = epoch;
        project_index_files_published_ = files_stored;
        publish_callback = project_index_publish_callback_;
        installed = true;
    }
    indexer_.notify();
    lock.unlock();
    if (installed)
        refresh_project_names();
    if (project_index_install_hook_)
        project_index_install_hook_();
    snapshot.reset();
    // Shards that arrived may include a header that is open: one
    // opened before any includer was known, or whose includer turned
    // out to be a step on another one's way to it.
    if (installed)
        reparse_open_headers_after_publish_();
    // Counted as building until here: the replaced snapshot holds
    // every shard it was built from, and a caller that waited for
    // idle expects a replaced shard to be gone, and every open file
    // it has parsed again to say so.
    lock.lock();
    indexer_.end_building();
    lock.unlock();
    // The queue has drained, so this burst is over.  Dropping the
    // header text here keeps the cache from outliving the work it
    // was collected for: the next burst re-reads whatever it needs
    // and therefore always sees current disk contents.  Done after
    // unlocking because the cache has its own mutex and must never
    // be taken under map_mutex_.
    background_header_texts_.clear();
    if (publish_callback)
        publish_callback();
    // The burst is over and its index is published, so the shard
    // writes it produced are no longer in anybody's way.  On a
    // one-CPU slice this thread is the only one there is to do
    // them; with a core to spare the writer thread already has.
    index_cache_writer_.drain_if_inline();
}

void Analyzer::expand_project_names(std::unique_lock<std::mutex>& lock) const {
    auto states = parsed_buffers_locked();
    const auto inputs = parse_inputs_;
    lock.unlock();
    project_names(states, extra_index_snapshot_ptr(), inputs, Expand::All);
    states.clear();
    lock.lock();
    indexer_.end_building();
    const auto publish_callback = project_index_publish_callback_;
    lock.unlock();
    // What was shown without these files is asked for again.
    if (publish_callback)
        publish_callback();
}

void Analyzer::requeue_discarded_locked(const IndexJob& job,
                                        const std::vector<std::string>& claims) const {
    const auto reindexed = indexer_.full_reindex_generation();
    if (reindexed == std::numeric_limits<uint64_t>::max() || reindexed <= job.generation) {
        for (const auto& header_uri : claims)
            shards_.drop_claim(header_uri);
    }
    if (extra_file_set_.contains(job.path) || docs_.contains(job.uri))
        indexer_.queue(job.path, /*front=*/true);
}

void Analyzer::requeue_adopted_locked(IndexJob& job) const {
    for (auto& path : job.adopted_paths) {
        if (extra_file_set_.contains(path))
            indexer_.queue(std::move(path), /*front=*/true);
    }
    job.adopted_paths.clear();
}

void Analyzer::index_open_buffer(IndexJob& job) const {
    // The queued path may represent an indirect include dependency
    // refresh, not a direct edit to this open document.  Reparse the
    // live text in the background so includes are resolved against the
    // latest open-buffer overlays, then atomically replace the stale
    // DocumentState if the user has not edited it meanwhile.
    auto reparsed_live_doc = make_state(job.uri, job.live_doc->text);
    auto live_index = get_dynamic_index(*reparsed_live_doc);
    std::vector<std::string> headers_to_build;
    bool to_announce = false;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (job.generation == indexer_.generation()) {
            if (commit_parse_locked(job.live_doc, reparsed_live_doc))
                update_extra_cache_for_live_state_locked(reparsed_live_doc,
                                                         std::move(live_index));
            to_announce = docs_.unannounced(job.uri);

            // Claim this buffer's headers too.  What makes an open buffer
            // different is its unsaved text, and a header's shard is built
            // from the header itself, so nothing about it is unsaved.
            // Skipping the claim here left a header that only an open
            // buffer includes without a shard of its own, which is both a
            // gap in the project index and the one case the edit path
            // cannot serve as directives alone.
            for (const auto& dependency : reparsed_live_doc->include_dependencies) {
                if (shards_.claim(dependency))
                    headers_to_build.push_back(dependency);
            }
        } else {
            requeue_discarded_locked(job, {});
        }
    }
    // Not queued any more when its own parse failed.
    if (to_announce) {
        {
            std::lock_guard<std::mutex> lock(parse_mutex_);
            parse_queue_.insert(job.uri);
        }
        parse_cv_.notify_all();
    }

    const auto& inputs = job.parse_inputs->for_path(job.path);
    auto built_headers = build_header_shards(headers_to_build, *reparsed_live_doc,
                                             inputs.defines,
                                             inputs.include_dir_paths, job.open_overlays,
                                             background_header_texts_, job.generation);
    std::unordered_set<std::string> own_readings;
    for (const auto& header : built_headers)
        if (header.stands_alone && !header.from_open_buffer &&
            job.parse_inputs->for_uri(header.uri).config_digest == inputs.config_digest)
            own_readings.insert(header.uri);
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (job.generation == indexer_.generation() && !built_headers.empty()) {
            for (auto& header : built_headers) {
                if (header.stands_alone)
                    shards_.set_stands_alone(header.uri);
                put_header_shard_locked(header.uri, StoredShard{
                    .path = path_from_file_uri(header.uri),
                    .uri = header.uri,
                    .index = std::move(header.index),
                    .own_reading = own_readings.contains(header.uri),
                });
            }
            invalidate_extra_snapshots_locked();
        }
        if (job.generation != indexer_.generation() && !headers_to_build.empty())
            requeue_discarded_locked(job, headers_to_build);
        indexer_.finish(job);
    }
}

void Analyzer::index_project_file(IndexJob& job) const {
    ParsedProjectFile file;
    if (!parse_project_file(job, file) || !commit_file_shard(job, file))
        return;
    auto built_headers = build_claimed_headers(job, file);
    commit_header_shards(job, file, built_headers);
    queue_shard_writes(job, file);
}

bool Analyzer::parse_project_file(IndexJob& job, ParsedProjectFile& file) const {
    file.inputs = &job.parse_inputs->for_path(job.path);
    const auto& inputs = *file.inputs;
    file.state = make_file_state_with_options(job.path, inputs.defines,
                                              inputs.include_dir_paths,
                                              job.open_overlays, false,
                                              &background_header_texts_, job.generation,
                                              /*collect_diagnostics=*/false,
                                              /*restrict_index_to_own_file=*/true);
    if (indexer_.stopping() || !file.state || !file.state->tree) {
        std::lock_guard<std::mutex> lock(map_mutex_);
        indexer_.finish(job);
        return false;
    }

    // Recorded before the warmup gate is released, so a sibling
    // worker that parses next -- seeded with this parse's headers -- finds
    // their digests already there and can key its own shard on them.
    remember_parsed_digests(*file.state, job.generation);

    // As build_header_shards() asks of a header it parses: this parse is
    // exactly that one when another file `include`s this one.
    file.stands_alone = reads_alone(*file.state->tree, file.state->index);

    // Take the shard out of the dying DocumentState and wrap it before
    // locking.  Copying it under map_mutex_ deep-copied every vector and
    // map in the index while all workers and request handlers waited.
    file.index = std::make_shared<SyntaxIndex>(std::move(file.state->index));

    if (background_index_hook_)
        background_index_hook_(job.path, /*headers_built=*/false);

    // Which `include`d files are filelist entries parsed with this file's
    // inputs -- the ones a claim must not parse a second time.  Resolved
    // before locking: normalizing and finding a file's project both stat.
    for (const auto& dependency : file.state->include_dependencies) {
        auto dependency_path = normalize_filesystem_path(path_from_file_uri(dependency)).string();
        // Same URI spelling too, or the adopted shard would land under a
        // second name for the same file.
        if (uri_from_path(dependency_path) == dependency &&
            job.parse_inputs->for_path(dependency_path).config_digest == inputs.config_digest)
            file.listed_dependencies.emplace_back(dependency, std::move(dependency_path));
    }
    return true;
}

bool Analyzer::commit_file_shard(IndexJob& job, ParsedProjectFile& file) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    if (job.generation != indexer_.generation()) {
        requeue_discarded_locked(job, {});
        indexer_.finish(job);
        return false;
    }

    // If the user opened/edited this file while the disk parse was in
    // flight, the live buffer is newer and must win. The didOpen /
    // didChange path builds and commits that live shard outside this
    // mutex, so do not build it here while holding map_mutex_.
    const bool opened_mid_parse = [&] {
        const auto doc = docs_.find(job.uri);
        return doc != docs_.end() && doc->second;
    }();
    if (!opened_mid_parse) {
        put_file_shard_locked(job.uri, StoredShard{
            .path = job.path,
            .uri = job.uri,
            .index = file.index,
            .own_reading = file.stands_alone,
        });
        invalidate_extra_snapshots_locked();
        file.shard_to_cache = std::move(file.index);
    }
    shards_.set_own_parse_stands_alone(job.uri, job.generation, file.stands_alone);

    // Claim the headers this parse pulled in.  Claiming inside the same
    // critical section that commits the shard is what keeps two workers
    // from building the same header concurrently; the build itself
    // happens in build_claimed_headers(), outside the lock.
    //
    // Claimed even when the buffer opened mid-parse and this file's own
    // shard is discarded: a header's shard is built from the header, so
    // whose text pulled it in does not matter.  Dropping the claim there
    // left a header nothing else includes without a shard at all, since
    // nothing re-queues a file that is now open.
    //
    // A closed filelist entry parsed with this file's inputs is the
    // exception: its queued parse and a standalone header parse are the
    // same parse, so one of them serves both.  If its own parse already
    // ran and stood alone, its filelist shard is the header's shard and
    // nothing is claimed.  If it ran and did not, the header is derived
    // from this file without retrying.  If it is still queued, it is
    // taken off the queue and the header build's parse becomes its own.
    for (const auto& dependency : file.state->include_dependencies) {
        if (shards_.claimed(dependency))
            continue;
        const auto listed = std::find_if(
            file.listed_dependencies.begin(), file.listed_dependencies.end(),
            [&](const auto& entry) { return entry.first == dependency; });
        if (listed != file.listed_dependencies.end() &&
            extra_file_set_.contains(listed->second) && !docs_.contains(dependency)) {
            if (const auto alone =
                    shards_.own_parse_stands_alone(dependency, job.generation)) {
                if (*alone) {
                    shards_.set_stands_alone(dependency);
                    shards_.claim(dependency);
                    file.served_by_own_shard.push_back(dependency);
                    continue;
                }
                file.listed_headers.emplace(dependency, ListedHeader::KnownFragment);
            } else if (indexer_.unqueue(listed->second)) {
                file.listed_headers.emplace(dependency, ListedHeader::Adopted);
                job.adopted_paths.push_back(listed->second);
            }
        }
        shards_.claim(dependency);
        file.headers_to_build.push_back(dependency);
    }
    return true;
}

std::vector<BuiltHeaderShard> Analyzer::build_claimed_headers(const IndexJob& job,
                                                              ParsedProjectFile& file) const {
    const auto& inputs = *file.inputs;
    for (const auto& header_uri : file.served_by_own_shard)
        project_standalone_header(background_header_texts_, *file.state->source_manager,
                                  header_uri, job.generation);

    // Build the claimed headers outside map_mutex_ for the same reason the
    // file's own shard is built outside it.  This worker stays counted as
    // active until they are committed, so the publish cannot fire on a
    // project index that is still missing header shards.
    auto built_headers = build_header_shards(file.headers_to_build, *file.state, inputs.defines,
                                             inputs.include_dir_paths,
                                             job.open_overlays, background_header_texts_,
                                             job.generation, file.state.get(),
                                             &file.listed_headers);
    // Again, for the headers build_header_shards() parsed on their own.
    remember_parsed_digests(*file.state, job.generation);

    if (background_index_hook_)
        background_index_hook_(job.path, /*headers_built=*/true);
    return built_headers;
}

void Analyzer::commit_header_shards(IndexJob& job, ParsedProjectFile& file,
                                    std::vector<BuiltHeaderShard>& built_headers) const {
    const auto& inputs = *file.inputs;
    std::lock_guard<std::mutex> lock(map_mutex_);
    if (job.generation != indexer_.generation() && !file.headers_to_build.empty())
        requeue_discarded_locked(job, file.headers_to_build);
    // Committed below, or discarded and so put back on the queue.
    if (job.generation != indexer_.generation())
        requeue_adopted_locked(job);
    job.adopted_paths.clear();
    if (job.generation == indexer_.generation() && !built_headers.empty()) {
        for (auto& header : built_headers) {
            if (header.stands_alone)
                shards_.set_stands_alone(header.uri);
            if (header.own_index) {
                // An adopted filelist entry: commit what its queued parse
                // would have, unless it was opened meanwhile -- then the
                // live buffer's shard wins, as in commit_file_shard().
                const auto listed = std::find_if(
                    file.listed_dependencies.begin(), file.listed_dependencies.end(),
                    [&](const auto& entry) { return entry.first == header.uri; });
                const bool closed =
                    listed != file.listed_dependencies.end() && !docs_.contains(header.uri);
                // Alone it can take an `include` that this file's
                // reading of it skips.  Only the parse of a file claims
                // what it includes, so this one gets its own turn.
                const bool committed =
                    closed && std::ranges::all_of(
                                  header.own_index->include_dependencies,
                                  [&](const std::string& dependency) {
                                      return file.state->include_dependency_set.contains(
                                          dependency);
                                  });
                // Last: a header both read is better built for this
                // one, whose macros and package it may need.
                if (closed && !committed)
                    indexer_.queue(listed->second, /*front=*/false);
                if (committed) {
                    put_file_shard_locked(header.uri, StoredShard{
                        .path = listed->second,
                        .uri = header.uri,
                        .index = header.own_index,
                        .own_reading = header.stands_alone,
                    });
                    // Written whether it stands alone or not: a
                    // fragment's derived header shard below is a file
                    // of its own (ShardRole::Header), and this is what
                    // the file's own entry in the index holds.
                    file.adopted_to_cache.push_back(PendingShardWrite{
                        .uri = header.uri,
                        .index = header.own_index,
                        .include_resolutions = resolutions_written_in(
                            header.own_include_resolutions, header.uri),
                        .stands_alone = header.stands_alone,
                        .config = inputs.config_digest, // adopted only where equal
                        .generation = job.generation,
                    });
                }
                shards_.set_own_parse_stands_alone(header.uri, job.generation,
                                                   header.stands_alone);
                // Standing alone, the file's shard *is* the header's
                // shard; a second copy is what this path exists to drop.
                if (closed && header.stands_alone) {
                    invalidate_extra_snapshots_locked();
                    continue;
                }
            }
            // Never a shard built from unsaved text; see
            // BuiltHeaderShard::from_open_buffer.  It still goes into
            // the in-memory index below -- that is the point of it --
            // but the on-disk cache keys shards on a digest of the
            // bytes a parse read, and the digest this burst holds for
            // this header is the one some includer took off disk.
            if (!header.from_open_buffer)
                file.headers_to_cache.emplace_back(header.uri, header.index,
                                                   header.stands_alone);
            put_header_shard_locked(header.uri, StoredShard{
                .path = path_from_file_uri(header.uri),
                .uri = header.uri,
                .index = std::move(header.index),
                .own_reading =
                    header.stands_alone && !header.from_open_buffer &&
                    std::ranges::any_of(file.listed_dependencies, [&](const auto& entry) {
                        return entry.first == header.uri;
                    }),
            });
        }
        invalidate_extra_snapshots_locked();
    }

    indexer_.release_warmup(job);

    // Claim the shard writes below while still holding map_mutex_.  The
    // handover happens in queue_shard_writes(), but the wake that follows the
    // decrement is what a test takes as "indexing finished" -- so the
    // writes have to be countable before it, or the drain wait after it
    // sees an empty queue and reports a cache that is not written yet.
    {
        size_t reserved = (file.shard_to_cache ? 1 : 0) + file.adopted_to_cache.size();
        for (const auto& [header_uri, header_index, stands_alone] : file.headers_to_cache) {
            (void)header_uri;
            (void)stands_alone;
            if (header_index)
                ++reserved;
        }
        file.reserved_writes = index_cache_writer_.reserve(reserved);
    }

    indexer_.release_active(job);
    indexer_.notify();
}

void Analyzer::queue_shard_writes(const IndexJob& job, ParsedProjectFile& file) const {
    const auto& inputs = *file.inputs;
    // Handed to the writer thread rather than written here: a cache write
    // is an optimization for the *next* launch and must never sit between
    // this one's last parse and its publish.
    if (file.shard_to_cache) {
        index_cache_writer_.queue(PendingShardWrite{
            .uri = job.uri,
            .index = std::move(file.shard_to_cache),
            .include_resolutions = resolutions_written_in(file.state->include_resolutions, job.uri),
            // Read back only when another file `include`s this one; see
            // preload_cached_shards().
            .stands_alone = file.stands_alone,
            .config = inputs.config_digest,
            .generation = job.generation,
        }, file.reserved_writes);
    }
    for (auto& write : file.adopted_to_cache)
        index_cache_writer_.queue(std::move(write), file.reserved_writes);
    std::vector<std::string> includer_dependencies;
    if (!file.headers_to_cache.empty()) {
        includer_dependencies.reserve(file.state->include_dependencies.size() + 1);
        includer_dependencies.push_back(job.uri);
        includer_dependencies.insert(includer_dependencies.end(),
                                     file.state->include_dependencies.begin(),
                                     file.state->include_dependencies.end());
    }
    for (auto& [header_uri, header_index, stands_alone] : file.headers_to_cache) {
        if (!header_index)
            continue;
        // A header that did not stand alone was sharded from this file's
        // tree, so its shard is only valid while that file and every file
        // its tree read are unchanged -- the macros it used may come from
        // any of them (pa.sv's `include "ma.svh"), and nothing inside the
        // shard records that, so they are passed in.
        //
        // Its own file, never the header's own shard: a listed header can
        // have both in this burst, and they differ (see ShardRole).  Keyed
        // on this file's config, which is what the header was parsed with.
        index_cache_writer_.queue(PendingShardWrite{
            .uri = header_uri,
            .index = std::move(header_index),
            .include_resolutions =
                resolutions_written_in(file.state->include_resolutions, header_uri),
            .extra_dependency_uris = stands_alone ? std::vector<std::string>{}
                                                  : includer_dependencies,
            .stands_alone = stands_alone,
            .role = IndexCache::ShardRole::Header,
            .config = inputs.config_digest,
            .generation = job.generation,
        }, file.reserved_writes);
    }
}

void Analyzer::note_shard_stored_locked(const std::string& path) const {
    if (!(project_index_snapshot_cache_ && project_index_snapshot_cache_->has_file(path)))
        ++project_index_files_stored_;
}

void Analyzer::put_header_shard_locked(const std::string& uri, StoredShard shard) const {
    const auto path = shard.path;
    if (shards_.put_header(uri, std::move(shard)))
        note_shard_stored_locked(path);
}

Analyzer::ProjectIndexPublishInput Analyzer::project_index_publish_input_locked() const {
    ProjectIndexPublishInput input;
    input.files_stored = project_index_files_stored_;
    // Patch the installed snapshot when it is the result of the last gather
    // (nothing cleared it or is still building over it) and no shard has come
    // or gone since: only the changed shards are looked at here, under the
    // lock, instead of copying and sorting all of them.
    const auto changes = shards_.take_changes();
    if (!changes.layout && project_index_snapshot_cache_ &&
        project_index_installed_epoch_ == project_index_snapshot_epoch_) {
        input.base = project_index_snapshot_cache_;
        for (const auto& [uri, header] : changes.replaced) {
            const auto* shard = header ? shards_.header(uri) : shards_.file(uri);
            if (!shard || !shard->index) {
                input.base.reset(); // not a replacement after all
                input.patches.clear();
                break;
            }
            input.patches.push_back(ProjectIndexPublishInput::Patch{
                .header = header,
                .shard = {.path = shard->path, .uri = uri, .index = shard->index},
            });
        }
    }
    if (input.base)
        return input;

    // In a fixed order, which neither map has.  Both are unordered_maps, so
    // "first definition wins" in build_project_index_snapshot() meant
    // "whichever bucket order this rehash produced wins", and SystemVerilog's
    // module namespace is flat and global -- two projects open at once
    // routinely both declare `fifo`.  find_module() breaks a proximity tie by
    // taking the candidate recorded first and says the answer is therefore
    // stable; it was stable only within one snapshot, and a republish (one per
    // indexing burst, one per edit of a listed file) could pick the other one.
    // Go-to-definition and AutoInst would answer differently for the same
    // cursor with nothing having changed.
    //
    // Headers first, then files, each by path.  Path is the one key that is
    // unique per shard, already held, and the same from one launch to the next.
    // Headers lead because a header's declarations belong to its own shard and
    // an includer's copy of them can be a burst behind -- only one closed
    // includer is re-queued when a header changes, by design -- so a consumer
    // that scans shards in order should meet the authoritative one first.
    //
    // Header shards are published alongside file shards: a file's own shard no
    // longer carries what it `include`d, so the header's shard is the only place
    // those declarations live.
    auto& shards = input.shards;
    shards.reserve(shards_.files().size() + shards_.headers().size());
    const auto add = [&shards](const StoredShard& entry) {
        if (entry.index)
            shards.push_back(ProjectIndexSnapshot::Shard{
                .path = entry.path,
                .uri = entry.uri,
                .index = entry.index,
            });
    };
    for (const auto* entry : ShardStore::sorted_by_path(shards_.headers()))
        add(*entry);
    input.header_count = shards.size();
    for (const auto* entry : ShardStore::sorted_by_path(shards_.files()))
        add(*entry);
    return input;
}

std::shared_ptr<const ProjectIndexSnapshot>
Analyzer::build_project_index_snapshot(ProjectIndexPublishInput input) {
    // Every writer of either shard map records a patch or dirties the layout,
    // so a base with no patches is exactly what a rebuild would produce.
    if (input.base && input.patches.empty())
        return input.base;
    auto snapshot = std::make_shared<ProjectIndexSnapshot>();
    if (input.base) {
        // Every slot as the base had it, the replaced shards' indexes swapped
        // in: the order a full gather would produce, since no shard came, went
        // or moved.  Each run (headers, then files) is sorted by path.
        snapshot->shards = input.base->shards;
        snapshot->header_count = input.base->header_count;
        auto& shards = snapshot->shards;
        for (auto& patch : input.patches) {
            const auto run_begin = shards.begin() + (patch.header ? 0 : snapshot->header_count);
            const auto run_end =
                patch.header ? shards.begin() + snapshot->header_count : shards.end();
            auto it = std::lower_bound(run_begin, run_end, patch.shard.path,
                                       [](const ProjectIndexSnapshot::Shard& shard,
                                          const std::string& path) { return shard.path < path; });
            while (it != run_end && it->path == patch.shard.path && it->uri != patch.shard.uri)
                ++it;
            if (it == run_end || it->uri != patch.shard.uri)
                return nullptr; // the layout moved after all; the caller gathers again
            it->index = std::move(patch.shard.index);
        }
    } else {
        snapshot->shards = std::move(input.shards);
        snapshot->header_count = input.header_count;
    }

    for (size_t shard_slot = 0; shard_slot < snapshot->shards.size(); ++shard_slot) {
        const auto& shard = snapshot->shards[shard_slot];
        const auto& index = *shard.index;
        for (size_t i = 0; i < index.classes.size(); ++i)
            snapshot->class_slots[index.classes[i].name].emplace_back(shard_slot, i);
        // `pa::base_t`: the package-scoped spellings, under package_scoped_key().
        for (const auto& [key, i] : index.package_class_by_scoped_name)
            if (i < index.classes.size())
                snapshot->class_slots[key].emplace_back(shard_slot, i);
        if (!index.macros.empty())
            snapshot->macro_shard_slots.push_back(shard_slot);

        // Lightweight global module lookup.  First definition still wins here,
        // but it is no longer the whole answer: a name declared in more than
        // one file also records its other declarations, and the lookup picks
        // among them per querying file.  See
        // ProjectIndexSnapshot::find_module().
        for (size_t i = 0; i < index.modules.size(); ++i) {
            const auto& module = index.modules[i];
            ProjectIndexModuleRef ref{
                .shard = shard.index,
                .module_index = i,
                .shard_slot = shard_slot,
            };
            const auto [slot, inserted] = snapshot->module_by_name.try_emplace(module.name, ref);
            if (inserted)
                continue;
            if (snapshot->module_path(slot->second) == shard.path)
                continue; // the same file reached through both shard maps
            auto& candidates = snapshot->module_duplicates[module.name];
            if (candidates.empty())
                candidates.push_back(slot->second);
            candidates.push_back(std::move(ref));
        }
        for (const auto& skipped : index.skipped_modules)
            snapshot->skipped_module_paths[skipped.name].push_back(shard.path);
    }
    return snapshot;
}

void Analyzer::clear_project_index_snapshot_locked() const {
    project_index_snapshot_cache_.reset();
    ++project_index_snapshot_epoch_; // a publish building now must not install
    // The shards went with it: what comes is stored, or listed and unread.
    project_index_files_published_ = project_index_files_stored_;
}

void Analyzer::put_file_shard_locked(const std::string& uri, StoredShard shard) const {
    const auto path = shard.path;
    if (shards_.put_file(uri, std::move(shard)))
        note_shard_stored_locked(path);
}

void Analyzer::update_extra_cache_for_live_state_locked(std::shared_ptr<const DocumentState> state,
                                                        SyntaxIndex index) const {
    if (!state)
        return;

    const auto path_string = state->normalized_path;
    const auto uri = state->uri;

    // Only files explicitly listed in the design filelist participate in the
    // project index.  Random open buffers should not pollute project-wide
    // completion for the configured design.
    if (!extra_file_set_.contains(path_string))
        return;

    // Replacing the shard of an entry the snapshot already lists changes that
    // entry only -- this runs once per typing burst in a listed file -- so it
    // is patched like a state change instead of rebuilt (4-8 ms on OpenTitan).
    const auto* previous = shards_.file(uri);
    const bool same_entry = previous && previous->path == path_string;
    put_file_shard_locked(uri, StoredShard{
        .path = path_string,
        .uri = uri,
        .index = std::make_shared<SyntaxIndex>(std::move(index)),
    });
    if (same_entry && extra_file_snapshot_cache_) {
        extra_index_snapshot_cache_.reset();
        extra_file_snapshot_stale_.insert(uri);
    } else {
        invalidate_extra_snapshots_locked();
    }

    // The per-file shard changed, so the published merged project snapshot is
    // stale until the background indexer republishes it.  Publish asynchronously
    // instead of merging synchronously on the edit/open path; this preserves the
    // HPC-friendly rule that request/edit handlers do not rebuild whole-project
    // state inline.
    indexer_.request_publish();
}
