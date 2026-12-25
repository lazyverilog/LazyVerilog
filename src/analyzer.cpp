#include "analyzer.hpp"
#include "parse_inputs.hpp"
#include "lsp_position.hpp"
#include "cpu_budget.hpp"
#include "dynamic_file_index.hpp"
#include "formal_arguments.hpp"
#include "syntax_index_shared.hpp"
#include "string_utils.hpp"
#include "diagnostic_code.hpp"
#include "features/fix_slang.hpp"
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

constexpr unsigned kMaxBackgroundIndexThreads = 8;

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
/// SyntaxIndex::build() uses the source text for one thing — finding where a
/// module instantiation ends — and it splits that text by line.  Handing a
/// header's build the *including* file's text would resolve those line numbers
/// against the wrong file, so find the header's own buffer.  getAllBuffers() is
/// documented as not thread safe; this is safe only because every background
/// worker owns its SourceManager.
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

/// Fills SyntaxIndex::unlisted_names of @p index, the shard of the file at
/// @p uri whose whole text is @p text.
static void list_unlisted_names(SyntaxIndex& index, const std::string& uri, std::string_view text) {
    std::unordered_set<std::string_view> known;
    for (const auto& ref : index.references)
        if (const auto actual = index.source_uri(ref.file_id); actual.empty() || actual == uri)
            known.insert(ref.name);
    const auto* keywords = slang::parsing::LexerFacts::getKeywordTable(
        slang::parsing::LexerFacts::getDefaultKeywordVersion(slang::LanguageVersion::Default));
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    };
    std::vector<std::string> names;
    for (size_t at = 0; at < text.size();) {
        const char c = text[at];
        if (word(c)) {
            const auto start = at;
            while (at < text.size() && word(text[at]))
                ++at;
            const auto name = text.substr(start, at - start);
            if (!std::isdigit(static_cast<unsigned char>(c)) && c != '$' &&
                (start == 0 || (text[start - 1] != '`' && text[start - 1] != '\'')) &&
                (!keywords || !keywords->contains(name)) && known.insert(name).second)
                names.emplace_back(name);
        } else if (c == '"') {
            for (++at; at < text.size() && text[at] != '"' && text[at] != '\n'; ++at)
                at += text[at] == '\\' && at + 1 < text.size();
            ++at;
        } else if (text.compare(at, 2, "//") == 0) {
            at = std::min(text.find('\n', at), text.size());
        } else if (text.compare(at, 2, "/*") == 0) {
            const auto end = text.find("*/", at + 2);
            at = end == std::string_view::npos ? text.size() : end + 2;
        } else {
            ++at;
        }
    }
    std::ranges::sort(names);
    index.unlisted_names = std::move(names);
    index.lists_unlisted_names = true;
}

struct BuiltHeaderShard {
    std::string uri;
    std::shared_ptr<const SyntaxIndex> index;
    /// Built from a parse of the header by itself, so the shard is the
    /// authoritative record of its declarations — the condition for serving an
    /// includer its directives alone.  See standalone_header_uris_.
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
        // A restricted build indexes only this file's own declarations and
        // occurrences; whatever it `include`s becomes one shard per header,
        // built once per indexing burst by background_index_loop().
        state->index = SyntaxIndex::build(
            *state->tree, sm_source, IndexDepth::Declarations,
            restrict_index_to_own_file ? std::string_view(uri) : std::string_view{});
        state->index.include_dependencies = state->include_dependencies;
        list_unlisted_names(state->index, uri, sm_source);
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
            const bool buffer_stands_alone =
                std::none_of(open_header->parse_diagnostics.begin(),
                             open_header->parse_diagnostics.end(),
                             [](const ParseDiagInfo& diag) { return diag.severity == 1; });
            if (buffer_stands_alone) {
                // The same build the disk path does, over the buffer's own
                // tree: make_state() parsed it as a whole file, which is what
                // "the header on its own" means here too.
                auto index = SyntaxIndex::build(*open_header->tree,
                                                std::string_view(open_header->text),
                                                IndexDepth::Declarations,
                                                std::string_view(header_uri));
                index.include_dependencies = open_header->include_dependencies;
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
        const bool stands_alone =
            header_state && header_state->tree &&
            std::none_of(header_state->parse_diagnostics.begin(),
                         header_state->parse_diagnostics.end(),
                         [](const ParseDiagInfo& diag) { return diag.severity == 1; });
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
        built.push_back(BuiltHeaderShard{
            .uri = header_uri,
            .index = std::move(header_index),
            .stands_alone = stands_alone,
            .own_index = std::move(own_index),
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
        // No source text is passed: it feeds only the ';'-scan fallback for an
        // instantiation's end line, which one text cannot serve for many files,
        // and which syntax_end_line0() uses only when the parsed range has no
        // valid end.
        auto derived = SyntaxIndex::build(*includer.tree, {}, IndexDepth::Declarations)
                           .split_by_source_file(derived_uris);
        // Both lists were appended to in the loop above, so the nth shard that
        // did not stand alone is the nth entry of derived_uris.
        size_t next = 0;
        for (auto& shard : built) {
            if (shard.stands_alone)
                continue;
            auto& index = derived[next++];
            index.include_dependencies =
                collect_include_dependency_uris(*includer.source_manager, shard.uri);
            if (const auto text = header_source_text(*includer.source_manager, shard.uri);
                !text.empty())
                list_unlisted_names(index, shard.uri, text);
            shard.index = std::make_shared<SyntaxIndex>(std::move(index));
        }
    }
    return built;
}

Analyzer::~Analyzer() { stop(); }

void Analyzer::stop() {
    if (stopped_.exchange(true))
        return;

    // With no writer thread, the queue's only other drain point is the end of a
    // burst.  A process that goes away mid-burst would drop everything queued
    // since the last publish, which costs the next launch a reparse of exactly
    // the files this launch just did.  Write them out instead, before the stop
    // flag closes the queue.
    if (shard_writes_need_inline_drain())
        drain_shard_writes_inline();

    // Stopped first: it holds shared_ptrs into the shards the rest of teardown
    // is about to drop, and it takes map_mutex_ to check its generation.
    {
        std::lock_guard<std::mutex> lock(index_cache_write_mutex_);
        index_cache_writer_stop_ = true;
    }
    index_cache_write_cv_.notify_all();
    if (index_cache_writer_.joinable())
        index_cache_writer_.join();

    if (parse_worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(parse_mutex_);
            parse_stop_.store(true);
        }
        parse_cv_.notify_all();
        parse_worker_.join();
    }
    if (!background_indexers_.empty()) {
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            background_stop_.store(true);
        }
        background_cv_.notify_all();
        for (auto& worker : background_indexers_) {
            if (worker.joinable())
                worker.join();
        }
    }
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
        graph_generation = include_graph_generation_;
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
            if (const auto it = extra_cache_includers_.find(uri); it != extra_cache_includers_.end()) {
                for (const auto& includer_uri : it->second) {
                    const auto entry = extra_cache_.find(includer_uri);
                    if (includer_uri != uri && !docs_.contains(includer_uri) &&
                        entry != extra_cache_.end() && entry->second.path != normalized_current_path)
                        includers.push_back({{entry->second.path, nullptr, includer_uri}, {}});
                }
            }
        }
        // Only the ones this buffer includes: the set is project-wide, and
        // copying all of it per keystroke would grow with the design.
        for (const auto& dependency_uri : previous_dependencies) {
            if (standalone_header_uris_.contains(dependency_uri))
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
            if (const auto it = extra_cache_includers_.find(candidate.uri);
                it != extra_cache_includers_.end()) {
                for (const auto& outer_uri : it->second) {
                    const auto entry = extra_cache_.find(outer_uri);
                    if (outer_uri != candidate.uri && outer_uri != uri &&
                        !docs_.contains(outer_uri) && entry != extra_cache_.end() &&
                        entry->second.path != normalized_current_path)
                        candidate.outers.push_back({entry->second.path, nullptr, outer_uri});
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

void Analyzer::open(const std::string& uri, const std::string& text) {
    auto state = make_state(uri, text);

    const auto path_string = state->normalized_path;

    bool listed_extra_file = false;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        docs_[uri] = state;
        invalidate_open_file_snapshot_locked(uri);
        listed_extra_file = extra_file_set_.contains(path_string);
        parse_committed_cv_.notify_all();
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
        docs_[uri] = state;
        invalidate_open_file_snapshot_locked(uri);
        listed_extra_file = extra_file_set_.contains(path_string);
        parse_committed_cv_.notify_all();

        if (queue_include_dependents_locked(uri)) {
            ++background_generation_;
            start_background_indexer_locked();
            background_cv_.notify_all();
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
    if (const auto it = extra_cache_includers_.find(uri); it != extra_cache_includers_.end()) {
        for (const auto& includer_uri : it->second) {
            const auto entry = extra_cache_.find(includer_uri);
            if (includer_uri != uri && entry != extra_cache_.end() &&
                entry->second.path != normalized_path)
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
    if (const auto it = extra_cache_includers_.find(from); it != extra_cache_includers_.end()) {
        for (const auto& outer_uri : it->second) {
            if (outer_uri != from && outer_uri != header_uri && extra_cache_.contains(outer_uri))
                return true;
        }
    }
    return std::ranges::any_of(docs_, [&](const auto& open) {
        return open.second && open.first != from && open.first != header_uri &&
               open.second->include_dependency_set.contains(from);
    });
}

void Analyzer::note_open_include_graph_locked(const std::string& uri) const {
    const auto doc = docs_.find(uri);
    if (doc == docs_.end() || !doc->second) {
        if (open_include_graph_.erase(uri))
            ++include_graph_generation_;
        return;
    }
    auto& known = open_include_graph_[uri];
    if (known != doc->second->include_dependencies) {
        known = doc->second->include_dependencies;
        ++include_graph_generation_;
    }
}

void Analyzer::reparse_open_headers_missing_includer() {
    std::vector<std::shared_ptr<const DocumentState>> picked;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        // Once per include graph change, not per parse: a file nothing includes
        // is looked at again only when something could have started to.
        if (includer_scan_generation_ == include_graph_generation_)
            return;
        includer_scan_generation_ = include_graph_generation_;
        for (const auto& [uri, state] : docs_) {
            if (!state || (state->includer_macros &&
                           state->includer_graph_generation == include_graph_generation_))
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
        // that landed since that text was read.
        if (expected) {
            const auto it = docs_.find(uri);
            if (it == docs_.end() || it->second.get() != expected)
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
        docs_[uri] = state;
        latest_version_[uri] = version;
        semantic_diagnostics_.erase(uri);
        invalidate_open_file_snapshot_locked(uri);
    }
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_pending_[uri] = ParseJob{uri, std::move(state), version};
        // Not once stop() has joined it: an indexer stop() is still joining
        // can get here (a publish asks an open header to parse again), and a
        // worker started then is still joinable when the destructor runs.
        if (!parse_worker_.joinable() && !parse_stop_.load())
            parse_worker_ = std::thread([this] { parse_worker_loop(); });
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
        ParseJob job;
        bool have_job = false;
        bool notify_idle = false;
        {
            std::unique_lock<std::mutex> lock(parse_mutex_);
            const auto takeable = [&] {
                return parse_stop_.load() ||
                       (!parse_paused_.load() && !parse_pending_.empty());
            };
            const bool deferred = !deferred_shards.empty() || !deferred_dependents.empty();
            if (!deferred && !parse_idle_wanted_.load()) {
                parse_cv_.wait(lock, [&] { return takeable() || parse_idle_wanted_.load(); });
                // Woken only to time an idle period: the timed wait below does it.
                if (!takeable())
                    continue;
            } else if (deferred) {
                parse_cv_.wait_for(lock, kLiveShardIdleDelay, takeable);
            } else if (const auto idle_for = Clock::now() - last_work;
                       idle_for < kParseIdleNotifyDelay) {
                parse_cv_.wait_for(lock, kParseIdleNotifyDelay - idle_for, takeable);
            }
            if (parse_stop_.load())
                break;
            if (!parse_paused_.load() && !parse_pending_.empty()) {
                auto it = parse_pending_.begin();
                job = std::move(it->second);
                parse_pending_.erase(it);
                have_job = true;
            } else if (parse_pending_.empty() && !deferred) {
                notify_idle = parse_idle_wanted_.exchange(false);
            }
        }

        if (!have_job) {
            const bool deferred_work = !deferred_shards.empty() || !deferred_dependents.empty();
            // The queue stayed empty for kLiveShardIdleDelay, so the user has
            // stopped typing and the deferred shards are worth building.
            for (auto& [shard_uri, deferred] : deferred_shards) {
                const auto& [shard_state, listed] = deferred;
                if (!listed) {
                    get_dynamic_index(*shard_state);
                    continue;
                }
                auto index = get_dynamic_index(*shard_state);
                std::lock_guard<std::mutex> lock(map_mutex_);
                if (const auto it = docs_.find(shard_uri);
                    it != docs_.end() && it->second == shard_state)
                    update_extra_cache_for_live_state_locked(shard_state, std::move(index));
            }
            deferred_shards.clear();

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
            if (!deferred_dependents.empty()) {
                std::lock_guard<std::mutex> lock(map_mutex_);
                bool queued = false;
                for (const auto& dependent_uri : deferred_dependents) {
                    if (queue_include_dependents_locked(dependent_uri))
                        queued = true;
                }
                if (queued) {
                    ++background_generation_;
                    start_background_indexer_locked();
                    background_cv_.notify_all();
                }
                deferred_dependents.clear();
            }
            if (deferred_work)
                last_work = Clock::now();
            if (notify_idle && parse_idle_cb_)
                parse_idle_cb_();
            continue;
        }

        std::shared_ptr<DocumentState> state;
        try {
            state = make_state(job.uri, job.pending->text); // outside all locks
        } catch (...) {
            std::lock_guard<std::mutex> lock(map_mutex_);
            if (latest_version_.contains(job.uri))
                failed_version_[job.uri] = job.version;
            throw;
        }
        state->doc_version = job.version;
        // What a request waiting on this edit would have waited: queueing and
        // the worker's other jobs included, not just make_state().
        state->parse_time = Clock::now() - job.pending->enqueued_at;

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
        // exactly `job.pending->text`; it states the invariant the share relies
        // on.  Nothing has published this state yet, so the assignment needs no
        // synchronization of its own.
        if (state->text == job.pending->text)
            state->share_folding_cache_with(*job.pending);

        bool committed = false;
        bool listed_extra = false;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            auto it = latest_version_.find(job.uri);
            if (it != latest_version_.end() && it->second == job.version) {
                docs_[job.uri] = state;
                invalidate_open_file_snapshot_locked(job.uri);
                listed_extra = extra_file_set_.contains(state->normalized_path);

                committed = true;
                // Wake any handler parked in get_parsed_state() for this file.
                // Broadcast: several requests can be waiting on the same
                // notification's reparse.
                parse_committed_cv_.notify_all();
            }
            // else: stale, discard
        }

        if (committed) {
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
            deferred_shards[job.uri] = {state, listed_extra};
            deferred_dependents.insert(job.uri);
            if (parse_complete_cb_)
                parse_complete_cb_(job.uri);
            // This parse may be the includer of a header opened before it.
            reparse_open_headers_missing_includer();
        }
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
    open_parse_header_texts_.invalidate(
        normalize_filesystem_path(path_from_file_uri(uri)).string());
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        docs_.erase(uri);
        latest_version_.erase(uri);
        failed_version_.erase(uri);
        semantic_diagnostics_.erase(uri);
        invalidate_open_file_snapshot_locked(uri);
        // A closed document never gets its parse, so release anyone waiting on
        // one instead of making them sit out the timeout.
        parse_committed_cv_.notify_all();
        // If the closed file is also in the filelist cache, replace its live shard
        // with a disk-backed parse in the background.  Keeping this asynchronous is
        // important for large buffers: closing a split should not synchronously
        // parse an include-heavy RTL file on the UI path.
        if (const auto it = extra_cache_.find(uri); it != extra_cache_.end()) {
            queue_background_file_locked(it->second.path, /*front=*/false);
            start_background_indexer_locked();
            background_cv_.notify_all();
        }
    }
    {
        std::lock_guard<std::mutex> lock(parse_mutex_);
        parse_pending_.erase(uri);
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
        // extra_cache_ or publish a ProjectIndexSnapshot; :LintAll is a manual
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
        parse_committed_cv_.wait_for(lock, timeout, [&] {
            const auto latest = current();
            return !latest || latest->tree;
        });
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

static bool same_location(const Location& lhs, const Location& rhs) {
    return lhs.uri == rhs.uri && lhs.line == rhs.line && lhs.col == rhs.col;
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

static std::optional<Location>
find_module_definition(const SyntaxIndex& index, const std::string& uri, const std::string& name) {
    auto it = index.module_by_name.find(name);
    if (it == index.module_by_name.end() || it->second >= index.modules.size())
        return std::nullopt;

    const auto& module = index.modules[it->second];
    const auto actual_uri = index.source_uri(module.file_id);
    const int line = to_lsp_line(module.line);
    return Location{actual_uri.empty() ? uri : actual_uri, line, module.col, line,
                    module.col + lsp_column_width(module.name)};
}

static const ModuleEntry* find_module_entry(const SyntaxIndex& index, const std::string& name) {
    auto it = index.module_by_name.find(name);
    if (it == index.module_by_name.end() || it->second >= index.modules.size())
        return nullptr;
    return &index.modules[it->second];
}

static const PortEntry* find_port_entry(const ModuleEntry& module, const std::string& name) {
    auto it = module.port_by_name.find(name);
    if (it == module.port_by_name.end() || it->second >= module.ports.size())
        return nullptr;
    return &module.ports[it->second];
}

static Location location_from_token_actual_uri(const slang::SourceManager& sm,
                                               const std::string& fallback_uri,
                                               const slang::parsing::Token& token);

static std::optional<Location> find_port_definition(const SyntaxIndex& index,
                                                    const std::string& uri,
                                                    const std::string& module_name,
                                                    const std::string& port_name) {
    const auto* module = find_module_entry(index, module_name);
    if (!module)
        return std::nullopt;
    const auto* port = find_port_entry(*module, port_name);
    if (!port)
        return std::nullopt;

    const auto actual_uri = index.source_uri(port->file_id);
    const int line = to_lsp_line(port->line);
    return Location{actual_uri.empty() ? uri : actual_uri, line, port->col, line,
                    port->col + lsp_column_width(port->name)};
}

// Class name that `owner::alias` names, for a `typedef` declared inside a class.
//
// Keyed by owner rather than by bare alias name: `typedef_by_name` holds one
// entry per name, and in a UVM project every class declares its own `type_id`,
// so a bare lookup answers with whichever class was indexed first.
static std::optional<std::string> scoped_typedef_base_type(const SyntaxIndex& index,
                                                           const std::string& owner,
                                                           const std::string& alias) {
    if (owner.empty() || alias.empty())
        return std::nullopt;
    const auto it = index.package_type_by_scoped_name.find(package_scoped_key(owner, alias));
    if (it == index.package_type_by_scoped_name.end() || it->second >= index.typedefs.size())
        return std::nullopt;
    auto name = canonical_type_name_from_text(index.typedefs[it->second].resolved);
    if (name.empty())
        return std::nullopt;
    return name;
}

// Resolve `package_name::member` through the package-scoped lookup maps.
//
// Three O(1) map probes, no linear scan: this runs on the request path for every
// qualified identifier, and CLAUDE.md forbids whole-project walks there.
static std::optional<Location> find_package_member(const SyntaxIndex& index,
                                                   const std::string& uri,
                                                   const std::string& package_name,
                                                   const std::string& member_name) {
    if (package_name.empty() || member_name.empty())
        return std::nullopt;
    if (!index.package_names.count(package_name))
        return std::nullopt;

    const auto key = package_scoped_key(package_name, member_name);
    auto make_loc = [&](SourceFileID file_id, int line, int col) {
        const auto actual_uri = index.source_uri(file_id);
        const int lsp_line = to_lsp_line(line);
        return Location{actual_uri.empty() ? uri : actual_uri, lsp_line, col, lsp_line,
                        col + lsp_column_width(member_name)};
    };

    if (auto it = index.package_value_by_scoped_name.find(key);
        it != index.package_value_by_scoped_name.end() && it->second < index.values.size()) {
        const auto& value = index.values[it->second];
        return make_loc(value.file_id, value.line, value.col);
    }
    if (auto it = index.package_type_by_scoped_name.find(key);
        it != index.package_type_by_scoped_name.end() && it->second < index.typedefs.size()) {
        const auto& td = index.typedefs[it->second];
        return make_loc(td.file_id, td.line, td.col);
    }
    if (auto it = index.package_class_by_scoped_name.find(key);
        it != index.package_class_by_scoped_name.end() && it->second < index.classes.size()) {
        const auto& cls = index.classes[it->second];
        return make_loc(cls.file_id, cls.line, cls.col);
    }

    // Enum members live under their typedef entry rather than in the value
    // table, so `pkg::IDLE` needs this extra step.
    for (const auto& td : index.typedefs) {
        if (td.parent_scope != package_name)
            continue;
        for (const auto& member : td.enum_members) {
            if (member.name == member_name)
                return make_loc(member.file_id, member.line, member.col);
        }
    }

    return std::nullopt;
}

static std::optional<std::string> symbol_id_for_index_location(const SyntaxIndex& index,
                                                               const Location& loc,
                                                               bool allow_name_fallback = false) {
    auto acceptable = [&](const ReferenceEntry& ref) {
        return ref.symbol_id && (allow_name_fallback || !ref.symbol_debug.starts_with("name:"));
    };

    // Keep SyntaxIndex compact for initial project warm-up: the index owns only
    // the raw reference vector, not auxiliary location / SymbolID maps.  This
    // lookup is used only to recover the clicked definition's semantic-ish
    // SymbolID, so a linear scan is acceptable and restores the older memory /
    // startup-time tradeoff: startup is faster, references can spend more time.
    const int reference_line = loc.line + 1;
    const auto file_it = index.source_file_ids.find(loc.uri);
    const SourceFileID requested_file_id =
        file_it == index.source_file_ids.end() ? kInvalidSourceFileID : file_it->second;

    size_t best_index = index.references.size();
    for (size_t i = 0; i < index.references.size(); ++i) {
        const auto& ref = index.references[i];
        if (!acceptable(ref) || ref.line != reference_line || ref.col != loc.col)
            continue;

        // Invalid FileID entries historically meant "owning shard URI" and
        // matched by line/column only.  Preserve that behavior while preferring
        // exact file-id matches when a shard contains included headers.
        if (ref.file_id != kInvalidSourceFileID && ref.file_id != requested_file_id)
            continue;

        best_index = i;
        break;
    }

    if (best_index < index.references.size())
        return index.references[best_index].symbol_debug;
    return std::nullopt;
}

/// Whether @p loc is the variable a loop header declares: `for (genvar i ...)`,
/// `for (int i ...)` or a `foreach` index.  Each one is scoped to its own loop,
/// but the index records an inline genvar as a module value, so every
/// same-named identifier in the module shares its SymbolID.
static bool declares_loop_variable(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                                   const Location& loc) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        const Location& loc;
        bool found{false};

        Visitor(const slang::SourceManager& sm, const std::string& uri, const Location& loc)
            : sm(sm), uri(uri), loc(loc) {}

        void check(const slang::parsing::Token& name) {
            if (found || !name)
                return;
            const auto at = location_from_token_actual_uri(sm, uri, name);
            found = at.uri == loc.uri && at.line == loc.line && at.col == loc.col;
        }

        void handle(const slang::syntax::LoopGenerateSyntax& node) {
            if (node.genvar)
                check(node.identifier);
            visitDefault(node);
        }
        void handle(const slang::syntax::ForVariableDeclarationSyntax& node) {
            if (node.declarator)
                check(node.declarator->name);
            visitDefault(node);
        }
        void handle(const slang::syntax::ForeachLoopListSyntax& node) {
            for (const auto* item : node.loopVariables)
                if (const auto* var = item ? item->as_if<slang::syntax::IdentifierNameSyntax>()
                                           : nullptr)
                    check(var->identifier);
            visitDefault(node);
        }
    } visitor(tree.sourceManager(), uri, loc);
    tree.root().visit(visitor);
    return visitor.found;
}

static std::optional<Location>
find_module_definition_in_tree(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                               const std::string& name) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        const std::string& name;
        std::optional<Location> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri, const std::string& name)
            : sm(sm), uri(uri), name(name) {}

        void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
            if (result)
                return;
            if (node.header->name.valueText() == name)
                result = location_from_token_actual_uri(sm, uri, node.header->name);
            if (!result)
                visitDefault(node);
        }
    };

    Visitor visitor(tree.sourceManager(), uri, name);
    tree.root().visit(visitor);
    return visitor.result;
}

static std::optional<Location>
find_port_definition_in_tree(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                             const std::string& module_name, const std::string& port_name) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        const std::string& module_name;
        const std::string& port_name;
        bool in_target_module{false};
        std::optional<Location> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri,
                const std::string& module_name, const std::string& port_name)
            : sm(sm), uri(uri), module_name(module_name), port_name(port_name) {}

        void maybe_set(const slang::parsing::Token& token) {
            if (!result && token && token.valueText() == port_name)
                result = location_from_token_actual_uri(sm, uri, token);
        }

        void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
            if (result)
                return;
            const bool was = in_target_module;
            in_target_module = node.header->name.valueText() == module_name;
            if (in_target_module)
                visitDefault(node);
            in_target_module = was;
        }

        void handle(const slang::syntax::ImplicitAnsiPortSyntax& node) {
            if (in_target_module && node.declarator)
                maybe_set(node.declarator->name);
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::ExplicitAnsiPortSyntax& node) {
            if (in_target_module)
                maybe_set(node.name);
            if (!result)
                visitDefault(node);
        }

        void handle(const slang::syntax::PortDeclarationSyntax& node) {
            if (!in_target_module)
                return;
            for (const auto* declarator : node.declarators) {
                if (declarator)
                    maybe_set(declarator->name);
                if (result)
                    return;
            }
            visitDefault(node);
        }

        // `.WIDTH(16)` in an instantiation names a parameter of the child's
        // `#(...)` list.  DefinitionTargetKind::NamedParameter resolves through
        // this same walker, so without a handler here it only ever matched
        // ports and a same-file parameter resolved to nothing at all.
        //
        // Deliberately scoped to ParameterPortListSyntax rather than to
        // ParameterDeclarationSyntax at large: a body `localparam` is a
        // ParameterDeclarationStatementSyntax and never reaches here, so it
        // cannot be claimed by a `#(...)` override that merely shares its name.
        void handle(const slang::syntax::ParameterPortListSyntax& node) {
            if (!in_target_module)
                return;
            for (const auto* declaration : node.declarations) {
                if (!declaration)
                    continue;
                if (const auto* value =
                        declaration->as_if<slang::syntax::ParameterDeclarationSyntax>()) {
                    for (const auto* declarator : value->declarators) {
                        if (declarator)
                            maybe_set(declarator->name);
                        if (result)
                            return;
                    }
                } else if (const auto* type_param =
                               declaration
                                   ->as_if<slang::syntax::TypeParameterDeclarationSyntax>()) {
                    // `parameter type T = logic [7:0]` is overridden by name the
                    // same way a value parameter is.
                    for (const auto* declarator : type_param->declarators) {
                        if (declarator)
                            maybe_set(declarator->name);
                        if (result)
                            return;
                    }
                }
            }
        }
    };

    Visitor visitor(tree.sourceManager(), uri, module_name, port_name);
    tree.root().visit(visitor);
    return visitor.result;
}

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

static std::optional<Location> find_macro_definition(const slang::syntax::SyntaxTree& tree,
                                                     const std::string& uri,
                                                     const std::string& name) {
    if (const auto* macro = find_macro_define(tree, name))
        return location_from_token_actual_uri(tree.sourceManager(), uri, macro->name);
    return std::nullopt;
}

static SymbolInfo macro_info(const slang::SourceManager& sm, const std::string& uri,
                             const slang::syntax::DefineDirectiveSyntax& macro) {
    const auto body = macro_body_text(macro);
    auto loc = location_from_token_actual_uri(sm, uri, macro.name);
    return SymbolInfo{.name = std::string(macro.name.valueText()),
                      .kind = "macro",
                      .detail = body.empty() ? "(empty)" : body,
                      .line = loc.line,
                      .col = loc.col};
}

static std::optional<SymbolInfo> find_macro_info(const slang::syntax::SyntaxTree& tree,
                                                 const std::string& uri, const std::string& name) {
    if (const auto* macro = find_macro_define(tree, name))
        return macro_info(tree.sourceManager(), uri, *macro);
    return std::nullopt;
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

/// `` `define `` of @p name recorded in a shard: the closed-file half of
/// find_macro_definition() / find_macro_info(), which need a live tree.
static const MacroEntry* find_macro_entry(const SyntaxIndex& index, const std::string& name) {
    for (const auto& mac : index.macros) {
        if (mac.name == name && mac.line > 0)
            return &mac;
    }
    return nullptr;
}

static std::optional<Location> find_macro_definition(const SyntaxIndex& index,
                                                     const std::string& uri,
                                                     const std::string& name) {
    const auto* mac = find_macro_entry(index, name);
    if (!mac)
        return std::nullopt;
    const auto actual_uri = index.source_uri(mac->file_id);
    const int line = to_lsp_line(mac->line);
    return Location{actual_uri.empty() ? uri : actual_uri, line, mac->col, line,
                    mac->col + lsp_column_width(mac->name)};
}

static std::optional<SymbolInfo> find_macro_info(const SyntaxIndex& index, const std::string& uri,
                                                 const std::string& name) {
    const auto loc = find_macro_definition(index, uri, name);
    if (!loc)
        return std::nullopt;
    const auto& body = find_macro_entry(index, name)->body;
    return SymbolInfo{.name = name,
                      .kind = "macro",
                      .detail = body.empty() ? "(empty)" : body,
                      .line = loc->line,
                      .col = loc->col};
}

static std::optional<Location>
find_subroutine_argument_definition(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                                    const std::string& subroutine_name,
                                    const std::string& argument_name) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        const std::string& subroutine_name;
        const std::string& argument_name;
        std::optional<Location> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri,
                const std::string& subroutine_name, const std::string& argument_name)
            : sm(sm), uri(uri), subroutine_name(subroutine_name), argument_name(argument_name) {}

        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            const auto* identifier =
                node.prototype->name->as_if<slang::syntax::IdentifierNameSyntax>();
            if (!identifier || identifier->identifier.valueText() != subroutine_name)
                return;

            if (!node.prototype->portList)
                return;

            for (const auto* port_base : node.prototype->portList->ports) {
                const auto* port =
                    port_base ? port_base->as_if<slang::syntax::FunctionPortSyntax>() : nullptr;
                if (!port)
                    continue;
                const auto& token = port->declarator->name;
                if (token.valueText() == argument_name) {
                    result = location_from_token_actual_uri(sm, uri, token);
                    return;
                }
            }
        }
    };

    Visitor visitor(tree.sourceManager(), uri, subroutine_name, argument_name);
    tree.root().visit(visitor);
    return visitor.result;
}

/// A declaration spelled like the identifier being resolved, with what the walk
/// knew about its surroundings: everything choose_generic_definition() weighs
/// except the cursor, so one walk serves every cursor of a references request.
struct GenericDeclarationCandidate {
    Location location;
    // Module and class names, typedef types: visible wherever their scope is.
    bool scope_sensitive{true};
    std::string module_name;
    std::string package_name;
    std::string class_name;
    // Innermost lexical scope, in one-based lines; zero means no restriction.
    std::pair<int, int> innermost_scope{0, 0};
    // Enclosing scopes that really restrict visibility, i.e. how deeply
    // shadowed the declaration is.
    int depth{0};
    // Subroutine bodies around the declaration.  Their formals and locals are
    // visible only to a cursor inside every one of them.
    std::vector<std::pair<int, int>> subroutine_bodies;
};

/// The declaration a use at @p use_line_one_based of @p name means, among
/// @p candidates in walk order.
///
/// @p preferred_class is the innermost class the cursor sits in.  A class
/// member is visible unqualified only inside its own class (and the classes
/// extending it, which the caller resolves separately), so the same-class
/// declaration answers over every other one; a generated register model
/// declares the same `sample` in a hundred classes.
// Whether @p sym_name of package @p package is visible at the cursor: inside
// that package, or imported by an import in scope (same module, at or before
// the use).  Callers pass only the asking file's imports in effect at the use
// (imports_in_effect_at()): a line alone cannot tell apart units sharing one.
static bool package_member_visible(std::string_view package, std::string_view sym_name,
                                   std::string_view preferred_module,
                                   std::string_view preferred_package,
                                   const std::vector<ImportEntry>& visible_imports,
                                   int use_line_one_based) {
    if (preferred_package == package)
        return true;
    for (const auto& imp : visible_imports) {
        if (imp.package_name != package)
            continue;
        // An import that knows its end is placed by its position range;
        // preferred_module may name a nested scope rather than its design unit.
        if (!imp.parent_scope.empty() && imp.end_line == 0 && imp.parent_scope != preferred_module)
            continue;
        if (imp.start_line > 0 && use_line_one_based < imp.start_line)
            continue;
        if (imp.end_line > 0 && use_line_one_based > imp.end_line)
            continue;
        if (imp.wildcard || imp.symbol_name == sym_name)
            return true;
    }
    return false;
}

struct GenericDefinition {
    std::optional<Location> best;
    // Set when `best` is a member of this class and the use is not in its body:
    // only a class that extends it, or one nested in it, sees that member.
    std::string member_of;
    // The best one that is no such member.
    std::optional<Location> outside;
};

static GenericDefinition
choose_generic_definition(const std::vector<GenericDeclarationCandidate>& candidates,
                          const std::string& name, const std::string& preferred_module,
                          const std::string& preferred_package,
                          const std::string& preferred_class,
                          const std::vector<ImportEntry>& visible_imports,
                          int use_line_one_based) {
    const auto package_member_visible = [&](std::string_view package_name) {
        if (package_name.empty())
            return true;

        // A symbol declared inside a package is visible without an import only
        // while resolving another identifier from that same package body.  It is
        // not injected into modules that merely `include the package text:
        //
        //   `include "params.svh"       // contains: package cpu_pkg; task add_number; ...
        //   module memory_top;
        //       add_number();           // must not jump to cpu_pkg::add_number
        //   endmodule
        //
        // SystemVerilog package members are reached by qualification
        // (cpu_pkg::add_number) or import (cpu_pkg::* / cpu_pkg::add_number).
        return ::package_member_visible(package_name, name, preferred_module, preferred_package,
                                        visible_imports, use_line_one_based);
    };

    const auto contains_use = [&](std::pair<int, int> scope) {
        const auto [start_line, end_line] = scope;
        if (start_line > 0 && use_line_one_based < start_line)
            return false;
        if (end_line > 0 && use_line_one_based > end_line)
            return false;
        return true;
    };

    // The best of the candidates, without other classes' members on demand.
    const auto best = [&](bool with_members, std::string* member_of) {
        std::optional<Location> first_result;
        std::optional<Location> scoped_result;
        std::optional<Location> class_result;
        std::string first_owner;
        std::string scoped_owner;
        // A declaration inside a generate block shadows a module-level one of the
        // same name, and the module-level declaration is visited first, so "first
        // match wins" would answer with the shadowed signal.
        int first_result_depth{-1};
        int scoped_result_depth{-1};
        int class_result_depth{-1};

        for (const auto& candidate : candidates) {
            if (!std::all_of(candidate.subroutine_bodies.begin(), candidate.subroutine_bodies.end(),
                             contains_use))
                continue;
            if (!package_member_visible(candidate.package_name))
                continue;
            // A declaration inside a block or loop header is only visible to uses
            // lexically inside that same block:
            //
            //     for (int i = 0; i < 10; i++) begin ... end
            //     for (int i = 0; i < 10; i++) begin o_data[i] = 1; end
            //                                               ^ the second `i`, not the first
            if (candidate.scope_sensitive && !contains_use(candidate.innermost_scope))
                continue;

            // A formal or a local is seen by the uses in its body, checked above.
            const bool member = !candidate.class_name.empty() &&
                                candidate.class_name != preferred_class &&
                                candidate.subroutine_bodies.empty();
            if (member && !with_members)
                continue;
            const auto& loc = candidate.location;
            const int depth = candidate.scope_sensitive ? candidate.depth : 0;
            if (!first_result || depth > first_result_depth) {
                first_result = loc;
                first_owner = member ? candidate.class_name : std::string{};
                first_result_depth = depth;
            }
            if (candidate.scope_sensitive && !preferred_module.empty() &&
                candidate.module_name == preferred_module &&
                (!scoped_result || depth > scoped_result_depth)) {
                scoped_result = loc;
                scoped_owner = member ? candidate.class_name : std::string{};
                scoped_result_depth = depth;
            }
            if (candidate.scope_sensitive && !preferred_class.empty() &&
                candidate.class_name == preferred_class &&
                (!class_result || depth > class_result_depth)) {
                class_result = loc;
                class_result_depth = depth;
            }
        }
        if (class_result)
            return class_result;
        if (member_of)
            *member_of = scoped_result ? std::move(scoped_owner) : std::move(first_owner);
        return scoped_result ? scoped_result : first_result;
    };
    GenericDefinition found;
    found.best = best(true, &found.member_of);
    found.outside = found.member_of.empty() ? found.best : best(false, nullptr);
    return found;
}

/// Every declaration of @p name in the tree, for choose_generic_definition().
struct GenericDefinitionVisitor : public slang::syntax::SyntaxVisitor<GenericDefinitionVisitor> {
    const slang::SourceManager& sm;
    const std::string& uri;
    const std::string& name;
    std::string current_module;
    std::string current_package;
    std::string current_class;
    int aggregate_type_depth{0};
    std::vector<std::pair<int, int>> subroutine_bodies;
    std::vector<GenericDeclarationCandidate> candidates;

    GenericDefinitionVisitor(const slang::SourceManager& sm, const std::string& uri,
                             const std::string& name)
        : sm(sm), uri(uri), name(name) {}

    // Lexical declaration scopes (begin/end blocks, loop headers) that enclose
    // the declarations being visited.  A pair of zero lines means "no lexical
    // restriction" — used for scopes that live in another file, where the
    // cursor's line number is not comparable.
    std::vector<std::pair<int, int>> scope_stack;

    void push_scope(slang::SourceRange range) {
        if (!range.start().valid() || !range.end().valid() ||
            uri_from_source_location(sm, range.start()) != uri) {
            scope_stack.emplace_back(0, 0);
            return;
        }
        scope_stack.emplace_back((int)sm.getFileLineNumber(range.start()),
                                 (int)sm.getFileLineNumber(range.end()));
    }

    int scope_depth() const {
        int depth = 0;
        for (const auto& [start_line, end_line] : scope_stack)
            if (start_line > 0 || end_line > 0)
                ++depth;
        return depth;
    }

    void maybe_set(slang::parsing::Token token, bool scope_sensitive = true) {
        if (!token || token.valueText() != name)
            return;
        candidates.push_back(GenericDeclarationCandidate{
            .location = location_from_token_actual_uri(sm, uri, token),
            .scope_sensitive = scope_sensitive,
            .module_name = current_module,
            .package_name = current_package,
            .class_name = current_class,
            .innermost_scope = scope_stack.empty() ? std::pair<int, int>{0, 0} : scope_stack.back(),
            .depth = scope_depth(),
            .subroutine_bodies = subroutine_bodies,
        });
    }

    void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
        maybe_set(node.header->name, false);

        auto previous_module = current_module;
        auto previous_package = current_package;
        const bool is_package = node.kind == slang::syntax::SyntaxKind::PackageDeclaration;
        current_module = std::string(node.header->name.valueText());
        if (is_package)
            current_package = current_module;
        visitDefault(node);
        current_module = std::move(previous_module);
        current_package = std::move(previous_package);
    }

    void handle(const slang::syntax::ClassDeclarationSyntax& node) {
        // Class names are ordinary type identifiers at use sites:
        //
        //     packet_cfg cfg;
        //     ^^^^^^^^^^ should jump to: class packet_cfg;
        //
        // The token fallback in definition_target_at() can identify the use
        // token, but the definition search still needs to expose the class
        // declaration name as a generic definition candidate.
        maybe_set(node.name, false);
        auto previous_class = std::move(current_class);
        current_class = std::string(node.name.valueText());
        visitDefault(node);
        current_class = std::move(previous_class);
    }

    // An embedded covergroup declares a member of the class, named like the
    // group, and its `with function sample(...)` is the group's own method:
    // visible inside the group only, never as the class's `sample`.
    void handle(const slang::syntax::ClockingDeclarationSyntax& node) {
        maybe_set(node.blockName);
        visitDefault(node);
    }

    void handle(const slang::syntax::CovergroupDeclarationSyntax& node) {
        maybe_set(node.name);
        push_scope(node.sourceRange());
        if (const auto* with = node.event
                                   ? node.event->as_if<slang::syntax::WithFunctionSampleSyntax>()
                                   : nullptr)
            maybe_set(with->sample);
        visitDefault(node);
        scope_stack.pop_back();
    }

    void handle(const slang::syntax::ImplicitAnsiPortSyntax& node) {
        maybe_set(node.declarator->name);
    }

    void handle(const slang::syntax::ExplicitAnsiPortSyntax& node) { maybe_set(node.name); }

    void handle(const slang::syntax::StructUnionTypeSyntax& node) {
        // Fields declared inside a struct / union are not visible as ordinary
        // unqualified identifiers in the surrounding module or package scope.
        //
        // Example:
        //
        //     typedef struct packed {
        //         logic valid;      // field, only reachable as obj.valid
        //     } fifo_entry_t;
        //     logic valid;          // module variable
        //     assign valid = entry.valid;
        //
        // A blanket DeclaratorSyntax handler used to treat both `valid`
        // declarations as scoped module definitions because included header
        // text is parsed under the including module.  Since the field appears
        // first, go-to-definition on the LHS `valid` jumped to the aggregate
        // field.  Keep aggregate fields out of the generic lookup path; member
        // access (`entry.valid`) is resolved by the dedicated ClassMember path
        // via find_typedef_field_definition().
        ++aggregate_type_depth;
        visitDefault(node);
        --aggregate_type_depth;
    }

    void handle(const slang::syntax::DeclaratorSyntax& node) {
        if (aggregate_type_depth > 0)
            return;
        maybe_set(node.name);
    }

    // A genvar is declared through an IdentifierNameSyntax list, not a
    // DeclaratorSyntax, so the handler above never sees it and the name
    // resolved to nothing at all -- taking references and rename down with it,
    // since both start from the definition.
    void handle(const slang::syntax::GenvarDeclarationSyntax& node) {
        for (const auto* ident : node.identifiers)
            if (ident)
                maybe_set(ident->identifier);
    }

    // The inline form `for (genvar i = 0; ...)` declares `i` on the loop header
    // itself, scoped to that loop like `for (int i ...)`; the separate-declaration
    // form leaves `genvar` empty and is covered by the handler above.
    void handle(const slang::syntax::LoopGenerateSyntax& node) {
        if (!node.genvar) {
            visitDefault(node);
            return;
        }
        push_scope(node.sourceRange());
        maybe_set(node.identifier);
        visitDefault(node);
        scope_stack.pop_back();
    }

    // `parameter type data_t = logic [7:0]` declares `data_t` through a
    // TypeAssignmentSyntax, not a DeclaratorSyntax, so the handler above never
    // sees it.  Like a module or class name it is a type identifier at its use
    // sites, so it is not scope-sensitive.
    void handle(const slang::syntax::TypeAssignmentSyntax& node) { maybe_set(node.name, false); }

    // `extern function void bump(int amount);` is a declaration in its own
    // right; without it the cursor on a prototype name resolves to nothing, and
    // references/rename — which both start from the definition — return empty.
    void handle(const slang::syntax::ClassMethodPrototypeSyntax& node) {
        if (node.prototype && node.prototype->name)
            if (const auto* identifier =
                    node.prototype->name->as_if<slang::syntax::IdentifierNameSyntax>())
                maybe_set(identifier->identifier, false);
        // Its formals are scoped to the prototype, as a body's are to the body;
        // left at class depth they read as same-named fields.
        const auto range = node.sourceRange();
        if (!range.start().valid() || !range.end().valid() ||
            uri_from_source_location(sm, range.start()) != uri)
            return;
        subroutine_bodies.emplace_back((int)sm.getFileLineNumber(range.start()),
                                       (int)sm.getFileLineNumber(range.end()));
        push_scope(range);
        visitDefault(node);
        scope_stack.pop_back();
        subroutine_bodies.pop_back();
    }

    void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
        if (const auto* identifier =
                node.prototype->name->as_if<slang::syntax::IdentifierNameSyntax>())
            maybe_set(identifier->identifier);

        // Subroutine formals and locals are not visible as unqualified names in
        // the surrounding scope, and included subroutine text is parsed under
        // the including module, so descending unconditionally lets a formal
        // (e.g. `input i_data`) shadow a same-named module declaration.  Only
        // expose the body's declarations when the cursor is lexically inside
        // this subroutine.
        const auto range = node.sourceRange();
        if (!range.start().valid() || !range.end().valid())
            return;
        if (uri_from_source_location(sm, range.start()) != uri)
            return;
        subroutine_bodies.emplace_back((int)sm.getFileLineNumber(range.start()),
                                       (int)sm.getFileLineNumber(range.end()));

        // A subroutine body is a scope in exactly the way a begin/end block is:
        //
        //     logic [7:0] count;                                     // module
        //     function automatic f(input logic [7:0] count);         // shadows it
        //         tmp = count + 1;                                   // means the formal
        //
        // Without pushing a scope here, formals and locals are recorded at the
        // same depth as module declarations, the module one is visited first,
        // and `depth > first_result_depth` then refuses to replace it.
        push_scope(range);
        visitDefault(node);
        scope_stack.pop_back();
        subroutine_bodies.pop_back();
    }

    void handle(const slang::syntax::TypedefDeclarationSyntax& node) {
        maybe_set(node.name);
        visitDefault(node);
    }

    void handle(const slang::syntax::BlockStatementSyntax& node) {
        push_scope(node.sourceRange());
        visitDefault(node);
        scope_stack.pop_back();
    }

    void handle(const slang::syntax::ForLoopStatementSyntax& node) {
        push_scope(node.sourceRange());
        visitDefault(node);
        scope_stack.pop_back();
    }

    void handle(const slang::syntax::ForeachLoopStatementSyntax& node) {
        push_scope(node.sourceRange());
        visitDefault(node);
        scope_stack.pop_back();
    }

    // A generate block owns its declarations exactly the way a begin/end block
    // does: `logic [7:0] dout;` inside `for ... begin : g_lanes` is a different
    // signal from a module-level `dout`.
    void handle(const slang::syntax::GenerateBlockSyntax& node) {
        push_scope(node.sourceRange());
        visitDefault(node);
        scope_stack.pop_back();
    }
};

// Index-based generic definition lookup.  Replaces the full AST walk for
// extra-file searches so closed project files are also searched and open
// files no longer pay a per-request AST traversal cost.
static std::optional<Location> find_generic_definition_from_index(
    const SyntaxIndex& index, const std::string& uri, const std::string& name,
    const std::string& preferred_module, const std::string& preferred_package,
    const std::vector<ImportEntry>& visible_imports, int use_line_one_based) {

    // Returns true when a symbol declared inside `parent_scope` (a package) is
    // reachable at the cursor position given the current file's import list.
    auto pkg_visible = [&](std::string_view parent_scope, std::string_view sym_name) -> bool {
        if (parent_scope.empty() || !index.package_names.count(std::string(parent_scope)))
            return true; // not in a package — module/interface scope, always visible
        return package_member_visible(parent_scope, sym_name, preferred_module, preferred_package,
                                      visible_imports, use_line_one_based);
    };

    auto make_loc = [&](SourceFileID file_id, int line, int col) -> Location {
        const auto actual_uri = index.source_uri(file_id);
        const int lsp_line = to_lsp_line(line);
        return Location{actual_uri.empty() ? uri : actual_uri, lsp_line, col, lsp_line,
                        col + lsp_column_width(name)};
    };

    // Modules and packages — scope-insensitive, always visible (mirrors
    // GenericDefinitionVisitor::handle(ModuleDeclarationSyntax) with scope_sensitive=false).
    if (auto it = index.module_by_name.find(name); it != index.module_by_name.end() &&
                                                    it->second < index.modules.size())
        return make_loc(index.modules[it->second].file_id, index.modules[it->second].line,
                        index.modules[it->second].col);

    // Classes — scope-insensitive (mirrors handle(ClassDeclarationSyntax) scope_sensitive=false).
    if (auto it = index.class_by_name.find(name); it != index.class_by_name.end() &&
                                                   it->second < index.classes.size())
        return make_loc(index.classes[it->second].file_id, index.classes[it->second].line,
                        index.classes[it->second].col);

    // Typedefs — O(1) lookup with package visibility check.
    if (auto it = index.typedef_by_name.find(name); it != index.typedef_by_name.end() &&
                                                     it->second < index.typedefs.size()) {
        const auto& td = index.typedefs[it->second];
        if (pkg_visible(td.parent_scope, name))
            return make_loc(td.file_id, td.line, td.col);
    }

    // Enum members are ordinary named constants at use sites.  They live under
    // their typedef entry in SyntaxIndex rather than in the flat value table.
    for (const auto& td : index.typedefs) {
        if (!pkg_visible(td.parent_scope, name))
            continue;
        for (const auto& member : td.enum_members) {
            if (member.name == name)
                return make_loc(member.file_id, member.line, member.col);
        }
    }

    // Returns false for a symbol that belongs to some *other* module's scope.
    //
    // A parameter, port, or variable declared in module `foo` is not visible
    // inside module `bar`; reaching it requires hierarchical or port
    // connection, not a bare identifier.  Without this check an unresolvable
    // name in the current file silently resolves to any same-named declaration
    // in any project file — e.g. `logic [DEPTH-1:0]` in a module with no DEPTH
    // jumping into an unrelated module's `#(parameter int DEPTH = 16)`.
    //
    // An empty parent_scope is compilation-unit scope and stays visible, as do
    // package members, which pkg_visible() gates on imports instead.
    auto module_scope_visible = [&](std::string_view parent_scope) -> bool {
        if (parent_scope.empty() || parent_scope == preferred_module)
            return true;
        const std::string scope(parent_scope);
        if (index.package_names.count(scope))
            return true; // package member — pkg_visible() owns this decision
        return !index.module_by_name.count(scope);
    };

    // Values: variables, nets, functions, tasks, parameters, ports.
    // Linear scan but over a flat POD-like vector — far cheaper than an AST
    // visitor walk.  Prefer a scoped hit (same module as cursor) over a generic
    // first hit to mirror GenericDefinitionVisitor's scoped_result priority.
    std::optional<Location> first_hit;
    std::optional<Location> scoped_hit;
    for (const auto& v : index.values) {
        if (v.name != name)
            continue;
        if (!pkg_visible(v.parent_scope, name))
            continue;
        if (!module_scope_visible(v.parent_scope))
            continue;
        auto loc = make_loc(v.file_id, v.line, v.col);
        if (!first_hit)
            first_hit = loc;
        if (!preferred_module.empty() && v.parent_scope == preferred_module && !scoped_hit)
            scoped_hit = loc;
    }
    return scoped_hit ? scoped_hit : first_hit;
}

static std::vector<GenericDeclarationCandidate>
generic_declarations(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                     const std::string& name) {
    GenericDefinitionVisitor visitor(tree.sourceManager(), uri, name);
    tree.root().visit(visitor);
    return std::move(visitor.candidates);
}

static GenericDefinition find_generic_definition(const slang::syntax::SyntaxTree& tree,
                                                       const std::string& uri,
                                                       const std::string& name,
                                                       const std::string& preferred_module,
                                                       const std::string& preferred_package,
                                                       const std::string& preferred_class,
                                                       const std::vector<ImportEntry>& visible_imports,
                                                       int use_line_one_based) {
    return choose_generic_definition(generic_declarations(tree, uri, name), name,
                                     preferred_module, preferred_package, preferred_class,
                                     visible_imports, use_line_one_based);
}

static std::optional<std::string> class_type_for_object_reference(const SyntaxIndex& index,
                                                                  std::string_view module_name,
                                                                  std::string_view object_name,
                                                                  int use_line_one_based) {
    if (module_name.empty() || object_name.empty())
        return std::nullopt;

    std::optional<std::string> result;
    for (const auto& value : index.values) {
        if (value.parent_scope != module_name || value.name != object_name ||
            !is_module_value_kind(value.kind))
            continue;

        // Block-local values carry a lexical visibility range.  Module-level
        // values have a zero range and are visible throughout the module.  If
        // multiple declarations with the same name are visible, prefer the
        // later one because it is the innermost/latest declaration encountered
        // by the structural index walk.
        if (value.scope_start_line > 0 && use_line_one_based < value.scope_start_line)
            continue;
        if (value.scope_end_line > 0 && use_line_one_based > value.scope_end_line)
            continue;

        const auto type = canonical_type_name_from_text(value.type);
        if (!type.empty())
            result = type;
    }
    return result;
}

/// Declared type of `object_name`, exactly as written.
///
/// class_type_for_object_reference() canonicalises to the trailing identifier,
/// which is right for `pkg::packet_t` but wrong for an interface port: the type
/// text is `AXI_BUS.Slave`, whose trailing identifier is the modport.
static std::optional<std::string> declared_type_text_for_object_reference(
    const SyntaxIndex& index, std::string_view module_name, std::string_view object_name,
    int use_line_one_based) {
    if (module_name.empty() || object_name.empty())
        return std::nullopt;

    std::optional<std::string> result;
    for (const auto& value : index.values) {
        if (value.parent_scope != module_name || value.name != object_name ||
            !is_module_value_kind(value.kind))
            continue;
        if (value.scope_start_line > 0 && use_line_one_based < value.scope_start_line)
            continue;
        if (value.scope_end_line > 0 && use_line_one_based > value.scope_end_line)
            continue;
        if (!value.type.empty())
            result = value.type;
    }
    return result;
}

/// Interface half of a declared-type text: `AXI_BUS.Slave` -> `AXI_BUS`, and
/// `virtual bus_if #(.W_ADDR(8))` -> `bus_if`, so a virtual interface handle
/// reaches its members like the interface instance it points at.
static std::string interface_name_from_type_text(std::string_view type_text) {
    return base_type_identifier(type_text);
}

/// A signal, modport or parameter declared inside interface @p interface_name.
///
/// Everything needed is already in the shard — `interface_names` says which
/// modules are interfaces, `ModuleEntry::modports` carries each modport's
/// location, and the interface's signals are ordinary ports and values — so
/// this is lookup only, with no extra indexing work.
static std::optional<Location> find_interface_member_definition(const SyntaxIndex& index,
                                                                const std::string& uri,
                                                                std::string_view interface_name,
                                                                std::string_view member_name,
                                                                std::string_view clocking = {}) {
    if (interface_name.empty() || member_name.empty())
        return std::nullopt;
    if (!index.interface_names.contains(std::string(interface_name)))
        return std::nullopt;

    const auto it = index.module_by_name.find(std::string(interface_name));
    if (it == index.module_by_name.end() || it->second >= index.modules.size())
        return std::nullopt;
    const auto& iface = index.modules[it->second];

    const auto locate = [&](SourceFileID file_id, int line, int col, size_t name_size)
        -> std::optional<Location> {
        if (line <= 0)
            return std::nullopt;
        const auto actual_uri = index.source_uri(file_id);
        const int lsp_line = to_lsp_line(line);
        return Location{actual_uri.empty() ? uri : actual_uri, lsp_line, col, lsp_line,
                        col + (int)name_size};
    };

    if (!clocking.empty()) {
        const auto scope = std::string(interface_name) + "." + std::string(clocking);
        for (const auto& value : index.values) {
            if (value.kind == "clockvar" && value.parent_scope == scope && value.name == member_name)
                return locate(value.file_id, value.line, value.col, lsp_column_width(value.name));
        }
        return std::nullopt;
    }

    for (const auto& modport : iface.modports) {
        if (modport.name == member_name)
            return locate(modport.file_id, modport.line, modport.col, lsp_column_width(modport.name));
    }
    for (const auto& port : iface.ports) {
        if (port.name == member_name)
            return locate(port.file_id, port.line, port.col, lsp_column_width(port.name));
    }
    for (const auto& value : index.values) {
        if (value.parent_scope != interface_name || value.name != member_name)
            continue;
        return locate(value.file_id, value.line, value.col, lsp_column_width(value.name));
    }
    return std::nullopt;
}

/// Instantiation named @p instance_name inside @p module_name.
///
/// `u_leaf.state_q` resolves `state_q`, but a cursor on `u_leaf` itself is a
/// plain identifier that no declarator matches, so it used to resolve to
/// nothing.  InstanceEntry already records where the instance is written.
static std::optional<Location> find_instance_definition(const SyntaxIndex& index,
                                                        const std::string& uri,
                                                        std::string_view module_name,
                                                        std::string_view instance_name) {
    if (instance_name.empty())
        return std::nullopt;
    for (const auto& inst : index.instances) {
        if (inst.instance_name != instance_name)
            continue;
        if (!module_name.empty() && !inst.parent_module.empty() &&
            inst.parent_module != module_name)
            continue;
        if (inst.line <= 0)
            continue;
        const auto actual_uri = index.source_uri(inst.file_id);
        const int lsp_line = to_lsp_line(inst.line);
        // InstanceEntry keeps the instantiation line but no column for the name,
        // so anchor at the start of the line the instance is written on.
        return Location{actual_uri.empty() ? uri : actual_uri, lsp_line, 0, lsp_line, 0};
    }
    return std::nullopt;
}

/// Declaration of @p member_name inside the generate block labelled @p label.
///
/// `gen_stall_mem.rf_rd_a_hz` names a signal declared inside `begin :
/// gen_stall_mem`.  A generate label is not a value, so the receiver had no
/// type and the member lookup never started.  The block and the reference are
/// in the same file by construction, so this reads the current AST rather than
/// asking the index to carry a per-declaration block name.
static std::optional<Location> find_generate_block_member_in_tree(
    const slang::syntax::SyntaxTree& tree, const std::string& uri, std::string_view label,
    std::string_view member_name) {
    if (label.empty() || member_name.empty())
        return std::nullopt;

    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view label;
        std::string_view member_name;
        int depth{0};
        std::optional<Location> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri, std::string_view label,
                std::string_view member_name)
            : sm(sm), uri(uri), label(label), member_name(member_name) {}

        void handle(const slang::syntax::GenerateBlockSyntax& node) {
            const auto* name_clause = node.beginName ? node.beginName : node.endName;
            const bool matches = name_clause && name_clause->name.valueText() == label;
            if (matches)
                ++depth;
            visitDefault(node);
            if (matches)
                --depth;
        }

        void handle(const slang::syntax::DeclaratorSyntax& node) {
            if (result || depth == 0 || !node.name || node.name.valueText() != member_name)
                return;
            result = location_from_token_actual_uri(sm, uri, node.name);
        }
    };

    Visitor visitor(tree.sourceManager(), uri, label, member_name);
    tree.root().visit(visitor);
    return visitor.result;
}

struct CovergroupMember {
    bool group_found{false};
    std::optional<Location> member;
};

/// A covergroup a covergroup_declarations() walk found: the scope that embeds
/// it and its members that have a source name, in declaration order (the
/// with-function sample() first, then coverpoint and cross labels).
struct CovergroupDeclaration {
    std::string scope;
    std::vector<std::pair<std::string, Location>> members;
};

/// Every covergroup named @p group in the tree, whatever scope embeds it.
static std::vector<CovergroupDeclaration>
covergroup_declarations(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                        std::string_view group) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view group;
        std::string current_scope;
        std::vector<CovergroupDeclaration> groups;

        Visitor(const slang::SourceManager& sm, const std::string& uri, std::string_view group)
            : sm(sm), uri(uri), group(group) {}

        void enter(std::string name, const slang::syntax::SyntaxNode& node) {
            auto previous = std::exchange(current_scope, std::move(name));
            visitDefault(node);
            current_scope = std::move(previous);
        }

        void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
            enter(std::string(node.header->name.valueText()), node);
        }

        void handle(const slang::syntax::ClassDeclarationSyntax& node) {
            enter(std::string(node.name.valueText()), node);
        }

        void handle(const slang::syntax::CovergroupDeclarationSyntax& node) {
            if (node.name.valueText() != group)
                return;
            auto& found = groups.emplace_back(CovergroupDeclaration{current_scope, {}});
            const auto add = [&](slang::parsing::Token token) {
                if (token)
                    found.members.emplace_back(std::string(token.valueText()),
                                               location_from_token_actual_uri(sm, uri, token));
            };
            if (const auto* with = node.event
                                       ? node.event->as_if<slang::syntax::WithFunctionSampleSyntax>()
                                       : nullptr)
                add(with->sample);
            for (const auto* item : node.members) {
                const slang::syntax::NamedLabelSyntax* label = nullptr;
                if (const auto* point = item->as_if<slang::syntax::CoverpointSyntax>())
                    label = point->label;
                else if (const auto* cross = item->as_if<slang::syntax::CoverCrossSyntax>())
                    label = cross->label;
                if (label)
                    add(label->name);
            }
        }
    };

    Visitor visitor(tree.sourceManager(), uri, group);
    tree.root().visit(visitor);
    return std::move(visitor.groups);
}

static std::unordered_set<std::string>
covergroup_names_in_tree(const slang::syntax::SyntaxTree& tree) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        std::unordered_set<std::string> names;
        void handle(const slang::syntax::CovergroupDeclarationSyntax& node) {
            names.emplace(node.name.valueText());
        }
    };
    Visitor visitor;
    tree.root().visit(visitor);
    return std::move(visitor.names);
}

/// @p member_name of the first of @p groups embedded in @p scope.
static CovergroupMember choose_covergroup_member(const std::vector<CovergroupDeclaration>& groups,
                                                 std::string_view scope,
                                                 std::string_view member_name) {
    for (const auto& group : groups) {
        if (group.scope != scope)
            continue;
        CovergroupMember result{.group_found = true};
        for (const auto& [name, location] : group.members) {
            if (name == member_name) {
                result.member = location;
                break;
            }
        }
        return result;
    }
    return {};
}

/// @p member_name of the covergroup @p group embedded in @p scope (a class or
/// module), when the scope embeds one.
///
/// `rd_cg.sample(data)` calls the group's own sample().  An embedded covergroup
/// is both a type and the class member of that name, so the receiver has no
/// declared type for the class lookups to follow, and answering from the
/// enclosing scope instead finds the class's own `sample` -- which every class
/// of a register model has.  A member the group does not declare (the built-in
/// sample(), get_coverage()) has no source to answer with.
static CovergroupMember find_covergroup_member_in_tree(const slang::syntax::SyntaxTree& tree,
                                                       const std::string& uri,
                                                       std::string_view scope,
                                                       std::string_view group,
                                                       std::string_view member_name) {
    if (scope.empty() || group.empty() || member_name.empty())
        return {};
    return choose_covergroup_member(covergroup_declarations(tree, uri, group), scope,
                                    member_name);
}

/// True when this file declares a generate block labelled @p label.
///
/// Used to tell a hierarchical address (`g_lane[0].acc`) from a handle whose
/// type simply could not be resolved: for the former, falling back to a
/// same-named signal of the enclosing scope answers with a different object.
static bool generate_block_label_exists_in_tree(const slang::syntax::SyntaxTree& tree,
                                                std::string_view label) {
    if (label.empty())
        return false;

    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        std::string_view label;
        bool found{false};

        explicit Visitor(std::string_view label) : label(label) {}

        void handle(const slang::syntax::GenerateBlockSyntax& node) {
            const auto* name_clause = node.beginName ? node.beginName : node.endName;
            if (name_clause && name_clause->name.valueText() == label)
                found = true;
            if (!found)
                visitDefault(node);
        }
    };

    Visitor visitor(label);
    tree.root().visit(visitor);
    return visitor.found;
}

static std::pair<int, int> source_range_lines_one_based(const slang::SourceManager& sm,
                                                        slang::SourceRange range) {
    if (!range.start().valid() || !range.end().valid())
        return {0, 0};
    const auto start = sm.getFileLineNumber(range.start());
    const auto end = sm.getFileLineNumber(range.end());
    return {start > 0 ? (int)start : 0, end > 0 ? (int)end : 0};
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
    /// The arguments were dropped on the way here, so a parameter's default may
    /// not be what it stands for.
    bool args_unknown{false};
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

/// A declaration of the receiver class_type_for_object_reference_in_tree()
/// asks about, with the lexical scope that bounds who can see it.
struct ObjectTypeDeclaration {
    // The module or class declaring it.
    std::string owner;
    // One-based lines; zero means no restriction.
    std::pair<int, int> scope{0, 0};
    // Scopes around it: of two visible declarations the deeper one is meant.
    size_t depth{0};
    // A formal or a local, which only its own subroutine sees.
    bool in_subroutine{false};
    std::string type; // as written
    // What indexes each of its unpacked dimensions: `string` of `q[string]`.
    std::vector<std::string> index_types;
    std::string name;
};

/// Which declarations choose_object_declaration() considers.
enum class ObjectScope {
    Any,
    Subroutine, ///< formals and locals, whatever module or class is around them
    Member,     ///< everything else
};

/// The innermost of @p declarations visible at
/// @p use_line_one_based; the later of two in one scope.
static const ObjectTypeDeclaration*
choose_object_declaration(const std::vector<ObjectTypeDeclaration>& declarations,
                          std::string_view module_name, int use_line_one_based,
                          ObjectScope wanted) {
    const ObjectTypeDeclaration* best = nullptr;
    for (const auto& declaration : declarations) {
        if (wanted == ObjectScope::Subroutine ? !declaration.in_subroutine
                                              : declaration.owner != module_name)
            continue;
        if (wanted == ObjectScope::Member && declaration.in_subroutine)
            continue;
        const auto [scope_start, scope_end] = declaration.scope;
        if (scope_start > 0 && use_line_one_based < scope_start)
            continue;
        if (scope_end > 0 && use_line_one_based > scope_end)
            continue;
        if (!best || declaration.depth >= best->depth)
            best = &declaration;
    }
    return best;
}

/// What indexes each of @p dimensions; `int` unless it names something.
static std::vector<std::string> index_types_of(
    const slang::SourceManager& sm,
    const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>& dimensions) {
    using namespace slang::syntax;
    std::vector<std::string> types;
    for (const auto* dimension : dimensions) {
        const auto* range = dimension->specifier
                                ? dimension->specifier->as_if<RangeDimensionSpecifierSyntax>()
                                : nullptr;
        const auto* index = range ? range->selector->as_if<BitSelectSyntax>() : nullptr;
        auto text = index ? render_syntax_node_text(sm, *index->expr) : std::string{};
        types.push_back(canonical_type_name_from_text(text).empty() ? "int" : std::move(text));
    }
    return types;
}

/// Index types of the array typedef @p name: `typedef bit edges_t[uvm_phase];`.
static std::vector<std::string> typedef_index_types(const slang::syntax::SyntaxTree& tree,
                                                    std::string_view name) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        std::string_view name;
        std::vector<std::string> types;
        Visitor(const slang::SourceManager& sm, std::string_view name) : sm(sm), name(name) {}
        void handle(const slang::syntax::TypedefDeclarationSyntax& node) {
            if (types.empty() && node.name.valueText() == name)
                types = index_types_of(sm, node.dimensions);
        }
    };
    Visitor visitor(tree.sourceManager(), name);
    tree.root().visit(visitor);
    return std::move(visitor.types);
}

/// Every declaration of @p object_name directly in a module or class, in walk
/// order; choose_object_declaration() picks per scope and use line.  A
/// `foreach` variable has the index type of the array it walks, looked up in
/// this file; @p loop_variables is false for that lookup.  An empty
/// @p object_name collects every object, for all_object_type_declarations().
static std::vector<ObjectTypeDeclaration>
object_type_declarations(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                         std::string_view object_name, bool loop_variables = true) {
    struct LoopVariable {
        size_t declaration; // which of `declarations` it is
        std::string array;
        size_t dimension;
        std::string owner; // the class or module around the loop
        std::string body_class;
        int line;
    };
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view object_name;
        std::string current_module;
        std::vector<std::pair<int, int>> scope_stack;
        bool in_subroutine = false;
        // `C` inside `task C::run()` written outside C.
        std::string body_class;
        std::vector<ObjectTypeDeclaration> declarations;
        std::vector<LoopVariable> loop_variables;

        Visitor(const slang::SourceManager& sm, const std::string& uri,
                std::string_view object_name)
            : sm(sm), uri(uri), object_name(object_name) {}

        bool wanted(std::string_view name) const {
            return object_name.empty() ? !name.empty() : name == object_name;
        }

        // The answer per buffer: reading a URI converts a path, and a walk
        // for every name asks once per declaration.
        std::unordered_map<uint32_t, bool> buffers_of_this_file;
        bool in_this_file(slang::SourceLocation location) {
            const auto [it, added] =
                buffers_of_this_file.try_emplace(location.buffer().getId(), true);
            if (added) {
                const auto decl_uri = uri_from_source_location(sm, location);
                it->second = decl_uri.empty() || decl_uri == uri;
            }
            return it->second;
        }

        void maybe_set(const slang::syntax::DataTypeSyntax& type,
                       const slang::parsing::Token& name,
                       const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>*
                           dimensions = nullptr) {
            if (!wanted(name.valueText()) || !in_this_file(name.location()))
                return;
            auto text = render_syntax_node_text(sm, type);
            if (canonical_type_name_from_text(text).empty())
                return;
            const auto scope = scope_stack.empty() ? std::pair<int, int>{0, 0} : scope_stack.back();
            declarations.push_back({current_module, scope, scope_stack.size(), in_subroutine,
                                    std::move(text),
                                    dimensions ? index_types_of(sm, *dimensions)
                                               : std::vector<std::string>{},
                                    std::string(name.valueText())});
        }

        void maybe_set(const slang::syntax::DataTypeSyntax& type,
                       const slang::syntax::SeparatedSyntaxList<slang::syntax::DeclaratorSyntax>& declarators) {
            for (const auto* decl : declarators)
                if (decl)
                    maybe_set(type, decl->name, &decl->dimensions);
        }

        void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
            const auto previous_module = current_module;
            current_module = std::string(node.header->name.valueText());
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            visitDefault(node);
            scope_stack.pop_back();
            current_module = previous_module;
        }

        // A class body is a declaration scope too, so `p.foo()` inside a method
        // has to find `p` among the class properties and method locals.
        void handle(const slang::syntax::ClassDeclarationSyntax& node) {
            const auto previous_module = current_module;
            current_module = std::string(node.name.valueText());
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            visitDefault(node);
            scope_stack.pop_back();
            current_module = previous_module;
        }

        // `task run_phase(uvm_phase phase);` — the receiver is an argument.
        void handle(const slang::syntax::FunctionPortSyntax& node) {
            if (in_subroutine && node.dataType && node.declarator)
                maybe_set(*node.dataType, node.declarator->name,
                          &node.declarator->dimensions);
        }

        // Its formals and locals are nobody else's: every driver of a testbench
        // has an `item` in more than one of its tasks.  A function's own name is
        // a variable of its return type (LRM 13.4.1): `make = new(...)`.
        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            const bool previous = std::exchange(in_subroutine, true);
            const auto* scoped =
                node.prototype->name->as_if<slang::syntax::ScopedNameSyntax>();
            auto previous_class = std::exchange(
                body_class,
                scoped ? std::string(scoped->left->getLastToken().valueText()) : std::string{});
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            maybe_set(*node.prototype->returnType, node.prototype->name->getLastToken());
            visitDefault(node);
            scope_stack.pop_back();
            body_class = std::move(previous_class);
            in_subroutine = previous;
        }

        // Its arguments and those of `with function sample(item it)`.
        void handle(const slang::syntax::CovergroupDeclarationSyntax& node) {
            const bool previous = std::exchange(in_subroutine, true);
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            visitDefault(node);
            scope_stack.pop_back();
            in_subroutine = previous;
        }

        void handle(const slang::syntax::ForLoopStatementSyntax& node) {
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            visitDefault(node);
            scope_stack.pop_back();
        }

        void handle(const slang::syntax::ForeachLoopStatementSyntax& node) {
            const auto lines = source_range_lines_one_based(sm, node.sourceRange());
            const auto* array =
                node.loopList->arrayName->as_if<slang::syntax::IdentifierNameSyntax>();
            size_t dimension = 0;
            for (const auto* variable : node.loopList->loopVariables) {
                const auto* name = variable->as_if<slang::syntax::IdentifierNameSyntax>();
                if (array && name && wanted(name->identifier.valueText())) {
                    loop_variables.push_back({declarations.size(),
                                              std::string(array->identifier.valueText()), dimension,
                                              current_module, body_class, lines.first});
                    declarations.push_back(
                        {current_module, lines, scope_stack.size() + 1, in_subroutine, "int", {},
                         std::string(name->identifier.valueText())});
                }
                ++dimension;
            }
            scope_stack.push_back(lines);
            visitDefault(node);
            scope_stack.pop_back();
        }

        void handle(const slang::syntax::ForVariableDeclarationSyntax& node) {
            if (node.type)
                maybe_set(*node.type, node.declarator->name);
        }

        void handle(const slang::syntax::BlockStatementSyntax& node) {
            scope_stack.push_back(source_range_lines_one_based(sm, node.sourceRange()));
            visitDefault(node);
            scope_stack.pop_back();
        }

        void handle(const slang::syntax::LocalVariableDeclarationSyntax& node) {
            maybe_set(*node.type, node.declarators);
            visitDefault(node);
        }

        void handle(const slang::syntax::DataDeclarationSyntax& node) {
            maybe_set(*node.type, node.declarators);
            visitDefault(node);
        }
    };

    Visitor visitor(tree.sourceManager(), uri, object_name);
    tree.root().visit(visitor);
    if (!loop_variables)
        return std::move(visitor.declarations);
    // The arrays walked by a walk for every name are among what it found.  As
    // found: another loop's variable is an `int` here, whatever it gets below.
    std::unordered_map<std::string, std::vector<ObjectTypeDeclaration>> arrays_by_name;
    if (object_name.empty()) {
        for (const auto& variable : visitor.loop_variables)
            arrays_by_name.try_emplace(variable.array);
        if (!arrays_by_name.empty())
            for (const auto& declaration : visitor.declarations)
                if (const auto it = arrays_by_name.find(declaration.name);
                    it != arrays_by_name.end())
                    it->second.push_back(declaration);
    }
    for (const auto& variable : visitor.loop_variables) {
        auto& arrays = arrays_by_name[variable.array];
        if (!object_name.empty())
            arrays = object_type_declarations(tree, uri, variable.array, false);
        const auto* array =
            choose_object_declaration(arrays, {}, variable.line, ObjectScope::Subroutine);
        // A method written outside its class sees the class's members, though
        // it is not on the class's lines.
        for (const auto& member : arrays)
            if (!array && !variable.body_class.empty() && member.owner == variable.body_class &&
                !member.in_subroutine)
                array = &member;
        if (!array)
            array = choose_object_declaration(arrays, variable.owner, variable.line,
                                              ObjectScope::Any);
        if (!array)
            continue;
        auto types = array->index_types;
        if (variable.dimension >= types.size())
            for (auto& type :
                 typedef_index_types(tree, canonical_type_name_from_text(array->type)))
                types.push_back(std::move(type));
        if (variable.dimension < types.size())
            visitor.declarations[variable.declaration].type = types[variable.dimension];
    }
    return std::move(visitor.declarations);
}

/// object_type_declarations() for every object of the file, from one walk.
static std::unordered_map<std::string, std::vector<ObjectTypeDeclaration>>
all_object_type_declarations(const slang::syntax::SyntaxTree& tree, const std::string& uri) {
    std::unordered_map<std::string, std::vector<ObjectTypeDeclaration>> by_name;
    for (auto& declaration : object_type_declarations(tree, uri, {})) {
        auto& declarations = by_name[declaration.name];
        declarations.push_back(std::move(declaration));
    }
    return by_name;
}

static std::optional<std::string>
choose_object_type_text(const std::vector<ObjectTypeDeclaration>& declarations,
                        std::string_view module_name, int use_line_one_based,
                        ObjectScope wanted = ObjectScope::Any) {
    const auto* best =
        choose_object_declaration(declarations, module_name, use_line_one_based, wanted);
    return best ? std::optional(best->type) : std::nullopt;
}

static std::optional<std::string> class_type_for_object_reference_in_tree(
    const slang::syntax::SyntaxTree& tree, const std::string& uri, std::string_view module_name,
    std::string_view object_name, int use_line_one_based) {
    const auto text = choose_object_type_text(object_type_declarations(tree, uri, object_name),
                                              module_name, use_line_one_based);
    return text ? std::optional(canonical_type_name_from_text(*text)) : std::nullopt;
}

/// Declared type of `type_name.field_name` when `type_name` is a typedef'd
/// struct or union.  The struct-shaped counterpart of
/// field_type_of() in definition_of_state(); aggregates have no base type to walk.
static std::optional<std::string> find_typedef_field_type(const SyntaxIndex& index,
                                                          std::string_view type_name,
                                                          std::string_view field_name) {
    if (type_name.empty() || field_name.empty())
        return std::nullopt;

    for (const auto& td : index.typedefs) {
        const std::string scoped_name =
            td.parent_scope.empty() ? td.name : td.parent_scope + "::" + td.name;
        if (td.name != type_name && scoped_name != type_name)
            continue;
        for (const auto& field : td.fields) {
            if (field.name != field_name || field.type.empty())
                continue;
            auto type = canonical_type_name_from_text(field.type);
            if (!type.empty())
                return type;
        }
    }
    return std::nullopt;
}

/// The type an alias stands for, as written, or nothing when @p type_name is
/// not an alias.
///
/// `parameter type T_BEAT = corner_pkg::outer_t` is indexed as a typedef whose
/// `resolved` text names the default type but which carries no fields of its
/// own; a plain `typedef outer_t beat_t;` has the same shape.  Members are
/// declared on the type the alias points at, so member lookup has to take that
/// hop.  A typedef that owns fields is an aggregate and ends the chain.
///
/// The *default* is what an alias resolves to: an instantiation-time parameter
/// override is not visible from the file being edited, which is the same choice
/// the rest of the parameter handling already makes.
///
/// A class's own typedefs are not considered: outside the class they need its
/// name in front, and inside it scoped_typedef_text() has already looked.  Every
/// UVM port declares a `this_type`, and each means its own class.  Likewise a
/// `parameter type T` belongs to the module or package declaring it, and
/// @p scope_module is the one being asked from.
static std::optional<std::string> typedef_alias_text(const SyntaxIndex& index,
                                                     std::string_view type_name,
                                                     std::string_view scope_module) {
    if (type_name.empty())
        return std::nullopt;
    const auto other_type = [&](const std::string& text) {
        const auto target = canonical_type_name_from_text(text);
        return !target.empty() && target != type_name;
    };
    for (const auto& td : index.typedefs) {
        if (td.name == type_name && td.fields.empty() && !td.resolved.empty() &&
            !index.class_by_name.contains(td.parent_scope) && other_type(td.resolved))
            return td.resolved;
    }

    // A `parameter type` is recorded as a parameter whose type text is
    // literally "type" and whose default value is the type it stands for —
    // as a header parameter port, or as a value for a body parameter.
    const auto visible = [&](const std::string& owner) {
        return owner == scope_module || index.package_names.contains(owner);
    };
    for (const auto& module : index.modules) {
        if (!visible(module.name))
            continue;
        for (const auto& port : module.ports)
            if (port.name == type_name && port.type == "type" && other_type(port.default_value))
                return port.default_value;
    }
    for (const auto& value : index.values) {
        if (value.name == type_name && value.type == "type" && visible(value.parent_scope) &&
            other_type(value.default_value))
            return value.default_value;
    }
    return std::nullopt;
}

/// Whether the identifier @p name stands in @p text.
static bool contains_identifier(std::string_view text, std::string_view name) {
    for (auto at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1))
        if ((at == 0 || !is_identifier_char(text[at - 1])) &&
            (at + name.size() == text.size() || !is_identifier_char(text[at + name.size()])))
            return true;
    return false;
}

/// `owner::alias` as written, when @p owner is a package or class of @p index
/// that declares it and it is not an aggregate.
static std::optional<std::string> scoped_typedef_text(const SyntaxIndex& index,
                                                      const std::string& owner,
                                                      const std::string& alias) {
    if (owner.empty() || alias.empty())
        return std::nullopt;
    const auto it = index.package_type_by_scoped_name.find(package_scoped_key(owner, alias));
    if (it == index.package_type_by_scoped_name.end() || it->second >= index.typedefs.size())
        return std::nullopt;
    const auto& td = index.typedefs[it->second];
    if (!td.fields.empty() || td.resolved.empty())
        return std::nullopt;
    return td.resolved;
}

static std::optional<Location> find_typedef_field_definition(const SyntaxIndex& index,
                                                            const std::string& uri,
                                                            std::string_view type_name,
                                                            std::string_view field_name) {
    if (type_name.empty() || field_name.empty())
        return std::nullopt;

    for (const auto& td : index.typedefs) {
        const std::string scoped_name =
            td.parent_scope.empty() ? td.name : td.parent_scope + "::" + td.name;
        if (td.name != type_name && scoped_name != type_name)
            continue;
        for (const auto& field : td.fields) {
            if (field.name != field_name || field.line <= 0)
                continue;
            const std::string actual_uri = index.source_uri(field.file_id);
            const int line = to_lsp_line(field.line);
            return Location{actual_uri.empty() ? uri : actual_uri, line, field.col, line,
                            field.col + lsp_column_width(field.name)};
        }
    }
    return std::nullopt;
}

static std::optional<Location> find_aggregate_field_declaration_at(const SyntaxIndex& index,
                                                                   const std::string& uri,
                                                                   std::string_view field_name,
                                                                   int lsp_line,
                                                                   int lsp_col) {
    if (field_name.empty())
        return std::nullopt;

    auto field_location_if_clicked = [&](const FieldEntry& field) -> std::optional<Location> {
        if (field.name != field_name || field.line <= 0 || field.col != lsp_col)
            return std::nullopt;

        const int field_lsp_line = to_lsp_line(field.line);
        if (field_lsp_line != lsp_line)
            return std::nullopt;

        const std::string actual_uri = index.source_uri(field.file_id);
        const std::string resolved_uri = actual_uri.empty() ? uri : actual_uri;
        if (resolved_uri != uri)
            return std::nullopt;

        return Location{resolved_uri, field_lsp_line, field.col, field_lsp_line,
                        field.col + lsp_column_width(field.name)};
    };

    // Generic unqualified lookup intentionally ignores aggregate fields, but
    // requests that start on the declaration token itself still need a stable
    // definition location.  Hover and references both ask definition_of() first
    // even for declarations:
    //
    //     typedef struct { logic addr; } packet_t;
    //                            ^ hover / references here
    //
    // Without this exact-location path, excluding fields from generic lookup
    // would make declaration-origin requests look unresolved.
    for (const auto& td : index.typedefs) {
        for (const auto& field : td.fields) {
            if (auto loc = field_location_if_clicked(field))
                return loc;
        }
    }
    for (const auto& cls : index.classes) {
        for (const auto& field : cls.fields) {
            if (auto loc = field_location_if_clicked(field))
                return loc;
        }
    }
    return std::nullopt;
}

static std::optional<Location> find_class_method_definition(const SyntaxIndex& index,
                                                            const std::string& uri,
                                                            std::string_view class_name,
                                                            std::string_view method_name) {
    if (class_name.empty() || method_name.empty())
        return std::nullopt;

    for (const auto& cls : index.classes) {
        const std::string class_scope =
            cls.parent_scope.empty() ? cls.name : cls.parent_scope + "::" + cls.name;
        if (class_scope != class_name && cls.name != class_name)
            continue;
        for (const auto& method : cls.methods) {
            if (method.name != method_name || method.line <= 0)
                continue;
            const std::string actual_uri = index.source_uri(method.file_id);
            const int line = to_lsp_line(method.line);
            return Location{actual_uri.empty() ? uri : actual_uri, line, method.col, line,
                            method.col + lsp_column_width(method.name)};
        }
    }
    return std::nullopt;
}

/// Class properties and class methods share the same member-access syntax at the
/// use site (`obj.member`).  Closed files are represented only by SyntaxIndex
/// shards, so both member families must be resolved from compact index facts
/// here; otherwise hover falls through to the generic "symbol" fallback even
/// though the definition location is known.
static std::optional<Location> class_member_location(const ClassEntry& cls,
                                                     const SyntaxIndex& index,
                                                     const std::string& uri,
                                                     std::string_view member_name) {
    const auto location = [&](const auto& entry) {
        const std::string actual_uri = index.source_uri(entry.file_id);
        const int line = to_lsp_line(entry.line);
        return Location{actual_uri.empty() ? uri : actual_uri, line, entry.col, line,
                        entry.col + lsp_column_width(entry.name)};
    };
    for (const auto& field : cls.fields)
        if (field.name == member_name && field.line > 0)
            return location(field);
    for (const auto& method : cls.methods)
        if (method.name == member_name && method.line > 0)
            return location(method);
    // A class-scoped typedef (`my_item::type_id`) is a member too, but it lives
    // in the typedef table rather than on the ClassEntry.
    for (const auto& td : index.typedefs)
        if (td.name == member_name && td.line > 0 && td.parent_scope == cls.name)
            return location(td);
    return std::nullopt;
}

static std::optional<Location> find_class_member_definition(const SyntaxIndex& index,
                                                            const std::string& uri,
                                                            std::string_view class_name,
                                                            std::string_view member_name) {
    if (class_name.empty() || member_name.empty())
        return std::nullopt;

    for (const auto& cls : index.classes) {
        const std::string class_scope =
            cls.parent_scope.empty() ? cls.name : cls.parent_scope + "::" + cls.name;
        if (class_scope != class_name && cls.name != class_name)
            continue;
        if (auto location = class_member_location(cls, index, uri, member_name))
            return location;
    }
    return std::nullopt;
}

// One SyntaxIndex shard plus the URI to fall back on when the shard carries no
// source file of its own.  Class hierarchies routinely span shards — a child in
// the current file extending a base in a closed project file — so member lookup
// has to be able to hop between them.
struct ClassLookupShard {
    const SyntaxIndex* index;
    const std::string* uri;
};

static const ClassEntry* find_class_entry(const SyntaxIndex& index, std::string_view class_name) {
    auto it = index.class_by_name.find(std::string(class_name));
    if (it == index.class_by_name.end() || it->second >= index.classes.size())
        return nullptr;
    return &index.classes[it->second];
}

// Resolve `member_name` on `class_name`, then on its `extends` ancestors.
//
// SystemVerilog inherits properties and methods, so `child.depth` and a bare
// `depth` inside a child class body both have to reach `pkt_base::depth`.  Each
// hop re-searches every shard because the base class is frequently declared in
// a different file than the child.
static std::optional<Location> find_class_member_in_hierarchy(
    std::span<const ClassLookupShard> shards, std::string class_name,
    std::string_view member_name) {
    std::unordered_set<std::string> visited;
    while (!class_name.empty() && visited.insert(class_name).second) {
        for (const auto& shard : shards) {
            if (auto loc = find_class_member_definition(*shard.index, *shard.uri, class_name,
                                                        member_name))
                return loc;
        }

        std::string base;
        for (const auto& shard : shards) {
            const auto* cls = find_class_entry(*shard.index, class_name);
            if (cls && !cls->base_class.empty()) {
                base = base_class_lookup_name(cls->base_class);
                break;
            }
        }
        class_name = std::move(base);
    }
    return std::nullopt;
}

// Whether `derived` reaches `base` through its `extends` chain.
//
// Each hop re-searches every shard for the same reason the member lookup above
// does: a base class is usually declared in a different file than the class
// that extends it.
static bool class_derives_from(std::span<const ClassLookupShard> shards, std::string derived,
                               std::string_view base) {
    std::unordered_set<std::string> visited;
    while (!derived.empty() && visited.insert(derived).second) {
        if (derived == base)
            return true;

        std::string next;
        for (const auto& shard : shards) {
            const auto* cls = find_class_entry(*shard.index, derived);
            if (cls && !cls->base_class.empty()) {
                next = base_class_lookup_name(cls->base_class);
                break;
            }
        }
        derived = std::move(next);
    }
    return false;
}

static std::string bind_class_parameter(const std::string& text,
                                        const std::vector<ClassParamEntry>& params,
                                        const std::vector<ClassParamEntry>& args);

/// One class declaration as the override-chain walk sees it.
struct OverrideClassNode {
    const ClassEntry* cls;
    const SyntaxIndex* index;
    std::string shard_uri; ///< shard it was read from
    std::string uri;       ///< file that declares it
    std::string path;
    std::string base; ///< bare name of the class it extends, empty if none
};

/// Every class of one extra-index snapshot by name and by the name it
/// extends.  Built once per snapshot (Analyzer::override_class_table()), so a
/// request only overlays the open buffers and walks the chain it asks about.
struct OverrideClassTable {
    /// The shards the nodes were read from, in snapshot order.  Weak: the
    /// table must not pin a replaced shard set (a project reload would keep
    /// the old one alive).  A node is read only while its shard is the one
    /// the request's snapshot holds; an expired shard's nodes are hidden.
    std::vector<std::pair<std::string, std::weak_ptr<const SyntaxIndex>>> shards;
    std::deque<OverrideClassNode> nodes; ///< snapshot order, i.e. sorted by path
    std::unordered_map<std::string, std::vector<size_t>> by_name;
    std::unordered_map<std::string, std::vector<size_t>> by_base;
    std::unordered_map<std::string, std::vector<size_t>> by_interface; ///< it implements
    std::vector<size_t> by_parameter; ///< `class C #(type BASE = B) extends BASE`

    /// `typedef agent_base #(...) my_agent_base;`, which a class can extend.
    struct Alias {
        std::string name;
        std::string target; ///< bare name of the type
        std::string shard_uri;
        std::string uri;
    };
    std::deque<Alias> aliases;
    std::unordered_map<std::string, std::vector<size_t>> alias_by_name;
    std::unordered_map<std::string, std::vector<size_t>> alias_by_target;

    void add(const SyntaxIndex& index, const std::string& shard_uri) {
        for (const auto& cls : index.classes)
            add_class(cls, index, shard_uri);
        for (const auto& td : index.typedefs) {
            if (td.is_enum || td.is_struct || td.resolved.empty())
                continue;
            auto target = base_class_lookup_name(td.resolved);
            if (target.empty() || target == td.name)
                continue;
            auto uri = index.source_uri(td.file_id);
            alias_by_name[td.name].push_back(aliases.size());
            alias_by_target[target].push_back(aliases.size());
            aliases.push_back({td.name, std::move(target), shard_uri,
                               uri.empty() ? shard_uri : std::move(uri)});
        }
    }

    void add_class(const ClassEntry& cls, const SyntaxIndex& index, const std::string& shard_uri) {
        auto cls_uri = index.source_uri(cls.file_id);
        if (cls_uri.empty())
            cls_uri = shard_uri;
        auto cls_path = path_from_file_uri(cls_uri);
        auto base = base_class_lookup_name(cls.base_class);
        by_name[cls.name].push_back(nodes.size());
        if (!base.empty())
            by_base[base].push_back(nodes.size());
        if (std::ranges::find(cls.params, base, &ClassParamEntry::name) != cls.params.end())
            by_parameter.push_back(nodes.size());
        for (const auto& name : cls.implements)
            by_interface[name].push_back(nodes.size());
        nodes.push_back({&cls, &index, shard_uri, std::move(cls_uri), std::move(cls_path),
                         std::move(base)});
    }
};

/// The published table with the open buffers' live classes laid over it: a
/// closed shard of an open file is hidden, its buffer's classes stand in.
class OverrideClassView {
  public:
    OverrideClassView(const OverrideClassTable& table,
                      const std::unordered_set<std::string>& hidden_shards)
        : table_(table), hidden_(hidden_shards) {}

    void overlay(const SyntaxIndex& index, const std::string& uri) { open_.add(index, uri); }

    static std::string key(const OverrideClassNode& node) {
        return node.uri + '\n' + node.cls->name;
    }

    std::vector<const OverrideClassNode*> named(const std::string& name) const {
        return collect(name, &OverrideClassTable::by_name);
    }
    std::vector<const OverrideClassNode*> extending(const std::string& name) const {
        auto result = collect(name, &OverrideClassTable::by_base);
        // And those that extend a typedef of it.
        std::unordered_set<std::string> followed{name};
        std::vector<std::string> todo{name};
        while (!todo.empty()) {
            const auto target = std::move(todo.back());
            todo.pop_back();
            for (const auto* table : {&table_, &open_})
                if (const auto it = table->alias_by_target.find(target);
                    it != table->alias_by_target.end())
                    for (const size_t i : it->second) {
                        const auto& alias = table->aliases[i];
                        if ((table == &table_ && hidden_.contains(alias.shard_uri)) ||
                            !followed.insert(alias.name).second || !named(alias.name).empty())
                            continue;
                        todo.push_back(alias.name);
                        for (const auto* node : collect(alias.name, &OverrideClassTable::by_base))
                            if (const auto* base = base_of(*node); base && base->cls->name == name)
                                result.push_back(node);
                    }
        }
        return result;
    }
    std::vector<const OverrideClassNode*> implementing(const std::string& name) const {
        return collect(name, &OverrideClassTable::by_interface);
    }

    /// The class @p name means when written in @p from_uri: one declared in that
    /// file, then one in the same package, then one the file imports, then the
    /// nearest by path, then the first by path -- sorted_by_path()'s order, so
    /// no tie depends on which buffers happen to be open.
    const OverrideClassNode* resolve(const std::string& name, const std::string& from_uri,
                                     std::string_view from_path, std::string_view from_scope,
                                     const std::vector<ImportEntry>& imports) const {
        const auto candidates = named(name);
        if (candidates.empty())
            return nullptr;
        if (candidates.size() == 1)
            return candidates.front();
        const auto rank = [&](const OverrideClassNode* c) {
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
        const OverrideClassNode* best = candidates.front();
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

    /// The class @p node extends, or null when no shard declares it.  One that
    /// extends a type parameter extends what @p derived, a class that extends
    /// it, gives it; else the class every other one given to it extends.
    const OverrideClassNode* base_of(const OverrideClassNode& node,
                                     const OverrideClassNode* derived = nullptr) const {
        if (node.base.empty())
            return nullptr;
        if (!extends_parameter(node))
            return class_named(node.base, node);
        const auto& bindings = bindings_of(node);
        if (derived) {
            const OverrideClassNode* own = nullptr;
            for (const auto& [bound, by] : bindings.classes)
                if (by && key(*by) == key(*derived)) {
                    if (own && key(*own) != key(*bound))
                        return bindings.common;
                    own = bound;
                }
            if (own)
                return own;
        }
        return bindings.common;
    }

    /// The classes that extend a type parameter which is given @p base, each
    /// with the class that gives it, if it is not the default.
    std::vector<std::pair<const OverrideClassNode*, const OverrideClassNode*>>
    given(const OverrideClassNode& base) const {
        std::vector<std::pair<const OverrideClassNode*, const OverrideClassNode*>> result;
        for (const auto* table : {&table_, &open_})
            for (const size_t i : table->by_parameter) {
                const auto& node = table->nodes[i];
                if (table == &table_ && hidden_.contains(node.shard_uri))
                    continue;
                for (const auto& [bound, by] : bindings_of(node).classes)
                    if (key(*bound) == key(base))
                        result.emplace_back(&node, by);
            }
        return result;
    }

    static bool extends_parameter(const OverrideClassNode& node) {
        const auto& params = node.cls->params;
        return std::ranges::find(params, node.base, &ClassParamEntry::name) != params.end();
    }

  private:
    struct Bindings {
        /// What the parameter is given, and by which class that extends it.
        std::vector<std::pair<const OverrideClassNode*, const OverrideClassNode*>> classes;
        /// The one of them that all the others extend; null when there is none,
        /// or when one of them is not known.
        const OverrideClassNode* common = nullptr;
    };

    const Bindings& bindings_of(const OverrideClassNode& node) const {
        const auto [it, added] = bindings_.try_emplace(key(node));
        if (!added)
            return it->second; // empty while it is being worked out
        Bindings found;
        std::unordered_set<std::string> visited;
        bool known = true;
        // Whatever @p text is in the body of @p in, given by @p by.
        const std::function<void(const std::string&, const OverrideClassNode&,
                                 const OverrideClassNode*)>
            add = [&](const std::string& text, const OverrideClassNode& in,
                      const OverrideClassNode* by) {
                const auto name = base_class_lookup_name(text);
                const auto& params = in.cls->params;
                if (std::ranges::find(params, name, &ClassParamEntry::name) == params.end()) {
                    const auto* bound = class_named(name, in);
                    known = known && bound;
                    if (bound)
                        found.classes.emplace_back(bound, by);
                    return;
                }
                if (!visited.insert(key(in) + "\n" + name).second)
                    return;
                // Its default, and what those that extend it say.
                if (const auto value = bind_class_parameter(name, params, {}); value != name)
                    add(value, in, by);
                for (const auto* child : collect(in.cls->name, &OverrideClassTable::by_base)) {
                    const auto* parent = class_named(child->base, *child);
                    if (!parent || key(*parent) != key(in))
                        continue;
                    const auto value = bind_class_parameter(name, params, child->cls->base_args);
                    if (value != name)
                        add(value, *child, by ? by : child);
                }
            };
        add(node.base, node, nullptr);
        for (const auto& [candidate, by] : found.classes) {
            if (!known || found.common)
                break;
            const bool above_all = std::ranges::all_of(found.classes, [&](const auto& other) {
                std::unordered_set<std::string> walked;
                for (const auto* cur = other.first; cur && walked.insert(key(*cur)).second;
                     cur = base_of(*cur))
                    if (key(*cur) == key(*candidate))
                        return true;
                return false;
            });
            if (above_all)
                found.common = candidate;
        }
        return bindings_[key(node)] = std::move(found);
    }

    const OverrideClassNode* class_named(std::string base, const OverrideClassNode& node) const {
        // `typedef agent_base #(...) my_base; class agent extends my_base;`
        for (int depth = 0; depth < 8; ++depth) {
            if (const auto* cls =
                    resolve(base, node.uri, node.path, scope_of(node), node.index->imports))
                return cls;
            const auto* alias = alias_near(base, node);
            if (!alias)
                return nullptr;
            base = alias->target;
        }
        return nullptr;
    }

  public:
    /// The package @p node is declared in.  A header opened on its own does
    /// not know it; the closed shard of the package that includes it does.
    std::string_view scope_of(const OverrideClassNode& node) const {
        return scope_of(*node.cls, node.uri);
    }

    /// The package around an occurrence at @p line of @p file_id in @p index
    /// (written in @p uri): whichever of the last class and the last
    /// module/interface/package declared above it in that file comes later.
    /// A module after a package's class is not in that package.
    ///
    /// shortcut: the index records where a class or package starts, not where
    /// it ends, so an occurrence after `endpackage` with no declaration
    /// between still counts as inside; index the end lines if that matters.
    std::string_view enclosing_scope(const SyntaxIndex& index, SourceFileID file_id, int line,
                                     const std::string& uri) const {
        const ClassEntry* cls = nullptr;
        for (const auto& c : index.classes)
            if (c.file_id == file_id && c.line <= line && (!cls || c.line > cls->line))
                cls = &c;
        const ModuleEntry* unit = nullptr;
        for (const auto& m : index.modules)
            if (m.file_id == file_id && m.line <= line && (!unit || m.line > unit->line))
                unit = &m;
        if (unit && (!cls || unit->line > cls->line))
            return index.package_names.contains(unit->name) ? std::string_view(unit->name)
                                                             : std::string_view{};
        return cls ? scope_of(*cls, uri) : std::string_view{};
    }

  private:
    /// @p cls's own package, or for a header that does not know it, the
    /// package of the nearest shard that includes the header.
    std::string_view scope_of(const ClassEntry& cls, const std::string& uri) const {
        if (!cls.parent_scope.empty())
            return cls.parent_scope;
        const OverrideClassNode* best = nullptr;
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

    /// The typedef @p name that @p node sees: its own file's, else the nearest.
    const OverrideClassTable::Alias* alias_near(const std::string& name,
                                                const OverrideClassNode& node) const {
        const OverrideClassTable::Alias* best = nullptr;
        std::pair<bool, PathProximityScore> best_rank;
        for (const auto* table : {&open_, &table_})
            if (const auto it = table->alias_by_name.find(name); it != table->alias_by_name.end())
                for (const size_t i : it->second) {
                    const auto& alias = table->aliases[i];
                    if (table == &table_ && hidden_.contains(alias.shard_uri))
                        continue;
                    const std::pair rank{alias.uri == node.uri,
                                         path_proximity_score(node.uri, alias.uri)};
                    if (!best || rank.first > best_rank.first ||
                        (rank.first == best_rank.first && rank.second > best_rank.second)) {
                        best = &alias;
                        best_rank = rank;
                    }
                }
        return best;
    }

    std::vector<const OverrideClassNode*>
    collect(const std::string& name,
            std::unordered_map<std::string, std::vector<size_t>> OverrideClassTable::*map) const {
        std::vector<const OverrideClassNode*> result;
        if (const auto it = (table_.*map).find(name); it != (table_.*map).end())
            for (const size_t i : it->second)
                if (!hidden_.contains(table_.nodes[i].shard_uri))
                    result.push_back(&table_.nodes[i]);
        if (const auto it = (open_.*map).find(name); it != (open_.*map).end())
            for (const size_t i : it->second)
                result.push_back(&open_.nodes[i]);
        return result;
    }

    const OverrideClassTable& table_;
    const std::unordered_set<std::string>& hidden_;
    OverrideClassTable open_;
    /// By key; the entries stay where they are.
    mutable std::unordered_map<std::string, Bindings> bindings_;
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
    std::vector<const OverrideClassNode*> named(const std::string& name) {
        if (added_.insert(name).second) {
            const auto add_all = [&](const SyntaxIndex& index, const std::string& uri) {
                if (find_class_entry(index, name))
                    for (const auto& cls : index.classes)
                        if (cls.name == name)
                            table_.add_class(cls, index, uri);
            };
            add_all(current_, uri_);
            if (snapshot_)
                if (const auto it = snapshot_->class_slots.find(name);
                    it != snapshot_->class_slots.end())
                    for (const auto& [slot, i] : it->second)
                        if (const auto& shard = snapshot_->shards[slot];
                            shard.uri != uri_ && i < shard.index->classes.size() &&
                            !live_.uris.contains(shard.uri))
                            table_.add_class(shard.index->classes[i], *shard.index, shard.uri);
            for (const auto& [uri, index] : live_.shards)
                add_all(*index, uri);
        }
        return view_.named(name);
    }

    /// A shard newer than the snapshot.
    void add_class(const ClassEntry& cls, const SyntaxIndex& index, const std::string& uri) {
        table_.add_class(cls, index, uri);
    }

    /// The class @p name declared in the package or class @p scope, empty for
    /// the file level: in @p uri itself, else the nearest to it.
    const OverrideClassNode* in_scope(const std::string& name, std::string_view scope,
                                      const std::string& uri, std::string_view path) {
        const OverrideClassNode* best = nullptr;
        std::pair<bool, PathProximityScore> best_rank;
        for (const auto* candidate : named(name)) {
            if (view_.scope_of(*candidate) != scope)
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
    const OverrideClassNode* base_of(const OverrideClassNode& derived) {
        if (derived.base.empty())
            return nullptr;
        named(derived.base);
        const auto qualifier = class_qualifier(derived.cls->base_class);
        if (qualifier)
            if (const auto* base =
                    in_scope(derived.base, *qualifier, derived.uri, derived.path))
                return base;
        return view_.base_of(derived);
    }

    /// What is written before the class name in @p written, `$unit` as the empty
    /// name of the file level; nothing when it is unqualified.
    static std::optional<std::string> class_qualifier(std::string_view written) {
        if (trim_copy(std::string(written.substr(0, written.find("::")))) == "$unit")
            return std::string{};
        auto qualifier = object_type_from_text(written).qualifier;
        return qualifier.empty() ? std::nullopt : std::optional(std::move(qualifier));
    }

    const OverrideClassView& view() const { return view_; }

  private:
    const SyntaxIndex& current_;
    const std::string& uri_;
    const ProjectIndexSnapshot* snapshot_;
    const LiveClassShards& live_;
    std::unordered_set<std::string> added_;
    OverrideClassTable table_;
    const std::unordered_set<std::string> hidden_; // none: named() leaves stale shards out
    OverrideClassView view_{table_, hidden_};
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

    const OverrideClassNode* node_of(const ClassEntry& cls) {
        for (const auto* node : classes.named(cls.name))
            if (node->cls == &cls)
                return node;
        return nullptr;
    }

    const OverrideClassNode* imported(const std::string& name,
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
    const OverrideClassNode* unqualified(const std::string& name,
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
        return classes.view().resolve(name, uri, path, {}, imports);
    }

    /// The imports a class of the package or class @p scope sees.
    static std::vector<ImportEntry> imports_of(const OverrideClassNode& node,
                                               std::string_view scope) {
        std::vector<ImportEntry> out;
        for (const auto& import : node.index->imports)
            if (import.parent_scope.empty() || import.parent_scope == scope)
                out.push_back(import);
        return out;
    }

    const OverrideClassNode* find(std::string_view written, const std::vector<std::string>& scopes,
                                  const std::vector<ImportEntry>& imports, const std::string& uri,
                                  std::string_view path) {
        const auto name = object_type_from_text(written).name;
        if (name.empty() || classes.named(name).empty())
            return nullptr;
        if (const auto qualifier = RequestClasses::class_qualifier(written))
            return classes.in_scope(name, *qualifier, uri, path);
        return unqualified(name, scopes, imports, uri, path);
    }

    const OverrideClassNode* base_of(const OverrideClassNode& derived) {
        const std::string scope(classes.view().scope_of(derived));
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
    const std::string scope(impl_->classes.view().scope_of(*where));
    const auto* node = impl_->find(written, {cls.name, scope}, impl_->imports_of(*where, scope),
                                   where->uri, where->path);
    return node ? node->cls : nullptr;
}

std::vector<const ClassEntry*> ClassFinder::with_bases(const ClassEntry& cls) {
    std::vector<const ClassEntry*> chain;
    std::unordered_set<const OverrideClassNode*> visited;
    for (const auto* node = impl_->node_of(cls); node && visited.insert(node).second;
         node = impl_->base_of(*node))
        chain.push_back(node->cls);
    return chain;
}

/// The methods one virtual method stands for: renaming any of them without the
/// rest silently turns an override into an unrelated method.
struct OverrideChain {
    struct Declaration {
        std::string class_name;
        Location location;
    };
    /// Every class of the root's subtree, by OverrideClassView::key(), whether
    /// or not it redeclares the method: a handle of a class that only
    /// inherits it still dispatches into the chain.
    std::unordered_set<std::string> keys;
    std::unordered_set<std::string> names;
    std::vector<Declaration> declarations; ///< the root's first
    /// Resolved ancestors above the root (none of them declares the method).
    std::vector<std::string> above;
    std::string unseen_base; ///< an ancestor no shard declares
    std::string unseen_from; ///< the class that extends it
    /// Classes between that extend a type parameter which is given others too:
    /// `super.m()` below them is spelled as theirs, for this chain or not.
    std::set<std::string> through;
    const OverrideClassNode* root = nullptr; ///< topmost class declaring the method
};

/// Walk up from @p start to the topmost ancestor declaring @p method, then, if
/// @p subtree, down to every class deriving from that one.  Index facts only,
/// never a tree; the walk down costs the subtree's fan-out, not the project's
/// class count.
///
/// shortcut: the index has no `virtual` flag, so a same-named non-virtual
/// method in a subclass (hiding rather than overriding) joins the chain too.
/// Renaming both keeps every binding as it was; add MethodEntry::is_virtual if
/// users want them kept apart.
/// shortcut: `implements` is not indexed, so an interface class's pure virtual
/// method and its implementations are separate chains; index the implemented
/// interfaces on ClassEntry when users rename across them.
static OverrideChain override_chain(const OverrideClassView& view, const OverrideClassNode& start,
                                    std::string_view method, bool subtree) {
    const auto declares = [&](const OverrideClassNode& node) {
        const auto& methods = node.cls->methods;
        return std::any_of(methods.begin(), methods.end(),
                           [&](const MethodEntry& m) { return m.name == method; });
    };

    OverrideChain chain;
    const OverrideClassNode* root = &start;
    std::vector<const OverrideClassNode*> ancestors;
    std::unordered_set<std::string> walked;
    const OverrideClassNode* derived = nullptr;
    for (const auto* cur = &start; cur && walked.insert(OverrideClassView::key(*cur)).second;) {
        ancestors.push_back(cur);
        if (declares(*cur))
            root = cur;
        const auto* next = view.base_of(*cur, derived);
        derived = cur;
        if (!next && !cur->base.empty()) {
            chain.unseen_base = cur->base;
            chain.unseen_from = cur->cls->name;
        }
        cur = next;
    }
    for (auto it = ancestors.rbegin(); it != ancestors.rend() && *it != root; ++it)
        chain.above.push_back((*it)->cls->name);
    chain.root = root;
    if (!subtree)
        return chain;

    std::vector<const OverrideClassNode*> queue{root};
    chain.keys.insert(OverrideClassView::key(*root));
    std::set<std::tuple<std::string, int, int>> declared;
    for (size_t q = 0; q < queue.size(); ++q) {
        const auto& node = *queue[q];
        chain.names.insert(node.cls->name);
        for (const auto& m : node.cls->methods) {
            if (m.name != method || m.line <= 0)
                continue;
            auto m_uri = node.index->source_uri(m.file_id);
            if (m_uri.empty())
                m_uri = node.uri;
            const int m_line = to_lsp_line(m.line);
            if (declared.emplace(m_uri, m_line, m.col).second)
                chain.declarations.push_back(
                    {node.cls->name, Location{m_uri, m_line, m.col, m_line,
                                              m.col + lsp_column_width(m.name)}});
        }
        const auto node_key = OverrideClassView::key(node);
        for (const auto* child : view.extending(node.cls->name)) {
            const auto* parent = view.base_of(*child);
            if (parent && OverrideClassView::key(*parent) == node_key &&
                chain.keys.insert(OverrideClassView::key(*child)).second)
                queue.push_back(child);
        }
        // `class C #(type BASE = B) extends BASE`: C, and what extends it.  Where
        // C is given other classes too and declares nothing, only what gives it
        // this one.
        for (const auto& [through, by] : view.given(node)) {
            const auto* common = view.base_of(*through);
            const auto* child =
                !by || declares(*through) || (common && OverrideClassView::key(*common) == node_key)
                    ? through
                    : by;
            if (child != through)
                chain.through.insert(through->cls->name);
            if (chain.keys.insert(OverrideClassView::key(*child)).second)
                queue.push_back(child);
        }
    }
    return chain;
}

/// Whether the interface class @p name, or one it extends, declares @p method.
static bool interface_class_declares(const OverrideClassView& view, const std::string& name,
                                     std::string_view method) {
    std::vector<std::string> queue{name};
    std::unordered_set<std::string> seen{name};
    for (size_t i = 0; i < queue.size(); ++i)
        for (const auto* node : view.named(queue[i])) {
            const auto& methods = node->cls->methods;
            if (std::any_of(methods.begin(), methods.end(),
                            [&](const MethodEntry& m) { return m.name == method; }))
                return true;
            for (const auto& base : node->cls->implements)
                if (seen.insert(base).second)
                    queue.push_back(base);
            if (!node->base.empty() && seen.insert(node->base).second)
                queue.push_back(node->base);
        }
    return false;
}

std::shared_ptr<const OverrideClassTable> Analyzer::override_class_table(
    const std::shared_ptr<const std::vector<ExtraIndexInfo>>& extra,
    const std::unordered_set<std::string>& open_uris) const {
    // Declared before the lock: a replaced table is freed after unlocking.
    std::shared_ptr<const OverrideClassTable> replaced;
    std::lock_guard<std::mutex> lock(override_class_table_mutex_);
    // Typing in a listed file republishes the snapshot with that file's shard
    // replaced, but the view hides an open file's shard anyway: keep the table
    // while every shard it holds is still the published one or open.
    const auto all_open = [&] {
        return std::all_of(override_class_table_stale_.begin(), override_class_table_stale_.end(),
                           [&](const std::string& uri) { return open_uris.contains(uri); });
    };
    if (const auto& table = override_class_table_) {
        if (override_class_table_checked_.lock() == extra && all_open())
            return table;
        bool current = table->shards.size() == extra->size();
        std::vector<std::string> stale;
        for (size_t i = 0; current && i < extra->size(); ++i) {
            const auto& [uri, index] = table->shards[i];
            current = uri == (*extra)[i].uri;
            const auto& now = (*extra)[i].index;
            if (current && (index.owner_before(now) || now.owner_before(index)))
                stale.push_back(uri);
        }
        if (current) {
            override_class_table_checked_ = extra;
            override_class_table_stale_ = std::move(stale);
            if (all_open())
                return table;
        }
    }
    auto table = std::make_shared<OverrideClassTable>();
    table->shards.reserve(extra->size());
    for (const auto& shard : *extra) {
        table->shards.emplace_back(shard.uri, shard.index);
        table->add(shard.index_ref(), shard.uri);
    }
    replaced = std::exchange(override_class_table_, table);
    override_class_table_checked_ = extra;
    override_class_table_stale_.clear();
    return table;
}

/// @p text, or the argument given for it when it names one of @p params.
static std::string bind_class_parameter(const std::string& text,
                                        const std::vector<ClassParamEntry>& params,
                                        const std::vector<ClassParamEntry>& args) {
    // A default may name an earlier parameter: `#(type REQ = item, type RSP = REQ)`.
    // It can only reach back, so the scan never revisits one.
    std::string bound = text;
    for (size_t i = params.size(); i-- > 0;) {
        if (params[i].name != bound)
            continue;
        const auto named = std::find_if(args.begin(), args.end(), [&](const ClassParamEntry& a) {
            return a.name == params[i].name;
        });
        if (named != args.end())
            return named->value;
        if (i < args.size() && args[i].name.empty())
            return args[i].value;
        if (params[i].value.empty())
            return bound;
        bound = params[i].value;
    }
    return bound;
}

/// The type @p text names in the body of @p cls, a class specialized with @p args.
static ObjectType object_type_in_class(const std::string& text, const ClassEntry& cls,
                                       const std::vector<ClassParamEntry>& args) {
    auto type = object_type_from_text(text, cls.name, cls.parent_scope);
    if (type.qualifier.empty()) {
        if (auto bound = bind_class_parameter(type.name, cls.params, args); bound != type.name)
            type = object_type_from_text(bound, cls.name, cls.parent_scope);
    }
    for (auto& arg : type.args)
        arg.value = bind_class_parameter(arg.value, cls.params, args);
    return type;
}

/// The type @p cls, specialized with @p args, extends.
static std::optional<ObjectType> class_base_type(const ClassEntry& cls,
                                                 const std::vector<ClassParamEntry>& args) {
    if (cls.base_class.empty())
        return std::nullopt;
    auto type = object_type_in_class(cls.base_class.substr(0, cls.base_class.find('#')), cls, args);
    for (const auto& arg : cls.base_args)
        type.args.push_back({arg.name, bind_class_parameter(arg.value, cls.params, args)});
    return type;
}

/// The type @p text names, written in @p cls, which @p self is a specialization of.
static ObjectType object_type_in_class(std::string_view text, const ClassEntry& cls,
                                       const std::shared_ptr<const ObjectType>& self,
                                       bool in_header = false) {
    auto type =
        object_type_from_text(text, cls.name, self->decl ? self->decl->scope : cls.parent_scope);
    type.scope = self;
    type.in_header = in_header;
    return type;
}

/// What the parameter @p name of @p cls stands for in @p self: the argument
/// given, which means what it means where it was written, else the default.
/// Nothing when @p cls has no such parameter.
static std::optional<ObjectType> class_parameter(const std::string& name, const ClassEntry& cls,
                                                 const std::shared_ptr<const ObjectType>& self) {
    size_t i = 0;
    while (i < cls.params.size() && cls.params[i].name != name)
        ++i;
    if (i == cls.params.size())
        return std::nullopt;
    const ClassParamEntry* given = nullptr;
    for (const auto& arg : self->args)
        if (arg.name == name)
            given = &arg;
    if (!given && i < self->args.size() && self->args[i].name.empty())
        given = &self->args[i];
    if (given) {
        auto type = object_type_from_text(given->value, self->scope_class, self->scope_qualifier);
        type.scope = self->scope;
        type.in_header = self->in_header;
        return type;
    }
    auto type = object_type_in_class(cls.params[i].value, cls, self, true);
    type.args_unknown = self->args_unknown;
    return type;
}

/// The type @p cls extends in @p self, or nothing when it has no base.
///
/// `super.member` names a member of the base class specifically.  Letting it
/// resolve against the derived class instead is only invisible while the derived
/// class does not redeclare the member -- `super.new()` always does.
static std::optional<ObjectType> class_base_type(const ClassEntry& cls,
                                                 const std::shared_ptr<const ObjectType>& self) {
    if (cls.base_class.empty())
        return std::nullopt;
    auto type = object_type_in_class(cls.base_class.substr(0, cls.base_class.find('#')), cls, self,
                                     true);
    type.args = cls.base_args;
    return type;
}

/// The class @p type names, from the first of @p shards declaring it: a class
/// of the package or outer class @p type is qualified with, or else written in.
/// When none is, any class of that name -- a package can export another's, or
/// import it -- unless @p type is qualified and @p exact, which only takes one
/// whose package its shard does not know.
static const ClassEntry* find_class_of_type(std::span<const ClassLookupShard> shards,
                                            const ObjectType& type, bool exact) {
    const auto& scope = !type.qualifier.empty() ? type.qualifier
                        : !type.found_in.empty() ? type.found_in
                                                 : type.scope_qualifier;
    const ClassEntry* any = nullptr;
    for (const auto& shard : shards) {
        const auto* first = find_class_entry(*shard.index, type.name);
        if (!first)
            continue;
        if (!any)
            any = first;
        const ClassEntry* scoped = nullptr;
        for (const auto& cls : shard.index->classes) {
            if (cls.name != type.name || cls.parent_scope.empty())
                continue;
            if (type.qualifier.empty() && cls.parent_scope == type.scope_class)
                return &cls; // nested in the class the name is written in
            if (!scoped && cls.parent_scope == scope)
                scoped = &cls;
        }
        if (scoped)
            return scoped;
        if (type.qualifier.empty() && (scope.empty() || first->parent_scope.empty()))
            break;
    }
    if (exact && any && !type.qualifier.empty() && !any->parent_scope.empty())
        return nullptr;
    return any;
}

// Declaration of `member_name` written inside `class_name`'s body in this tree.
//
// `Class::member` is not only a static method call: it also reaches a nested
// typedef, which is how the utils macros publish `type_id`.  Those typedefs are
// produced by macro expansion, so the answer is wherever the token really came
// from, which is what location_from_token_actual_uri() reports.
static std::optional<Location> find_class_scoped_declaration_in_tree(
    const slang::syntax::SyntaxTree& tree, const std::string& uri, std::string_view class_name,
    std::string_view member_name) {
    if (class_name.empty() || member_name.empty())
        return std::nullopt;
    using namespace slang::syntax;

    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view class_name;
        std::string_view member_name;
        std::optional<Location> result;

        Visitor(const slang::SourceManager& sm, const std::string& uri, std::string_view class_name,
                std::string_view member_name)
            : sm(sm), uri(uri), class_name(class_name), member_name(member_name) {}

        void accept(const slang::parsing::Token& token) {
            if (!result && token && token.valueText() == member_name)
                result = location_from_token_actual_uri(sm, uri, token);
        }

        void accept_parameters(const ParameterDeclarationBaseSyntax& base) {
            if (const auto* params = base.as_if<ParameterDeclarationSyntax>()) {
                for (const auto* decl : params->declarators)
                    if (decl)
                        accept(decl->name);
            } else if (const auto* types = base.as_if<TypeParameterDeclarationSyntax>()) {
                for (const auto* decl : types->declarators)
                    if (decl)
                        accept(decl->name);
            }
        }

        void handle(const ClassDeclarationSyntax& node) {
            if (std::string_view(node.name.valueText()) != class_name) {
                visitDefault(node);
                return;
            }
            for (const auto* item : node.items) {
                if (!item)
                    continue;
                if (const auto* td = item->as_if<TypedefDeclarationSyntax>()) {
                    accept(td->name);
                } else if (const auto* prop = item->as_if<ClassPropertyDeclarationSyntax>()) {
                    if (const auto* nested = prop->declaration->as_if<TypedefDeclarationSyntax>())
                        accept(nested->name);
                    else if (const auto* data = prop->declaration->as_if<DataDeclarationSyntax>()) {
                        for (const auto* decl : data->declarators)
                            if (decl)
                                accept(decl->name);
                    } else if (const auto* params = prop->declaration
                                                        ->as_if<ParameterDeclarationStatementSyntax>()) {
                        accept_parameters(*params->parameter);
                    }
                } else if (const auto* params = item->as_if<ParameterDeclarationStatementSyntax>()) {
                    accept_parameters(*params->parameter);
                } else if (const auto* method = item->as_if<ClassMethodDeclarationSyntax>()) {
                    if (const auto* id =
                            method->declaration->prototype->name->as_if<IdentifierNameSyntax>())
                        accept(id->identifier);
                } else if (const auto* proto = item->as_if<ClassMethodPrototypeSyntax>()) {
                    if (const auto* id = proto->prototype->name->as_if<IdentifierNameSyntax>())
                        accept(id->identifier);
                }
            }
        }
    } visitor(tree.sourceManager(), uri, class_name, member_name);

    tree.root().visit(visitor);
    return visitor.result;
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

static std::string name_text(const slang::syntax::NameSyntax& name) {
    if (const auto* identifier = name.as_if<slang::syntax::IdentifierNameSyntax>())
        return token_text(identifier->identifier);
    return trim_copy(name.toString());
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

/// Whether any of the sorted @p cursors is on a logical line of @p tree's text
/// that holds a `define -- the directive's own line or one it continues with a
/// trailing `\`.  From the text only, so a `define in a comment counts too;
/// that just costs the full walk.  Lines are found through the source
/// manager's line table, so the cost does not grow with the file.
static bool cursors_in_define(const slang::syntax::SyntaxTree& tree,
                              const std::vector<std::pair<int, int>>& cursors) {
    const auto& sm = tree.sourceManager();
    // Its own text only: slang v12 also lists the `include`d buffers, after it.
    const auto buffers = tree.getSourceBufferIds();
    for (const auto buffer : buffers.first(std::min<size_t>(buffers.size(), 1))) {
        const std::string_view text = sm.getSourceText(buffer);
        for (const auto& [line, col] : cursors) {
            if (line < 0)
                continue;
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
                continue;
            size_t end = text.find('\n', start);
            if (end == std::string_view::npos)
                end = text.size();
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
            if (text.substr(start, end - start).find("`define") != std::string_view::npos)
                return true;
        }
    }
    return false;
}

enum class DefinitionTargetKind {
    None,
    Instance,
    NamedPort,
    NamedParameter,
    NamedArgument,
    ClassMember,
    Constructor,
    Macro,
    PackageMember,
    Generic,
};

struct DefinitionTarget {
    DefinitionTargetKind kind{DefinitionTargetKind::None};
    std::string name;
    std::string module_name;
    std::string subroutine_name;
    std::string object_name;
    // Whole dotted receiver written before `name`, outermost first.
    //
    //     csr_addr.csr_decode.priv_lvl   cursor on priv_lvl
    //     -> {"csr_addr", "csr_decode"}
    //
    // `object_name` is the innermost element and stays the answer for the common
    // one-hop case.  The rest is what a chain deeper than one dot needs: the
    // innermost element alone is a field name, not something declared in the
    // enclosing module, so resolution has to start from the outermost receiver
    // and follow each field's type in turn.
    std::vector<std::string> object_path;
    // Left-hand side of a `pkg::name` qualification, verbatim.  The visitor only
    // has the syntax tree, so it cannot know whether this really names a
    // package; definition_of_state() decides that against the index.
    std::string package_qualifier;
    // Owner of `package_qualifier` when the qualifier is itself scoped, as in
    // `my_item::type_id::create`: "my_item" here, "type_id" above.  A type alias
    // is only identifiable together with the class that declares it -- in a UVM
    // project every class declares its own `type_id`.
    std::string qualifier_scope;
    // Everything before the last `::`, outermost first and with its `#(...)`:
    // {"pkg", "box #(int)"} of `pkg::box #(int)::make`.
    std::vector<std::string> qualifier_path;
    // The method whose result the callee is a method of: `get` of
    // `uvm_root::get().set_timeout(...)`, `qualifier_path` being its own.
    std::string receiver_call;
    std::string scope_module;
    std::string scope_package;
    // Innermost class body the cursor sits in, empty outside class scope.
    // Unqualified names there may be inherited members.
    std::string scope_class;
    // `C` for a bare name in `task C::run()` written outside C, where
    // scope_class is empty: it may be a formal or a local.
    std::string body_class;
    // Constructor only: the constructed type as written, when the syntax around
    // `new` spells it.  Empty when it is the type of the object `object_path`
    // leads to, the left-hand side of an assignment.
    std::string constructed_type;
};

/// The names @p left joins with `::`, for DefinitionTarget::qualifier_path; false
/// when a part of it is something else.  `local::` says where to look, no name.
static bool scope_path_of(const slang::SourceManager& sm, const slang::syntax::NameSyntax& left,
                          std::vector<std::string>& path) {
    using namespace slang::syntax;
    if (left.getFirstToken().kind == slang::parsing::TokenKind::LocalKeyword &&
        left.kind != SyntaxKind::ScopedName)
        return true;
    if (left.kind == SyntaxKind::IdentifierName || left.kind == SyntaxKind::ClassName) {
        path.push_back(render_syntax_node_text(sm, left));
        return true;
    }
    const auto* scoped = left.as_if<ScopedNameSyntax>();
    return scoped && scoped->separator.kind == slang::parsing::TokenKind::DoubleColon &&
           scope_path_of(sm, *scoped->left, path) && scope_path_of(sm, *scoped->right, path);
}

/// `h` / `this.agent.drv[2]` / `C::h` as a path to look the object's type up
/// by, outermost name first; false when a part of it is not a plain name.
/// An element select is dropped: the declared type is the element's.  What is
/// before the last `::` goes to @p qualifier as written: `pkg::C #(int)`.
static bool object_path_of(const slang::syntax::ExpressionSyntax& expr,
                           std::vector<std::string>& path, std::string& qualifier) {
    using namespace slang::syntax;
    if (const auto* name = expr.as_if<IdentifierNameSyntax>()) {
        path.emplace_back(name->identifier.valueText());
        return true;
    }
    if (const auto* name = expr.as_if<IdentifierSelectNameSyntax>()) {
        path.emplace_back(name->identifier.valueText());
        return true;
    }
    if (expr.kind == SyntaxKind::ThisHandle || expr.kind == SyntaxKind::SuperHandle) {
        path.emplace_back(expr.as<KeywordNameSyntax>().keyword.valueText());
        return true;
    }
    if (const auto* member = expr.as_if<MemberAccessExpressionSyntax>()) {
        if (!object_path_of(*member->left, path, qualifier))
            return false;
        path.emplace_back(member->name.valueText());
        return true;
    }
    if (const auto* select = expr.as_if<ElementSelectExpressionSyntax>())
        return object_path_of(*select->left, path, qualifier);
    if (const auto* scoped = expr.as_if<ScopedNameSyntax>()) {
        if (scoped->separator.kind == slang::parsing::TokenKind::DoubleColon) {
            // `local::h` is `h` of the class around an inline constraint.
            if (scoped->left->getFirstToken().kind == slang::parsing::TokenKind::LocalKeyword)
                return scoped->left->kind != SyntaxKind::ScopedName &&
                       object_path_of(*scoped->right, path, qualifier);
            qualifier = trim_copy(scoped->left->toString());
            return !qualifier.empty() && object_path_of(*scoped->right, path, qualifier);
        }
        return object_path_of(*scoped->left, path, qualifier) &&
               object_path_of(*scoped->right, path, qualifier);
    }
    return false;
}

/// Whether an element of an array is selected anywhere in the dotted @p name.
static bool has_element_select(const slang::syntax::NameSyntax& name) {
    using namespace slang::syntax;
    if (const auto* scoped = name.as_if<ScopedNameSyntax>())
        return has_element_select(*scoped->left) || has_element_select(*scoped->right);
    return name.kind == SyntaxKind::IdentifierSelectName;
}

/// Fills @p target with what @p node constructs: the class it names
/// (`C::new(...)`), or the type of the declaration, assignment or return it is
/// the value of.  False when nothing around it gives one (`f(new(...))`).
static bool constructor_target(const slang::SourceManager& sm,
                               const slang::syntax::NewClassExpressionSyntax& node,
                               DefinitionTarget& target) {
    using namespace slang::syntax;
    if (const auto* scoped = node.scopedNew->as_if<ScopedNameSyntax>()) {
        target.constructed_type = render_syntax_node_text(sm, *scoped->left);
        return !target.constructed_type.empty();
    }
    const SyntaxNode* value = &node;
    const SyntaxNode* parent = node.parent;
    while (parent && parent->kind == SyntaxKind::ParenthesizedExpression)
        value = std::exchange(parent, parent->parent);
    if (!parent)
        return false;

    if (const auto* assignment = parent->as_if<BinaryExpressionSyntax>()) {
        return (assignment->kind == SyntaxKind::AssignmentExpression ||
                assignment->kind == SyntaxKind::NonblockingAssignmentExpression) &&
               assignment->right.get() == value &&
               object_path_of(*assignment->left, target.object_path, target.package_qualifier);
    }
    if (parent->kind == SyntaxKind::EqualsValueClause && parent->parent &&
        parent->parent->kind == SyntaxKind::Declarator) {
        const DataTypeSyntax* type = nullptr;
        if (const SyntaxNode* declaration = parent->parent->parent) {
            if (const auto* data = declaration->as_if<DataDeclarationSyntax>())
                type = data->type;
            else if (const auto* local = declaration->as_if<LocalVariableDeclarationSyntax>())
                type = local->type;
            else if (const auto* loop = declaration->as_if<ForVariableDeclarationSyntax>())
                type = loop->type;
        }
        if (type)
            target.constructed_type = render_syntax_node_text(sm, *type);
        return !target.constructed_type.empty();
    }
    if (parent->kind == SyntaxKind::ReturnStatement) {
        while (parent && parent->kind != SyntaxKind::FunctionDeclaration)
            parent = parent->parent;
        if (parent)
            target.constructed_type = render_syntax_node_text(
                sm, *parent->as<FunctionDeclarationSyntax>().prototype->returnType);
        return !target.constructed_type.empty();
    }
    return false;
}

/// Where the code before @p end of @p source ends: back over white space and
/// `//` comments.  A comment's full stop is not the dot of `a.b`.
static size_t code_end_before(std::string_view source, size_t end) {
    bool on_line_of_code = true;
    while (end > 0) {
        if (std::isspace(static_cast<unsigned char>(source[end - 1]))) {
            on_line_of_code &= source[--end] != '\n';
            continue;
        }
        if (on_line_of_code)
            return end;
        size_t i = source.rfind('\n', end - 1) + 1; // npos + 1 is 0
        bool in_string = false;
        for (; i < end; ++i) {
            if (in_string && source[i] == '\\')
                ++i;
            else if (source[i] == '"')
                in_string = !in_string;
            else if (!in_string && source.substr(i, 2) == "//")
                break;
        }
        if (i >= end)
            return end;
        end = i;
        on_line_of_code = true;
    }
    return 0;
}

/// Classifies the token under each of a set of cursors in one walk.
///
/// One cursor is go-to-definition; many are find_references() asking about
/// every token spelled like its target, which used to cost one walk of the
/// whole file per token.  Each cursor keeps the first answer the walk gives it,
/// so a node that claims one cursor still descends for the others.
struct DefinitionTargetVisitor : public slang::syntax::SyntaxVisitor<DefinitionTargetVisitor> {
    const slang::SourceManager& sm;
    const std::string& uri;
    // Sorted and unique: (line, col).
    std::vector<std::pair<int, int>> cursors;
    std::vector<DefinitionTarget> targets;
    // A macro body token whose expansion covers the cursor.  Held aside rather
    // than accepted outright: the same expansion also covers the arguments the
    // user typed, and an identifier there is the better answer.  Body tokens are
    // visited first, so the walk has to continue past them to find out.
    std::vector<DefinitionTarget> macro_targets;
    size_t unclaimed;
    std::string current_module;
    std::string current_package;
    std::string current_class;
    // Inside `function ... C::m(...)` written outside C (current_class is C).
    bool in_out_of_block = false;
    // Whether `new` is a target: for signature help, which asks about calls.
    bool constructors = false;
    CursorSubtreeFilter filter;

    DefinitionTargetVisitor(const slang::SourceManager& sm, const std::string& uri,
                            std::vector<std::pair<int, int>> sorted_cursors)
        : sm(sm), uri(uri), cursors(std::move(sorted_cursors)), targets(cursors.size()),
          macro_targets(cursors.size()), unclaimed(cursors.size()), filter(sm, uri) {}

    /// Enters only subtrees an unclaimed cursor can be in; the context
    /// (current_module and the rest) comes from ancestors, which are entered.
    template <typename T>
    void visit(const T& node) {
        if (unclaimed == 0 || !filter.may_hold(node, cursors, [this](size_t i) {
                return targets[i].kind == DefinitionTargetKind::None;
            }))
            return;
        SyntaxVisitor<DefinitionTargetVisitor>::visit(node);
    }

    DefinitionTarget result(size_t i) const {
        return targets[i].kind != DefinitionTargetKind::None ? targets[i] : macro_targets[i];
    }

    std::pair<size_t, size_t> cursors_in(slang::SourceRange range) const {
        return cursor_span(sm, cursors, range, uri);
    }

    /// The target slot of the still-unclaimed cursor @p token covers, if any.
    /// The caller fills it in, which claims it.
    DefinitionTarget* unclaimed_cursor_in(const slang::parsing::Token& token) {
        if (!token || !token.location().valid() || unclaimed == 0)
            return nullptr;
        const auto [first, last] = cursors_in(visible_range_for_token(sm, token));
        for (size_t i = first; i < last; ++i) {
            if (targets[i].kind == DefinitionTargetKind::None) {
                --unclaimed;
                return &targets[i];
            }
        }
        return nullptr;
    }

    /// The cursor @p token may claim as a definite target, if any.
    ///
    /// visitToken() already defers macro-body tokens: their expansion range is
    /// the whole invocation, which also covers the arguments the user typed, so
    /// an identifier written in those arguments is the better answer and the
    /// walk has to continue past the body token to find it.  The typed node
    /// handlers need the same rule.  Without it the type name in a macro body
    /// such as `` `define COPY(ARG) function void f(peer_t rhs); ARG = rhs.ARG;
    /// endfunction `` claims a cursor sitting on `cfg` in `` `COPY(cfg) `` and
    /// resolves to peer_t instead of the user's own declaration.
    DefinitionTarget* claim(const slang::parsing::Token& token) {
        if (token && token.location().valid() && sm.isMacroLoc(token.location()) &&
            !sm.isMacroArgLoc(token.location()))
            return nullptr;
        return unclaimed_cursor_in(token);
    }

    /// Whole dotted receiver written before @p token, outermost first.
    ///
    /// Scanning back only one word stops at the second dot of `a.b.c`, which is
    /// why a chain deeper than one hop used to resolve to nothing.
    std::vector<std::string> receiver_chain_before_member_dot(
        const slang::parsing::Token& token) const {
        if (!token || !token.location().valid())
            return {};
        // Ask the question of the text the user actually typed; see the note in
        // object_before_member_dot() about macro arguments.
        auto loc = token.location();
        if (sm.isMacroArgLoc(loc))
            loc = sm.getFullyOriginalLoc(loc);
        if (!loc.valid())
            return {};
        const auto source = sm.getSourceText(loc.buffer());
        size_t i = loc.offset();
        if (i > source.size())
            return {};

        // Bounded: a receiver deeper than this is not something the compact
        // index can follow anyway, and the cap keeps the scan off the hot path.
        constexpr size_t kMaxReceiverChain = 8;
        std::vector<std::string> chain;
        while (chain.size() < kMaxReceiverChain) {
            i = code_end_before(source, i);
            if (i == 0 || source[i - 1] != '.')
                break;
            --i;
            i = code_end_before(source, i);
            const size_t end = i;
            while (i > 0 && syntax_fragment_edge_is_wordlike(source[i - 1]))
                --i;
            if (i == end)
                break;
            chain.emplace_back(source.substr(i, end - i));
        }
        std::reverse(chain.begin(), chain.end());
        return chain;
    }

    std::string object_before_member_dot(const slang::parsing::Token& token) const {
        if (!token || !token.location().valid())
            return {};
        // Ask the question of the text the user actually typed.  A macro
        // argument is expanded into the macro's body, so scanning backwards from
        // the expansion buffer sees whatever the body put in front of it: in
        // `` `define COPY(ARG) ARG = rhs.ARG; ``, the second ARG is preceded by
        // "rhs." there, and `` `COPY(cfg) `` would be read as `rhs.cfg` even
        // though the user wrote a bare `cfg`.  At the call site the same token is
        // preceded by "(", so no member access is inferred.
        auto loc = token.location();
        if (sm.isMacroArgLoc(loc))
            loc = sm.getFullyOriginalLoc(loc);
        if (!loc.valid())
            return {};
        const auto source = sm.getSourceText(loc.buffer());
        size_t i = loc.offset();
        if (i > source.size())
            return {};
        i = code_end_before(source, i);
        if (i == 0 || source[i - 1] != '.')
            return {};
        --i;
        i = code_end_before(source, i);
        const size_t end = i;
        while (i > 0 && syntax_fragment_edge_is_wordlike(source[i - 1]))
            --i;
        if (i == end)
            return {};
        return std::string(source.substr(i, end - i));
    }

    void handle(const slang::syntax::ModuleDeclarationSyntax& node) {
        if (auto* target = claim(node.header->name)) {
            target->kind = DefinitionTargetKind::Generic;
            target->name = std::string(node.header->name.valueText());
            target->scope_module = current_module;
            target->scope_package = current_package;
        }

        auto previous_module = current_module;
        auto previous_package = current_package;
        const bool is_package = node.kind == slang::syntax::SyntaxKind::PackageDeclaration;
        current_module = std::string(node.header->name.valueText());
        if (is_package)
            current_package = current_module;
        visitDefault(node);
        current_module = std::move(previous_module);
        current_package = std::move(previous_package);
    }

    // Tracked so an unqualified name inside a class body can be resolved
    // against that class and the classes it extends.
    void handle(const slang::syntax::ClassDeclarationSyntax& node) {
        auto previous_class = current_class;
        current_class = std::string(node.name.valueText());
        visitDefault(node);
        current_class = std::move(previous_class);
    }

    // `function void C::m(...)` written outside the class body: its body
    // resolves names (`super.m`, inherited members) against C, as if inside it.
    void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
        const auto* scoped =
            current_class.empty() && node.prototype && node.prototype->name
                ? node.prototype->name->as_if<slang::syntax::ScopedNameSyntax>()
                : nullptr;
        if (!scoped || !scoped->left || !scoped->left->getLastToken()) {
            visitDefault(node);
            return;
        }
        current_class = std::string(scoped->left->getLastToken().valueText());
        in_out_of_block = true;
        visitDefault(node);
        in_out_of_block = false;
        current_class.clear();
    }

    void handle(const slang::syntax::HierarchyInstantiationSyntax& node) {
        if (auto* target = claim(node.type)) {
            target->kind = DefinitionTargetKind::Instance;
            target->name = std::string(node.type.valueText());
            target->module_name = target->name;
            target->scope_module = current_module;
            target->scope_package = current_package;
        }

        const std::string module_name(node.type.valueText());
        if (node.parameters) {
            for (const auto* parameter : node.parameters->parameters) {
                const auto* named =
                    parameter ? parameter->as_if<slang::syntax::NamedParamAssignmentSyntax>()
                              : nullptr;
                if (!named)
                    continue;
                if (auto* target = claim(named->name)) {
                    target->kind = DefinitionTargetKind::NamedParameter;
                    target->name = std::string(named->name.valueText());
                    target->module_name = module_name;
                    target->scope_module = current_module;
                    target->scope_package = current_package;
                }
            }
        }

        for (const auto* instance : node.instances) {
            if (!instance)
                continue;
            if (instance->decl) {
                if (auto* target = claim(instance->decl->name)) {
                    target->kind = DefinitionTargetKind::Instance;
                    target->name = std::string(instance->decl->name.valueText());
                    target->module_name = module_name;
                    target->scope_module = current_module;
                    target->scope_package = current_package;
                }
            }

            for (const auto* connection : instance->connections) {
                if (!connection)
                    continue;
                const auto* named = connection->as_if<slang::syntax::NamedPortConnectionSyntax>();
                if (!named)
                    continue;
                if (auto* target = claim(named->name)) {
                    target->kind = DefinitionTargetKind::NamedPort;
                    target->name = std::string(named->name.valueText());
                    target->module_name = module_name;
                    target->scope_module = current_module;
                    target->scope_package = current_package;
                }
            }
        }
        visitDefault(node);
    }

    void handle(const slang::syntax::InvocationExpressionSyntax& node) {
        const auto* callee = node.left->as_if<slang::syntax::IdentifierNameSyntax>();
        if (!callee || !node.arguments) {
            visitDefault(node);
            return;
        }

        const std::string subroutine_name(callee->identifier.valueText());
        for (const auto* argument : node.arguments->parameters) {
            if (!argument)
                continue;
            const auto* named = argument->as_if<slang::syntax::NamedArgumentSyntax>();
            if (!named)
                continue;
            if (auto* target = claim(named->name)) {
                target->kind = DefinitionTargetKind::NamedArgument;
                target->name = std::string(named->name.valueText());
                target->subroutine_name = subroutine_name;
                target->scope_module = current_module;
                target->scope_package = current_package;
            }
        }

        visitDefault(node);
    }

    // `pkg::WIDTH`, `pkg::byte_t`, `pkg::my_class`.
    //
    // Without this handler the qualifier is lost: NamedTypeSyntax's as_if to
    // IdentifierNameSyntax fails for a scoped name, so the cursor falls through
    // to visitToken() and is reported as a bare Generic identifier, which then
    // happily resolves to a same-named local declaration.
    //
    // Only the right-hand identifier becomes a PackageMember.  A cursor on the
    // left half is a reference to the package itself and already resolves, so it
    // must keep going through the default walk.
    void handle(const slang::syntax::ScopedNameSyntax& node) {
        if (constructors && node.left && node.right &&
            node.separator.kind == slang::parsing::TokenKind::Dot) {
            if (const auto* right = node.right->as_if<slang::syntax::IdentifierNameSyntax>())
                claim_member_call(right->identifier, *node.left);
            visitDefault(node);
            return;
        }
        // slang uses ScopedNameSyntax for both `pkg::name` and dotted
        // hierarchical/member names such as `fifo_entry.valid`.  Only the `::`
        // form is a package qualification; the dotted form belongs to the
        // member-access path and must not be intercepted here.
        if (!node.left || !node.right ||
            node.separator.kind != slang::parsing::TokenKind::DoubleColon) {
            // …with one exception: a dotted name whose receiver carries a
            // select (`g_lane[0].acc`) parses as ScopedNameSyntax, not as a
            // MemberAccessExpressionSyntax, so nothing below records the
            // receiver.  The cursor then reached visitToken() as a bare
            // identifier and resolved to whatever same-named signal the
            // enclosing module happened to declare — a different object.
            //
            // Deliberately narrow: only `receiver[i].member`, the shape the
            // deeper hierarchical walk cannot start from.  Longer paths
            // (`u_dut.u_leaf.sig`) already resolve through the instance and
            // hierarchy machinery, and claiming them here would take that away.
            // In a class the path is one of handles, whatever its length, and
            // `this.regs[i].f` is as much a select as `regs[i].f`.
            if (node.left && node.right &&
                node.separator.kind == slang::parsing::TokenKind::Dot &&
                (node.left->kind == slang::syntax::SyntaxKind::IdentifierSelectName ||
                 (!current_class.empty() && has_element_select(*node.left)))) {
                if (const auto* right =
                        node.right->as_if<slang::syntax::IdentifierNameSyntax>()) {
                    std::vector<std::string> chain;
                    std::string qualifier;
                    if (object_path_of(*node.left, chain, qualifier) && qualifier.empty()) {
                        if (auto* target = claim(right->identifier)) {
                            target->kind = DefinitionTargetKind::ClassMember;
                            target->name = std::string(right->identifier.valueText());
                            target->object_path = std::move(chain);
                            target->object_name = target->object_path.back();
                            target->scope_module = current_module;
                            target->scope_package = current_package;
                            target->scope_class = current_class;
                        }
                    }
                }
            }
            visitDefault(node);
            return;
        }

        // The qualifier is usually a bare IdentifierNameSyntax (`pkg::name`), but
        // a parameterized class qualifier (`uvm_config_db #(T)::get`) parses as
        // ClassNameSyntax instead — same identifier, plus a parameter list this
        // lookup doesn't need. Accept either so a parameterized-class static
        // method call isn't left to fall through to an unscoped bare lookup.
        slang::parsing::Token right_identifier;
        if (const auto* name = node.right->as_if<slang::syntax::IdentifierNameSyntax>())
            right_identifier = name->identifier;
        else if (const auto* select = node.right->as_if<slang::syntax::IdentifierSelectNameSyntax>())
            right_identifier = select->identifier; // `C::list[i]`
        slang::parsing::Token left_identifier;
        std::string left_owner;
        if (const auto* left_id = node.left->as_if<slang::syntax::IdentifierNameSyntax>())
            left_identifier = left_id->identifier;
        else if (const auto* left_class = node.left->as_if<slang::syntax::ClassNameSyntax>())
            left_identifier = left_class->identifier;
        else if (const auto* left_scoped = node.left->as_if<slang::syntax::ScopedNameSyntax>()) {
            // Two hops: `my_item::type_id::create`.  The qualifier that matters
            // for `create` is `type_id`, but that alias is only identifiable
            // together with the class that declares it, so carry `my_item` too.
            //
            // Without this the whole expression fell through to the unqualified
            // walk, which resolves `create` against the enclosing class -- and in
            // UVM that class always has one, generated by the same factory macro
            // that declares `type_id`.
            if (left_scoped->separator.kind == slang::parsing::TokenKind::DoubleColon &&
                left_scoped->left && left_scoped->right) {
                if (const auto* alias =
                        left_scoped->right->as_if<slang::syntax::IdentifierNameSyntax>())
                    left_identifier = alias->identifier;
                else if (const auto* cls =
                             left_scoped->right->as_if<slang::syntax::ClassNameSyntax>())
                    left_identifier = cls->identifier;
                if (const auto* owner =
                        left_scoped->left->as_if<slang::syntax::IdentifierNameSyntax>())
                    left_owner = std::string(owner->identifier.valueText());
                else if (const auto* owner_class =
                             left_scoped->left->as_if<slang::syntax::ClassNameSyntax>())
                    left_owner = std::string(owner_class->identifier.valueText());
            }
        }

        if (left_identifier && right_identifier) {
            if (auto* target = claim(right_identifier)) {
                target->kind = DefinitionTargetKind::PackageMember;
                target->name = std::string(right_identifier.valueText());
                target->package_qualifier = std::string(left_identifier.valueText());
                target->qualifier_scope = std::move(left_owner);
                if (!scope_path_of(sm, *node.left, target->qualifier_path))
                    target->qualifier_path.clear();
                target->scope_module = current_module;
                target->scope_package = current_package;
                target->scope_class = current_class;
            }
        }

        visitDefault(node);
    }

    // `import pkg::NAME;` — a PackageImportItemSyntax carries bare tokens rather
    // than a ScopedNameSyntax, so it needs its own handler.  This is the case
    // where a package-qualified name would otherwise resolve to a local
    // declaration of the same name.
    void handle(const slang::syntax::PackageImportItemSyntax& node) {
        if (auto* target = claim(node.item)) {
            target->kind = DefinitionTargetKind::PackageMember;
            target->name = std::string(node.item.valueText());
            target->package_qualifier = std::string(node.package.valueText());
            target->scope_module = current_module;
            target->scope_package = current_package;
        }
        visitDefault(node);
    }

    /// Receiver identifiers of a member-access expression, outermost first.
    ///
    /// An element select is transparent here: every copy of a generate loop
    /// shares one declaration, so `gen[0].u.sig` resolves like `gen.u.sig`.
    static void collect_receiver_chain(const slang::syntax::ExpressionSyntax* expr,
                                       std::vector<std::string>& out) {
        if (!expr || out.size() > 8)
            return;
        if (const auto* ident = expr->as_if<slang::syntax::IdentifierNameSyntax>()) {
            out.emplace_back(ident->identifier.valueText());
            return;
        }
        if (const auto* member = expr->as_if<slang::syntax::MemberAccessExpressionSyntax>()) {
            collect_receiver_chain(member->left, out);
            out.emplace_back(member->name.valueText());
            return;
        }
        if (const auto* select = expr->as_if<slang::syntax::ElementSelectExpressionSyntax>())
            collect_receiver_chain(select->left, out);
    }

    void handle(const slang::syntax::NewClassExpressionSyntax& node) {
        // `super.new(...)` is a member of the base, which visitToken() claims.
        const auto* scoped = node.scopedNew->as_if<slang::syntax::ScopedNameSyntax>();
        const bool is_member =
            scoped && scoped->separator.kind != slang::parsing::TokenKind::DoubleColon;
        DefinitionTarget found;
        if (constructors && !is_member && constructor_target(sm, node, found)) {
            if (auto* target = claim(node.scopedNew->getLastToken())) {
                found.kind = DefinitionTargetKind::Constructor;
                found.name = "new";
                found.scope_module = current_module;
                found.scope_package = current_package;
                found.scope_class = current_class;
                *target = std::move(found);
            }
        }
        visitDefault(node);
    }

    /// The callee of `receiver.name(...)`, with the receiver read from the tree.
    /// A receiver that is not a path of names (`get().item`) leaves the path
    /// empty: its last name alone would be looked up as some other object.
    void claim_member_call(const slang::parsing::Token& name,
                           const slang::syntax::ExpressionSyntax& receiver) {
        auto* target = claim(name);
        if (!target)
            return;
        target->kind = DefinitionTargetKind::ClassMember;
        target->name = std::string(name.valueText());
        if (object_path_of(receiver, target->object_path, target->package_qualifier))
            target->object_name = target->object_path.back();
        else {
            target->object_path.clear();
            target->package_qualifier.clear();
            const auto* call = receiver.as_if<slang::syntax::InvocationExpressionSyntax>();
            const auto* scoped =
                call ? call->left->as_if<slang::syntax::ScopedNameSyntax>() : nullptr;
            const auto* method =
                scoped ? scoped->right->as_if<slang::syntax::IdentifierNameSyntax>() : nullptr;
            if (method && scoped->separator.kind == slang::parsing::TokenKind::DoubleColon &&
                scope_path_of(sm, *scoped->left, target->qualifier_path) &&
                !target->qualifier_path.empty())
                target->receiver_call = std::string(method->identifier.valueText());
        }
        target->scope_module = current_module;
        target->scope_package = current_package;
        target->scope_class = current_class;
    }

    void handle(const slang::syntax::MemberAccessExpressionSyntax& node) {
        if (constructors)
            claim_member_call(node.name, *node.left);
        else if (auto* target = claim(node.name)) {
            target->kind = DefinitionTargetKind::ClassMember;
            target->name = std::string(node.name.valueText());
            collect_receiver_chain(node.left, target->object_path);
            target->object_name =
                target->object_path.empty() ? std::string{} : target->object_path.back();
            target->scope_module = current_module;
            target->scope_package = current_package;
        }
        visitDefault(node);
    }

    void handle(const slang::syntax::NamedTypeSyntax& node) {
        if (const auto* identifier = node.name->as_if<slang::syntax::IdentifierNameSyntax>()) {
            if (auto* target = claim(identifier->identifier)) {
                target->kind = DefinitionTargetKind::Generic;
                target->name = std::string(identifier->identifier.valueText());
                target->scope_module = current_module;
                target->scope_package = current_package;
            }
        }
        visitDefault(node);
    }

    void visitToken(slang::parsing::Token token) {
        if (unclaimed == 0 || !token || !token.location().valid())
            return;

        if (sm.isMacroLoc(token.location()) && !sm.isMacroArgLoc(token.location())) {
            auto macro_name = sm.getMacroName(token.location());
            if (macro_name.empty())
                return;
            // Only the `NAME itself: the range runs on over the arguments, and
            // a `INNER written in one of them names INNER, not this macro.
            const auto range = sm.getExpansionRange(token.location());
            const auto name_end = range.start() + 1 + macro_name.size();
            const auto [first, last] = cursors_in(
                {range.start(), name_end < range.end() ? name_end : range.end()});
            for (size_t i = first; i < last; ++i) {
                if (targets[i].kind != DefinitionTargetKind::None ||
                    macro_targets[i].kind != DefinitionTargetKind::None)
                    continue;
                macro_targets[i].kind = DefinitionTargetKind::Macro;
                macro_targets[i].name = std::string(macro_name);
                macro_targets[i].scope_module = current_module;
                macro_targets[i].scope_package = current_package;
            }
            return;
        }

        // `new` is lexed as a keyword, not an identifier, so `super.new(...)`
        // never reached the member-access branch and resolved to nothing --
        // while `super.arm(...)` right next to it worked.  The constructor is
        // indexed like any other method; only this classification was missing.
        const bool is_member_name_token =
            token.kind == slang::parsing::TokenKind::Identifier ||
            token.kind == slang::parsing::TokenKind::NewKeyword;
        if (!is_member_name_token)
            return;
        auto* target = unclaimed_cursor_in(token);
        if (!target)
            return;
        auto object_path = receiver_chain_before_member_dot(token);
        // A bare `new` is an object creation, not a name the user can be asking
        // about; only `receiver.new` is a member reference.
        if (object_path.empty() && token.kind == slang::parsing::TokenKind::NewKeyword) {
            ++unclaimed;
            return;
        }
        target->name = std::string(token.valueText());
        target->scope_module = current_module;
        target->scope_package = current_package;
        // The receiver of `obj.member` inside a class body is looked up in that
        // class, so the enclosing class has to travel with the target just as it
        // does for unqualified names.
        target->scope_class = current_class;
        if (object_path.empty()) {
            // A bare name in an out-of-block body may be a formal or local
            // shadowing a field; that body's names resolve as they did before
            // it had a class, and only `this.`/`super.`/handle access uses it.
            // A callee is no variable: `C::m` calls C's methods by bare name.
            if (in_out_of_block && !constructors)
                target->body_class = std::exchange(target->scope_class, {});
            target->kind = DefinitionTargetKind::Generic;
            return;
        }
        target->kind = DefinitionTargetKind::ClassMember;
        target->object_name = object_path.back();
        target->object_path = std::move(object_path);
    }
};

/// Sorted, without duplicates: the order DefinitionTargetVisitor takes.
static std::vector<std::pair<int, int>> sorted_cursors(std::vector<std::pair<int, int>> cursors) {
    std::sort(cursors.begin(), cursors.end());
    cursors.erase(std::unique(cursors.begin(), cursors.end()), cursors.end());
    return cursors;
}

static DefinitionTarget definition_target_at(const slang::syntax::SyntaxTree& tree,
                                             const std::string& uri, int line, int col,
                                             bool constructors = false) {
    DefinitionTargetVisitor visitor(tree.sourceManager(), uri, {{line, col}});
    visitor.constructors = constructors;
    visitor.filter.enabled = !cursors_in_define(tree, visitor.cursors);
    tree.root().visit(visitor);
    return visitor.result(0);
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
                                                        const DefinitionTarget& target,
                                                        const Location& definition) {
    // A member spelled once per owner cannot be identified by location alone
    // when every owner's copy expands from the same macro body: UVM's factory
    // macros give each registered class its own `type_id`, and all of them
    // report the macro's own line.  The location scan below would hand back
    // whichever class was indexed first.  When the cursor named the owner
    // (`lv_full_item::type_id`), resolve under that owner instead.
    if (!target.package_qualifier.empty() && !target.name.empty()) {
        const auto key = package_scoped_key(target.package_qualifier, target.name);
        if (auto it = idx.package_type_by_scoped_name.find(key);
            it != idx.package_type_by_scoped_name.end() && it->second < idx.typedefs.size()) {
            const auto& td = idx.typedefs[it->second];
            return symbol_info_for_typedef_entry(td, td.name, definition);
        }
    }

    // Otherwise try an exact definition-location lookup.  This is the most
    // robust path for closed project files because the clicked token may be
    // classified only as a generic identifier, while `definition_of_state()`
    // has already resolved the exact declaration in a SyntaxIndex shard.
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

    if (target.kind == DefinitionTargetKind::Instance) {
        auto it = idx.module_by_name.find(target.module_name);
        if (it == idx.module_by_name.end())
            return std::nullopt;
        return SymbolInfo{.name = target.module_name,
                          .kind = "module",
                          .detail = "module",
                          .doc = module_doc_from_entry(idx.modules[it->second]),
                          .line = definition.line,
                          .col = definition.col};
    }
    if (target.kind == DefinitionTargetKind::NamedPort) {
        auto mit = idx.module_by_name.find(target.module_name);
        if (mit == idx.module_by_name.end())
            return std::nullopt;
        const auto& mod = idx.modules[mit->second];
        auto pit = mod.port_by_name.find(target.name);
        if (pit == mod.port_by_name.end())
            return std::nullopt;
        const auto& port = mod.ports[pit->second];
        return SymbolInfo{.name = target.name,
                          .kind = "port",
                          .detail = port.decl_type.empty() ? port.type : port.decl_type,
                          .line = definition.line,
                          .col = definition.col};
    }
    if (target.kind == DefinitionTargetKind::NamedParameter) {
        auto mit = idx.module_by_name.find(target.module_name);
        if (mit == idx.module_by_name.end())
            return std::nullopt;
        const auto& mod = idx.modules[mit->second];
        auto pit = mod.port_by_name.find(target.name);
        if (pit == mod.port_by_name.end())
            return std::nullopt;
        const auto& port = mod.ports[pit->second];
        std::string detail = port.type;
        if (!port.default_value.empty())
            detail += " = " + port.default_value;
        return SymbolInfo{.name = target.name,
                          .kind = "parameter",
                          .detail = detail,
                          .line = definition.line,
                          .col = definition.col};
    }
    if (target.kind == DefinitionTargetKind::ClassMember) {
        for (const auto& cls : idx.classes) {
            for (const auto& f : cls.fields) {
                if (f.name == target.name)
                    return SymbolInfo{.name = target.name,
                                      .kind = "variable",
                                      .detail = f.type,
                                      .line = definition.line,
                                      .col = definition.col};
            }
            for (const auto& m : cls.methods) {
                if (m.name == target.name)
                    return SymbolInfo{
                        .name = target.name,
                        .kind = m.is_task ? "task" : "function",
                        .detail = m.is_task ? "task" : "function",
                        .doc = method_entry_hover_doc(m),
                        .line = definition.line,
                        .col = definition.col};
            }
        }
        return std::nullopt;
    }
    if (target.kind == DefinitionTargetKind::Generic) {
        // function/task first
        for (const auto& v : idx.values) {
            if (v.name != target.name)
                continue;
            if (v.kind != "function" && v.kind != "task")
                continue;
            std::string doc;
            if (!v.signature.empty())
                doc = v.signature;
            return SymbolInfo{.name = target.name,
                              .kind = v.kind,
                              .detail = v.kind,
                              .doc = std::move(doc),
                              .line = definition.line,
                              .col = definition.col};
        }
        // typedef/enum/struct
        auto tit = idx.typedef_by_name.find(target.name);
        if (tit != idx.typedef_by_name.end()) {
            return symbol_info_for_typedef_entry(idx.typedefs[tit->second], target.name,
                                                 definition);
        }
        // variable/net/parameter/localparam
        for (const auto& v : idx.values) {
            if (v.name == target.name) {
                return SymbolInfo{.name = target.name,
                                  .kind = v.kind.empty() ? "variable" : v.kind,
                                  .detail = v.type,
                                  .line = definition.line,
                                  .col = definition.col};
            }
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

    auto ident = extract_ident(state->text, line, col);
    if (ident.empty())
        return std::nullopt;

    if (const auto* macro = macro_definition_in_effect_at(*state->tree, line, col))
        return macro_info(state->tree->sourceManager(), uri, *macro);

    auto target = definition_target_at(*state->tree, uri, line, col);
    // Nearest-first, and shared with the definition_of_state() call below: a
    // macro two projects both define is the same ambiguity a module is, and
    // hover answering from one project while go-to-definition answers from the
    // other is the disagreement this ordering exists to prevent.
    auto extra_files = ranked_extra_files(*state);

    // A macro this file's own parse never saw defined (it comes from an earlier
    // file of the compilation unit) is no Macro target; spot it by its
    // backtick, as definition_of_state() does.
    std::string macro_name = target.kind == DefinitionTargetKind::Macro ? target.name : "";
    if (target.kind == DefinitionTargetKind::None || target.name.empty()) {
        if (auto span = extract_ident_span(state->text, line, col);
            span && is_backtick_identifier(state->text, line, span->start_col))
            macro_name = span->text;
    }
    if (!macro_name.empty()) {
        if (auto info = find_macro_info(*state->tree, uri, macro_name))
            return info;
        if (auto info = first_ranked_tree_answer(
                *extra_files, &uri,
                [&](const slang::syntax::SyntaxTree& tree, const std::string& tree_uri) {
                    return find_macro_info(tree, tree_uri, macro_name);
                }))
            return info;
        if (auto info = first_ranked_answer<ExtraFileInfo>(
                *extra_files, &uri, [&](const ExtraFileInfo& extra) {
                    return find_macro_info(extra.index_ref(), extra.uri, macro_name);
                }))
            return info;
        // A backticked name nobody defines is a directive (`timescale, `ifdef,
        // ...) or a typo: fall through so hover stays quiet on it.
        if (target.kind == DefinitionTargetKind::Macro)
            return SymbolInfo{
                .name = macro_name, .kind = "macro", .detail = "(empty)", .line = line, .col = col};
    }

    // Reuse the extra-file snapshot already collected for hover.  Calling
    // definition_of() here would collect the same snapshot again, and for open
    // filelist entries that can mean repeating live-buffer index work during a
    // single user-visible hover request.
    auto definition = definition_of_state(*state, uri, line, col, *extra_files, &uri, nullptr,
                                          DefinitionUse::Click);
    // Miss path only, mirroring definition_of(): a hierarchical path such as
    // `u_dut.g_lane[0].acc` is resolved by the walk below, not by the scope
    // lookups above, and without this hover stays empty on a token that
    // go-to-definition answers.
    if (!definition)
        definition = hierarchical_definition(*state, uri, line, col);
    if (definition) {
        std::string name = target.name.empty() ? ident : target.name;

        // The current document's SyntaxTree may contain tokens whose actual
        // source URI is an included file, for example:
        //
        //     // memory_top.sv
        //     `include "params.svh"   // defines typedef enum ... state_t;
        //     state_t state;
        //
        // `definition_of_state()` correctly reports the typedef location as
        // params.svh, but that declaration is still inside this live SyntaxTree.
        // Restricting the rich AST hover path to `definition->uri == uri` made
        // included-file typedefs, parameters, variables, and class members fall
        // through to the bare "symbol" fallback whenever the include file was
        // not also listed as an extra/project file.  Always try the current tree
        // first; token_at_location() matches exact URI/line/column, so this does
        // not steal metadata for definitions that only exist in a different
        // shard.
        if (auto info = symbol_info_from_definition(*state->tree, uri, name, *definition, nullptr,
                                                    target.package_qualifier))
            return info;

        if (definition->uri != uri) {
            for (const auto* extra : *extra_files) {
                if (extra->uri != definition->uri || !extra->state || !extra->state->tree)
                    continue;
                if (auto info = symbol_info_from_definition(*extra->state->tree, extra->uri, name,
                                                            *definition, &extra->index_ref()))
                    return info;
            }
        }

        for (const auto* extra : *extra_files) {
            if (extra->uri != definition->uri)
                continue;
            if (auto info = symbol_info_from_index(extra->index_ref(), target, *definition)) {
                // A generate-block declaration is indexed without its type, so
                // recover it from the declaration's own line — one line read,
                // and only when hover would otherwise show a bare name.
                if (info->detail.empty())
                    info->detail = declaration_type_from_source_line(
                        extra->path, definition->line, definition->col, info->name);
                return info;
            }
            break;
        }

        // A project file's shard also indexes everything it `include`s, and the
        // included header is usually not itself a filelist entry -- UVM lists
        // uvm_pkg.sv, which includes every uvm_*.svh.  Matching shards by URI
        // alone therefore finds nothing for such declarations and hover degrades
        // to a bare name.  Fall back to scanning the shards; the entries carry
        // their own file_id, so the location match stays exact.
        // Skipping the definition's own URI: already tried above.
        if (auto info = first_ranked_answer<ExtraFileInfo>(*extra_files, &definition->uri,
                                            [&](const ExtraFileInfo& extra) {
                                                return symbol_info_from_index(extra.index_ref(),
                                                                              target, *definition);
                                            }))
            return info;
        return SymbolInfo{
            .name = name, .kind = "symbol", .line = definition->line, .col = definition->col};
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
    const slang::SourceManager& sm;
    const std::string& uri;
    const std::vector<std::pair<int, int>>& cursors;
    std::vector<std::optional<IdentifierAtPosition>> results;
    size_t unanswered;
    CursorSubtreeFilter filter;

    IdentifierTokenVisitor(const slang::SourceManager& sm, const std::string& uri,
                           const std::vector<std::pair<int, int>>& cursors)
        : sm(sm), uri(uri), cursors(cursors), results(cursors.size()),
          unanswered(cursors.size()), filter(sm, uri) {}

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
            results[i] = IdentifierAtPosition{
                .name = name,
                .line = token_line,
                .col = token_col,
                .end_col = token_col + lsp_column_width(name),
            };
            --unanswered;
        }
    }
};

/// The Identifier token under each of @p cursors (sorted and unique), in one
/// walk.
static std::vector<std::optional<IdentifierAtPosition>>
identifier_tokens_at(const slang::syntax::SyntaxTree& tree, const std::string& uri,
                     const std::vector<std::pair<int, int>>& cursors) {
    IdentifierTokenVisitor visitor(tree.sourceManager(), uri, cursors);
    visitor.filter.enabled = !cursors_in_define(tree, cursors);
    tree.root().visit(visitor);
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
    return std::nullopt;
}

/// The identifier at a position of this snapshot.  A request holding a snapshot
/// must ask this rather than Analyzer::identifier_at(), which reads the latest
/// document: an edit in between gives a column of a different text.
static std::optional<IdentifierAtPosition>
identifier_in_state(const DocumentState& state, const std::string& uri, int line, int col) {
    if (!state.tree)
        return std::nullopt;
    if (auto found = identifier_tokens_at(*state.tree, uri, {{line, col}}).front())
        return found;
    return macro_identifier_at(state.text, line, col);
}

std::optional<IdentifierAtPosition> Analyzer::identifier_at(const std::string& uri, int line,
                                                            int col) const {
    auto state = get_state(uri);
    if (!state)
        return std::nullopt;
    return identifier_in_state(*state, uri, line, col);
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

// ── Hierarchical references (tb.u_dut.u_sub.sig) ─────────────────────────────
//
// The index already knows every instance and every module's signals; what was
// missing is the walk between them.  Segments are resolved one at a time
// against published index snapshots — no reparse, no project-wide merge — and
// an unresolved segment ends the walk with no answer rather than a same-named
// guess from an unrelated module.

/// Dotted path the cursor sits in, e.g. {"tb","u_dut","g_lanes","u_sub","stage"}
/// for a cursor anywhere in `tb.u_dut.g_lanes[0].u_sub.stage`.  Array indices are
/// dropped; the clicked segment is the last one returned.
static std::vector<std::string> hierarchical_path_at(const std::string& text, int line, int col,
                                                     const IdentifierAtPosition& ident) {
    size_t line_start = 0;
    for (int i = 0; i < line; ++i) {
        line_start = text.find('\n', line_start);
        if (line_start == std::string::npos)
            return {};
        ++line_start;
    }
    size_t line_end = text.find('\n', line_start);
    if (line_end == std::string::npos)
        line_end = text.size();
    const std::string_view src(text.data() + line_start, line_end - line_start);
    (void)col;
    if (ident.col < 0 || ident.col > lsp_column_width(src))
        return {};

    const auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    };

    std::vector<std::string> segments{ident.name};
    // An LSP column, not a byte: `é` before the path is one column and two bytes.
    size_t i = lsp_col_to_byte_offset(text, line_start, ident.col) - line_start;
    while (i > 0) {
        size_t j = i;
        while (j > 0 && std::isspace(static_cast<unsigned char>(src[j - 1])))
            --j;
        if (j == 0 || src[j - 1] != '.')
            break;
        --j; // consume the dot
        while (j > 0 && std::isspace(static_cast<unsigned char>(src[j - 1])))
            --j;
        // An optional array index on the preceding segment: g_lanes[0].
        if (j > 0 && src[j - 1] == ']') {
            const size_t close = j - 1;
            size_t open = close;
            while (open > 0 && src[open - 1] != '[')
                --open;
            if (open == 0)
                break;
            j = open - 1;
            while (j > 0 && std::isspace(static_cast<unsigned char>(src[j - 1])))
                --j;
        }
        const size_t word_end = j;
        while (j > 0 && is_word(src[j - 1]))
            --j;
        if (j == word_end)
            break;
        segments.insert(segments.begin(), std::string(src.substr(j, word_end - j)));
        i = j;
    }
    return segments;
}

/// A module declaration found in an index, together with the index that holds it.
struct HierarchyModule {
    const SyntaxIndex* index{nullptr};
    std::string shard_uri;
    const ModuleEntry* entry{nullptr};
};

static std::optional<Location> hierarchy_location(const SyntaxIndex& index,
                                                  const std::string& shard_uri,
                                                  SourceFileID file_id, int line_one_based,
                                                  int col, int name_length) {
    if (line_one_based <= 0)
        return std::nullopt;
    const auto file_uri = index.source_uri(file_id);
    const int lsp_line = to_lsp_line(line_one_based);
    return Location{file_uri.empty() ? shard_uri : file_uri, lsp_line, col, lsp_line,
                    col + name_length};
}

std::optional<Location> Analyzer::hierarchical_definition(const DocumentState& state,
                                                          const std::string& uri, int line,
                                                          int col) const {
    auto ident = identifier_in_state(state, uri, line, col);
    if (!ident || ident->name.empty())
        return std::nullopt;
    auto segments = hierarchical_path_at(state.text, line, col, *ident);
    if (segments.size() < 2)
        return std::nullopt;

    // Snapshots this walk resolves against: open buffers first (an open file is
    // authoritative for its own declarations), then the published project index.
    std::vector<std::pair<std::string, std::shared_ptr<const DocumentState>>> open_states;
    for_each_state([&](const std::string& state_uri,
                       const std::shared_ptr<const DocumentState>& doc) {
        if (doc && doc->tree)
            open_states.emplace_back(state_uri, doc);
    });
    auto project = project_index_snapshot();

    // Which file is asking.  A name two projects both declare is resolved
    // toward this one; see ProjectIndexSnapshot::find_module().
    const std::string& from_path = state.normalized_path;

    const auto find_module = [&](const std::string& name) -> std::optional<HierarchyModule> {
        for (const auto& [state_uri, doc] : open_states) {
            const auto& index = get_structural_index(*doc);
            const auto it = index.module_by_name.find(name);
            if (it != index.module_by_name.end())
                return HierarchyModule{&index, state_uri, &index.modules[it->second]};
        }
        if (project) {
            const auto* ref = project->find_module(name, from_path);
            if (ref && ref->shard) {
                const auto& index = *ref->shard;
                // The shard's URI is the file it was built from; entries carry
                // their own file_id for `include`d declarations.
                std::string shard_uri;
                for (const auto& shard : project->shards)
                    if (shard.index == ref->shard) {
                        shard_uri = shard.uri;
                        break;
                    }
                return HierarchyModule{&index, shard_uri, &index.modules[ref->module_index]};
            }
        }
        return std::nullopt;
    };

    const auto find_instance = [&](const HierarchyModule& owner,
                                   const std::string& name) -> const InstanceEntry* {
        for (const auto& inst : owner.index->instances)
            if (inst.parent_module == owner.entry->name && inst.instance_name == name)
                return &inst;
        return nullptr;
    };

    // First segment: the enclosing module itself, an instance in it, or a module
    // named directly.
    std::optional<HierarchyModule> current;
    size_t next = 1;
    if (auto module = find_module(segments[0])) {
        current = std::move(module);
    } else {
        // `u_dut.sig` written inside the testbench: resolve the instance against
        // whichever module in this document declares it.
        const auto& own_index = get_structural_index(state);
        for (const auto& inst : own_index.instances) {
            if (inst.instance_name != segments[0])
                continue;
            current = find_module(inst.module_name);
            break;
        }
        if (!current && segments.size() > 2) {
            // `g_lanes[0].u_leaf.sig`: the first segment is a generate block
            // label.  A generate block is not a module and not an instance, and
            // instances written inside one are filed under the enclosing module,
            // so the label can be skipped — but only once the next segment is
            // confirmed to be an instance, so an unknown name cannot silently
            // disappear.  Same rule the middle of the walk already applies.
            for (const auto& inst : own_index.instances) {
                if (inst.instance_name != segments[1])
                    continue;
                current = find_module(inst.module_name);
                next = 2;
                break;
            }
        }
        if (!current)
            return std::nullopt;
    }

    // Declaration inside a named generate block of the module reached so far.
    const auto find_generate_member = [&](const HierarchyModule& owner, std::string_view label,
                                          std::string_view name) -> const ValueEntry* {
        for (const auto& value : owner.index->values) {
            if (value.name != name || value.generate_label != label ||
                value.parent_scope != owner.entry->name)
                continue;
            return &value;
        }
        return nullptr;
    };

    for (; next + 1 < segments.size(); ++next) {
        const auto* inst = find_instance(*current, segments[next]);
        if (!inst) {
            // A named generate block sits in the path but is not an instance —
            // the index records instances inside a generate under the enclosing
            // module.  Skip the segment only when the next one really is an
            // instance of the module reached so far, so an unknown name cannot
            // silently disappear.
            if (next + 2 < segments.size() && find_instance(*current, segments[next + 1]))
                continue;
            // `dut.g_lane[0].acc`: the block is the last hop and the leaf is one
            // of its declarations, which carries the label in the index.
            if (next + 2 == segments.size()) {
                if (const auto* value =
                        find_generate_member(*current, segments[next], segments.back()))
                    return hierarchy_location(*current->index, current->shard_uri, value->file_id,
                                              value->line, value->col,
                                              (int)segments.back().size());
            }
            return std::nullopt;
        }
        auto target = find_module(inst->module_name);
        if (!target)
            return std::nullopt;
        current = std::move(target);
    }

    // Last segment: a port, a value or an instance of the module reached.
    const auto& leaf = segments.back();
    const auto name_length = (int)leaf.size();
    for (const auto& port : current->entry->ports)
        if (port.name == leaf)
            return hierarchy_location(*current->index, current->shard_uri, port.file_id, port.line,
                                      port.col, name_length);
    for (const auto& value : current->index->values)
        if (value.name == leaf && value.parent_scope == current->entry->name)
            return hierarchy_location(*current->index, current->shard_uri, value.file_id,
                                      value.line, value.col, name_length);
    if (const auto* inst = find_instance(*current, leaf))
        return hierarchy_location(*current->index, current->shard_uri, inst->file_id, inst->line,
                                  0, name_length);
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

    // Skip the current document during extra-file iteration to avoid searching
    // it twice.  The snapshot itself is shared and immutable, so this remains
    // O(1) instead of copying and erase/removing a potentially large filelist
    // vector on every goto-definition request.
    auto ranked = ranked_extra_files(*state);
    auto result = definition_of_state(*state, uri, line, col, *ranked, &uri, nullptr,
                                      DefinitionUse::Click);
    // Miss path only: an `include directive resolves no identifier, and every
    // successful definition keeps its current cost.
    if (!result)
        result = include_target_at(*state, line);
    // Miss path only: a hierarchical path costs nothing until every other
    // resolution has already failed.
    if (!result)
        result = hierarchical_definition(*state, uri, line, col);
    log_perf("definition_of " + uri + ":" + std::to_string(line) + ":" + std::to_string(col),
             start);
    return result;
}

std::optional<Location> Analyzer::callee_definition(const std::string& uri, int line,
                                                    int col) const {
    auto state = get_parsed_state(uri);
    if (!state || !state->tree)
        return std::nullopt;
    auto result = definition_of_state(*state, uri, line, col, *ranked_extra_files(*state), &uri,
                                      nullptr, DefinitionUse::Callee);
    // `u_dut.load_mem(...)`: a task addressed through the instance tree.
    if (!result)
        result = hierarchical_definition(*state, uri, line, col);
    return result;
}

/// What the files of one request declare, looked up once per name.
struct ClassScopes {
    std::shared_ptr<const LiveClassShards> live; ///< the open buffers, for `declared`
    std::shared_ptr<const ProjectIndexSnapshot> snapshot; ///< what `declared` reads
    std::unique_ptr<RequestClasses> declared;
    std::unordered_map<std::string, std::vector<ClassDecl>> classes;     ///< by name
    std::unordered_map<std::string, bool> packages;                      ///< is it one?
    std::unordered_map<std::string, std::vector<ImportEntry>> imports;   ///< by package
    std::map<std::pair<const ClassEntry*, std::string>, std::optional<std::string>>
        class_aliases; ///< the typedefs of a class
    /// Of a class without parameters, which is the same wherever it is named:
    /// what it extends, and where it or a base declares a method.
    std::unordered_map<const ClassEntry*, std::optional<ObjectType>> bases;
    std::map<std::pair<const ClassEntry*, std::string>, std::optional<Location>> methods;
    /// The tasks and functions of interfaces, by interface and name.
    std::map<std::pair<std::string, std::string>, std::optional<Location>> interface_members;
};

/// The walks of one document's tree that definition_of_state() makes, done
/// once for a whole references request instead of once per candidate token.
///
/// find_references() resolves every token spelled like its target to tell the
/// target's uses from other declarations' (visit_tree).  Each resolution walked
/// the whole file several times, so a name repeated in every class of a
/// generated file cost (tokens x file size): highlighting `sample` in a 270 KB
/// UVM register model took over ten seconds.  The cursors' own questions are
/// answered in one walk up front, every other walk is memoized on its
/// arguments, and the three whose answer depends on the cursor's line or
/// enclosing class keep what their walk saw for the name and choose per cursor
/// -- memoized per class they would walk the file once per class again.
struct DefinitionTreeQueries {
    const DocumentState& state;
    const std::string uri;
    std::vector<std::pair<int, int>> cursors;
    std::vector<DefinitionTarget> targets;
    std::vector<std::optional<IdentifierAtPosition>> identifiers;
    /// Set to have `identifiers` for callees too.
    bool want_identifiers{false};
    std::map<std::string, std::vector<GenericDeclarationCandidate>> generic_declarations_by_name;
    std::map<std::string, std::vector<ObjectTypeDeclaration>> object_type_declarations_by_name;
    std::map<std::vector<std::string>, std::optional<Location>> locations;
    std::map<std::string, std::vector<CovergroupDeclaration>> covergroups_by_name;
    std::map<std::string, bool> generate_labels;
    /// For callee_formals(): the cursors are callees, and there are many, so
    /// what one lookup walks the file for is collected for every name at once.
    const bool callees;
    std::optional<std::unordered_map<std::string, std::vector<ObjectTypeDeclaration>>>
        all_object_types;
    std::optional<std::unordered_set<std::string>> covergroup_names;
    /// Also for them: what every call asks the shards again, by the key each
    /// question is about.  The shards do not change within a request.
    std::shared_ptr<const LiveClassShards> live;
    std::string own_path;
    std::optional<std::unordered_set<std::string>> unit_subroutines; ///< outside any package
    std::unordered_map<std::string, std::vector<const ExtraFileInfo*>> shards_with_alias;
    std::unordered_map<std::string, std::optional<std::string>> scoped_typedefs;
    std::map<std::tuple<std::string, std::string, std::string, int>, std::optional<Location>>
        qualified_members;
    /// The methods a class has, own and inherited, by qualifier and name.
    struct ClassMethods {
        std::unordered_set<std::string> names;
        bool complete{false}; ///< every base class is known
    };
    std::map<std::pair<std::string, std::string>, ClassMethods> methods_of_class;
    std::map<std::pair<std::string, std::string>, std::optional<Location>> subroutines;
    std::unordered_map<std::string, std::vector<ImportEntry>> imports_of_package;
    std::optional<std::unordered_map<std::string_view, std::vector<const ClassEntry*>>>
        classes_by_name;
    ClassScopes scopes;

    DefinitionTreeQueries(const DocumentState& state, std::string uri, bool callees = false)
        : state(state), uri(std::move(uri)), callees(callees) {}

    /// Answers the cursors' own questions for @p positions in one walk each.
    void prefetch(std::vector<std::pair<int, int>> positions) {
        cursors = sorted_cursors(std::move(positions));
        DefinitionTargetVisitor visitor(state.tree->sourceManager(), uri, cursors);
        visitor.constructors = callees;
        visitor.filter.enabled = !cursors_in_define(*state.tree, cursors);
        state.tree->root().visit(visitor);
        targets.clear();
        for (size_t i = 0; i < cursors.size(); ++i)
            targets.push_back(visitor.result(i));
        if (!callees || want_identifiers)
            identifiers = identifier_tokens_at(*state.tree, uri, cursors);
    }

    /// Whether the tree has an identifier at a prefetched position.
    bool in_tree(const std::pair<int, int>& at) const {
        const auto i = cursor_index(at.first, at.second);
        return i && *i < identifiers.size() && identifiers[*i];
    }

    std::optional<size_t> cursor_index(int line, int col) const {
        const auto it = std::lower_bound(cursors.begin(), cursors.end(), std::pair{line, col});
        if (it == cursors.end() || *it != std::pair{line, col})
            return std::nullopt;
        return size_t(it - cursors.begin());
    }

    DefinitionTarget target_at(int line, int col) const {
        if (const auto i = cursor_index(line, col))
            return targets[*i];
        return definition_target_at(*state.tree, uri, line, col);
    }

    /// Analyzer::identifier_at() against this request's snapshot.
    std::optional<IdentifierAtPosition> identifier_at(int line, int col) const {
        if (const auto i = cursor_index(line, col); i && identifiers[*i])
            return identifiers[*i];
        if (!cursor_index(line, col)) {
            if (auto found = identifier_tokens_at(*state.tree, uri, {{line, col}}).front())
                return found;
        }
        return macro_identifier_at(state.text, line, col);
    }

    template <typename Compute>
    std::optional<Location> location(std::vector<std::string> key, Compute&& compute) {
        if (auto it = locations.find(key); it != locations.end())
            return it->second;
        auto answer = compute();
        locations.emplace(std::move(key), answer);
        return answer;
    }

    GenericDefinition generic_definition(const std::string& name,
                                               const std::string& preferred_module,
                                               const std::string& preferred_package,
                                               const std::string& preferred_class,
                                               const std::vector<ImportEntry>& visible_imports,
                                               int use_line_one_based) {
        auto it = generic_declarations_by_name.find(name);
        if (it == generic_declarations_by_name.end())
            it = generic_declarations_by_name
                     .emplace(name, generic_declarations(*state.tree, uri, name))
                     .first;
        return choose_generic_definition(it->second, name, preferred_module, preferred_package,
                                         preferred_class, visible_imports, use_line_one_based);
    }

    /// The classes of @p index, this file's own, that are called @p name.
    std::span<const ClassEntry* const> own_classes(const SyntaxIndex& index,
                                                   std::string_view name) {
        if (!classes_by_name) {
            classes_by_name.emplace();
            for (const auto& cls : index.classes)
                (*classes_by_name)[cls.name].push_back(&cls);
        }
        const auto found = classes_by_name->find(name);
        if (found == classes_by_name->end())
            return {};
        return found->second;
    }

    const std::vector<ObjectTypeDeclaration>& object_types(const std::string& object) {
        if (callees) {
            static const std::vector<ObjectTypeDeclaration> kNone;
            if (!all_object_types)
                all_object_types = all_object_type_declarations(*state.tree, uri);
            const auto found = all_object_types->find(object);
            return found == all_object_types->end() ? kNone : found->second;
        }
        auto it = object_type_declarations_by_name.find(object);
        if (it == object_type_declarations_by_name.end())
            it = object_type_declarations_by_name
                     .emplace(object, object_type_declarations(*state.tree, uri, object))
                     .first;
        return it->second;
    }

    CovergroupMember covergroup_member(const std::string& scope, const std::string& group,
                                       const std::string& member) {
        if (scope.empty() || group.empty() || member.empty())
            return {};
        if (callees) {
            if (!covergroup_names)
                covergroup_names = covergroup_names_in_tree(*state.tree);
            if (!covergroup_names->contains(group))
                return {};
        }
        auto it = covergroups_by_name.find(group);
        if (it == covergroups_by_name.end())
            it = covergroups_by_name.emplace(group, covergroup_declarations(*state.tree, uri, group))
                     .first;
        return choose_covergroup_member(it->second, scope, member);
    }

    bool generate_label_exists(const std::string& label) {
        if (auto it = generate_labels.find(label); it != generate_labels.end())
            return it->second;
        const bool exists = generate_block_label_exists_in_tree(*state.tree, label);
        generate_labels.emplace(label, exists);
        return exists;
    }
};

/// The last answer of callee_formals() for one document, and what it was read
/// from.  Held weakly: a cache must not keep a replaced snapshot alive.
struct CalleeFormalsCache {
    std::vector<std::weak_ptr<const void>> sources;
    std::vector<std::pair<int, int>> callees;
    std::vector<std::shared_ptr<const std::vector<FormalArgument>>> formals;
};

std::vector<std::shared_ptr<const std::vector<FormalArgument>>>
Analyzer::callee_formals(const DocumentState& state,
                         const std::vector<std::pair<int, int>>& callees) const {
    // An editor asks again after an edit while the parse runs, and gets the old
    // tree's answer; and again when an index is published.
    std::vector<std::weak_ptr<const void>> sources{project_index_snapshot()};
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        sources.push_back(extra_file_snapshot_locked());
        for (const auto& [uri, doc] : docs_)
            if (uri != state.uri)
                sources.push_back(doc);
    }
    const auto same = [](const std::weak_ptr<const void>& a, const std::weak_ptr<const void>& b) {
        return !a.owner_before(b) && !b.owner_before(a);
    };
    {
        std::lock_guard<std::mutex> lock(state.callee_formals_mutex_);
        if (const auto& cached = state.callee_formals_cache_;
            cached && cached->callees == callees &&
            std::equal(sources.begin(), sources.end(), cached->sources.begin(),
                       cached->sources.end(), same))
            return cached->formals;
    }
    auto formals = compute_callee_formals(state, callees);
    auto cache = std::make_shared<const CalleeFormalsCache>(
        CalleeFormalsCache{std::move(sources), callees, formals});
    std::lock_guard<std::mutex> lock(state.callee_formals_mutex_);
    state.callee_formals_cache_ = std::move(cache);
    return formals;
}

std::vector<std::shared_ptr<const std::vector<FormalArgument>>>
Analyzer::compute_callee_formals(const DocumentState& state,
                         const std::vector<std::pair<int, int>>& callees) const {
    using Formals = std::shared_ptr<const std::vector<FormalArgument>>;
    std::vector<Formals> result(callees.size());
    if (!state.tree || callees.empty())
        return result;

    const auto ranked = ranked_extra_files(state);
    DefinitionTreeQueries queries(state, state.uri, true);
    queries.prefetch(callees);
    const auto& own_index = get_structural_index(state);
    std::unordered_map<std::string_view, const SyntaxIndex*> shard_of;
    for (const auto* extra : *ranked)
        shard_of.try_emplace(extra->uri, &extra->index_ref());

    // The formals of what @p index declares at @p at.  A macro can declare one
    // method in several classes from one place: if those differ, none.
    const auto read = [](const SyntaxIndex& index, const std::string& shard_uri,
                         const Location& at, std::optional<Formals>& found) {
        const auto matches = [&](const auto& entry) {
            if (entry.line != at.line + 1 || entry.col != at.col)
                return false;
            const auto actual = index.source_uri(entry.file_id);
            return (actual.empty() ? shard_uri : actual) == at.uri;
        };
        const auto add = [&](std::optional<std::vector<FormalArgument>> formals) {
            if (!formals)
                found = Formals{};
            else if (!found)
                found = std::make_shared<const std::vector<FormalArgument>>(std::move(*formals));
            else if (*found && **found != *formals)
                found = Formals{};
        };
        for (const auto& cls : index.classes)
            for (const auto& method : cls.methods)
                if (matches(method))
                    add(formal_arguments(method.params));
        for (const auto& value : index.values)
            if ((value.kind == "function" || value.kind == "task") && matches(value))
                add(formal_arguments_of_signature(value.signature, value.name));
    };

    std::map<std::tuple<std::string, int, int>, Formals> by_declaration;
    for (size_t i = 0; i < callees.size(); ++i) {
        const auto at = definition_of_state(state, state.uri, callees[i].first, callees[i].second,
                                            *ranked, &state.uri, &queries, DefinitionUse::Callee);
        if (!at)
            continue;
        const auto [it, added] = by_declaration.try_emplace({at->uri, at->line, at->col});
        if (added) {
            std::optional<Formals> found;
            if (at->uri == state.uri)
                read(own_index, state.uri, *at, found);
            else if (const auto shard = shard_of.find(at->uri); shard != shard_of.end())
                read(*shard->second, at->uri, *at, found);
            // Written by a macro of another file: the class's shard has it.
            if (!found) {
                read(own_index, state.uri, *at, found);
                for (const auto* extra : *ranked)
                    if (extra->uri != state.uri)
                        read(extra->index_ref(), extra->uri, *at, found);
            }
            if (found)
                it->second = std::move(*found);
        }
        result[i] = it->second;
    }
    return result;
}

/// The function or task @p name that a bare call at @p line:@p col of a class of
/// @p package means: the package's own, else the one a package it imports
/// declares.  Nothing when two imported packages declare it, or when this file
/// declares one outside any package, which hides an import beside it.
static std::optional<Location>
package_subroutine(const DocumentState& state, const std::string& uri, int line, int col,
                   const std::string& name, const std::string& package,
                   std::span<const ExtraFileInfo* const> ranked, DefinitionTreeQueries& queries) {
    const auto& own_index = get_dynamic_index(state);
    const auto each_shard = [&](auto&& probe) {
        probe(own_index, uri);
        for (const auto* extra : ranked)
            if (extra->uri != uri)
                probe(extra->index_ref(), extra->uri);
    };
    const auto location_of = [](const ValueEntry& value, const SyntaxIndex& index,
                                const std::string& shard_uri) {
        const auto actual = index.source_uri(value.file_id);
        const int value_line = to_lsp_line(value.line);
        return Location{actual.empty() ? shard_uri : actual, value_line, value.col, value_line,
                        value.col + lsp_column_width(value.name)};
    };
    const auto is_subroutine = [](const ValueEntry& value) {
        return value.kind == "function" || value.kind == "task";
    };
    const auto declared_in = [&](const std::string& owner) -> std::optional<Location> {
        const auto [known, added] = queries.subroutines.try_emplace({owner, name});
        auto& found = known->second;
        if (!added)
            return found;
        const auto key = package_scoped_key(owner, name);
        each_shard([&](const SyntaxIndex& index, const std::string& shard_uri) {
            if (found)
                return;
            const auto it = index.package_value_by_scoped_name.find(key);
            if (it != index.package_value_by_scoped_name.end() &&
                it->second < index.values.size() && is_subroutine(index.values[it->second]))
                found = location_of(index.values[it->second], index, shard_uri);
        });
        return found;
    };

    if (package.empty()) {
        // The index leaves these out.
        if (!queries.unit_subroutines) {
            queries.unit_subroutines.emplace();
            if (const auto* unit =
                    state.tree->root().as_if<slang::syntax::CompilationUnitSyntax>())
                for (const auto* member : unit->members)
                    if (const auto* sub =
                            member->as_if<slang::syntax::FunctionDeclarationSyntax>())
                        queries.unit_subroutines->emplace(
                            sub->prototype->name->getLastToken().valueText());
        }
        if (queries.unit_subroutines->contains(name))
            return std::nullopt;
    } else if (auto found = declared_in(package)) {
        return found;
    }

    // The imports in effect here, and the package's own when it `include`s this
    // file.
    auto imports = imports_in_effect_at(own_index.imports, line + 1, col);
    if (!package.empty()) {
        const auto [known, added] = queries.imports_of_package.try_emplace(package);
        if (added)
            each_shard([&](const SyntaxIndex& index, const std::string&) {
                for (const auto& import : index.imports)
                    if (import.parent_scope == package)
                        known->second.push_back(import);
            });
        imports.insert(imports.end(), known->second.begin(), known->second.end());
    }
    std::set<std::string> explicit_packages, wildcard_packages;
    for (const auto& import : imports) {
        if (import.wildcard)
            wildcard_packages.insert(import.package_name);
        else if (import.symbol_name == name)
            explicit_packages.insert(import.package_name);
    }
    for (const auto* packages : {&explicit_packages, &wildcard_packages}) {
        std::optional<Location> found;
        for (const auto& imported : *packages) {
            auto declared = declared_in(imported);
            if (!declared)
                continue;
            if (found && (found->uri != declared->uri || found->line != declared->line ||
                          found->col != declared->col))
                return std::nullopt;
            found = std::move(declared);
        }
        if (found)
            return found;
    }

    return std::nullopt;
}

std::optional<Location>
Analyzer::definition_of_state(const DocumentState& state, const std::string& uri, int line, int col,
                              std::span<const ExtraFileInfo* const> ranked,
                              const std::string* skip_extra_uri,
                              DefinitionTreeQueries* tree_queries, DefinitionUse use) const {
    if (!state.tree)
        return std::nullopt;
    const bool callee = use == DefinitionUse::Callee;

    // Only the walks of the tree the queries were built for.
    DefinitionTreeQueries* const queries =
        tree_queries && &tree_queries->state == &state && tree_queries->uri == uri ? tree_queries
                                                                                   : nullptr;
    // A walk of this tree whose answer depends only on its arguments, which
    // name it in @p key.
    const auto this_tree = [&](std::vector<std::string> key, auto&& walk) {
        return queries ? queries->location(std::move(key), walk) : walk();
    };

    auto skip_extra = [&](const ExtraFileInfo* extra) {
        return skip_extra_uri && extra->uri == *skip_extra_uri;
    };

    // `ranked` arrives nearest-first, and that ordering is the whole
    // cross-project answer.
    //
    // Every by-name search below takes the first candidate that can answer it.
    // SystemVerilog's module and package namespaces are flat and global while
    // this index is a union across every open project, so "the first candidate"
    // decides which project a name resolves into -- and the candidates used to
    // arrive sorted by path, which meant the alphabetically-first project won
    // every tie regardless of which file was asking.  Two projects open in one
    // editor session both declaring `fifo` is routine, and go-to-definition on
    // the one in `chip_b` landed in `chip_a`.
    //
    // The order is the caller's because it is a property of the request and
    // costs a pass over the filelist to produce; ranked_extra_files() memoizes
    // it per snapshot and asking file.  Having it decided once, outside, is
    // also what lets every scan below stay the first-match scan it already was.
    // This is the rule AutoInst, AutoWire, inlay hints, lint and the RTL tree
    // already went through ProjectIndexSnapshot::find_module() to get; both
    // share its scoring function, so the features can no longer disagree about
    // which project a name belongs to.

    // The two shapes every recovery below is written in, curried onto this
    // request's candidates and skip -- both invariant across the twelve call
    // sites, and making each site spell them reopens the per-site freedom this
    // closed.  The rationale lives on first_ranked_answer().
    const auto nearest_shard_answer = [&](auto&& probe) {
        return first_ranked_answer(ranked, skip_extra_uri, std::forward<decltype(probe)>(probe));
    };
    // The same for a typedef called @p alias.  Most type names are none, and a
    // call asks about its class's name in every scope around it.
    const auto nearest_alias_answer =
        [&](const std::string& alias,
            auto&& probe) -> decltype(probe(std::declval<const ExtraFileInfo&>())) {
        if (!queries || !queries->callees)
            return nearest_shard_answer(probe);
        const auto [it, added] = queries->shards_with_alias.try_emplace(alias);
        if (added)
            for (const auto* extra : ranked)
                if (!skip_extra(extra) && extra->index_ref().typedef_by_name.contains(alias))
                    it->second.push_back(extra);
        for (const auto* extra : it->second)
            if (auto answer = probe(*extra))
                return answer;
        return {};
    };
    const auto nearest_open_buffer_answer = [&](auto&& probe) {
        return first_ranked_tree_answer(ranked, skip_extra_uri,
                                        std::forward<decltype(probe)>(probe));
    };

    // callee_formals() asks only about calls the parser saw, never about a
    // macro's body.
    if (const auto* macro = queries && queries->callees
                                ? nullptr
                                : macro_definition_in_effect_at(*state.tree, line, col))
        return location_from_token_actual_uri(state.tree->sourceManager(), uri, macro->name);

    auto target = queries ? queries->target_at(line, col)
                          : definition_target_at(*state.tree, uri, line, col, callee);

    // This tree, then open buffers, then shards: a macro defined in a closed
    // file is known only to that file's shard.
    const auto find_macro = [&](const std::string& name) -> std::optional<Location> {
        if (auto loc = this_tree({"macro", name},
                                 [&] { return find_macro_definition(*state.tree, uri, name); }))
            return loc;
        if (auto loc = nearest_open_buffer_answer(
                [&](const slang::syntax::SyntaxTree& tree, const std::string& tree_uri) {
                    return find_macro_definition(tree, tree_uri, name);
                }))
            return loc;
        return nearest_shard_answer([&](const ExtraFileInfo& extra) {
            return find_macro_definition(extra.index_ref(), extra.uri, name);
        });
    };

    if (target.kind == DefinitionTargetKind::None || target.name.empty()) {
        auto ident = extract_ident_span(state.text, line, col);
        if (!ident || (!is_backtick_identifier(state.text, line, ident->start_col) &&
                       !is_define_identifier(state.text, line, ident->start_col)))
            return std::nullopt;
        return find_macro(ident->text);
    }

    if (target.kind == DefinitionTargetKind::Macro)
        return find_macro(target.name);

    // One branch for both.  `.name(...)` at an instantiation is spelled the same
    // way whether it connects a port or overrides a parameter, and either way
    // the declaration it resolves to lives in the instantiated module's header,
    // which find_port_definition() covers.  These were two identical copies.
    if (target.kind == DefinitionTargetKind::NamedPort ||
        target.kind == DefinitionTargetKind::NamedParameter) {
        if (auto loc = this_tree({"port", target.module_name, target.name}, [&] {
                return find_port_definition_in_tree(*state.tree, uri, target.module_name,
                                                    target.name);
            }))
            return loc;
        return nearest_shard_answer([&](const ExtraFileInfo& extra) {
            return find_port_definition(extra.index_ref(), extra.uri, target.module_name,
                                        target.name);
        });
    }

    if (target.kind == DefinitionTargetKind::NamedArgument) {
        if (auto loc = this_tree({"argument", target.subroutine_name, target.name}, [&] {
                return find_subroutine_argument_definition(*state.tree, uri,
                                                           target.subroutine_name, target.name);
            }))
            return loc;

        return nearest_open_buffer_answer(
            [&](const slang::syntax::SyntaxTree& tree, const std::string& tree_uri) {
                return find_subroutine_argument_definition(tree, tree_uri,
                                                           target.subroutine_name, target.name);
            });
    }

    if (target.kind == DefinitionTargetKind::Instance) {
        if (auto loc = this_tree({"module", target.module_name}, [&] {
                return find_module_definition_in_tree(*state.tree, uri, target.module_name);
            }))
            return loc;
        return nearest_shard_answer([&](const ExtraFileInfo& extra) {
            return find_module_definition(extra.index_ref(), extra.uri, target.module_name);
        });
    }

    // `f(...)` in a class is `this.f(...)` when the class or a base declares it.
    // Asked of callee_formals() only: signature help reads a bare name itself.
    const bool bare_callee =
        callee && queries && queries->callees && target.kind == DefinitionTargetKind::Generic;
    if (bare_callee) {
        if (target.scope_class.empty())
            return std::nullopt;
        target.kind = DefinitionTargetKind::ClassMember;
        target.object_name = "this";
        target.object_path = {"this"};
    }

    const int use_line_one_based = line + 1;
    const auto& current_index = get_structural_index(state);

    // Every shard a class hierarchy could be spread across, current file first.
    auto class_lookup_shards = [&] {
        std::vector<ClassLookupShard> shards;
        shards.reserve(ranked.size() + 1);
        shards.push_back(ClassLookupShard{&current_index, &uri});
        for (const auto* extra : ranked) {
            if (!skip_extra(extra))
                shards.push_back(ClassLookupShard{&extra->index_ref(), &extra->uri});
        }
        return shards;
    };

    // A class name more than one shard declares (`pa::drv`, `pb::drv`) means
    // the one this file sees: same file, same package, imported, then nearest
    // by path -- the ranking rename's override chain gives every occurrence,
    // so go-to-definition and rename agree.  Ranks, never filters: a miss falls
    // back to the first-match scans.  nullopt when the name is not declared
    // twice.
    struct RankedClass {
        Location location;
        bool visible; ///< same file, same package or imported, not just nearest
        std::optional<Location> member; ///< @p member on it or the bases it resolves
        bool own_member; ///< it declares @p member itself
        std::string scope; ///< the package or outer class it is declared in
    };
    // The published snapshot is rebuilt in the background, so for a moment after
    // an edit it still holds the open buffer's old classes, and a position from
    // it names nothing in the new text.  A call being typed cannot wait: the
    // buffers stand in for their own shards, as they do for rename.
    auto live_shards = queries ? queries->live : nullptr;
    if (!live_shards) {
        live_shards = callee ? std::make_shared<const LiveClassShards>(opened_file_index_shards(uri))
                             : std::make_shared<const LiveClassShards>();
        if (queries)
            queries->live = live_shards;
    }
    const auto& live = *live_shards;
    // Calls @p visit with each class of this file called @p name.
    const auto each_own_class = [&](const std::string& name, auto&& visit) {
        if (queries && queries->callees) {
            for (const auto* cls : queries->own_classes(current_index, name))
                visit(*cls);
        } else if (find_class_entry(current_index, name)) {
            for (const auto& cls : current_index.classes)
                if (cls.name == name)
                    visit(cls);
        }
    };
    const auto own_path = [&] {
        if (!queries)
            return path_from_file_uri(uri);
        if (queries->own_path.empty())
            queries->own_path = path_from_file_uri(uri);
        return queries->own_path;
    };
    const auto import_ranked_class = [&](const std::string& name, std::string_view member,
                                         const ObjectType& written =
                                             {}) -> std::optional<RankedClass> {
        const std::string& qualifier = written.qualifier;
        // A file can declare a name twice too, in two packages or as nested
        // classes of two others.
        std::vector<const ClassEntry*> own_classes;
        each_own_class(name, [&](const ClassEntry& cls) { own_classes.push_back(&cls); });
        // A request with no candidate files (references' first, own-file pass)
        // has nothing else to rank against.
        if (ranked.empty() && own_classes.size() < 2 && !callee)
            return std::nullopt;
        // The published snapshot answers "who declares `name`" in one lookup,
        // so the common unambiguous name costs no pass over the shards.  The
        // asking file stands in with its live index for its own shard.
        const auto snapshot = project_index_snapshot();
        const auto& slots = snapshot->class_slots;
        size_t declared = own_classes.size();
        if (const auto it = slots.find(name); it != slots.end())
            for (const auto& [slot, i] : it->second)
                declared += snapshot->shards[slot].uri != uri;
        if (declared < 2 && !callee)
            return std::nullopt;
        RequestClasses classes(current_index, uri, snapshot.get(), live);
        // A shard newer than the snapshot.
        if (classes.named(name).empty())
            for (const auto* extra : ranked)
                if (const auto* cls = find_class_entry(extra->index_ref(), name)) {
                    classes.add_class(*cls, extra->index_ref(), extra->uri);
                    break;
                }
        const OverrideClassView& view = classes.view();
        const auto imports =
            imports_in_effect_at(get_dynamic_index(state).imports, use_line_one_based, col);
        // A nested class of a class around the use hides one outside it, and a
        // written qualifier decides outright.  A type read from a declaration
        // elsewhere means what it means there.
        const OverrideClassNode* node = nullptr;
        std::vector<std::string> owners{qualifier};
        if (qualifier.empty())
            owners.insert(owners.end(), {written.scope_class, written.scope_qualifier});
        for (auto owner = target.scope_class; !owner.empty() && owners.size() < 16;) {
            const ClassEntry* enclosing = nullptr;
            each_own_class(owner, [&](const ClassEntry& cls) {
                if (cls.line <= use_line_one_based && (!enclosing || cls.line > enclosing->line))
                    enclosing = &cls;
            });
            owners.push_back(std::move(owner));
            owner = enclosing && !current_index.package_names.contains(enclosing->parent_scope)
                        ? enclosing->parent_scope
                        : std::string{};
        }
        for (const auto& owner : owners) {
            if (node || owner.empty())
                continue;
            for (const auto* candidate : view.named(name))
                if (view.scope_of(*candidate) == owner &&
                    (!node || (candidate->uri == uri && node->uri != uri)))
                    node = candidate;
        }
        if (!node)
            node = view.resolve(name, uri, own_path(), target.scope_package, imports);
        if (!node)
            return std::nullopt;
        const auto scope = view.scope_of(*node);
        // `pa::drv` with no `drv` known in pa: another package's is a guess.
        if (callee && !qualifier.empty() && !scope.empty() && scope != qualifier)
            return std::nullopt;
        const bool visible =
            node->uri == uri ||
            (!scope.empty() &&
             package_member_visible(scope, name, target.scope_module, target.scope_package,
                                    imports, use_line_one_based));
        std::optional<Location> found;
        std::unordered_set<const OverrideClassNode*> walked;
        for (const auto* cur = member.empty() ? nullptr : node;
             cur && !found && walked.insert(cur).second; cur = classes.base_of(*cur))
            found = class_member_location(*cur->cls, *cur->index, cur->shard_uri, member);
        const int cls_line = to_lsp_line(node->cls->line);
        return RankedClass{Location{node->uri, cls_line, node->cls->col, cls_line,
                                    node->cls->col + lsp_column_width(name)},
                           visible, std::move(found),
                           std::any_of(node->cls->methods.begin(), node->cls->methods.end(),
                                       [&](const MethodEntry& m) { return m.name == member; }),
                           std::string(scope)};
    };

    if (target.kind == DefinitionTargetKind::Generic) {
        if (auto loc =
                find_aggregate_field_declaration_at(current_index, uri, target.name, line, col))
            return loc;
    }

    // Where class members are looked up, gathered on the first lookup that
    // needs it.
    std::optional<std::vector<ClassLookupShard>> class_shards;
    const auto lookup_shards = [&]() -> std::span<const ClassLookupShard> {
        if (!class_shards)
            class_shards = class_lookup_shards();
        return *class_shards;
    };

    // A hint is not asked for, so nobody checks it: it is only given when the
    // class is known, never for the likeliest of several.  Signature help and
    // go-to-definition fall back on the ranking above.
    const bool hints = queries && queries->callees;

    // Set once the class could not be told for a click or a call being typed:
    // from then on types are looked up by their names alone, the likeliest of
    // several.  It is a lookup of its own, not a looser one, so that what it
    // finds does not depend on how far the first got.
    bool by_name = false;

    ClassScopes own_scopes;
    auto& scopes = queries ? queries->scopes : own_scopes;
    // Every class called @p name, this file's first, then the nearest.
    const auto classes_named = [&](const std::string& name) -> const std::vector<ClassDecl>& {
        const auto [known, added] = scopes.classes.try_emplace(name);
        auto& found = known->second;
        if (!added)
            return found;
        const auto each = [&](const SyntaxIndex& index, const std::string& shard_uri, auto&& visit) {
            if (!find_class_entry(index, name))
                return;
            for (const auto& cls : index.classes) {
                if (cls.name != name)
                    continue;
                auto actual = index.source_uri(cls.file_id);
                visit(cls, actual.empty() ? shard_uri : std::move(actual));
            }
        };
        if (!scopes.declared) {
            // The buffers for a click too: the published shard of an open header
            // may come from a parse that did not know its macros.
            scopes.live = callee ? live_shards
                                 : std::make_shared<const LiveClassShards>(
                                       opened_file_index_shards(uri));
            scopes.snapshot = project_index_snapshot();
            scopes.declared = std::make_unique<RequestClasses>(
                current_index, queries ? queries->uri : uri, scopes.snapshot.get(), *scopes.live);
        }
        const auto& open = scopes.live->uris;
        auto nodes = scopes.declared->named(name);
        // A shard newer than the snapshot.
        for (const auto* extra : nodes.empty() ? ranked : std::span<const ExtraFileInfo* const>{})
            if (!skip_extra(extra))
                each(extra->index_ref(), extra->uri, [&](const ClassEntry& cls, std::string) {
                    scopes.declared->add_class(cls, extra->index_ref(), extra->uri);
                });
        if (nodes.empty())
            nodes = scopes.declared->named(name);
        for (const auto* node : nodes) {
            // The buffer says what an open file declares, no other shard.
            if (node->uri != node->shard_uri &&
                (node->uri == uri || open.contains(node->uri)))
                continue;
            const std::string scope(scopes.declared->view().scope_of(*node));
            const auto same = std::find_if(found.begin(), found.end(), [&](const ClassDecl& d) {
                return d.uri == node->uri && d.cls->line == node->cls->line;
            });
            if (same == found.end())
                found.push_back({node->cls, node->index, node->shard_uri, node->uri, scope});
            else {
                if (same->scope.empty())
                    same->scope = scope;
                // Closed, a header may be indexed without its package's macros.
                if (!same->listed && same->cls->parent_scope.empty() &&
                    !node->cls->parent_scope.empty()) {
                    same->listed = node->cls;
                    same->listed_index = node->index;
                    same->listed_uri = node->shard_uri;
                }
            }
        }
        // A header does not know its package; the package that includes it does.
        const bool unknown =
            std::any_of(found.begin(), found.end(), [&](const ClassDecl& decl) {
                return decl.scope.empty() || decl.uri == uri || open.contains(decl.uri);
            });
        for (const auto* extra : unknown ? ranked : std::span<const ExtraFileInfo* const>{})
            each(extra->index_ref(), extra->uri, [&](const ClassEntry& cls, std::string actual) {
                for (auto& decl : found) {
                    if (decl.uri != actual)
                        continue;
                    if (decl.scope.empty())
                        decl.scope = cls.parent_scope;
                    if (!decl.listed && decl.index != &extra->index_ref()) {
                        decl.listed = &cls;
                        decl.listed_index = &extra->index_ref();
                        decl.listed_uri = extra->uri;
                    }
                }
            });
        // Of one package written twice the nearest is meant, open or not.
        if (found.size() > 1) {
            std::vector<std::pair<PathProximityScore, ClassDecl>> ordered;
            for (auto& decl : found) {
                auto score = path_proximity_score(own_path(), path_from_file_uri(decl.uri));
                ordered.emplace_back(score, std::move(decl));
            }
            std::stable_sort(ordered.begin(), ordered.end(), [&](const auto& a, const auto& b) {
                const bool own_a = a.second.uri == uri, own_b = b.second.uri == uri;
                return own_a != own_b ? own_a : a.first > b.first;
            });
            for (size_t i = 0; i < found.size(); ++i)
                found[i] = std::move(ordered[i].second);
        }
        return found;
    };
    const auto is_package = [&](const std::string& name) {
        const auto [known, added] = scopes.packages.try_emplace(name, false);
        if (added) {
            known->second = current_index.package_names.contains(name);
            for (const auto* extra : ranked)
                known->second = known->second || extra->index_ref().package_names.contains(name);
        }
        return known->second;
    };
    const auto imports_of = [&](const std::string& package) -> const std::vector<ImportEntry>& {
        const auto [known, added] = scopes.imports.try_emplace(package);
        const auto add = [&](const SyntaxIndex& index) {
            for (const auto& import : index.imports)
                if (import.parent_scope == package)
                    known->second.push_back(import);
        };
        if (added) {
            add(get_dynamic_index(state));
            for (const auto* extra : ranked)
                if (!skip_extra(extra))
                    add(extra->index_ref());
        }
        return known->second;
    };

    // The class around the use.  A file can declare its name in two packages, so
    // it is the last one of that name to start above the use.
    const auto enclosing_class = [&] {
        ObjectType type{.name = target.scope_class, .scope_qualifier = target.scope_package};
        const ClassEntry* enclosing = nullptr;
        each_own_class(target.scope_class, [&](const ClassEntry& cls) {
            if (cls.line > use_line_one_based || (enclosing && cls.line <= enclosing->line))
                return;
            const auto cls_uri = current_index.source_uri(cls.file_id);
            if (cls_uri.empty() || cls_uri == uri)
                enclosing = &cls;
        });
        // `task C::run()` in a file of its own: C stands in another.
        if (enclosing) {
            type.qualifier = enclosing->parent_scope;
            if (by_name)
                return type;
            for (const auto& decl : classes_named(target.scope_class))
                if (decl.cls == enclosing)
                    type.decl = decl;
            if (type.decl)
                type.qualifier = type.decl->scope;
        }
        return type;
    };
    // What a type name written at the use is looked for in, beyond that class.
    const auto enclosing_scope = [&](ObjectType& type) {
        return type.qualifier.empty() ? type.scope_qualifier : type.qualifier;
    };
    // @p text as a type written at the use.
    const auto written_here = [&](std::string_view text) {
        if (target.scope_class.empty())
            return object_type_from_text(text, {}, target.scope_package);
        auto around = enclosing_class();
        auto scope = enclosing_scope(around);
        auto type = object_type_from_text(text, target.scope_class, std::move(scope));
        if (by_name)
            return type;
        type.scope = std::make_shared<const ObjectType>(std::move(around));
        return type;
    };

    // The walks up an `extends` chain below stop at a class they have seen: the
    // declaration, never its name, because `agent` may extend `vend::agent`.
    using SeenClasses = std::unordered_set<const ClassEntry*>;

    /// What a type name means: a class, or the type it is another name for.
    struct Meaning {
        const ClassDecl* cls{nullptr};
        std::optional<ObjectType> alias;
        bool ambiguous{false};
        explicit operator bool() const { return cls || alias || ambiguous; }
    };
    // `scope::alias` as written, whichever file declares it.
    const auto alias_text = [&](const std::string& scope, const std::string& alias) {
        const auto declared = [&] {
            auto text = scoped_typedef_text(current_index, scope, alias);
            if (!text)
                text = nearest_alias_answer(alias, [&](const ExtraFileInfo& extra) {
                    return scoped_typedef_text(extra.index_ref(), scope, alias);
                });
            return text;
        };
        if (!hints)
            return declared();
        const auto [it, added] =
            queries->scoped_typedefs.try_emplace(package_scoped_key(scope, alias), std::nullopt);
        if (added)
            it->second = declared();
        return it->second;
    };
    // Whether what stands at @p line of @p file, in a class called like @p decl,
    // stands in @p decl: no answer when no class of that name starts above it, as
    // for what a macro writes or a file included in the middle of a class.
    const auto written_in = [&](const ClassDecl& decl, const std::string& file,
                                int line) -> std::optional<bool> {
        const ClassDecl* around = nullptr;
        for (const auto& other : classes_named(decl.cls->name))
            if (other.uri == file && other.cls->line <= line &&
                (!around || other.cls->line > around->cls->line))
                around = &other;
        if (!around)
            return std::nullopt;
        return around->uri == decl.uri && around->cls->line == decl.cls->line;
    };
    // The typedef @p alias of @p decl itself.  The index files it under the name
    // of the class, which another package can have too, so where it is written
    // decides.  Nothing when @p decl has none and its base is to be asked; an
    // empty text when it may have one, but whose it is cannot be told.
    const auto find_class_alias = [&](const ClassDecl& decl,
                                      const std::string& alias) -> std::optional<std::string> {
        std::optional<std::string> own;
        std::vector<std::string> loose; // written outside every class of that name, nearest first
        bool shared = false;            // and another class of that name may be meant
        const auto collect = [&](const SyntaxIndex& index, const std::string& shard_uri) {
            if (!index.package_type_by_scoped_name.contains(
                    package_scoped_key(decl.cls->name, alias)))
                return;
            const auto file_of = [&](SourceFileID id) {
                auto file = index.source_uri(id);
                return file.empty() ? shard_uri : std::string(file);
            };
            for (const auto& td : index.typedefs) {
                if (td.name != alias || td.parent_scope != decl.cls->name)
                    continue;
                // A struct is no class, and hides one of the base.
                const auto text = td.fields.empty() ? td.resolved : std::string{};
                if (const auto here = written_in(decl, file_of(td.file_id), td.line)) {
                    // Of an open file the buffer says what it holds.
                    if (*here && &index == decl.index)
                        own = text;
                    continue;
                }
                if (text.empty())
                    continue;
                // A macro wrote it into a class this index has seen.
                bool ours = false, others = false;
                for (const auto& cls : index.classes)
                    if (cls.name == decl.cls->name)
                        (file_of(cls.file_id) == decl.uri ? ours : others) = true;
                if (others && !ours)
                    continue;
                if (!ours || others)
                    shared = true;
                if (std::find(loose.begin(), loose.end(), text) == loose.end())
                    loose.push_back(text);
            }
        };
        collect(*decl.index, decl.shard_uri);
        if (own)
            return own->empty() && !hints ? std::nullopt : own;
        // The index the class is in knows best what a macro wrote into it; another
        // one may spell the same type in another way.
        if (loose.size() == 1 && !shared)
            return loose.front();
        nearest_alias_answer(alias, [&](const ExtraFileInfo& extra) {
            if (&extra.index_ref() != decl.index)
                collect(extra.index_ref(), extra.uri);
            return std::optional<std::string>{};
        });
        if (loose.empty())
            return std::nullopt;
        // `type_id` is registry #(this class) in every class that has one.
        const auto& text = loose.front();
        const bool sure = loose.size() == 1 &&
                          (!shared || classes_named(decl.cls->name).size() < 2 ||
                           contains_identifier(text, decl.cls->name));
        // Asked for, the nearest will do: the class has a typedef of that name,
        // so its base's is another one.  Two texts are mostly one type, which an
        // open buffer's index and a shard space differently.
        return sure || !hints ? text : std::string{};
    };
    const auto class_alias_text = [&](const ClassDecl& decl, const std::string& alias) {
        const auto [known, added] = scopes.class_aliases.try_emplace({decl.cls, alias});
        if (added)
            known->second = find_class_alias(decl, alias);
        return known->second;
    };
    // @p name as @p scope, a package or a module, declares it.
    const auto declared_in = [&](const std::string& name, const std::string& scope) {
        Meaning found;
        for (const auto& decl : classes_named(name))
            if (!found.cls && decl.scope == scope)
                found.cls = &decl;
        if (!found.cls && !scope.empty())
            if (const auto text = alias_text(scope, name))
                found.alias = object_type_from_text(*text, {}, scope);
        return found;
    };
    // The same through @p imports: an explicit one, then a wildcard, then what
    // those packages export in turn.  Two answers are none.
    const auto imported = [&](const std::string& name, std::vector<ImportEntry> imports) {
        std::unordered_set<std::string> looked;
        for (int level = 0; level < 4 && !imports.empty(); ++level) {
            for (const bool wildcard : {false, true}) {
                Meaning found;
                std::set<std::string> packages;
                for (const auto& import : imports)
                    if (import.wildcard == wildcard && (wildcard || import.symbol_name == name))
                        packages.insert(import.package_name);
                for (const auto& package : packages) {
                    auto here = declared_in(name, package);
                    if (!here)
                        continue;
                    if (found)
                        return Meaning{.ambiguous = true};
                    found = std::move(here);
                }
                if (found)
                    return found;
            }
            std::vector<ImportEntry> next;
            for (const auto& import : imports)
                if ((import.wildcard || import.symbol_name == name) &&
                    looked.insert(import.package_name).second) {
                    const auto& more = imports_of(import.package_name);
                    next.insert(next.end(), more.begin(), more.end());
                }
            imports = std::move(next);
        }
        return Meaning{};
    };

    // The three below call each other: a name is looked up in a class and its
    // bases, and a base is named by a name.
    std::function<Meaning(const ObjectType&, int)> meaning_of;
    std::function<Meaning(const std::string&, const ObjectType&, int)> member_type;
    constexpr int kMaxTypeDepth = 48; // a class extending its own parameter
    // Classes that extend and parameterize each other in circles multiply the
    // lookups with every level.  One question gets this many names; real code
    // needs one or two per base class.
    constexpr int kMaxTypeNames = 2000;
    int type_names = 0;

    const auto resolve = [&](std::optional<ObjectType> type,
                             int depth) -> std::optional<ObjectType> {
        if (depth == 0)
            type_names = 0;
        // A receiver declared with a `parameter type` (or any typedef alias)
        // names a stand-in, not the type that declares the members.
        for (int hop = 0; type && !type->decl && hop < 32; ++hop) {
            auto found = meaning_of(*type, depth);
            if (found.cls) {
                type->decl = *found.cls;
                if (!found.cls->scope.empty())
                    type->qualifier = found.cls->scope;
            } else if (found.alias && !(hints && found.alias->args_unknown)) {
                type = std::move(found.alias);
            } else if (found.alias) {
                return std::nullopt;
            } else {
                break;
            }
        }
        // Cut short, so what was found may not be what the name means.
        if (type_names > kMaxTypeNames)
            return std::nullopt;
        return type;
    };
    // The same for `by_name`.
    const auto resolve_by_name = [&](std::optional<ObjectType> type) {
        std::unordered_set<std::string> visited;
        while (type && visited.insert(type->qualifier + "::" + type->name).second) {
            std::optional<std::string> next;
            std::string owner;
            std::string owner_scope;
            const auto alias_of = [&](const std::string& scope) {
                next = scoped_typedef_text(current_index, scope, type->name);
                if (!next)
                    next = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                        return scoped_typedef_text(extra.index_ref(), scope, type->name);
                    });
                if (next)
                    owner = owner_scope = scope;
            };
            if (!type->qualifier.empty()) {
                alias_of(type->qualifier);
            } else {
                // The class it is written in and the bases it inherits from,
                // whose typedefs and type parameters hide everything outside.
                SeenClasses classes;
                std::optional<ObjectType> scope;
                if (!type->scope_class.empty())
                    scope = ObjectType{.name = type->scope_class,
                                       .scope_qualifier = type->scope_qualifier};
                while (!next && scope) {
                    const auto* cls = find_class_of_type(lookup_shards(), *scope, callee);
                    if (!cls || !classes.insert(cls).second)
                        break;
                    if (auto bound = bind_class_parameter(type->name, cls->params, {});
                        bound != type->name) {
                        next = std::move(bound);
                        owner = cls->name;
                        owner_scope = cls->parent_scope;
                        break;
                    }
                    alias_of(cls->name);
                    if (next)
                        owner_scope = cls->parent_scope;
                    scope = class_base_type(*cls, scope->args);
                }
                if (!next && !target.scope_package.empty())
                    alias_of(target.scope_package);
            }
            if (!next && !find_class_of_type(lookup_shards(), *type, callee)) {
                next = typedef_alias_text(current_index, type->name, target.scope_module);
                if (!next)
                    next = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                        return typedef_alias_text(extra.index_ref(), type->name, {});
                    });
            }
            if (!next)
                break;
            // A class as the owner is a scope for the next name; a package is
            // not a class, and finding none there costs nothing.
            type = object_type_from_text(*next, std::move(owner), std::move(owner_scope));
        }
        return type;
    };
    const auto resolve_alias_chain = [&](std::optional<ObjectType> type) {
        return by_name ? resolve_by_name(std::move(type)) : resolve(std::move(type), 0);
    };
    const auto class_decl = [&](const ObjectType& type) -> const ClassDecl* {
        return type.decl ? &*type.decl : nullptr;
    };
    const auto class_of_type = [&](const ObjectType& type) -> const ClassEntry* {
        if (type.decl)
            return type.decl->cls;
        if (hints)
            return nullptr;
        return find_class_of_type(lookup_shards(), type, callee);
    };
    // What the class @p type is extends.
    const auto base_of_type = [&](const ObjectType& type,
                                  int depth = 0) -> std::optional<ObjectType> {
        const auto* cls = class_of_type(type);
        if (!cls)
            return std::nullopt;
        if (by_name)
            return resolve_by_name(class_base_type(*cls, type.args));
        const auto find = [&] {
            return resolve(class_base_type(*cls, std::make_shared<const ObjectType>(type)), depth);
        };
        if (!hints || !cls->params.empty())
            return find();
        if (const auto known = scopes.bases.find(cls); known != scopes.bases.end())
            return known->second;
        auto base = find();
        if (type_names <= kMaxTypeNames)
            scopes.bases.emplace(cls, base);
        return base;
    };

    // The type @p name of the class @p type or a base of it: a parameter, a
    // typedef or a nested class.  They hide everything outside.
    member_type = [&](const std::string& name, const ObjectType& type, int depth) {
        Meaning found;
        SeenClasses seen;
        for (std::optional<ObjectType> cur = type; cur && type_names <= kMaxTypeNames;) {
            const auto* cls = class_of_type(*cur);
            if (!cls || !seen.insert(cls).second)
                break;
            const auto self = std::make_shared<const ObjectType>(*cur);
            if ((found.alias = class_parameter(name, *cls, self)))
                return found;
            const ClassDecl* loose = nullptr; // of a class of that name, no telling which
            for (const auto& nested : classes_named(name)) {
                if (nested.scope != cls->name)
                    continue;
                const auto here = cur->decl
                                      ? written_in(*cur->decl, nested.uri, nested.cls->line)
                                      : std::nullopt;
                if (here.value_or(false) && !found.cls)
                    found.cls = &nested;
                else if (!here && !loose)
                    loose = &nested;
            }
            if (!found.cls && loose) {
                if (hints && classes_named(cls->name).size() > 1)
                    return Meaning{.ambiguous = true};
                found.cls = loose;
            }
            if (found)
                return found;
            const auto text =
                cur->decl ? class_alias_text(*cur->decl, name) : alias_text(cls->name, name);
            if (text) {
                found.alias = object_type_in_class(*text, *cls, self);
                return found;
            }
            cur = base_of_type(*cur, depth + 1);
        }
        return found;
    };

    meaning_of = [&](const ObjectType& type, int depth) {
        const auto& name = type.name;
        Meaning found;
        if (depth > kMaxTypeDepth)
            type_names = kMaxTypeNames;
        if (name.empty() || ++type_names > kMaxTypeNames)
            return found;
        const auto& known = classes_named(name);
        if (!type.qualifier.empty()) {
            if (is_package(type.qualifier)) {
                if (!(found = declared_in(name, type.qualifier)))
                    found = imported(name, imports_of(type.qualifier));
                return found;
            }
            // `outer::node`.  The arguments of `outer #(4)::` are not kept.
            auto owner = type.outer.empty()
                             ? ObjectType{.name = type.qualifier}
                             : object_type_from_text(type.outer + "::" + type.qualifier);
            owner.scope_class = type.scope_class;
            owner.scope_qualifier = type.scope_qualifier;
            owner.scope = type.scope;
            owner.in_header = type.in_header;
            owner.args_unknown = true;
            if (owner = resolve(std::move(owner), depth + 1).value_or(ObjectType{}); owner.decl)
                return member_type(name, owner, depth + 1);
            // A package nobody has indexed.
            if (known.size() == 1 && known.front().scope.empty())
                found.cls = &known.front();
            else if (!hints)
                found = declared_in(name, type.qualifier);
            return found;
        }

        // The class it is written in and the bases it inherits from, then the
        // classes around that one.
        std::string scope = type.scope_qualifier;
        std::string file = uri;
        if (!type.scope_class.empty()) {
            const auto around =
                type.scope ? *type.scope
                           : resolve(ObjectType{.name = type.scope_class,
                                                .scope_qualifier = type.scope_qualifier},
                                     depth + 1)
                                 .value_or(ObjectType{});
            if (const auto* cls = class_of_type(around)) {
                if (type.in_header)
                    found.alias = class_parameter(name, *cls,
                                                  std::make_shared<const ObjectType>(around));
                else
                    found = member_type(name, around, depth + 1);
                if (around.decl) {
                    scope = around.decl->scope;
                    file = around.decl->uri;
                }
            }
        }
        for (int level = 0; !found && level < 8 && !scope.empty() && !is_package(scope); ++level) {
            const ClassDecl* outer = nullptr;
            for (const auto& decl : classes_named(scope))
                if (!outer || (decl.uri == file && outer->uri != file))
                    outer = &decl;
            if (!outer)
                break;
            found = member_type(name,
                                ObjectType{.name = scope, .args_unknown = true, .decl = *outer},
                                depth + 1);
            scope = outer->scope;
        }
        if (found)
            return found;

        // The package around it, and what that imports.  Outside a package the
        // file is what it is written in.
        if (scope.empty()) {
            for (const auto& decl : known)
                if (!found.cls && decl.scope.empty() && decl.uri == file)
                    found.cls = &decl;
        } else {
            found = declared_in(name, scope);
        }
        if (found)
            return found;
        std::vector<ImportEntry> imports;
        if (!scope.empty())
            imports = imports_of(scope);
        if (scope.empty() || scope == target.scope_package || scope == target.scope_module) {
            const auto here = imports_in_effect_at(get_dynamic_index(state).imports,
                                                   use_line_one_based, col);
            imports.insert(imports.end(), here.begin(), here.end());
        }
        if ((found = imported(name, std::move(imports))))
            return found;

        // Not found where it should be, as while a file is broken or not listed:
        // the only one there is.
        bool several = false;
        for (const auto& decl : known) {
            if (!decl.scope.empty() && !is_package(decl.scope) && decl.scope != target.scope_module)
                continue; // nested in some class
            several |= found.cls && found.cls->scope != decl.scope;
            if (!found.cls)
                found.cls = &decl;
        }
        if (several)
            return Meaning{.ambiguous = true};
        if (found)
            return found;
        auto text = typedef_alias_text(current_index, name, target.scope_module);
        if (!text)
            text = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                return typedef_alias_text(extra.index_ref(), name, {});
            });
        if (text)
            found.alias = object_type_from_text(*text, {}, scope);
        return found;
    };

    // The type `a::b::c` names at the use, when it is a class.
    const auto qualified_type =
        [&](const std::vector<std::string>& path) -> std::optional<ObjectType> {
        size_t next = 0;
        type_names = 0;
        auto type = written_here(path[next++]);
        if (is_package(type.name)) {
            if (path.size() < 2)
                return std::nullopt;
            auto package = std::move(type.name);
            type = written_here(path[next++]);
            type.qualifier = std::move(package);
        }
        auto resolved = resolve_alias_chain(std::move(type));
        for (; resolved && resolved->decl && next < path.size(); ++next) {
            auto part = object_type_from_text(path[next]);
            auto found = member_type(part.name, *resolved, 0);
            if (found.cls) {
                part.decl = *found.cls;
                part.qualifier = found.cls->scope;
                part.args_unknown = true;
                resolved = std::move(part);
            } else {
                resolved = found.alias && found.alias->args_unknown && hints
                               ? std::nullopt
                               : resolve_alias_chain(std::move(found.alias));
            }
        }
        return resolved && resolved->decl ? resolved : std::nullopt;
    };

    // Whether a macro of another file writes the member @p name of @p decl.
    const auto macro_writes = [](const ClassDecl& decl, const std::string& name) {
        const auto written = [&](const auto& member) {
            return member.name == name && member.file_id != decl.listed->file_id;
        };
        return decl.listed && (std::ranges::any_of(decl.listed->methods, written) ||
                               std::ranges::any_of(decl.listed->fields, written));
    };
    const auto method_location = [&](const ClassDecl& decl, const std::string& name) {
        auto loc = class_member_location(*decl.cls, *decl.index, decl.shard_uri, name);
        if (!loc && macro_writes(decl, name))
            loc = class_member_location(*decl.listed, *decl.listed_index, decl.listed_uri, name);
        return loc;
    };
    // Where the class @p type is, or a base of it, declares @p member.
    const auto find_member = [&](const ObjectType& type, const std::string& member,
                                 bool method) -> std::optional<Location> {
        SeenClasses seen;
        for (std::optional<ObjectType> cur = type; cur && cur->decl;) {
            const auto& decl = *cur->decl;
            if (!seen.insert(decl.cls).second)
                break;
            if (!method || macro_writes(decl, member) ||
                std::any_of(decl.cls->methods.begin(), decl.cls->methods.end(),
                            [&](const MethodEntry& m) { return m.name == member; }))
                if (auto loc = method_location(decl, member))
                    return loc;
            // Its own typedef, which only a click asks for: found by name.
            if (!method && class_alias_text(decl, member))
                break;
            // A member of an enum it declares: `instr::OVERFLOW`.
            if (!method)
                for (const auto& td : decl.index->typedefs) {
                    if (!td.is_enum || td.parent_scope != decl.cls->name ||
                        td.file_id != decl.cls->file_id)
                        continue;
                    for (const auto& value : td.enum_members)
                        if (value.name == member) {
                            const auto actual = decl.index->source_uri(value.file_id);
                            const int at = to_lsp_line(value.line);
                            return Location{actual.empty() ? decl.uri : actual, at, value.col, at,
                                            value.col + lsp_column_width(value.name)};
                        }
                }
            cur = base_of_type(*cur);
        }
        return std::nullopt;
    };
    const auto member_of = [&](const ObjectType& type, const std::string& member, bool method) {
        if (!hints || !method || !type.decl || !type.decl->cls->params.empty())
            return find_member(type, member, method);
        const auto [known, added] = scopes.methods.try_emplace({type.decl->cls, member});
        if (added)
            known->second = find_member(type, member, method);
        return known->second;
    };
    // What the call before `.name(...)` returns: `uvm_factory::get()`.
    const auto type_of_static_call = [&]() -> std::optional<ObjectType> {
        SeenClasses seen;
        for (auto cur = qualified_type(target.qualifier_path); cur && cur->decl;) {
            const auto& cls = *cur->decl->cls;
            if (!seen.insert(&cls).second)
                break;
            for (const auto& method : cls.methods)
                if (method.name == target.receiver_call)
                    return resolve_alias_chain(object_type_in_class(
                        method.return_type, cls, std::make_shared<const ObjectType>(*cur)));
            cur = base_of_type(*cur);
        }
        return std::nullopt;
    };

    // Declared type of `field` on @p type or a class it extends.  The receiver
    // is often itself an inherited field, e.g. `seq_item_port` declared by
    // `uvm_driver` and used from a subclass, and its type a parameter the
    // subclass gave: `req` of `extends uvm_driver #(my_item)`.
    const auto field_type_of = [&](std::optional<ObjectType> type,
                                   const std::string& field) -> std::optional<ObjectType> {
        SeenClasses visited;
        if (!by_name)
            type = resolve_alias_chain(std::move(type));
        while (type) {
            const auto* cls = class_of_type(*type);
            if (!cls || !visited.insert(cls).second)
                break;
            const auto of = [&](const ClassEntry& from) -> std::optional<ObjectType> {
                for (const auto& entry : from.fields)
                    if (entry.name == field && !canonical_type_name_from_text(entry.type).empty())
                        return by_name ? object_type_in_class(entry.type, *cls, type->args)
                                       : object_type_in_class(
                                             entry.type, *cls,
                                             std::make_shared<const ObjectType>(*type));
                return std::nullopt;
            };
            if (auto declared = of(*cls))
                return declared;
            if (type->decl && macro_writes(*type->decl, field))
                if (auto declared = of(*type->decl->listed))
                    return declared;
            type = base_of_type(*type);
        }
        return std::nullopt;
    };

    // The declared type of an object, for the member of it a call or a click
    // names (`a.b.c`) and for the constructor an assignment to it calls
    // (`a.b = new(...)`): one inference, so the two cannot disagree about what
    // the object is.
    const auto object_type_of = [&](const std::string& object,
                                    bool member_only) -> std::optional<ObjectType> {
        std::vector<ObjectTypeDeclaration> walked;
        if (!queries)
            walked = object_type_declarations(*state.tree, uri, object);
        const auto& declarations = queries ? queries->object_types(object) : walked;
        // Scopes are known by their lines.  Where one of a block of the same name
        // starts or ends on this line, either variable may be meant.
        if (hints && !member_only) {
            const ObjectTypeDeclaration* seen = nullptr;
            bool shared = false, differ = false;
            for (const auto& d : declarations) {
                if (d.scope.first > use_line_one_based ||
                    (d.scope.second > 0 && d.scope.second < use_line_one_based) ||
                    (!d.in_subroutine && d.owner != target.scope_class))
                    continue;
                shared |= d.in_subroutine && (d.scope.first == use_line_one_based ||
                                              d.scope.second == use_line_one_based);
                differ |= seen && seen->type != d.type;
                seen = &d;
            }
            if (shared && differ)
                return std::nullopt;
        }
        const auto choose = [&](std::string_view scope, ObjectScope wanted) {
            return choose_object_type_text(declarations, scope, use_line_one_based, wanted);
        };
        // The innermost scope first: a formal or a local, the enclosing class
        // with what it inherits, then the module or package around it.
        std::optional<std::string> text;
        if (!member_only)
            text = choose({}, ObjectScope::Subroutine);
        if (!text && !target.scope_class.empty()) {
            text = choose(target.scope_class, ObjectScope::Member);
            if (!text)
                text = declared_type_text_for_object_reference(current_index, target.scope_class,
                                                               object, use_line_one_based);
            // An embedded covergroup is a member of its own name, and has no
            // class.  A base's variable called the same is another object.
            if (!text) {
                const auto group =
                    queries ? queries->covergroup_member(target.scope_class, object, "new")
                            : find_covergroup_member_in_tree(*state.tree, uri, target.scope_class,
                                                             object, "new");
                if (group.group_found)
                    return std::nullopt;
            }
            if (!text)
                if (auto type = field_type_of(enclosing_class(), object))
                    return type;
        }
        if (!text && !member_only)
            text = choose(target.scope_module, ObjectScope::Any);
        if (!text && !member_only)
            text = declared_type_text_for_object_reference(current_index, target.scope_module,
                                                           object, use_line_one_based);
        if (!text && !member_only)
            text = choose({}, ObjectScope::Member);
        if (!text)
            return std::nullopt;
        auto type = written_here(*text);
        if (hints)
            return type;
        // Two packages can declare the class, and the field of it asked for next
        // is the one of the class this file sees, not of the first file's.
        if (type.qualifier.empty())
            if (auto seen = import_ranked_class(type.name, {}, type))
                type.found_in = std::move(seen->scope);
        return type;
    };

    // The type of the object @p path leads to.
    const auto type_of_path = [&](std::span<const std::string> path) {
        std::optional<ObjectType> type;
        if (path.empty())
            return type;
        // `C::shared = new(...)`, `pkg::handle.start(...)`.
        if (!target.package_qualifier.empty()) {
            type = resolve_alias_chain(written_here(
                by_name ? object_type_from_text(target.package_qualifier).name
                        : target.package_qualifier));
            if (type)
                type = field_type_of(type, path.front());
            if (!type) {
                const auto in_package = [&](const SyntaxIndex& index) {
                    return declared_type_text_for_object_reference(
                        index, target.package_qualifier, path.front(), 0);
                };
                auto text = in_package(current_index);
                if (!text)
                    text = nearest_shard_answer(
                        [&](const ExtraFileInfo& extra) { return in_package(extra.index_ref()); });
                if (text)
                    type = by_name ? object_type_from_text(*text)
                                   : object_type_from_text(*text, {}, target.package_qualifier);
            }
            type = resolve_alias_chain(std::move(type));
            for (size_t i = 1; type && i < path.size(); ++i)
                type = resolve_alias_chain(field_type_of(std::move(type), path[i]));
            return type;
        }
        // `super` and `this` are not declarations to look up; they name the base
        // class and the enclosing class directly.  Resolving `super` explicitly
        // matters for a member the derived class also declares -- a constructor
        // always is one, which is why `super.arm()` worked and `super.new()`
        // answered with the derived class's own `new`.
        size_t next = 1;
        if (!target.scope_class.empty() && path.front() == "super") {
            type = base_of_type(enclosing_class());
        } else if (!target.scope_class.empty() && path.front() == "this") {
            if (path.size() == 1)
                return std::optional(enclosing_class());
            type = object_type_of(path[1], true);
            next = 2;
        } else {
            type = object_type_of(path.front(), false);
        }
        type = resolve_alias_chain(std::move(type));
        // Follow the rest of the path one field at a time: the type of `a.b` is
        // the type of field `b` inside `a`'s type.  Bounded by the number of
        // dots the user actually typed, and every step is a lookup in an index
        // already held for this request.
        for (; type && next < path.size(); ++next) {
            auto field = field_type_of(type, path[next]);
            for (const auto& shard : field ? std::span<const ClassLookupShard>{} : lookup_shards())
                if (auto name = find_typedef_field_type(*shard.index, type->name, path[next])) {
                    if (field && field->name != *name)
                        return std::optional<ObjectType>{}; // two structs of that name
                    field = hints ? written_here(*name) : object_type_from_text(*name);
                    if (!hints)
                        break;
                }
            // `vif.proxy.write()`: what the interface declares.
            if (!field && !hints)
                for (const auto& shard : lookup_shards()) {
                    if (!shard.index->interface_names.contains(type->name))
                        continue;
                    for (const auto& value : shard.index->values)
                        if (value.name == path[next] && value.parent_scope == type->name &&
                            value.kind == "variable")
                            field = object_type_from_text(value.type);
                    if (field)
                        break;
                }
            type = resolve_alias_chain(std::move(field));
        }
        return type;
    };

    // A class's own constructor.  Not an ancestor's: a class that declares none
    // gets one without arguments (LRM 8.7).
    const auto constructor_of = [&](const ObjectType& type) -> std::optional<Location> {
        if (hints) {
            const auto* decl = class_decl(type);
            return decl ? method_location(*decl, "new") : std::nullopt;
        }
        const auto cls = import_ranked_class(type.name, "new", type);
        return cls && cls->own_member ? cls->member : std::nullopt;
    };

    if (target.kind == DefinitionTargetKind::PackageMember) {
        // A member of a class: the one of the package written, or else seen from
        // here.  What is not found that way is looked up by name below.
        if (!target.qualifier_path.empty()) {
            const auto find = [&]() -> std::optional<Location> {
                if (const auto owner = qualified_type(target.qualifier_path))
                    return member_of(*owner, target.name, hints);
                const auto& package = target.qualifier_path.front();
                if (!hints || target.qualifier_path.size() > 1 || !is_package(package))
                    return std::nullopt;
                if (auto loc = find_package_member(current_index, uri, package, target.name))
                    return loc;
                return nearest_shard_answer([&](const ExtraFileInfo& extra) {
                    return find_package_member(extra.index_ref(), extra.uri, package, target.name);
                });
            };
            if (!hints) {
                if (auto loc = find())
                    return loc;
            } else {
                // The same for every such call of a class.
                std::string written;
                for (const auto& part : target.qualifier_path)
                    written.append(part).append("::");
                const auto around = enclosing_class();
                const int class_line = around.decl ? around.decl->cls->line : 0;
                const auto [it, added] = queries->qualified_members.try_emplace(
                    {written, target.name, target.scope_class, class_line});
                if (added)
                    it->second = find();
                return it->second;
            }
        }
        // `my_item::type_id::create` — the qualifier is a type alias, so the
        // member lives in the type it names, not under the alias.  Substitute
        // before any lookup below; nothing is keyed by the alias name.
        const auto typedef_target = [&](const std::string& owner, const std::string& alias) {
            auto aliased = scoped_typedef_base_type(current_index, owner, alias);
            if (!aliased) {
                aliased = nearest_alias_answer(alias, [&](const ExtraFileInfo& extra) {
                    return scoped_typedef_base_type(extra.index_ref(), owner, alias);
                });
            }
            return aliased;
        };
        // `agent_t::type_id` -- the alias itself is a typedef written in the
        // enclosing class or package, the way UVMF declares every agent.
        const auto visible_typedef_target = [&](const std::string& alias) {
            auto aliased = typedef_target(target.scope_class, alias);
            if (!aliased)
                aliased = typedef_target(target.scope_package, alias);
            return aliased;
        };
        std::string qualifier = target.package_qualifier;
        if (!target.qualifier_scope.empty()) {
            const std::string owner =
                visible_typedef_target(target.qualifier_scope).value_or(target.qualifier_scope);
            if (auto aliased = typedef_target(owner, qualifier))
                qualifier = *aliased;
        } else if (auto aliased = visible_typedef_target(qualifier)) {
            qualifier = *aliased;
        }

        if (auto loc = find_package_member(current_index, uri, qualifier, target.name))
            return loc;
        if (auto loc = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                return find_package_member(extra.index_ref(), extra.uri, qualifier, target.name);
            }))
            return loc;

        // The qualifier may name a class rather than a package: `my_item::type_id`,
        // `my_class::static_method`.  Resolve inside that class only — this is
        // still a qualified lookup, so it must not fall back to unrelated
        // same-named declarations.
        if (state.tree) {
            if (auto loc = this_tree({"class-scoped", qualifier, target.name}, [&] {
                    return find_class_scoped_declaration_in_tree(*state.tree, uri, qualifier,
                                                                 target.name);
                }))
                return loc;
        }
        if (auto loc = find_class_member_in_hierarchy(class_lookup_shards(), qualifier,
                                                      target.name))
            return loc;

        // Deliberately no generic fallback.  A qualified name that the package
        // does not export must report "no definition" rather than silently
        // resolving to a same-named local or other-module declaration.
        return std::nullopt;
    }

    const auto constructor = [&]() -> std::optional<Location> {
        std::optional<ObjectType> type;
        if (!target.constructed_type.empty()) {
            type = written_here(target.constructed_type);
        } else {
            type = type_of_path(target.object_path);
        }
        type = resolve_alias_chain(std::move(type));
        return type ? constructor_of(*type) : std::nullopt;
    };
    if (target.kind == DefinitionTargetKind::Constructor) {
        auto loc = constructor();
        if (!loc && !hints) {
            by_name = true;
            loc = constructor();
        }
        return loc;
    }

    // A member of an object.  Sets @p settled when nothing else is to be tried.
    const auto object_member = [&](bool& settled) -> std::optional<Location> {
        settled = true;
        // Resolve simple object member calls by first identifying the object's
        // declared object type in the current lexical module, then looking up
        // the requested member inside that class/aggregate.  This intentionally runs
        // before the generic definition fallback so:
        //
        //   Packet p;
        //   p.req_data();
        //
        // jumps to `class Packet::req_data`, not to an unrelated unit-level
        // `task req_data`.
        // Resolution starts at the outermost receiver.  For `a.b.c` that is `a`;
        // `b` is a field of `a`'s type, not a declaration the module has.
        const std::string& base_receiver =
            target.object_path.empty() ? target.object_name : target.object_path.front();

        const auto receiver_type = type_of_path(
            target.object_path.empty() ? std::span<const std::string>{}
                                       : std::span<const std::string>(target.object_path).first(1));
        const auto class_type =
            !by_name && !target.receiver_call.empty() ? type_of_static_call()
            : target.object_path.size() > 1           ? type_of_path(target.object_path)
                                                      : receiver_type;
        if (callee && class_type && target.name == "new")
            return constructor_of(*class_type);
        // `pkg::handle.f(...)`: a local object called `handle` is another one.
        if (callee && !class_type && !target.package_qualifier.empty())
            return std::nullopt;

        if (bare_callee && class_type) {
            const auto [known, added] =
                queries->methods_of_class.try_emplace({class_type->qualifier, class_type->name});
            auto& methods = known->second;
            if (added) {
                SeenClasses seen;
                std::optional<ObjectType> type = class_type;
                while (type) {
                    const auto* cls = class_of_type(*type);
                    if (!cls || !seen.insert(cls).second)
                        break;
                    for (const auto& method : cls->methods)
                        methods.names.insert(method.name);
                    if (type->decl && type->decl->listed)
                        for (const auto& method : type->decl->listed->methods)
                            if (method.file_id != type->decl->listed->file_id)
                                methods.names.insert(method.name);
                    methods.complete = cls->base_class.empty();
                    type = base_of_type(*type);
                }
            }
            if (!methods.names.contains(target.name)) {
                // A subroutine of the package, or of one it imports -- unless a
                // base class is unknown, which may declare a method that hides
                // it.
                if (!methods.complete)
                    return std::nullopt;
                const auto* decl = class_decl(*class_type);
                const std::string scope = decl ? decl->scope : target.scope_package;
                // So may a module or a class around this one, whose subroutines
                // are not looked up here, and an import inside the class.
                if (target.scope_module != target.scope_package ||
                    (!scope.empty() && !is_package(scope)))
                    return std::nullopt;
                int class_line = 0;
                each_own_class(class_type->name, [&](const ClassEntry& cls) {
                    if (cls.line <= use_line_one_based)
                        class_line = std::max(class_line, cls.line);
                });
                for (const auto& import : imports_in_effect_at(
                         get_dynamic_index(state).imports, use_line_one_based, col))
                    if (import.start_line > class_line && class_line > 0)
                        return std::nullopt;
                return package_subroutine(state, uri, line, col, target.name, scope, ranked,
                                          *queries);
            }
        }

        if (hints && class_type) {
            if (class_type->decl)
                return member_of(*class_type, target.name, true);
            // `virtual bus_if vif`: no class, and the one interface of that name.
            if (!class_type->qualifier.empty() || !classes_named(class_type->name).empty())
                return std::nullopt;
            const auto [known, added] =
                scopes.interface_members.try_emplace({class_type->name, target.name});
            if (added) {
                bool several = false;
                const auto look = [&](const SyntaxIndex& index, const std::string& file) {
                    auto loc = find_interface_member_definition(index, file, class_type->name,
                                                                target.name);
                    if (!loc)
                        return;
                    several |= known->second && (known->second->uri != loc->uri ||
                                                 known->second->line != loc->line);
                    known->second = std::move(loc);
                };
                look(get_dynamic_index(state), uri);
                for (const auto& [file, index] : live.shards)
                    look(*index, file);
                for (const auto* extra : ranked)
                    if (!skip_extra(extra) && !live.uris.contains(extra->uri))
                        look(extra->index_ref(), extra->uri);
                if (several)
                    known->second.reset();
            }
            return known->second;
        }

        if (class_type) {
            // The object type may name either a class or a typedef'd aggregate.
            // Search both compact index families so `obj.field` works for
            // closed-file classes as well as structs/unions.  Class lookup
            // walks the `extends` chain; typedef aggregates have no base type.
            const auto shards = lookup_shards();
            if (auto ranked_class =
                    import_ranked_class(class_type->name, target.name, *class_type);
                ranked_class && ranked_class->member)
                return ranked_class->member;
            if (!callee || class_type->qualifier.empty() ||
                class_of_type(*class_type))
                if (auto loc = find_class_member_in_hierarchy(shards, class_type->name,
                                                              target.name))
                    return loc;
            // A base spelled through a typedef or a type parameter is not a
            // class name the walks above can follow.
            SeenClasses visited;
            for (auto type = class_type; type;) {
                const auto* cls = class_of_type(*type);
                if (!cls || !visited.insert(cls).second)
                    break;
                type = base_of_type(*type);
                if (type)
                    if (auto loc = find_class_member_in_hierarchy(shards, type->name, target.name))
                        return loc;
            }
            if (auto loc = find_typedef_field_definition(current_index, uri, class_type->name,
                                                         target.name))
                return loc;
            if (auto loc = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                    return find_typedef_field_definition(extra.index_ref(), extra.uri,
                                                         class_type->name, target.name);
                }))
                return loc;
        }

        if (!class_type && target.object_path.size() == 1) {
            const auto& scope =
                target.scope_class.empty() ? target.scope_module : target.scope_class;
            const auto covergroup =
                queries ? queries->covergroup_member(scope, base_receiver, target.name)
                        : find_covergroup_member_in_tree(*state.tree, uri, scope, base_receiver,
                                                         target.name);
            if (covergroup.group_found)
                return covergroup.member;
        }

        // What follows goes by names alone.
        if (hints)
            return std::nullopt;

        // Interface ports.  `AXI_BUS.Slave bus;` then `bus.aw_valid` — the
        // receiver's declared type names an interface, and the member is one of
        // that interface's signals.  Also covers a cursor on the modport of
        // `AXI_BUS.Slave`, where the receiver is the interface name itself.
        // `vif.drv_cb.ready` is one hop longer: the middle segment names a
        // clocking block of the interface and the member is one of its clockvars.
        if (target.object_path.size() <= 2) {
            const std::string clocking =
                target.object_path.size() == 2 ? target.object_path[1] : std::string{};
            std::string interface_name;
            if (auto type_text = declared_type_text_for_object_reference(
                    current_index, target.scope_module, base_receiver, use_line_one_based))
                interface_name = interface_name_from_type_text(*type_text);
            // A virtual interface handle is a class property, not a module
            // value, so the module-scope lookup above finds nothing.  The
            // receiver type already resolved for the class path is the answer
            // there: `virtual bus_if #(.W_ADDR(8)) vif;` reduces to `bus_if`,
            // whose members live where an instance's do.
            if (interface_name.empty() && receiver_type)
                interface_name = interface_name_from_type_text(receiver_type->name);
            if (interface_name.empty() && !by_name)
                return std::nullopt;
            if (interface_name.empty())
                interface_name = base_receiver;

            if (auto loc = find_interface_member_definition(current_index, uri, interface_name,
                                                            target.name, clocking))
                return loc;
            if (auto loc = nearest_shard_answer([&](const ExtraFileInfo& extra) {
                    return find_interface_member_definition(extra.index_ref(), extra.uri,
                                                            interface_name, target.name, clocking);
                }))
                return loc;
        }

        // What follows goes by the receiver's name again.
        if (!by_name)
            return std::nullopt;

        // `gen_stall_mem.rf_rd_a_hz` — the receiver is a generate block label,
        // not a value, so nothing above can explain it.
        if (state.tree && !target.object_path.empty()) {
            if (auto loc = this_tree({"generate-member", target.object_path.back(), target.name},
                                     [&] {
                                         return find_generate_block_member_in_tree(
                                             *state.tree, uri, target.object_path.back(),
                                             target.name);
                                     }))
                return loc;
        }
        settled = false;
        return std::nullopt;
    };
    if (target.kind == DefinitionTargetKind::ClassMember) {
        bool settled = false;
        auto loc = object_member(settled);
        if (!loc && !hints) {
            by_name = true;
            loc = object_member(settled);
        }
        if (loc || settled)
            return loc;
    }

    // What follows is for a click.  A callee is no scope and no bare name.
    if (queries && queries->callees)
        return std::nullopt;

    // `g_lane[0].acc` addresses the `acc` inside that generate block, so the
    // module's own same-named signal is a different object.  Once the member
    // lookups above have missed, answering from the enclosing scope is worse
    // than answering nothing — it sends the user to the wrong declaration, and
    // find-references and rename then merge the two.  Restricted to a receiver
    // that names a scope (a generate block here), because a handle whose type
    // this file cannot resolve still benefits from the generic fallback.
    // Same rule when the path starts at an instance (`u_top.gen_lane[0].sig`):
    // that is an address into another module, and the enclosing module's own
    // same-named signal is a different object.  definition_of() still gets to
    // try the hierarchical walk after this returns nothing.
    const auto path_root_names_a_scope = [&](const std::string& root) {
        if (root.empty())
            return false;
        const bool generate_label =
            state.tree && (queries ? queries->generate_label_exists(root)
                                   : generate_block_label_exists_in_tree(*state.tree, root));
        return generate_label ||
               find_instance_definition(current_index, uri, target.scope_module, root).has_value();
    };

    bool receiver_names_a_scope =
        target.kind == DefinitionTargetKind::ClassMember && !target.object_path.empty() &&
        path_root_names_a_scope(target.object_path.front());

    // A longer path (`u_top.gen_lane[0].sig`) never reaches the ClassMember
    // classification — slang spells it as a scoped name — so read the dotted
    // path straight from the source and apply the same rule.
    if (!receiver_names_a_scope) {
        if (auto ident = queries ? queries->identifier_at(line, col)
                                 : identifier_in_state(state, uri, line, col)) {
            const auto segments = hierarchical_path_at(state.text, line, col, *ident);
            if (segments.size() >= 2)
                receiver_names_a_scope = path_root_names_a_scope(segments.front());
        }
    }

    if (receiver_names_a_scope) {
        // `gen_lane[0].u_leaf.state_q` with the cursor on the instance segment:
        // the name is an instantiation inside that block, not a member of it.
        if (auto loc = find_instance_definition(current_index, uri, target.scope_module,
                                                target.name))
            return loc;
        return std::nullopt;
    }

    // Everything below goes by the bare name.  That is a best effort for a
    // click, but the parameters of some other `put` are wrong for this call.
    if (use != DefinitionUse::Navigation && use != DefinitionUse::Click)
        return std::nullopt;

    std::vector<ImportEntry> visible_imports;
    if (state.tree)
        visible_imports =
            imports_in_effect_at(get_dynamic_index(state).imports, use_line_one_based, col);

    const auto in_file =
        queries ? queries->generic_definition(target.name, target.scope_module,
                                              target.scope_package, target.scope_class,
                                              visible_imports, use_line_one_based)
                : find_generic_definition(*state.tree, uri, target.name, target.scope_module,
                                          target.scope_package, target.scope_class,
                                          visible_imports, use_line_one_based);
    // `cfg c;` of a class `cfg`, in a file where some other class has a field
    // `cfg`: that field is the answer only when there is no other.
    const auto unseen_member = [&] {
        const auto& owner = in_file.member_of;
        if (owner.empty())
            return false;
        std::unordered_set<std::string> visited;
        // The class around the use, the ones it extends and the ones around it.
        std::vector<std::string> classes{target.scope_class.empty() ? target.body_class
                                                                    : target.scope_class};
        while (!classes.empty()) {
            auto name = std::move(classes.back());
            classes.pop_back();
            if (name.empty() || !visited.insert(name).second)
                continue;
            if (name == owner)
                return false;
            bool declared = false;
            for (const auto& shard : lookup_shards()) {
                const auto* cls = find_class_entry(*shard.index, name);
                if (!cls)
                    continue;
                declared = true;
                if (!cls->base_class.empty())
                    classes.push_back(base_class_lookup_name(cls->base_class));
                if (!cls->parent_scope.empty() && find_class_entry(*shard.index, cls->parent_scope))
                    classes.push_back(cls->parent_scope);
            }
            // A base spelled through a typedef or in no file: it may see it.
            if (!declared)
                return false;
        }
        return true;
    }();
    if (const auto& loc = unseen_member ? in_file.outside : in_file.best)
        return loc;

    // The receiver half of a hierarchical reference: in `u_leaf.state_q` the
    // cursor on `u_leaf` is a plain identifier that matches no declarator, so it
    // used to resolve to nothing even though `state_q` resolved fine.
    if (target.kind == DefinitionTargetKind::Generic) {
        if (auto loc = find_instance_definition(current_index, uri, target.scope_module,
                                                target.name))
            return loc;
    }

    // An unqualified name inside a class body that the current file cannot
    // explain may be an inherited member:
    //
    //     class pkt_child extends pkt_base;
    //         function void bump();
    //             depth = depth + 1;   // pkt_base::depth, declared elsewhere
    //
    // This runs after the current-file walk so method locals and same-file
    // declarations keep shadowing the base class, and before the project-wide
    // generic scan so an unrelated same-named symbol cannot win over a real
    // inherited member.
    if (!target.scope_class.empty()) {
        if (auto loc =
                find_class_member_in_hierarchy(class_lookup_shards(), target.scope_class,
                                               target.name))
            return loc;
    }

    // Only a class the file can see: a nearer class it does not import must not
    // hide an imported typedef or function of that name.
    if (const auto ranked_class = import_ranked_class(target.name, {});
        ranked_class && ranked_class->visible)
        return ranked_class->location;
    if (auto loc = nearest_shard_answer([&](const ExtraFileInfo& extra) {
            return find_generic_definition_from_index(extra.index_ref(), extra.uri, target.name,
                                                      target.scope_module, target.scope_package,
                                                      visible_imports, use_line_one_based);
        }))
        return loc;
    return use == DefinitionUse::Click ? in_file.best : std::nullopt;
}

/// Whether a target of this kind can be recovered from the compact shards.
///
/// These are the kinds whose declaration a closed project file can hold and
/// whose lookup the shards actually carry, so references/rename started from a
/// use site can find their target without walking a closed file's AST.  Named
/// as a set rather than spelled as a condition on each recovery, because the
/// recoveries are now one loop and it decides whether that loop runs at all.
static bool target_kind_recoverable_from_shards(DefinitionTargetKind kind) {
    switch (kind) {
    case DefinitionTargetKind::Instance:
    case DefinitionTargetKind::NamedPort:
    case DefinitionTargetKind::NamedParameter:
    case DefinitionTargetKind::PackageMember:
    case DefinitionTargetKind::Generic:
        return true;
    default:
        return false;
    }
}

/// A file with every macro use that writes a name itself spelled out, and where
/// the name then stands.
struct ExpandedMacros {
    struct Name {
        std::string macro;
        int use_line{0};
        std::pair<int, int> at; ///< in `text`
    };
    std::string text;
    std::vector<Name> names;
};

/// The uses in @p state whose macro text writes @p name -- not as an argument
/// typed at the use -- replaced by what they expand to, so that the name can be
/// looked up like any other.
static ExpandedMacros expand_macros_writing(const DocumentState& state, const std::string& name) {
    struct Use {
        size_t end{0};
        std::string macro;
        std::string text;
        std::vector<size_t> names; ///< offsets in `text`
    };
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& name;
        std::map<size_t, Use> uses; ///< by offset in the file

        Visitor(const slang::SourceManager& sm, const std::string& name) : sm(sm), name(name) {}

        void visitToken(slang::parsing::Token token) {
            if (!token || !token.location().valid() || !sm.isMacroLoc(token.location()))
                return;
            slang::SourceRange range(token.location(), token.location());
            while (sm.isMacroLoc(range.start()))
                range = sm.getExpansionRange(range.start());
            auto& use = uses[range.start().offset()];
            use.end = std::max(use.end, range.end().offset());
            if (token.kind == slang::parsing::TokenKind::Identifier && token.valueText() == name &&
                !sm.isMacroArgLoc(token.location())) {
                use.macro = std::string(sm.getMacroName(token.location()));
                use.names.push_back(use.text.size());
            }
            use.text.append(token.rawText()).append(" ");
        }
    };
    Visitor visitor(state.tree->sourceManager(), name);
    state.tree->root().visit(visitor);

    ExpandedMacros result;
    size_t copied = 0;
    std::vector<std::pair<size_t, ExpandedMacros::Name>> names;
    for (const auto& [start, use] : visitor.uses) {
        if (use.names.empty() || start < copied || use.end > state.text.size())
            continue;
        result.text.append(state.text, copied, start - copied);
        const int line = int(std::count(state.text.begin(), state.text.begin() + start, '\n'));
        for (const auto offset : use.names)
            names.push_back({result.text.size() + offset, {use.macro, line, {}}});
        result.text += use.text;
        copied = use.end;
    }
    result.text.append(state.text, copied);
    for (auto& [offset, found] : names) {
        const auto start = offset ? result.text.rfind('\n', offset - 1) : std::string::npos;
        const size_t line_start = start == std::string::npos ? 0 : start + 1;
        found.at = {int(std::count(result.text.begin(), result.text.begin() + offset, '\n')),
                    lsp_column_width(std::string_view(result.text).substr(line_start,
                                                                          offset - line_start))};
        result.names.push_back(std::move(found));
    }
    return result;
}

/// Whether @p name can be @p parts put together, an empty one standing for any
/// text.
static bool fits_paste(std::span<const std::string_view> parts, std::string_view name) {
    if (parts.empty())
        return name.empty();
    if (!parts.front().empty())
        return name.starts_with(parts.front()) &&
               fits_paste(parts.subspan(1), name.substr(parts.front().size()));
    for (size_t skip = 0; skip <= name.size(); ++skip)
        if (fits_paste(parts.subspan(1), name.substr(skip)))
            return true;
    return false;
}

/// Whether @p macro's text spells @p name, or pastes something together that
/// may (`` write``SFX `` for `write_x`).
/// @p qualifier_may_mean_target answers for the `C` of a `C::name` it spells.
/// @p pasted_calls gets the macros it calls by a name put together.
static bool macro_may_write(const MacroEntry& macro, std::string_view name,
                            const std::function<bool(const std::string&)>& qualifier_may_mean_target,
                            std::vector<std::vector<std::string_view>>& pasted_calls) {
    // Not the word test of the index, for which a backtick is part of a word.
    const auto is_identifier_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    };
    const std::string_view body = macro.body;
    for (size_t at = 0; at < body.size();) {
        if (!is_identifier_char(body[at])) {
            ++at;
            continue;
        }
        size_t end = at;
        while (end < body.size() && is_identifier_char(body[end]))
            ++end;
        const auto word = body.substr(at, end - at);
        const bool formal =
            std::find(macro.params.begin(), macro.params.end(), word) != macro.params.end();
        // `` `name `` is a macro's.
        const bool called = at > 0 && body[at - 1] == '`' && !(at > 1 && body[at - 2] == '`');
        if (!formal && !called && word == name) {
            const auto before = body.substr(0, at);
            size_t start = before.size() - std::min<size_t>(before.size(), 2);
            while (start > 0 && is_identifier_char(before[start - 1]))
                --start;
            const std::string qualifier(
                before.ends_with("::") ? before.substr(start, before.size() - 2 - start) : "");
            if (qualifier.empty() ||
                std::find(macro.params.begin(), macro.params.end(), qualifier) !=
                    macro.params.end() ||
                qualifier_may_mean_target(qualifier))
                return true;
        }
        // `` riscv_``KIND``_instr `` as a whole: what is written of it has to
        // fit, with anything for the formals.
        if (body.substr(end).starts_with("``")) {
            std::vector<std::string_view> parts; // empty for a formal
            for (size_t start = at;;) {
                size_t stop = start;
                while (stop < body.size() && is_identifier_char(body[stop]))
                    ++stop;
                const auto part = body.substr(start, stop - start);
                parts.push_back(std::find(macro.params.begin(), macro.params.end(), part) !=
                                        macro.params.end()
                                    ? std::string_view{}
                                    : part);
                end = stop;
                if (!body.substr(stop).starts_with("``") || stop + 2 >= body.size() ||
                    !is_identifier_char(body[stop + 2]))
                    break;
                start = stop + 2;
            }
            // `` VAR``[i] `` pastes nothing to the argument.
            if (called)
                pasted_calls.push_back(std::move(parts));
            else if (parts.size() > 1 && fits_paste(parts, name))
                return true;
        }
        at = end;
    }
    return false;
}

struct WrittenName {
    std::pair<int, int> at; ///< zero-based line and UTF-16 column
    /// Offsets of the backticks of the macro calls it is an argument of.
    std::vector<size_t> macro_calls;
    /// In the braces or parentheses of a `with`, or an argument of a macro named
    /// after one.
    bool in_with = false;
    size_t offset = 0;
    /// Of the last `with` before it, if any.
    size_t with_at = 0;
};

/// Every @p name written in @p text, but for those in comments, strings and
/// `define bodies.
static std::vector<WrittenName> written_names(std::string_view text, std::string_view name) {
    std::vector<WrittenName> result;
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    };
    // Open parentheses: the backtick of the macro called, or npos.
    std::vector<size_t> open;
    size_t macro_name_end = 0;
    size_t macro_tick = 0;
    std::vector<bool> braces; // opened by a `with`
    bool with_seen = false;
    size_t with_at = 0;
    std::vector<size_t> with_open; // depths of the parentheses after one
    const auto in_with_macro = [&] {
        return std::any_of(open.begin(), open.end(), [&](size_t tick) {
            if (tick == std::string_view::npos)
                return false;
            auto end = tick + 1;
            std::string macro;
            while (end < text.size() && word(text[end]))
                macro += char(std::tolower(static_cast<unsigned char>(text[end++])));
            return macro.find("with") != std::string::npos;
        });
    };
    if (name.empty() || text.find(name) == std::string_view::npos)
        return result;
    int line = 0;
    size_t line_start = 0;
    const auto step = [&](size_t& at) {
        if (text[at++] == '\n') {
            ++line;
            line_start = at;
        }
    };
    for (size_t at = 0; at < text.size();) {
        const auto rest = text.substr(at);
        if (rest.starts_with("//")) {
            while (at < text.size() && text[at] != '\n')
                ++at;
        } else if (rest.starts_with("/*")) {
            const auto end = text.find("*/", at + 2);
            for (const auto stop = end == std::string_view::npos ? text.size() : end + 2; at < stop;)
                step(at);
        } else if (text[at] == '"') {
            for (step(at); at < text.size() && text[at] != '"' && text[at] != '\n';)
                if (text[at] == '\\' && at + 1 < text.size()) {
                    ++at;
                    step(at);
                } else {
                    ++at;
                }
            if (at < text.size() && text[at] == '"')
                ++at;
        } else if (rest.starts_with("`define")) {
            for (char last = 0; at < text.size() && (text[at] != '\n' || last == '\\');) {
                if (text[at] != '\r')
                    last = text[at];
                step(at);
            }
        } else if (word(text[at])) {
            const auto start = at;
            while (at < text.size() && word(text[at]))
                ++at;
            const bool macro = start > 0 && text[start - 1] == '`';
            if (macro) {
                macro_name_end = at;
                macro_tick = start - 1;
            } else if (text.substr(start, at - start) == name) {
                WrittenName found{
                    {line, lsp_column_width(text.substr(line_start, start - line_start))}, {}};
                for (const auto tick : open)
                    if (tick != std::string_view::npos)
                        found.macro_calls.push_back(tick);
                found.in_with =
                    (!braces.empty() && braces.back()) || !with_open.empty() || in_with_macro();
                found.offset = start;
                found.with_at = with_at;
                result.push_back(std::move(found));
            } else if (text.substr(start, at - start) == "with") {
                with_seen = true;
                with_at = start;
            }
        } else {
            if (text[at] == '{') {
                braces.push_back(with_seen || (!braces.empty() && braces.back()));
                with_seen = false;
            } else if (text[at] == '}' && !braces.empty()) {
                braces.pop_back();
            } else if (text[at] == ';') {
                with_seen = false;
            }
            if (text[at] == '(' && with_seen) {
                with_open.push_back(open.size());
                with_seen = false;
            }
            if (text[at] == ')' && !with_open.empty() && with_open.back() + 1 == open.size()) {
                with_open.pop_back();
                // `with (id) { ... }`
                with_seen = true;
            }
            if (text[at] == '(')
                open.push_back(macro_name_end != 0 && macro_name_end == at ? macro_tick
                                                                          : std::string_view::npos);
            else if (text[at] == ')' && !open.empty())
                open.pop_back();
            else if (macro_name_end == at && (text[at] == ' ' || text[at] == '\t'))
                ++macro_name_end;
            step(at);
        }
    }
    return result;
}

static size_t past_closing_parenthesis(std::string_view text, size_t open, size_t& comma);

/// Whether the @p size characters at @p offset name a bin or a coverpoint.
static bool labels_coverage(std::string_view text, size_t offset, size_t size) {
    const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    auto end = offset;
    while (end > 0 && space(text[end - 1]))
        --end;
    auto start = end;
    while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
        --start;
    const auto before = text.substr(start, end - start);
    if (before == "bins" || before == "illegal_bins" || before == "ignore_bins")
        return true;
    auto after = text.substr(std::min(offset + size, text.size()));
    const auto skip_space = [&] {
        while (!after.empty() && space(after.front()))
            after.remove_prefix(1);
    };
    skip_space();
    if (!after.starts_with(':'))
        return false;
    after.remove_prefix(1);
    skip_space();
    return after.starts_with("coverpoint") || after.starts_with("cross");
}

/// @p state's text with the calls of macros it does not know blanked, but for
/// those at @p kept: `uvm_object_utils(item) would end the class it is in.
static std::string without_unknown_macros(const DocumentState& state,
                                          const std::set<size_t>& kept) {
    std::set<std::string_view> known{"define",       "undef",       "undefineall", "include",
                                     "ifdef",        "ifndef",      "elsif",       "else",
                                     "endif",        "timescale",   "line",        "pragma",
                                     "resetall",     "celldefine",  "endcelldefine",
                                     "begin_keywords", "end_keywords", "default_nettype",
                                     "unconnected_drive", "nounconnected_drive"};
    for (const auto* def : state.tree->getDefinedMacros())
        known.insert(def->name.valueText());
    auto text = state.text;
    for (size_t at = text.find('`'); at != std::string::npos; at = text.find('`', at + 1)) {
        auto end = at + 1;
        while (end < text.size() && syntax_fragment_edge_is_wordlike(text[end]))
            ++end;
        if (kept.contains(at) || end == at + 1 || end >= text.size() || text[end] != '(' ||
            known.contains(std::string_view(state.text).substr(at + 1, end - at - 1)))
            continue;
        size_t comma = 0;
        const auto close = past_closing_parenthesis(text, end, comma);
        // One with a name to look up inside stays.
        if (close == std::string::npos || kept.lower_bound(at) != kept.lower_bound(close))
            continue;
        for (auto i = at; i < close; ++i)
            if (text[i] != '\n' && text[i] != '\r')
                text[i] = ' ';
    }
    return text;
}

/// Whether @p text has a `covergroup` of that @p name.
static bool declares_covergroup(std::string_view text, std::string_view name) {
    constexpr std::string_view kKeyword = "covergroup";
    for (auto at = text.find(kKeyword); at != std::string_view::npos; at = text.find(kKeyword, at)) {
        at += kKeyword.size();
        auto rest = text.substr(at);
        rest.remove_prefix(std::min(rest.find_first_not_of(" \t\r\n"), rest.size()));
        if (!name.empty() && rest.starts_with(name) &&
            (rest.size() == name.size() || !syntax_fragment_edge_is_wordlike(rest[name.size()])))
            return true;
    }
    return false;
}

/// Whether @p def is a variable of a block, a loop or a subroutine's body, which
/// no other file can name.  A formal is not: `f(.a(1))`.
static bool is_local_variable(const slang::syntax::SyntaxTree& tree, const Location& def) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const Location& def;
        int bodies = 0;
        bool found = false;
        Visitor(const slang::SourceManager& sm, const Location& def) : sm(sm), def(def) {}

        void check(const slang::parsing::Token& name) {
            if (bodies == 0 || found || !name)
                return;
            const auto at = location_from_token_actual_uri(sm, def.uri, name);
            found = at.line == def.line && at.col == def.col && at.uri == def.uri;
        }
        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            ++bodies;
            visitDefault(node);
            --bodies;
        }
        void handle(const slang::syntax::BlockStatementSyntax& node) {
            ++bodies;
            visitDefault(node);
            --bodies;
        }
        void handle(const slang::syntax::ForLoopStatementSyntax& node) {
            ++bodies;
            visitDefault(node);
            --bodies;
        }
        void handle(const slang::syntax::ForeachLoopStatementSyntax& node) {
            ++bodies;
            for (const auto* name : node.loopList->loopVariables)
                if (const auto* variable =
                        name ? name->as_if<slang::syntax::IdentifierNameSyntax>() : nullptr)
                    check(variable->identifier);
            visitDefault(node);
            --bodies;
        }
        void handle(const slang::syntax::LoopGenerateSyntax& node) {
            ++bodies;
            if (node.genvar)
                check(node.identifier);
            --bodies;
            visitDefault(node);
        }
        void handle(const slang::syntax::FunctionPortSyntax&) {}
        void handle(const slang::syntax::PortDeclarationSyntax&) {}
        void handle(const slang::syntax::DeclaratorSyntax& node) { check(node.name); }
    };
    Visitor visitor(tree.sourceManager(), def);
    tree.root().visit(visitor);
    return visitor.found;
}

/// What is written right before byte @p at: a `.`, and whether something that it
/// selects from (`x.`, `x[i].`, `x().`) stands before that.
struct DotBefore {
    bool dot{false};
    bool receiver{false};
};
static DotBefore dot_before(std::string_view text, size_t at) {
    at = skip_blanks_and_comments_back(text, at);
    if (at == 0 || text[at - 1] != '.')
        return {};
    at = skip_blanks_and_comments_back(text, at - 1);
    const char before = at > 0 ? text[at - 1] : '\0';
    return {true, syntax_fragment_edge_is_wordlike(before) || before == ')' || before == ']'};
}

/// The names that the one at byte @p at is selected from: `top`, `u` of
/// `top.u[0].name`.
static std::vector<std::string_view> path_before(std::string_view text, size_t at) {
    std::vector<std::string_view> path;
    while (true) {
        at = skip_blanks_and_comments_back(text, at);
        if (at == 0 || text[at - 1] != '.')
            return path;
        at = skip_blanks_and_comments_back(text, at - 1);
        if (!skip_select_backward(text, at))
            return path;
        const auto end = at;
        while (at > 0 && syntax_fragment_edge_is_wordlike(text[at - 1]))
            --at;
        if (at == end)
            return path;
        path.push_back(text.substr(at, end - at));
    }
}

/// Past the parenthesis that closes the one at @p open, or npos.  @p comma gets
/// the first comma directly between them.
static size_t past_closing_parenthesis(std::string_view text, size_t open, size_t& comma) {
    comma = std::string_view::npos;
    int depth = 0;
    for (size_t at = open; at < text.size(); ++at) {
        const auto rest = text.substr(at);
        if (rest.starts_with("//")) {
            at = text.find('\n', at);
        } else if (rest.starts_with("/*")) {
            at = text.find("*/", at + 2);
            at += at == std::string_view::npos ? 0 : 1;
        } else if (text[at] == '"') {
            for (++at; at < text.size() && text[at] != '"'; ++at)
                if (text[at] == '\\')
                    ++at;
        } else if (text[at] == '(' || text[at] == '[' || text[at] == '{') {
            ++depth;
        } else if (text[at] == ')' || text[at] == ']' || text[at] == '}') {
            if (--depth == 0)
                return at + 1;
        } else if (text[at] == ',' && depth == 1 && comma == std::string_view::npos) {
            comma = at;
        }
        if (at == std::string_view::npos)
            break;
    }
    return std::string_view::npos;
}

/// @p text with each `do_with(item, {name == 1;}) of a macro nothing expands
/// written as `void'(item.name);`, for each @p name in it.  @p places gets where
/// each name went; lines stay.
static std::string
macro_constraints_as_members(const std::string& text, std::string_view name,
                             std::map<std::pair<int, int>, std::pair<int, int>>& places) {
    std::string result;
    size_t copied = 0;
    size_t call_end = 0;
    std::string object;
    const auto column = [&] {
        const auto start = result.rfind('\n');
        return lsp_column_width(
            std::string_view(result).substr(start == std::string::npos ? 0 : start + 1));
    };
    // Of the call: only its line breaks.
    const auto skip_to = [&](size_t end) {
        for (; copied < end; ++copied)
            if (text[copied] == '\n')
                result += '\n';
    };
    for (const auto& [at, macro_calls, in_with, offset, with_at] : written_names(text, name)) {
        if (!in_with || macro_calls.empty())
            continue;
        if (offset >= call_end) {
            const auto open = text.find('(', macro_calls.front());
            size_t comma = 0;
            const auto end = past_closing_parenthesis(text, open, comma);
            if (end == std::string::npos || comma == std::string::npos || comma > offset ||
                text.find('{', comma) > offset)
                continue;
            skip_to(call_end);
            result.append(text, copied, macro_calls.front() - copied);
            copied = macro_calls.front();
            call_end = end;
            object = text.substr(open + 1, comma - open - 1);
            std::erase_if(object, [](char c) { return std::isspace(static_cast<unsigned char>(c)); });
        }
        // `local::name`, `item.name`, `cfg.name`: not the object's own.
        auto before = offset;
        while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1])))
            --before;
        if (before == 0 || text[before - 1] == '.' || text[before - 1] == ':')
            continue;
        skip_to(offset);
        result += "void'(" + object + ".";
        places[at] = {at.first, column()};
        result += std::string(name) + ");";
    }
    skip_to(call_end);
    result.append(text, copied);
    return result;
}

/// What to write in place of @p length columns before a name, so that the name
/// says which object it is looked up in.
struct NamedObject {
    int length{0};
    std::string text;
};

/// The object of each bare @p name in the constraints of an `obj.randomize()
/// with {...}` (`obj.`; `this.` for a plain `randomize()`), and of each
/// `item.name` in a `queue.find() with (...)` (`queue[0].` for `item.`).
static std::map<std::pair<int, int>, NamedObject>
named_objects(const DocumentState& state, const std::string& uri, std::string_view name) {
    struct Names : public slang::syntax::SyntaxVisitor<Names> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view name;
        const std::string& object;
        std::string_view iterator; ///< empty in constraints
        std::map<std::pair<int, int>, NamedObject>& result;
        slang::parsing::Token previous;
        slang::parsing::Token head; ///< of the path the token is in
        Names(const slang::SourceManager& sm, const std::string& uri, std::string_view name,
              const std::string& object, std::string_view iterator,
              std::map<std::pair<int, int>, NamedObject>& result)
            : sm(sm), uri(uri), name(name), object(object), iterator(iterator), result(result) {}
        void visitToken(slang::parsing::Token token) {
            using slang::parsing::TokenKind;
            const auto before = previous;
            previous = token;
            if (token.kind != TokenKind::Identifier)
                return;
            const bool member = before && before.kind == TokenKind::Dot;
            if (!member)
                head = token;
            if (token.valueText() != name || (before && before.kind == TokenKind::DoubleColon) ||
                member == iterator.empty() ||
                (member && (!head || head.valueText() != iterator)) ||
                (sm.isMacroLoc(token.location()) && !sm.isMacroArgLoc(token.location())))
                return;
            const auto start = visible_range_for_token(sm, token).start();
            if (uri_from_path(sm.getFullPath(start.buffer())) != uri)
                return;
            const std::pair at{to_lsp_line(int(sm.getFileLineNumber(start))), lsp_column(sm, start)};
            if (!member) {
                result[at] = {0, object + "."};
                return;
            }
            // The path up to the name, with the iterator replaced.
            const auto first = visible_range_for_token(sm, head).start();
            if (first.buffer() != start.buffer() || first.offset() > start.offset() ||
                sm.getFileLineNumber(first) != sm.getFileLineNumber(start))
                return;
            const auto path =
                sm.getSourceText(first.buffer()).substr(first.offset(), start.offset() - first.offset());
            result[at] = {lsp_column_width(path),
                          object + "[0]" + std::string(path.substr(iterator.size()))};
        }
    };
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view name;
        std::map<std::pair<int, int>, NamedObject> result;
        Visitor(const slang::SourceManager& sm, const std::string& uri, std::string_view name)
            : sm(sm), uri(uri), name(name) {}
        void handle(const slang::syntax::ArrayOrRandomizeMethodExpressionSyntax& node) {
            if (node.method) {
                std::string object;
                for (auto it = node.method->tokens_begin(); it != node.method->tokens_end(); ++it)
                    object += std::string((*it).rawText());
                if (node.constraints)
                    constraints(*node.constraints, std::move(object));
                else if (node.args)
                    elements(*node.args, std::move(object));
            }
            visitDefault(node);
        }
        void constraints(const slang::syntax::SyntaxNode& body, std::string object) {
            const auto call = object.rfind("randomize");
            object.resize(call == std::string::npos ? 0 : call);
            if (object.empty())
                object = "this.";
            if (!object.ends_with('.')) // `std::`
                return;
            object.pop_back();
            Names names(sm, uri, name, object, {}, result);
            body.visit(names);
        }
        void elements(const slang::syntax::SyntaxNode& body, std::string object) {
            // `queue.find(x) with (x.name == 1)`
            std::string iterator = "item";
            if (object.ends_with(')')) {
                const auto open = object.rfind('(');
                if (open == std::string::npos)
                    return;
                if (open + 2 < object.size())
                    iterator = object.substr(open + 1, object.size() - open - 2);
                object.resize(open);
            }
            const auto dot = object.rfind('.');
            if (dot == std::string::npos || object.find('(') != std::string::npos)
                return;
            object.resize(dot);
            Names names(sm, uri, name, object, iterator, result);
            body.visit(names);
        }
    };
    Visitor visitor(state.tree->sourceManager(), uri, name);
    state.tree->root().visit(visitor);
    return std::move(visitor.result);
}

/// Whether @p offset of @p state's text is code an `ifdef leaves out.
static bool in_disabled_text(const DocumentState& state, size_t offset) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& text;
        size_t offset;
        bool found{false};
        Visitor(const slang::SourceManager& sm, const std::string& text, size_t offset)
            : sm(sm), text(text), offset(offset) {}
        void look(const slang::syntax::TokenList& tokens) {
            for (const auto& token : tokens) {
                const auto at = token.location();
                if (at.valid() && at.offset() == offset && sm.isFileLoc(at) &&
                    sm.getSourceText(at.buffer()).substr(0, text.size()) == text)
                    found = true;
            }
        }
        void visitToken(slang::parsing::Token token) {
            if (found || !token)
                return;
            for (const auto& trivia : token.trivia()) {
                const auto* directive =
                    trivia.kind == slang::parsing::TriviaKind::Directive ? trivia.syntax() : nullptr;
                if (!directive)
                    continue;
                if (const auto* branch =
                        directive->as_if<slang::syntax::ConditionalBranchDirectiveSyntax>())
                    look(branch->disabledTokens);
                else if (const auto* other =
                             directive->as_if<slang::syntax::UnconditionalBranchDirectiveSyntax>())
                    look(other->disabledTokens);
                directive->visit(*this);
            }
        }
    };
    Visitor visitor(state.tree->sourceManager(), state.text, offset);
    state.tree->root().visit(visitor);
    return visitor.found;
}

/// How many closed files one references or rename request parses to see what a
/// use the index cannot attribute means.
constexpr size_t kMaxReferenceParses = 256;

struct NamedToken {
    std::string name;
    Location at;
};

/// The zero-based lines of the subroutine with a body that @p def is written in.
static std::optional<std::pair<int, int>> subroutine_lines(const slang::syntax::SyntaxTree& tree,
                                                           const Location& def) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const Location& def;
        std::optional<std::pair<int, int>> found;
        Visitor(const slang::SourceManager& sm, const Location& def) : sm(sm), def(def) {}
        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            const auto first = location_from_token_actual_uri(sm, def.uri, node.getFirstToken());
            const auto last = location_from_token_actual_uri(sm, def.uri, node.end);
            if (first.uri == def.uri && last.uri == def.uri && first.line <= def.line &&
                def.line <= last.line)
                found = {first.line, last.line};
        }
    };
    Visitor visitor(tree.sourceManager(), def);
    tree.root().visit(visitor);
    return visitor.found;
}

/// Which argument of the macro call whose backtick is at @p tick holds @p offset;
/// nullopt when more than white space is written before it there.
static std::optional<size_t> starts_macro_argument(std::string_view text, size_t tick,
                                                   size_t offset) {
    auto at = text.find('(', tick);
    if (at == std::string_view::npos || at >= offset)
        return std::nullopt;
    size_t index = 0, depth = 0;
    bool first = true;
    for (++at; at < offset; ++at) {
        const char c = text[at];
        if (c == '"') {
            for (++at; at < offset && text[at] != '"'; ++at)
                at += text[at] == '\\';
            first = false;
        } else if (c == ',' && depth == 0) {
            ++index;
            first = true;
        } else if (!std::isspace(static_cast<unsigned char>(c))) {
            depth += c == '(' || c == '[' || c == '{';
            depth -= depth > 0 && (c == ')' || c == ']' || c == '}');
            first = false;
        }
    }
    return first ? std::optional(index) : std::nullopt;
}

/// Whether the macro @p name writes its argument @p index after a dot, as
/// `cb.METHOD`, itself or through a macro it uses.
static bool macro_calls_argument(const std::vector<const MacroEntry*>& macros,
                                 std::string_view name, size_t index, int depth = 0) {
    for (const auto* macro : macros) {
        if (macro->name != name || index >= macro->params.size() || depth > 8)
            continue;
        const std::string_view body = macro->body;
        for (const auto& use : written_names(body, macro->params[index])) {
            const auto offset = lsp_position_to_byte_offset(body, use.at.first, use.at.second);
            if (dot_before(body, offset).dot)
                return true;
            for (const auto tick : use.macro_calls) {
                auto end = tick + 1;
                while (end < body.size() && syntax_fragment_edge_is_wordlike(body[end]))
                    ++end;
                if (const auto inner = starts_macro_argument(body, tick, offset);
                    inner && macro_calls_argument(macros, body.substr(tick + 1, end - tick - 1),
                                                  *inner, depth + 1))
                    return true;
            }
        }
    }
    return false;
}

/// Whether an argument of the macro @p name stays what it is where the call is
/// written: no text of the macro puts a dot, a `::` or a `with` before it, or
/// pastes it.  False for a macro no index has.
static bool macro_keeps_arguments(const std::vector<const MacroEntry*>& macros,
                                  std::string_view name, int depth = 0) {
    bool known = false;
    for (const auto* macro : macros) {
        if (macro->name != name)
            continue;
        known = true;
        const std::string_view body = macro->body;
        if (depth > 8)
            return false;
        for (const auto& param : macro->params)
            for (const auto& use : written_names(body, param)) {
                const auto offset = lsp_position_to_byte_offset(body, use.at.first, use.at.second);
                const auto before = body.substr(0, skip_blanks_and_comments_back(body, offset));
                if (use.in_with || before.ends_with('.') || before.ends_with("::") ||
                    before.ends_with("``") || before.ends_with("with") ||
                    body.substr(offset + param.size()).starts_with("``"))
                    return false;
                for (const auto tick : use.macro_calls) {
                    auto end = tick + 1;
                    while (end < body.size() && syntax_fragment_edge_is_wordlike(body[end]))
                        ++end;
                    if (!macro_keeps_arguments(macros, body.substr(tick + 1, end - tick - 1),
                                               depth + 1))
                        return false;
                }
            }
    }
    return known;
}

/// Whether the @p size characters at @p offset can only be a use of a name: an
/// operand, or a type before what it declares.  False when in doubt.
static bool is_plain_use(std::string_view text, size_t offset, size_t size) {
    const auto word_before = [&](size_t end) {
        auto start = end;
        while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
            --start;
        return text.substr(start, end - start);
    };
    const auto before = skip_blanks_and_comments_back(text, offset);
    const auto previous = word_before(before);
    const char last = before > 0 ? text[before - 1] : ';';
    if (last == '.' || last == '`' || (last == ':' && before > 1 && text[before - 2] == ':'))
        return false;
    // An operand, whatever is declared around it.
    if (std::string_view("=+-*/%<>!&|^~?").find(last) != std::string_view::npos)
        return true;
    // What declares names in a list or without a type, up to here.
    constexpr std::string_view kDeclaring[] = {
        "function", "task",     "foreach",    "covergroup", "sequence", "property",  "let",
        "enum",     "struct",   "union",      "modport",    "clocking", "module",    "parameter",
        "class",    "input",    "output",     "inout",      "ref",      "interface", "localparam",
        "program",  "checker",  "typedef",    "import",     "export",   "genvar",    "package",
        "primitive"};
    auto statement = text.rfind(';', before == 0 ? 0 : before - 1);
    statement = statement == std::string_view::npos ? 0 : statement + 1;
    // `[N-1:0]`, but not the variable of `foreach (list[n])`.
    if (last == '[')
        return text.substr(statement, before - statement).find("foreach") == std::string_view::npos;
    // The array of a loop, but not its variable.
    if (last == '(' && word_before(skip_blanks_and_comments_back(text, before - 1)) == "foreach")
        return true;
    bool declaring = false;
    for (auto at = statement; at < before;) {
        // The words of a comment or a string say nothing.
        const auto rest = text.substr(at, before - at);
        if (rest.starts_with("//") || rest.starts_with("/*")) {
            const auto end = rest.starts_with("//") ? rest.find('\n') : rest.find("*/", 2);
            at = end == std::string_view::npos ? before : at + end + 1;
            continue;
        }
        if (rest.starts_with('"')) {
            for (++at; at < before && text[at] != '"' && text[at] != '\n'; ++at)
                at += text[at] == '\\' ? 1 : 0;
            ++at;
            continue;
        }
        if (!syntax_fragment_edge_is_wordlike(text[at])) {
            ++at;
            continue;
        }
        auto end = at;
        while (end < before && syntax_fragment_edge_is_wordlike(text[end]))
            ++end;
        const auto found = text.substr(at, end - at);
        if (found == "begin") { // `foreach (list[i]) begin f(a, N)`
            statement = end;
            declaring = false;
        }
        declaring = declaring || std::ranges::find(kDeclaring, found) != std::end(kDeclaring);
        at = end;
    }
    if (declaring)
        return false;
    if (last == '(' || last == '{')
        return true;
    auto after = text.substr(offset + size);
    after.remove_prefix(std::min(after.find_first_not_of(" \t\r\n"), after.size()));
    // `A ? x : N` and `[M:N]`, but not `begin : N`.
    if (last == ':') {
        const auto labelled = word_before(skip_blanks_and_comments_back(text, before - 1));
        return labelled != "begin" && labelled != "fork" && !labelled.starts_with("end") &&
               !labelled.starts_with("join");
    }
    // `f(a, N)`, but not `int a, N;`.
    if (last == ',') {
        int depth = 0;
        for (auto at = statement; at < before; ++at)
            depth += text[at] == '(' || text[at] == '{' ? 1 : text[at] == ')' || text[at] == '}' ? -1 : 0;
        return depth > 0;
    }
    if (previous == "return")
        return true;
    const bool starts = last == ';' || previous == "begin" || previous == "end" ||
                        previous == "endfunction" || previous == "endtask" ||
                        previous == "endclass" || previous == "else";
    return starts && (after.starts_with("::") || after.starts_with('('));
}

/// The name before the parentheses that end at @p end; empty for a macro's.
static std::string_view word_before_parentheses(std::string_view text, size_t end) {
    int depth = 0;
    while (end > 0) {
        --end;
        depth += text[end] == ')' ? 1 : text[end] == '(' ? -1 : 0;
        if (depth == 0)
            break;
    }
    end = skip_blanks_and_comments_back(text, end);
    auto start = end;
    while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
        --start;
    return start > 0 && text[start - 1] == '`' ? std::string_view{} : text.substr(start, end - start);
}

/// Whether a macro's text @p body has the word @p name, and not only as a piece
/// of one it puts together (`` name``SFX ``).
static bool writes_whole_name(std::string_view body, std::string_view name) {
    const auto word = [&](size_t at) {
        return at < body.size() && (std::isalnum(static_cast<unsigned char>(body[at])) ||
                                    body[at] == '_' || body[at] == '$');
    };
    for (auto at = body.find(name); at != std::string_view::npos; at = body.find(name, at + 1))
        if (!(at > 0 && word(at - 1)) && !word(at + name.size()) &&
            !body.substr(0, at).ends_with("``") && !body.substr(at + name.size()).starts_with("``"))
            return true;
    return false;
}

static bool is_built_in_type(std::string_view name) {
    static constexpr std::string_view kBuiltIn[] = {
        "bit",      "logic",   "reg",    "int",    "integer",  "byte",      "shortint",
        "longint",  "time",    "real",   "event",  "string",   "shortreal", "realtime",
        "chandle",  "process", "signed", "wire",   "unsigned", "semaphore", "mailbox"};
    return std::ranges::find(kBuiltIn, name) != std::end(kBuiltIn);
}

struct PathStep {
    std::string_view name;
    bool selected{false}; ///< called or indexed
};

/// `mon`, `config`, `get_txn` of `mon.config.get_txn().`, whose last dot is at
/// @p dot; without a `this`, and empty when it starts with anything else.
static std::vector<PathStep> object_path_before(std::string_view text, size_t dot) {
    std::vector<PathStep> path;
    while (true) {
        auto end = skip_blanks_and_comments_back(text, dot);
        PathStep step;
        if (end > 0 && text[end - 1] == ')') {
            step = {word_before_parentheses(text, end), true};
        } else {
            step.selected = end > 0 && text[end - 1] == ']';
            if (!skip_select_backward(text, end))
                return {};
            auto start = end;
            while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
                --start;
            step.name = text.substr(start, end - start);
        }
        if (step.name.empty() || step.name == "super")
            return {};
        const auto left =
            skip_blanks_and_comments_back(text, size_t(step.name.data() - text.data()));
        if (left > 0 && (text[left - 1] == ':' || text[left - 1] == '`'))
            return {};
        const bool goes_on = left > 0 && text[left - 1] == '.';
        if (step.name != "this")
            path.insert(path.begin(), step);
        if (!goes_on)
            return !path.empty() && path.front().selected && step.name != "this" &&
                           text[size_t(step.name.data() - text.data()) + step.name.size()] == '('
                       ? std::vector<PathStep>{}
                       : path;
        dot = left - 1;
    }
}

/// What @p arguments, the inside of `#(...)`, give the parameter @p name, which
/// is the one at @p index; empty when nothing.
static std::string specialization_argument(std::string_view arguments, std::string_view name,
                                           size_t index) {
    const auto trimmed = [](std::string_view text) {
        const auto first = text.find_first_not_of(" \t\r\n");
        return first == std::string_view::npos
                   ? std::string_view{}
                   : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    };
    size_t position = 0, start = 0;
    int depth = 0;
    for (size_t at = 0; at <= arguments.size(); ++at) {
        const char c = at < arguments.size() ? arguments[at] : ',';
        depth += c == '(' || c == '[' || c == '{' ? 1 : c == ')' || c == ']' || c == '}' ? -1 : 0;
        if (at < arguments.size() && (c != ',' || depth != 0))
            continue;
        auto argument = trimmed(arguments.substr(start, at - start));
        if (argument.starts_with('.')) {
            const auto open = argument.find('(');
            if (open != std::string_view::npos && argument.back() == ')' &&
                trimmed(argument.substr(1, open - 1)) == name)
                return std::string(trimmed(argument.substr(open + 1, argument.size() - open - 2)));
        } else if (position == index) {
            return std::string(argument);
        }
        ++position;
        start = at + 1;
    }
    return {};
}

/// Whether every array, queue or string has a method @p name.
static bool is_builtin_method_name(std::string_view name) {
    static constexpr std::string_view kNames[] = {
        "size",       "delete",    "insert",   "push_back",   "push_front", "pop_back",
        "pop_front",  "find",      "find_index", "find_first", "find_last", "find_first_index",
        "find_last_index", "min",  "max",      "unique",      "unique_index", "reverse",
        "sort",       "rsort",     "shuffle",  "sum",         "product",    "and",
        "or",         "xor",       "exists",   "num",         "first",      "last",
        "next",       "prev",      "len",      "putc",        "getc",       "toupper",
        "tolower",    "compare",   "icompare", "substr",      "name",       "map"};
    return std::ranges::find(kNames, name) != std::end(kNames);
}

/// The types @p text itself declares @p name with, `C` for `C #(T) name`;
/// nothing when it declares it in a way that does not show one.
static std::optional<std::vector<std::string>> written_types_of(std::string_view text,
                                                                std::string_view name,
                                                                bool* arrays = nullptr) {
    std::vector<std::string> types;
    if (arrays)
        *arrays = true;
    const auto word_start = [&](size_t end) {
        while (end > 0 && syntax_fragment_edge_is_wordlike(text[end - 1]))
            --end;
        return end;
    };
    static constexpr std::string_view kBeforeUse[] = {
        "begin",      "end",      "else",     "do",      "return",   "fork",     "join",
        "join_any",   "join_none", "endcase", "endfunction", "endtask", "endclass", "endgroup",
        "inside",     "disable",  "assign",   "wait",    "case",     "initial",  "final",
        "always",     "or",       "and",      "iff",     "with",     "dist",     "solve",
        "before",     "soft",     "unique",   "assert",  "assume",   "cover",    "force",
        "release",    "default",  "generate", "posedge", "negedge",  "matches",  "tagged",
        "randcase",   "forever",  "coverpoint", "cross", "alias",    "deassign", "endgenerate"};
    for (const auto& written : written_names(text, name)) {
        const auto offset = written.offset;
        auto end = skip_blanks_and_comments_back(text, offset);
        if (end == 0)
            continue;
        const char last = text[end - 1];
        const auto next = text.find_first_not_of(" \t\r\n", offset + name.size());
        if (next != std::string_view::npos && text[next] == '.')
            continue; // `f(a, name.b)`
        if (last == ',') {
            if (!is_plain_use(text, offset, name.size()))
                return std::nullopt; // `C a, name;`
            continue;
        }
        if (last == ']') {
            if (!skip_select_backward(text, end))
                return std::nullopt;
        } else if (last == ')') {
            // `C #(T) name`, not `if (x) name.f()`.
            int depth = 0;
            auto open = end;
            while (open > 0) {
                --open;
                depth += text[open] == ')' ? 1 : text[open] == '(' ? -1 : 0;
                if (depth == 0)
                    break;
            }
            open = skip_blanks_and_comments_back(text, open);
            if (open == 0 || text[open - 1] != '#')
                continue;
            end = skip_blanks_and_comments_back(text, open - 1);
        } else if (!syntax_fragment_edge_is_wordlike(last)) {
            continue; // an operand, a member, or the start of a statement
        }
        const auto start = word_start(end);
        const auto word = text.substr(start, end - start);
        if (std::ranges::find(kBeforeUse, word) != std::end(kBeforeUse))
            continue;
        if (word.empty() || std::isdigit(static_cast<unsigned char>(word.front())) ||
            (start > 0 && text[start - 1] == '`'))
            return std::nullopt;
        types.emplace_back(word);
        if (arrays)
            *arrays = *arrays && next != std::string_view::npos && text[next] == '[';
    }
    return types;
}

/// Whether @p text has a `typedef T name[$];`, and no other typedef @p name.
static bool is_array_typedef(std::string_view text, std::string_view name) {
    bool found = false;
    for (const auto& written : written_names(text, name)) {
        const auto next = text.find_first_not_of(" \t\r\n", written.offset + name.size());
        const auto statement = text.rfind(';', written.offset);
        const auto start = statement == std::string_view::npos ? 0 : statement + 1;
        if (written_names(text.substr(start, written.offset - start), "typedef").empty())
            continue;
        if (next == std::string_view::npos || text[next] != '[')
            return false;
        found = true;
    }
    return found;
}

/// The subroutine whose argument is declared at @p formal.
static std::optional<NamedToken> subroutine_with_formal(const slang::syntax::SyntaxTree& tree,
                                                        const Location& formal) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const Location& formal;
        std::optional<NamedToken> found;
        Visitor(const slang::SourceManager& sm, const Location& formal) : sm(sm), formal(formal) {}
        void look(const slang::syntax::FunctionPortListSyntax* ports,
                  const slang::parsing::Token& name, std::string_view called) {
            if (found || !ports)
                return;
            for (const auto* base : ports->ports)
                if (const auto* port =
                        base ? base->as_if<slang::syntax::FunctionPortSyntax>() : nullptr) {
                    const auto at =
                        location_from_token_actual_uri(sm, formal.uri, port->declarator->name);
                    if (at.uri != formal.uri || at.line != formal.line || at.col != formal.col)
                        continue;
                    found = NamedToken{std::string(called),
                                       location_from_token_actual_uri(sm, formal.uri, name)};
                    return;
                }
        }
        void handle(const slang::syntax::FunctionPrototypeSyntax& node) {
            const auto name = node.name->getLastToken();
            look(node.portList, name, name.valueText());
        }
        // Its arguments are given to `new`.
        void handle(const slang::syntax::CovergroupDeclarationSyntax& node) {
            look(node.portList, node.name, "new");
        }
    };
    Visitor visitor(tree.sourceManager(), formal);
    tree.root().visit(visitor);
    return visitor.found;
}

/// The argument @p name of the subroutine whose own name is at @p subroutine.
static std::optional<Location> formal_of_subroutine(const slang::syntax::SyntaxTree& tree,
                                                    const Location& subroutine,
                                                    std::string_view name) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const Location& subroutine;
        std::string_view name;
        std::optional<Location> found;
        Visitor(const slang::SourceManager& sm, const Location& subroutine, std::string_view name)
            : sm(sm), subroutine(subroutine), name(name) {}
        void handle(const slang::syntax::FunctionPrototypeSyntax& node) {
            if (found || !node.portList)
                return;
            const auto at =
                location_from_token_actual_uri(sm, subroutine.uri, node.name->getLastToken());
            if (at.uri != subroutine.uri || at.line != subroutine.line || at.col != subroutine.col)
                return;
            for (const auto* base : node.portList->ports)
                if (const auto* port =
                        base ? base->as_if<slang::syntax::FunctionPortSyntax>() : nullptr;
                    port && port->declarator->name.valueText() == name)
                    found = location_from_token_actual_uri(sm, subroutine.uri,
                                                           port->declarator->name);
        }
    };
    Visitor visitor(tree.sourceManager(), subroutine, name);
    tree.root().visit(visitor);
    return visitor.found;
}

/// What is called with the named argument written at @p line and @p col: its
/// name is empty where that is not a call (`extends base(.a(1))`).
/// @p created gets the variable that a `new` with it is assigned to.
static std::optional<NamedToken> callee_of_named_argument(const slang::syntax::SyntaxTree& tree,
                                                          const std::string& uri, int line,
                                                          int col, std::string* created = nullptr) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        int line, col;
        std::string* created_for;
        std::optional<NamedToken> found;
        Visitor(const slang::SourceManager& sm, const std::string& uri, int line, int col,
                std::string* created_for)
            : sm(sm), uri(uri), line(line), col(col), created_for(created_for) {}
        void handle(const slang::syntax::NamedArgumentSyntax& node) {
            const auto at = location_from_token_actual_uri(sm, uri, node.name);
            if (at.uri != uri || at.line != line || at.col != col) {
                visitDefault(node);
                return;
            }
            found.emplace();
            const slang::syntax::SyntaxNode* call = nullptr;
            if (node.parent)
                call = node.parent->parent;
            slang::parsing::Token callee;
            if (const auto* invocation =
                    call ? call->as_if<slang::syntax::InvocationExpressionSyntax>() : nullptr)
                callee = invocation->left->getLastToken();
            else if (const auto* created =
                         call ? call->as_if<slang::syntax::NewClassExpressionSyntax>() : nullptr)
                callee = created->scopedNew->getLastToken();
            if (created_for && call && call->parent &&
                call->kind == slang::syntax::SyntaxKind::NewClassExpression)
                if (const auto* assigned =
                        call->parent->as_if<slang::syntax::BinaryExpressionSyntax>();
                    assigned && assigned->right == call &&
                    assigned->left->kind == slang::syntax::SyntaxKind::IdentifierName)
                    *created_for = std::string(assigned->left->getLastToken().valueText());
            if (callee)
                found = NamedToken{std::string(callee.valueText()),
                                   location_from_token_actual_uri(sm, uri, callee)};
        }
    };
    Visitor visitor(tree.sourceManager(), uri, line, col, created);
    tree.root().visit(visitor);
    return visitor.found;
}

std::shared_ptr<const DocumentState> Analyzer::open_or_parsed(const std::string& uri) const {
    if (auto open = get_state(uri))
        return open;
    const auto text = read_file_text_optional(path_from_file_uri(uri));
    return text ? make_state(uri, *text) : nullptr;
}

std::optional<Location> Analyzer::called_subroutine(const DocumentState& state,
                                                    const std::string& uri,
                                                    const Location& callee) const {
    const auto extra = ranked_extra_files(state);
    DefinitionTreeQueries queries(state, uri, true);
    queries.prefetch({{callee.line, callee.col}});
    return definition_of_state(state, uri, callee.line, callee.col, *extra, &uri, &queries,
                               DefinitionUse::Callee);
}

std::optional<Location> Analyzer::named_argument_definition(const DocumentState& state,
                                                            const std::string& uri, int line,
                                                            int col, std::string_view name) const {
    const auto callee =
        state.tree ? callee_of_named_argument(*state.tree, uri, line, col) : std::nullopt;
    if (!callee || callee->name.empty())
        return std::nullopt;
    const auto subroutine = called_subroutine(state, uri, callee->at);
    const auto declaring = subroutine ? open_or_parsed(subroutine->uri) : nullptr;
    return declaring && declaring->tree ? formal_of_subroutine(*declaring->tree, *subroutine, name)
                                        : std::nullopt;
}

/// One half of a method written in two: `extern function int f(int a);` in its
/// class, or `function int C::f(int a);` outside it.  Both declare the argument.
struct MethodHalf {
    std::string class_name; ///< empty in a file `include`d in the class
    std::string method;
    bool is_body = false;
    Location formal;
};

/// The halves in @p tree that have an argument @p formal, written in @p uri.
static std::vector<MethodHalf> method_halves(const slang::syntax::SyntaxTree& tree,
                                             const std::string& uri, std::string_view formal) {
    struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        const std::string& uri;
        std::string_view formal;
        std::string class_name;
        std::vector<MethodHalf> halves;
        Visitor(const slang::SourceManager& sm, const std::string& uri, std::string_view formal)
            : sm(sm), uri(uri), formal(formal) {}

        void add(const slang::syntax::FunctionPrototypeSyntax& prototype, std::string cls,
                 bool is_body) {
            if (!prototype.portList)
                return;
            for (const auto* base : prototype.portList->ports) {
                const auto* port =
                    base ? base->as_if<slang::syntax::FunctionPortSyntax>() : nullptr;
                if (!port || port->declarator->name.valueText() != formal)
                    continue;
                auto at = location_from_token_actual_uri(sm, uri, port->declarator->name);
                if (at.uri == uri)
                    halves.push_back({std::move(cls),
                                      std::string(prototype.name->getLastToken().valueText()),
                                      is_body, std::move(at)});
                return;
            }
        }
        void handle(const slang::syntax::ClassDeclarationSyntax& node) {
            auto outer = std::exchange(class_name, std::string(node.name.valueText()));
            visitDefault(node);
            class_name = std::move(outer);
        }
        void handle(const slang::syntax::ClassMethodPrototypeSyntax& node) {
            if (std::any_of(node.qualifiers.begin(), node.qualifiers.end(), [](const auto& token) {
                    return token.kind == slang::parsing::TokenKind::ExternKeyword;
                }))
                add(*node.prototype, class_name, false);
        }
        void handle(const slang::syntax::FunctionDeclarationSyntax& node) {
            if (const auto* scoped =
                    node.prototype->name->as_if<slang::syntax::ScopedNameSyntax>())
                add(*node.prototype, std::string(scoped->left->getLastToken().valueText()), true);
        }
    };
    Visitor visitor(tree.sourceManager(), uri, formal);
    tree.root().visit(visitor);
    return std::move(visitor.halves);
}

std::vector<Location> Analyzer::find_references(const std::string& uri, int line, int col,
                                                bool include_declaration, bool this_file_only,
                                                std::string* rename_refusal) const {
    bool may_be_argument = false;
    auto result = find_references_of_declaration(uri, line, col, include_declaration,
                                                 this_file_only, rename_refusal, nullptr,
                                                 &may_be_argument);
    if (this_file_only || !may_be_argument || (rename_refusal && !rename_refusal->empty()))
        return result;
    // The language wants an argument to have one name in both halves.
    const auto state = get_state(uri);
    const auto name = state ? identifier_in_state(*state, uri, line, col) : std::nullopt;
    if (!name || !state->tree)
        return result;
    auto def = named_argument_definition(*state, uri, name->line, name->col, name->name);
    if (!def)
        def = definition_of(uri, line, col);
    if (!def)
        return result;
    const auto halves_in = [&](const std::string& file) {
        const auto doc = open_or_parsed(file);
        return doc && doc->tree ? method_halves(*doc->tree, file, name->name)
                                : std::vector<MethodHalf>{};
    };
    const auto here = halves_in(def->uri);
    const auto own = std::find_if(here.begin(), here.end(), [&](const MethodHalf& half) {
        return half.formal.line == def->line && half.formal.col == def->col;
    });
    if (own == here.end())
        return result;
    std::vector<Location> others;
    const auto collect = [&](const std::vector<MethodHalf>& halves) {
        for (const auto& half : halves)
            if (half.is_body != own->is_body && half.method == own->method &&
                !half.class_name.empty() && half.class_name == own->class_name)
                others.push_back(half.formal);
    };
    collect(here);
    if (others.empty() && !own->class_name.empty()) {
        const auto member = own->class_name + "::" + own->method;
        const auto extra = extra_index_snapshot_ptr();
        for (const auto& file : *extra) {
            const auto& index = file.index_ref();
            std::set<std::string> files;
            for (const auto& ref : index.references)
                if (ref.name == own->method && (ref.symbol_debug == "class_method::" + member ||
                                                ref.symbol_debug == "scoped_member::" + member)) {
                    auto actual = index.source_uri(ref.file_id);
                    files.insert(actual.empty() ? file.uri : std::move(actual));
                }
            for (const auto& each : files)
                if (each != def->uri &&
                    std::none_of(others.begin(), others.end(),
                                 [&](const Location& found) { return found.uri == each; }))
                    collect(halves_in(each));
        }
    }
    if (others.size() != 1) {
        if (rename_refusal)
            *rename_refusal = "cannot tell where the " +
                              std::string(own->is_body ? "`extern` declaration" : "body") + " of `" +
                              (own->class_name.empty() ? "" : own->class_name + "::") +
                              own->method + "` is, whose argument `" + name->name +
                              "` has to keep the same name; not renaming it";
        return result;
    }
    // A search starts in an open file; a closed one is parsed for it.
    const auto more = find_references_of_declaration(others[0].uri, others[0].line, others[0].col,
                                                     include_declaration, false, rename_refusal,
                                                     open_or_parsed(others[0].uri));
    result.insert(result.end(), more.begin(), more.end());
    const auto key = [](const Location& at) { return std::tie(at.uri, at.line, at.col); };
    std::sort(result.begin(), result.end(),
              [&](const Location& a, const Location& b) { return key(a) < key(b); });
    result.erase(std::unique(result.begin(), result.end(),
                             [&](const Location& a, const Location& b) { return key(a) == key(b); }),
                 result.end());
    return result;
}

std::vector<Location> Analyzer::find_references_of_declaration(
    const std::string& uri, int line, int col, bool include_declaration, bool this_file_only,
    std::string* rename_refusal, std::shared_ptr<const DocumentState> asked_in,
    bool* may_be_argument) const {
    // References/Rename must not walk closed project-file ASTs.  Current and
    // other open files are live SyntaxTrees; closed project files require a
    // future reference-occurrence index before they can participate scalably.
    // The definition_of_state() calls below therefore pass no candidates at
    // all, which restricts them to the current document.
    std::shared_ptr<const DocumentState> state = asked_in ? std::move(asked_in) : get_state(uri);
    if (!state)
        return {};
    auto target = identifier_in_state(*state, uri, line, col);

    // Keep one immutable view of the closed-file project index for the whole
    // request.  Grabbing extra_index_snapshot_ptr() repeatedly would both
    // contend on map_mutex_ and could mix different background-index
    // generations in one references response if a didChange / shard publish
    // happened between loops.
    const auto extra_idx = extra_index_snapshot_ptr();
    if (!target)
        return {};
    bool in_constraint_of_object = false;
    bool retargeted = false; // to another declaration than go-to-definition's
    auto target_info = state->tree ? definition_target_at(*state->tree, uri, line, col)
                                   : DefinitionTarget{};
    auto target_def = definition_of_state(*state, uri, line, col, {});
    if (!this_file_only)
        if (const auto def =
                named_argument_definition(*state, uri, target->line, target->col, target->name)) {
            target_def = def;
            target_info.kind = DefinitionTargetKind::NamedArgument;
            retargeted = true;
        }
    if (state->tree && !this_file_only) {
        // `addr` in `obj.randomize() with { addr == 1; }` is `obj.addr` first.
        const auto objects = named_objects(*state, uri, target->name);
        if (const auto it = objects.find({target->line, target->col}); it != objects.end()) {
            auto text = state->text;
            const auto first = target->col - it->second.length;
            const auto offset = lsp_position_to_byte_offset(text, target->line, first);
            text.replace(offset,
                         lsp_position_to_byte_offset(text, target->line, target->col) - offset,
                         it->second.text);
            const auto member_col = first + lsp_column_width(it->second.text);
            const auto member = make_state(uri, text);
            if (member && member->tree)
                if (const auto def = definition_of_state(*member, uri, target->line, member_col,
                                                         *ranked_extra_files(*state), &uri, nullptr,
                                                         DefinitionUse::Member)) {
                    target_info =
                        definition_target_at(*member->tree, uri, target->line, member_col);
                    target_def = def;
                    in_constraint_of_object = true;
                }
        }
    }
    if (!target_def && target_kind_recoverable_from_shards(target_info.kind)) {
        // A name only a closed project file can explain -- an instantiated
        // module, a port or parameter on one, or a package member reached
        // through an import.  The definition_of_state() call above deliberately
        // ran with no extra files, so it could not leave the open buffers; each
        // of these used to recover with its own copy of one loop, two of them
        // byte-identical, and every copy took whichever shard came first.
        //
        // Nearest-first, for the reason definition_of_state() is: the module
        // namespace is flat and global across a union index, so with two
        // projects open the first shard that could answer was the one from the
        // alphabetically first project rather than the asking file's own.
        // References started from a use site in one project would resolve their
        // target into the other and then report that module's occurrences.
        const auto visible_imports =
            (target_info.kind == DefinitionTargetKind::Generic && state->tree)
                ? imports_in_effect_at(get_dynamic_index(*state).imports, line + 1, col)
                : std::vector<ImportEntry>{};
        const auto ranked = by_path_proximity(std::span<const ExtraIndexInfo>(*extra_idx),
                                              std::string_view(state->normalized_path));
        target_def = first_ranked_answer<ExtraIndexInfo>(
            ranked, nullptr, [&](const ExtraIndexInfo& extra) -> std::optional<Location> {
                switch (target_info.kind) {
                case DefinitionTargetKind::Instance:
                    return find_module_definition(extra.index_ref(), extra.uri,
                                                  target_info.module_name);
                case DefinitionTargetKind::NamedPort:
                case DefinitionTargetKind::NamedParameter:
                    return find_port_definition(extra.index_ref(), extra.uri,
                                                target_info.module_name, target_info.name);
                case DefinitionTargetKind::PackageMember:
                    return find_package_member(extra.index_ref(), extra.uri,
                                               target_info.package_qualifier, target_info.name);
                case DefinitionTargetKind::Generic:
                    return find_generic_definition_from_index(
                        extra.index_ref(), extra.uri, target_info.name, target_info.scope_module,
                        target_info.scope_package, visible_imports, line + 1);
                default:
                    return std::nullopt; // guarded by target_kind_recoverable_from_shards()
                }
            });
    } else if (!in_constraint_of_object &&
               (target_info.kind == DefinitionTargetKind::ClassMember ||
                target_info.kind == DefinitionTargetKind::PackageMember)) {
        // Even when the open-buffer lookup answered: with the declaring type out
        // of view it settles for a same-named declaration in this file, so
        // `cfg.PLEN` became the module's own `PLEN` parameter.
        //
        // A member access whose declaring type lives in another file:
        // `handle.field`, `iface.sig`, `iface.task()`, `pkt.header`.  The
        // definition_of_state() call above deliberately ran with no extra files,
        // so it could not leave the open buffers and often left target_def null --
        // and without this recovery the request returns *nothing at all* from the
        // use site, while the very same cursor position answers go-to-definition
        // correctly and a search started from the declaration finds this use.
        //
        // The snapshot is the shared immutable one go-to-definition itself uses:
        // closed project files carry only their compact index shard
        // (ExtraFileInfo::state is null for them), so this resolves through the
        // same index lookups and never walks a closed file's AST.
        const auto extra_full = ranked_extra_files(*state);
        if (auto full = definition_of_state(*state, uri, line, col, *extra_full, &uri))
            target_def = full;
    }
    // An inherited member written bare, or a class another file declares.
    if (!target_def && state->tree)
        target_def =
            definition_of_state(*state, uri, line, col, *ranked_extra_files(*state), &uri);
    if (!target_def) {
        // Last resort, still miss-path only: a hierarchical path such as
        // `u_mid.u_leaf.r_stage` is resolved by hierarchical_definition(), which
        // definition_of() calls *after* definition_of_state() and which the
        // recovery above therefore never reaches.  Without it, references from a
        // hierarchical use site return nothing even though go-to-definition on
        // the same token lands on the declaration.
        target_def = hierarchical_definition(*state, uri, line, col);
    }
    if (!target_def)
        return {};
    // Whether @p def is of no package and in a file nothing `include`s, as the
    // settings of another target are: a package's member is found before it.
    const auto outside_any_package = [&](const Location& def) {
        return std::none_of(extra_idx->begin(), extra_idx->end(), [&](const ExtraIndexInfo& extra) {
            const auto& index = extra.index_ref();
            return (extra.uri == def.uri &&
                    std::any_of(index.package_symbols.begin(), index.package_symbols.end(),
                                [&](const auto& package) {
                                    return std::find(package.second.begin(), package.second.end(),
                                                     target->name) != package.second.end();
                                })) ||
                   std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                             def.uri) != index.include_dependencies.end();
        });
    };
    // Used in a file a package `include`s, which does not say so itself: the
    // members of that package and of those it imports come first.
    if (!this_file_only && target_def && target_def->uri != uri &&
        target_info.kind == DefinitionTargetKind::Generic && outside_any_package(*target_def)) {
        std::set<std::string> packages;
        for (const auto& extra : *extra_idx) {
            const auto& index = extra.index_ref();
            if (std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                          uri) == index.include_dependencies.end())
                continue;
            for (const auto& [package, members] : index.package_symbols)
                packages.insert(package);
            for (const auto& import : index.imports)
                if (import.wildcard || import.symbol_name == target->name)
                    packages.insert(import.package_name);
        }
        const auto member = [&]() -> std::optional<Location> {
            if (!packages.empty())
                for (const auto& extra : by_path_proximity(std::span<const ExtraIndexInfo>(*extra_idx),
                                                           std::string_view(state->normalized_path)))
                    for (const auto& package : packages)
                        if (auto def = find_package_member(extra->index_ref(), extra->uri, package,
                                                           target->name))
                            return def;
            return std::nullopt;
        }();
        if (member) {
            target_def = member;
            retargeted = true;
        }
    }
    // `cb.data` leads to `input data;` of a clocking block, which is another
    // name for the interface's own `data`.
    if (!this_file_only) {
        const auto is_clocking_item = [&](const SyntaxIndex& index) {
            return std::any_of(index.values.begin(), index.values.end(), [&](const ValueEntry& value) {
                const auto file = index.source_uri(value.file_id);
                return value.kind == "clockvar" && value.name == target->name &&
                       to_lsp_line(value.line) == target_def->line &&
                       value.col == target_def->col && (file.empty() || file == target_def->uri);
            });
        };
        auto declaring = get_state(target_def->uri);
        if (declaring && declaring->tree) {
            if (!is_clocking_item(get_dynamic_index(*declaring)))
                declaring = nullptr;
        } else {
            declaring = nullptr;
            for (const auto& extra : *extra_idx)
                if (extra.uri == target_def->uri && is_clocking_item(extra.index_ref()))
                    if (const auto text = read_file_text_optional(extra.path)) {
                        declaring = make_state(extra.uri, *text);
                        break;
                    }
        }
        if (declaring && declaring->tree)
            if (const auto signal = definition_of_state(*declaring, target_def->uri,
                                                        target_def->line, target_def->col, {});
                signal && signal->uri == target_def->uri && signal->line != target_def->line) {
                target_def = signal;
                retargeted = true;
            }
    }
    // `configuration.vif` in a class with a `vif` of its own: go-to-definition
    // offers that one, but it is only a guess.
    if (rename_refusal && !in_constraint_of_object && !retargeted &&
        target_info.kind == DefinitionTargetKind::ClassMember && target_def->uri == uri) {
        const auto extra_full = ranked_extra_files(*state);
        const auto strictly = [&](DefinitionUse use) {
            return definition_of_state(*state, uri, line, col, *extra_full, &uri, nullptr, use);
        };
        const auto& values = get_dynamic_index(*state).values;
        const bool of_clocking =
            std::any_of(values.begin(), values.end(), [&](const ValueEntry& value) {
                return value.kind == "clocking" && value.name == target_info.object_name;
            });
        // `m.sig` in module m itself.
        const auto through = [&] {
            const auto leads = hierarchical_definition(*state, uri, line, col);
            return leads && leads->uri == target_def->uri && leads->line == target_def->line &&
                   leads->col == target_def->col;
        };
        if (!of_clocking && !strictly(DefinitionUse::Member) &&
            !strictly(DefinitionUse::Callee) && !through()) {
            *rename_refusal = "cannot tell whose `" + target->name + "` is used at " +
                              path_from_file_uri(uri) + ":" + std::to_string(line + 1) +
                              "; not renaming it";
            return {};
        }
    }

    std::string target_symbol_debug;
    if (target_info.kind == DefinitionTargetKind::Instance) {
        // Go-to-definition on an instance name resolves to the instantiated
        // module declaration.  Use the module symbol identity for the closed
        // project occurrence index, matching other instantiations of that
        // module and the declaration itself instead of all same-spelled
        // instance names.
        target_symbol_debug = "module::" + target_info.module_name;
    } else if (target_info.kind == DefinitionTargetKind::NamedPort) {
        target_symbol_debug = "module_port::" + target_info.module_name + "::" + target_info.name;
    } else if (target_info.kind == DefinitionTargetKind::NamedParameter) {
        target_symbol_debug =
            "module_param::" + target_info.module_name + "::" + target_info.name;
    } else if (target_info.kind == DefinitionTargetKind::ClassMember) {
        const auto& current_index = get_structural_index(*state);
        const int use_line_one_based = line + 1;
        auto class_type =
            class_type_for_object_reference(current_index, target_info.scope_module,
                                            target_info.object_name, use_line_one_based);
        if (!class_type && state->tree) {
            class_type = class_type_for_object_reference_in_tree(
                *state->tree, uri, target_info.scope_module, target_info.object_name,
                use_line_one_based);
        }
        const bool has_class_method =
            class_type &&
            (find_class_method_definition(current_index, uri, *class_type, target_info.name)
                 .has_value() ||
             std::any_of(extra_idx->begin(), extra_idx->end(), [&](const ExtraIndexInfo& extra) {
                 return find_class_method_definition(extra.index_ref(), extra.uri, *class_type,
                                                     target_info.name)
                     .has_value();
             }));
        if (has_class_method)
            target_symbol_debug =
                symbol_canonical("class_method", *class_type, target_info.name);
    } else if (target_info.kind == DefinitionTargetKind::Macro) {
        target_symbol_debug = "macro::" + target_info.name;
    } else if (is_backtick_identifier(state->text, line, target->col) ||
               is_define_identifier(state->text, line, target->col)) {
        // Raw backtick fallback: if the cursor did not map to an expansion
        // token (or the cursor is on a `define name), still use the same macro
        // SymbolID that the syntax index emits for declarations and invocation
        // sites.
        target_symbol_debug = "macro::" + target->name;
    }
    if (target_symbol_debug.empty()) {
        // Prefer the symbol identity at the token the user actually clicked.
        // This matters for declaration tokens whose plain name appears in
        // multiple declaration scopes:
        //
        //   typedef struct { logic addr; } a_t;
        //   typedef struct { logic addr; } b_t;
        //                          ^ clicked here
        //
        // A generic definition fallback may find the first `addr` declaration
        // textually, but the current-file structural index has a scoped
        // declaration occurrence at the clicked location:
        //
        //   typedef_field::b_t::addr
        //
        // Recovering that ID first prevents same-name typedef fields from being
        // merged by references/rename.
        // By reference: this is the index cached on the immutable snapshot,
        // and `state` holds it alive for the rest of the request.  Binding it
        // to a value copied every declaration and reference occurrence in the
        // file, on a path a click runs.
        const auto& current_structural_index = get_structural_index(*state);
        Location clicked_loc{uri, target->line, target->col, target->line, target->end_col};
        // Prefer the symbol identity at the token the user actually clicked.
        // This matters for declaration tokens whose plain name appears in
        // multiple declaration scopes:
        //
        //   typedef struct { logic addr; } a_t;
        //   typedef struct { logic addr; } b_t;
        //                          ^ clicked here
        //
        // A generic definition fallback may find the first `addr` declaration
        // textually, but the current-file structural index has a scoped
        // declaration occurrence at the clicked location:
        //
        //   typedef_field::b_t::addr
        //
        // Recovering that ID first prevents same-name typedef fields from being
        // merged by references/rename.  It is also what identifies an override
        // as itself rather than as the base method it resolves to.
        if (auto id = in_constraint_of_object || retargeted
                          ? std::nullopt
                          : symbol_id_for_index_location(current_structural_index, clicked_loc)) {
            // Two spellings name a *use*, not a declaration, and must not be
            // adopted here:
            //
            //   * `scoped_member::P::N` is what a shard records for `P::N` when
            //     it never parsed P.
            //   * `class_member::C::N` is the kind-neutral alias for
            //     `handle.member`; for an inherited member C is the *deriving*
            //     class, not the one that declares the member.
            //
            // Adopting either restricts the search to the occurrences spelled
            // that same weak way, silently dropping the declaration and every
            // sibling use -- which is what makes rename from such a use site
            // rewrite only part of the symbol and leave the code uncompilable.
            // Leave them to the alias bridging below and let the declaration's
            // own shard supply the authoritative identity.
            if (!id->starts_with("scoped_member::") && !id->starts_with("class_member::"))
                target_symbol_debug = *id;
        }

        // If the cursor was on a declaration or on a syntactic generic token
        // such as a hierarchy type, recover the project-index SymbolID from the
        // declaration location.  This keeps "find references from declaration"
        // precise without keeping closed-file ASTs alive.
        if (target_symbol_debug.empty() && target_def->uri == uri) {
            if (auto id = symbol_id_for_index_location(current_structural_index, *target_def))
                target_symbol_debug = *id;
        }
        if (target_symbol_debug.empty() && target_def->uri != uri)
            if (const auto declaring = get_state(target_def->uri); declaring && declaring->tree)
                if (auto id = symbol_id_for_index_location(get_structural_index(*declaring),
                                                           *target_def))
                    target_symbol_debug = *id;
        if (target_symbol_debug.empty()) {
            for (const auto& extra : *extra_idx) {
                if (extra.uri != target_def->uri)
                    continue;
                if (auto id = symbol_id_for_index_location(extra.index_ref(), *target_def))
                    target_symbol_debug = *id;
                break;
            }
        }
        // The name of a clocking block is only listed as a value; its uses are
        // spelled like those of a signal.
        if (target_symbol_debug.empty()) {
            const auto name_clocking = [&](const SyntaxIndex& index) {
                for (const auto& value : index.values)
                    if (value.kind == "clocking" && value.name == target->name &&
                        to_lsp_line(value.line) == target_def->line && value.col == target_def->col)
                        target_symbol_debug =
                            "module_signal::" + value.parent_scope + "::" + value.name;
            };
            if (const auto declaring = get_state(target_def->uri); declaring && declaring->tree)
                name_clocking(get_dynamic_index(*declaring));
            else
                for (const auto& extra : *extra_idx)
                    if (extra.uri == target_def->uri)
                        name_clocking(extra.index_ref());
        }
    }
    // A fragment `include`d in a class body does not know the class.
    bool in_class_fragment = false;
    if (!target_symbol_debug.starts_with("class_"))
        for (const auto& extra : *extra_idx) {
            const auto& index = extra.index_ref();
            if (std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                          target_def->uri) == index.include_dependencies.end())
                continue;
            const auto here = [&](const auto& member) {
                return member.name == target->name && to_lsp_line(member.line) == target_def->line &&
                       member.col == target_def->col &&
                       index.source_uri(member.file_id) == target_def->uri;
            };
            for (const auto& cls : index.classes) {
                const bool method = std::any_of(cls.methods.begin(), cls.methods.end(), here);
                if (method || std::any_of(cls.fields.begin(), cls.fields.end(), here))
                    target_symbol_debug = symbol_canonical(method ? "class_method" : "class_field",
                                                           cls.name, target->name);
            }
            in_class_fragment = target_symbol_debug.starts_with("class_");
            if (in_class_fragment)
                break;
        }
    // A loop variable is scoped to its loop, but its ID names the whole module:
    // drop the ID so the AST path below verifies each same-named token instead.
    if (target_symbol_debug.starts_with("module_signal::") && target_def->uri == uri &&
        state->tree && declares_loop_variable(*state->tree, uri, *target_def))
        target_symbol_debug.clear();
    std::string fallback_symbol_debug;
    if (target_symbol_debug.empty()) {
        // If the lightweight index cannot prove a scope-qualified identity, keep
        // open-buffer references on the AST/definition-verification path below
        // to avoid same-name false positives.  Closed project files cannot be
        // walked as ASTs, so retain a conservative unresolved-name SymbolID for
        // their compact occurrence shards.  This fixes the "empty references"
        // case for symbols whose only indexed identity is `name:<identifier>`
        // without downgrading precise open-file reference searches.
        // Do not use unresolved `name:<identifier>` as a bridge out of an open
        // buffer.  The AST path below can verify same-definition references
        // precisely, but a closed shard cannot distinguish scopes for generic
        // names such as a method-local `item` versus an unrelated `item` in a
        // library file.  Only a declaration that lives in a closed file needs
        // the bridge, because nothing can walk its AST to do better.
        //
        // Testing the declaration's own URI rather than the request URI is what
        // makes the guard hold: an open file is normally listed in the filelist
        // too, so its own closed shard offers exactly the `name:` ID this is
        // meant to refuse.  Owner-qualified SymbolIDs above still carry
        // cross-file references for modules, ports, parameters, typedef fields
        // and macros.
        if (!get_state(target_def->uri)) {
            for (const auto& extra : *extra_idx) {
                if (extra.uri != target_def->uri)
                    continue;
                if (auto id = symbol_id_for_index_location(extra.index_ref(), *target_def, true);
                    id && id->starts_with("name:")) {
                    fallback_symbol_debug = *id;
                }
                break;
            }
        }
    }
    // A module port is indexed under two identities at the same declaration
    // location: `module_port::M::P` (also emitted for `.P(...)` named port
    // connections at instantiation sites) and `module_signal::M::P` (emitted for
    // ordinary body references, because ports are module values too).  Parameter
    // ports pair `module_param::M::P` with `module_signal::M::P` the same way.
    // Whichever identity the clicked location resolves to, references/rename must
    // match both, otherwise renaming a port declaration misses every use of it in
    // the module body.  `module_port::M::P` exists only when M declares port P,
    // so aliasing a plain module signal cannot collide with an unrelated symbol.
    constexpr std::array<std::string_view, 3> kModuleMemberPrefixes = {
        "module_port::", "module_param::", "module_signal::"};
    std::vector<SymbolID> alias_symbol_ids;
    for (const auto prefix : kModuleMemberPrefixes) {
        if (!target_symbol_debug.starts_with(prefix))
            continue;
        const auto qualified_name = target_symbol_debug.substr(prefix.size());
        for (const auto alias_prefix : kModuleMemberPrefixes) {
            if (alias_prefix == prefix)
                continue;
            alias_symbol_ids.push_back(
                SymbolID::from_canonical(std::string(alias_prefix) + qualified_name));
        }
        break;
    }

    SymbolID fallback_symbol_id = SymbolID::from_canonical(fallback_symbol_debug);
    const bool allow_include_name_bridge =
        target && target_info.scope_package.empty() &&
        !target_symbol_debug.starts_with("class_method::");
    // `vif.drv_cb.addr` is an interface item whatever it is called.
    const bool bridge_skips_interface_items = target_symbol_debug.starts_with("class_field::");
    const SymbolID include_bridge_name_id =
        allow_include_name_bridge ? SymbolID::from_canonical("name:" + target->name) : SymbolID{};

    // Package members are reached from other files by import, and an importing
    // file cannot attribute the bare name to its owning package on its own:
    //
    //   common_pkg.sv   package common_pkg; function void foo(); ...
    //                     -> package_subroutine::common_pkg::foo
    //   pkg_use.sv      import common_pkg::*; ... foo();
    //                     -> name:foo, because this shard never saw the package
    //
    // Bridge the two, but only into shards whose own import list makes this
    // package's members visible, so unrelated same-named symbols elsewhere in
    // the project cannot be merged into the rename.
    std::string target_package;
    {
        auto owning_package = [&](const SyntaxIndex& index) {
            for (const auto& [package_name, symbols] : index.package_symbols) {
                if (std::find(symbols.begin(), symbols.end(), target->name) != symbols.end())
                    return package_name;
            }
            return std::string{};
        };
        if (target_def->uri == uri)
            target_package = owning_package(get_structural_index(*state));
        if (target_package.empty()) {
            for (const auto& extra : *extra_idx) {
                if (extra.uri != target_def->uri)
                    continue;
                target_package = owning_package(extra.index_ref());
                break;
            }
        }
        // An enum's members are the package's, but only listed with the enum.
        if (constexpr std::string_view kEnumMember = "enum_member::";
            target_package.empty() && target_symbol_debug.starts_with(kEnumMember)) {
            auto scope = target_symbol_debug.substr(kEnumMember.size());
            scope.resize(scope.find("::"));
            const auto is_scope = [&](const SyntaxIndex& index) {
                return index.package_symbols.contains(scope);
            };
            if (is_scope(get_structural_index(*state)) ||
                std::any_of(extra_idx->begin(), extra_idx->end(), [&](const ExtraIndexInfo& extra) {
                    return is_scope(extra.index_ref());
                }))
                target_package = std::move(scope);
        }
        // A header parsed alone does not know the package that `include`s it.
        if (target_package.empty()) {
            const auto declares_target = [&](const SyntaxIndex& index) {
                const auto here = [&](const auto& entry) {
                    return entry.name == target->name && to_lsp_line(entry.line) == target_def->line &&
                           entry.col == target_def->col &&
                           index.source_uri(entry.file_id) == target_def->uri;
                };
                return std::any_of(index.values.begin(), index.values.end(), here) ||
                       std::any_of(index.classes.begin(), index.classes.end(), here) ||
                       std::any_of(index.typedefs.begin(), index.typedefs.end(),
                                   [&](const TypedefEntry& td) {
                                       return here(td) || std::any_of(td.enum_members.begin(),
                                                                      td.enum_members.end(), here);
                                   });
            };
            for (const auto& extra : *extra_idx) {
                const auto& index = extra.index_ref();
                if (std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                              target_def->uri) == index.include_dependencies.end())
                    continue;
                auto package = owning_package(index);
                if (package.empty() || !declares_target(index))
                    continue;
                target_package = std::move(package);
                // The package's shard names it so, whatever it is.
                for (const auto kind :
                     {"package_value", "package_subroutine", "typedef", "class"}) {
                    auto id = symbol_canonical(kind, target_package, target->name);
                    alias_symbol_ids.push_back(SymbolID::from_canonical(id));
                    if (target_symbol_debug.empty())
                        target_symbol_debug = std::move(id);
                    // Any bare use of the name was for want of an identity.
                    fallback_symbol_id = {};
                }
                break;
            }
        }
    }
    // A class or typedef of a header opened alone: its package's shards write the
    // package before it.
    for (const auto prefix :
         {std::string_view("class_field::"), std::string_view("class::"),
          std::string_view("typedef::"), std::string_view("typedef_field::"),
          std::string_view("enum_member::")}) {
        if (!target_symbol_debug.starts_with(prefix))
            continue;
        const auto rest = std::string_view(target_symbol_debug).substr(prefix.size());
        const auto owner = rest.substr(0, rest.find("::"));
        const auto declares_owner = [&](const SyntaxIndex& index, const auto& entry) {
            return entry.name == owner && !entry.parent_scope.empty() &&
                   index.package_symbols.contains(entry.parent_scope) &&
                   index.source_uri(entry.file_id) == target_def->uri;
        };
        std::unordered_set<std::string> packages;
        for (const auto& extra : *extra_idx) {
            const auto& index = extra.index_ref();
            for (const auto& cls : index.classes)
                if (declares_owner(index, cls))
                    packages.insert(cls.parent_scope);
            for (const auto& td : index.typedefs)
                if (declares_owner(index, td))
                    packages.insert(td.parent_scope);
        }
        for (const auto& package : packages)
            alias_symbol_ids.push_back(SymbolID::from_canonical(
                std::string(prefix) + package + "::" + std::string(rest)));
        break;
    }
    // A class file that is listed and also `include`d in its package is read
    // twice: on its own, with the class at file scope (`class::cfg`), and by
    // the package (`class::pkg::cfg`).  Both are the declaration's identities,
    // so both are searched.  The package's other files -- listed too, so read
    // on their own -- record a use of it as a bare `name:cfg`, which, written
    // inside the package, means the package's class: those are bridged below
    // (package_fragment_uris).  OpenTitan's key_sideload agent found 1 use of
    // 8, on a cold start always and after #293 on a warm one too.
    std::unordered_set<std::string> package_fragment_uris;
    if (target && target_def && !target_symbol_debug.empty()) {
        for (const auto& extra : *extra_idx) {
            const auto& index = extra.index_ref();
            if (extra.uri != target_def->uri && !index.source_file_ids.contains(target_def->uri))
                continue;
            const auto id = symbol_id_for_index_location(index, *target_def);
            if (!id || *id == target_symbol_debug || id->starts_with("scoped_member::") ||
                id->starts_with("class_member::"))
                continue;
            // A bare `name:cfg` is no identity: any argument, member or local of
            // that name has it too.
            if (!id->starts_with("name:"))
                alias_symbol_ids.push_back(SymbolID::from_canonical(*id));
            for (const auto& [package_name, symbols] : index.package_symbols) {
                if (std::find(symbols.begin(), symbols.end(), target->name) == symbols.end())
                    continue;
                if (target_package.empty())
                    target_package = package_name;
                if (package_name == target_package)
                    package_fragment_uris.insert(index.source_files.begin(),
                                                 index.source_files.end());
                break;
            }
        }
    }
    const SymbolID target_symbol_id = SymbolID::from_canonical(target_symbol_debug);
    const SymbolID import_bridge_name_id =
        target_package.empty() ? SymbolID{} : SymbolID::from_canonical("name:" + target->name);

    // A file that writes `common_pkg::foo` instead of importing states the
    // owning package at the use site, so its shard records
    // `scoped_member::common_pkg::foo` without having parsed the package.  The
    // spelling is deliberately kind-neutral: the referencing shard cannot tell
    // a parameter from a typedef, a function or an enum member, and all four
    // reach it the same way.  Matching on scope and name is what makes one
    // alias cover them, and it stays additive -- a shard that did parse the
    // package still emits the precise `package_value::` identity, which
    // target_symbol_id already matches.
    const SymbolID scoped_member_alias_id =
        target_package.empty()
            ? SymbolID{}
            : SymbolID::from_canonical("scoped_member::" + target_package + "::" + target->name);

    // `handle.member` in another file is recorded under the receiver's bare
    // type name and a kind-neutral `class_member::` prefix, because that shard
    // never parsed the class body: it knows neither the owning package nor
    // whether the member is a field or a method.  Treat that spelling as the
    // same symbol.  When the class is package-scoped the alias is admitted only
    // inside shards importing that package, so a same-named member on an
    // unrelated class stays out of the result.
    SymbolID class_member_alias_id;
    std::string class_member_package;
    std::string class_member_class;
    std::string class_member_name;
    // An interface member — `bus.gnt`, `tb_bus.drive(...)` — is recorded by a
    // file that only *uses* the interface under the same kind-neutral
    // `class_member::` alias, so its declaration accepts that spelling too.
    // Gated on the owner really being an interface, so an ordinary module
    // signal never starts matching handle-shaped occurrences.
    const auto owner_is_interface = [&](std::string_view owner) {
        if (owner.empty())
            return false;
        const std::string owner_name(owner);
        if (get_structural_index(*state).interface_names.contains(owner_name))
            return true;
        for (const auto& extra : *extra_idx) {
            if (extra.index_ref().interface_names.contains(owner_name))
                return true;
        }
        if (auto project = project_index_snapshot()) {
            for (const auto& shard : project->shards) {
                if (shard.index && shard.index->interface_names.contains(owner_name))
                    return true;
            }
        }
        return false;
    };

    // `typedef_field::` joins the two class spellings here: a struct field
    // reached through a receiver whose typedef this shard never parsed is
    // recorded with the same kind-neutral `class_member::` alias, because that
    // shard cannot tell a struct field from a class member either.
    for (const auto prefix : {std::string_view("class_field::"),
                              std::string_view("class_method::"),
                              std::string_view("typedef_field::"),
                              std::string_view("module_signal::"),
                              std::string_view("module_port::"),
                              std::string_view("interface_subroutine::")}) {
        if (!target_symbol_debug.starts_with(prefix))
            continue;
        const std::string_view rest = std::string_view(target_symbol_debug).substr(prefix.size());
        const auto member_sep = rest.rfind("::");
        if (member_sep == std::string_view::npos)
            break;
        const auto owner = rest.substr(0, member_sep);
        // A module signal or subroutine only takes the handle-shaped alias when
        // its owner really is an interface; a plain module signal is reached by
        // a hierarchical path, which is a different question.
        if ((prefix == "module_signal::" || prefix == "module_port::" ||
             prefix == "interface_subroutine::") &&
            !owner_is_interface(owner))
            break;
        const auto member = rest.substr(member_sep + 2);
        const auto scope_sep = owner.rfind("::");
        if (scope_sep == std::string_view::npos) {
            class_member_class = std::string(owner);
        } else {
            class_member_package = std::string(owner.substr(0, scope_sep));
            class_member_class = std::string(owner.substr(scope_sep + 2));
        }
        class_member_name = std::string(member);
        if (!class_member_class.empty())
            class_member_alias_id = SymbolID::from_canonical(
                "class_member::" + class_member_class + "::" + class_member_name);
        break;
    }

    // An unqualified inherited member — `depth` inside a class that extends the
    // one declaring it — is recorded by the deriving file's shard as
    // `class_member::<that class>::depth`, because that shard never parsed the
    // base class and cannot name the owner.  Complete the hop here: accept such
    // an occurrence only when its class really derives from the class the
    // clicked declaration belongs to, so an unrelated class with a same-named
    // member stays out of references and rename.
    std::vector<ClassLookupShard> hierarchy_shards;
    std::unordered_map<std::string, bool> derives_cache;
    hierarchy_shards.reserve(extra_idx->size() + 1);
    hierarchy_shards.push_back(ClassLookupShard{&get_structural_index(*state), &uri});
    for (const auto& extra : *extra_idx)
        hierarchy_shards.push_back(ClassLookupShard{&extra.index_ref(), &extra.uri});

    auto is_inherited_member_occurrence = [&](const ReferenceEntry& ref) {
        static constexpr std::string_view kPrefix = "class_member::";
        if (class_member_class.empty() || !ref.symbol_debug.starts_with(kPrefix))
            return false;
        const std::string_view rest = std::string_view(ref.symbol_debug).substr(kPrefix.size());
        const auto member_sep = rest.rfind("::");
        if (member_sep == std::string_view::npos)
            return false;
        if (rest.substr(member_sep + 2) != class_member_name)
            return false;
        std::string derived(rest.substr(0, member_sep));
        if (derived == class_member_class)
            return false; // already covered by class_member_alias_id
        auto [it, inserted] = derives_cache.try_emplace(derived, false);
        if (inserted)
            it->second = class_derives_from(hierarchy_shards, derived, class_member_class);
        return it->second;
    };

    // A file may name a package type without importing it — `pkg::beat_t b;`
    // then `b.field`.  Its shard has no ImportEntry, but it does declare
    // something of that qualified type, which is the same proof that the
    // occurrence means this package's type and not a same-named one elsewhere.
    // Declarations are orders of magnitude fewer than occurrences, and the
    // answer is cached per shard, so this stays off the hot path.
    std::unordered_map<const SyntaxIndex*, bool> declares_qualified_owner_cache;
    auto shard_declares_qualified_owner = [&](const SyntaxIndex& index) {
        if (class_member_package.empty() || class_member_class.empty())
            return false;
        auto [it, inserted] = declares_qualified_owner_cache.try_emplace(&index, false);
        if (!inserted)
            return it->second;

        const std::string qualified = class_member_package + "::" + class_member_class;
        const auto names_type = [&](const std::string& type_text) {
            if (type_text.rfind(qualified, 0) != 0)
                return false;
            // `pkg::beat_t` and `pkg::beat_t [3:0]`, but not `pkg::beat_two_t`.
            return type_text.size() == qualified.size() ||
                   !syntax_fragment_edge_is_wordlike(type_text[qualified.size()]);
        };

        bool found = false;
        for (const auto& value : index.values) {
            if (names_type(value.type)) {
                found = true;
                break;
            }
        }
        if (!found) {
            for (const auto& module : index.modules) {
                for (const auto& port : module.ports) {
                    if (names_type(port.type) || names_type(port.decl_type)) {
                        found = true;
                        break;
                    }
                }
                if (found)
                    break;
            }
        }
        it->second = found;
        return found;
    };

    auto admits_class_member_alias = [&](const std::vector<ImportEntry>& imports,
                                         const SyntaxIndex& index) {
        // A class outside any package is reached by bare name, so there is no
        // import to require.
        if (class_member_package.empty())
            return true;
        if (std::any_of(imports.begin(), imports.end(), [&](const ImportEntry& import) {
                return import.package_name == class_member_package &&
                       (import.wildcard || import.symbol_name == class_member_class);
            }))
            return true;
        return shard_declares_qualified_owner(index);
    };

    auto imports_target_package = [&](const std::vector<ImportEntry>& imports) {
        return std::any_of(imports.begin(), imports.end(), [&](const ImportEntry& import) {
            return import.package_name == target_package &&
                   (import.wildcard || import.symbol_name == target->name);
        });
    };

    auto index_includes_target_source = [&](const SyntaxIndex& index) {
        // Included-file declarations can be seen under two different syntactic
        // worlds: the standalone header that the user opened, and every parsed
        // includer shard.  If a shard lists the definition URI as an include
        // dependency, unresolved `name:<identifier>` occurrences in that shard
        // are plausible references to the clicked header declaration.
        //
        // Important: do not treat `source_files` alone as a match.  The root
        // file is also present there, and enabling a name bridge for ordinary
        // same-file symbols revives the broad fallback false positives that the
        // owner-qualified SymbolID path is designed to avoid.
        return target_def &&
               std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                         target_def->uri) != index.include_dependencies.end();
    };

    // A class method's override chain, filled below once the open buffers are
    // known.  Each class of the chain under both spellings a use of it can
    // take, mapped to the class's bare name.
    std::unordered_map<SymbolID, std::string, SymbolIDHash> override_chain_ids;
    std::unordered_set<std::string> override_chain_keys;
    // Chain class names some other class also bears (another package's `drv`).
    std::unordered_set<std::string> override_ambiguous;
    std::unordered_map<std::string, const OverrideClassNode*> override_resolved;
    // The same spellings for the ancestors above the chain's root and for an
    // ancestor no shard declares: a `super.m()` reaching them is the evidence
    // that the method overrides something the chain cannot see.
    std::unordered_set<SymbolID, SymbolIDHash> override_above_ids;
    bool override_outside_evidence = false;
    std::string override_unseen_base;
    std::string override_unseen_from;
    std::vector<Location> override_declarations;
    /// Occurrences whose class name several classes bear, and the index's guess.
    std::map<std::tuple<std::string, int, int>, bool> override_by_name;
    std::unordered_set<std::string> override_chain_names;
    std::shared_ptr<const OverrideClassTable> override_table;
    std::optional<OverrideClassView> override_view;
    // documentHighlight runs on every cursor move, so it never walks the
    // root's subtree (all of uvm_component's): each chain-spelled occurrence
    // of the one file walks up from its own class to see if it meets the root.
    bool override_upward = false;
    std::string override_member;
    std::string override_root_key;
    std::unordered_map<std::string, bool> override_reaches_root;
    const auto reaches_root = [&](const OverrideClassNode& node) {
        auto first = OverrideClassView::key(node);
        if (const auto it = override_reaches_root.find(first); it != override_reaches_root.end())
            return it->second;
        bool found = false;
        std::unordered_set<std::string> walked;
        const OverrideClassNode* derived = nullptr;
        for (const auto* cur = &node; cur;) {
            auto k = OverrideClassView::key(*cur);
            if (k == override_root_key) {
                found = true;
                break;
            }
            if (!walked.insert(std::move(k)).second)
                break;
            cur = override_view->base_of(*cur, std::exchange(derived, cur));
        }
        override_reaches_root.emplace(std::move(first), found);
        return found;
    };

    // The class an occurrence's spelling names, resolved from where it is
    // written: its file, its imports and the package around it.  The one
    // ranking for every occurrence, the cursor's included.
    const auto override_resolve_at = [&](const std::string& file_uri, const SyntaxIndex& index,
                                         const ReferenceEntry& ref,
                                         const std::vector<ImportEntry>& imports,
                                         const std::string& name) -> const OverrideClassNode* {
        auto occurrence_uri = index.source_uri(ref.file_id);
        if (occurrence_uri.empty())
            occurrence_uri = file_uri;
        const auto scope =
            override_view->enclosing_scope(index, ref.file_id, ref.line, occurrence_uri);
        auto [memo, inserted] = override_resolved.try_emplace(occurrence_uri + '\n' +
                                                              std::string(scope) + '\n' + name);
        if (inserted)
            memo->second = override_view->resolve(name, occurrence_uri,
                                                   path_from_file_uri(occurrence_uri), scope, imports);
        return memo->second;
    };
    // The class named by a `class_method::C::m` / `class_member::C::m` spelling
    // of the chain's method, empty for any other spelling.
    const auto override_spelled_class = [&](const ReferenceEntry& ref) -> std::string {
        std::string_view spelling = ref.symbol_debug;
        if (!spelling.starts_with("class_method::") && !spelling.starts_with("class_member::"))
            return {};
        spelling.remove_prefix(std::string_view("class_method::").size());
        if (spelling.size() <= override_member.size() + 2 || !spelling.ends_with(override_member))
            return {};
        spelling.remove_suffix(override_member.size());
        if (!spelling.ends_with("::"))
            return {};
        spelling.remove_suffix(2);
        return std::string(spelling);
    };

    // Whether a chain-spelled occurrence means a class of the chain.  The
    // spelling carries a bare class name, so when another class shares it the
    // occurrence's own file decides, the way the chain itself was resolved.
    // nullopt: not a chain spelling, let the ordinary rules answer.
    auto override_chain_match = [&](const std::string& file_uri, const SyntaxIndex& index,
                                    const ReferenceEntry& ref,
                                    const std::vector<ImportEntry>& imports) -> std::optional<bool> {
        // Every chain spelling names the method itself: one string compare
        // turns away the rest of a shard before any hashing.
        if (override_member.empty() || ref.name != override_member)
            return std::nullopt;
        if (override_upward) {
            const auto name = override_spelled_class(ref);
            if (name.empty())
                return std::nullopt;
            const auto* node = override_resolve_at(file_uri, index, ref, imports, name);
            return node && reaches_root(*node);
        }
        if (override_above_ids.contains(ref.symbol_id))
            override_outside_evidence = true;
        const auto it = override_chain_ids.find(ref.symbol_id);
        if (it == override_chain_ids.end())
            return std::nullopt;
        if (!override_ambiguous.contains(it->second))
            return true;
        const auto* node = override_resolve_at(file_uri, index, ref, imports, it->second);
        const bool in_chain = node && override_chain_keys.contains(OverrideClassView::key(*node));
        // `b_pkg::agent other; other.go()` is spelled `agent` as well: the tree
        // tells which one is meant, and this answer stands where it cannot.
        auto actual = index.source_uri(ref.file_id);
        if (actual.empty())
            actual = file_uri;
        auto& answer = override_by_name[{std::move(actual), to_lsp_line(ref.line), ref.col}];
        answer = answer || in_chain;
        return false;
    };

    auto reference_matches_target = [&](const std::string& index_uri, const SyntaxIndex& index,
                                        const ReferenceEntry& ref,
                                        const std::vector<ImportEntry>& imports) {
        if (target_symbol_id && ref.symbol_id == target_symbol_id)
            return true;
        if (std::find(alias_symbol_ids.begin(), alias_symbol_ids.end(), ref.symbol_id) !=
            alias_symbol_ids.end())
            return true;
        // A match by the bare name alone may be another thing of that name (a
        // local, a named argument, a member): the tree tells, and this answer
        // stands where it cannot.
        const auto unless_tree_disagrees = [&] {
            if (this_file_only)
                return true;
            auto actual = index.source_uri(ref.file_id);
            if (actual.empty())
                actual = index_uri;
            override_by_name[{std::move(actual), to_lsp_line(ref.line), ref.col}] = true;
            return false;
        };
        if (fallback_symbol_id && ref.symbol_id == fallback_symbol_id)
            return unless_tree_disagrees();
        if (include_bridge_name_id && ref.symbol_id == include_bridge_name_id &&
            !(bridge_skips_interface_items && ref.form == RefForm::ViaInterface) &&
            index_includes_target_source(index))
            return unless_tree_disagrees();
        if (import_bridge_name_id && ref.symbol_id == import_bridge_name_id &&
            (imports_target_package(imports) || package_fragment_uris.contains(index_uri)))
            return unless_tree_disagrees();
        if (scoped_member_alias_id && ref.symbol_id == scoped_member_alias_id)
            return true;
        if (class_member_alias_id && ref.symbol_id == class_member_alias_id &&
            admits_class_member_alias(imports, index))
            return true;
        if (is_inherited_member_occurrence(ref) && admits_class_member_alias(imports, index))
            return true;
        return false;
    };

    std::vector<Location> result;
    std::set<std::tuple<std::string, int, int>> seen;

    auto add_if_same_definition =
        [&](const std::string& file_uri, int ref_line, int ref_col,
            const std::function<std::optional<Location>(const std::string&, int, int)>& resolver) {
            auto candidate_def = resolver(file_uri, ref_line, ref_col);
            if (!candidate_def || !same_location(*candidate_def, *target_def))
                return;
            if (!include_declaration && file_uri == target_def->uri &&
                ref_line == target_def->line && ref_col == target_def->col)
                return;

            auto key = std::make_tuple(file_uri, ref_line, ref_col);
            if (!seen.insert(key).second)
                return;
            result.push_back(Location{file_uri, ref_line, ref_col, ref_line,
                                      ref_col + lsp_column_width(target->name)});
        };

    // Tree walks every candidate's resolution would repeat, shared per document
    // for the whole request (DefinitionTreeQueries).
    std::map<std::string, std::unique_ptr<DefinitionTreeQueries>> tree_queries;

    auto visit_tree =
        [&](const slang::syntax::SyntaxTree& tree, const std::string& fallback_uri,
            const std::function<void(const std::string&, std::vector<std::pair<int, int>>)>&
                prefetch,
            const std::function<std::optional<Location>(const std::string&, int, int)>& resolver) {
            struct Visitor : public slang::syntax::SyntaxVisitor<Visitor> {
                const slang::SourceManager& sm;
                const std::string& fallback_uri;
                const std::string& name;
                std::vector<std::tuple<std::string, int, int>> candidates;

                Visitor(const slang::SourceManager& sm, const std::string& fallback_uri,
                        const std::string& name)
                    : sm(sm), fallback_uri(fallback_uri), name(name) {}

                void visitToken(slang::parsing::Token token) {
                    if (!token || token.kind != slang::parsing::TokenKind::Identifier ||
                        token.valueText() != name)
                        return;

                    const auto loc = location_from_token_actual_uri(sm, fallback_uri, token);
                    candidates.emplace_back(loc.uri, loc.line, loc.col);
                }
            };

            Visitor visitor(tree.sourceManager(), fallback_uri, target->name);
            tree.root().visit(visitor);

            // Every candidate is resolved, so ask the tree all of their
            // questions at once before resolving any.
            std::map<std::string, std::vector<std::pair<int, int>>> positions_by_uri;
            for (const auto& [candidate_uri, ref_line, ref_col] : visitor.candidates)
                positions_by_uri[candidate_uri].emplace_back(ref_line, ref_col);
            for (auto& [candidate_uri, positions] : positions_by_uri)
                prefetch(candidate_uri, std::move(positions));

            for (const auto& [candidate_uri, ref_line, ref_col] : visitor.candidates)
                add_if_same_definition(candidate_uri, ref_line, ref_col, resolver);
        };

    // A buffer being parsed again has no tree, and the loops below pass over it.
    if (rename_refusal) {
        std::vector<std::shared_ptr<const DocumentState>> pending;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            for (const auto& [state_uri, open] : docs_)
                if (open && !open->tree && open->text.find(target->name) != std::string::npos)
                    pending.push_back(open);
        }
        for (const auto& open : pending) {
            get_parsed_state(open->uri, read_wait_limit_.load());
            const auto now = get_state(open->uri);
            if (now && !now->tree) {
                *rename_refusal = path_from_file_uri(open->uri) + " also writes `" + target->name +
                                  "` and is still being read; try again in a moment";
                return {};
            }
        }
    }

    std::vector<std::pair<std::string, std::shared_ptr<const DocumentState>>> open_states;
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        open_states.reserve(docs_.size());
        for (const auto& [state_uri, state] : docs_)
            open_states.emplace_back(state_uri, state);
        // A pointer copy, resolved outside the lock.  project_root_for() walks
        // up to the nearest config and stats directories on the way, which is a
        // round trip per level on a shared filesystem; every other parse-input
        // lookup takes the pointer under the lock for the same reason.
        parse_inputs = parse_inputs_;
    }

    // Which project a file belongs to, memoized by *directory* for the length of
    // this request.
    //
    // Answered by the resolver that already decides the file's config and its
    // shard directory, never by a second walk: a third notion of "which project
    // is this file in" is how the features came to disagree about it before.
    //
    // Keyed on the containing directory because that is the question the
    // resolver actually answers -- it caches per directory, and a project's
    // files come in directories of tens or hundreds.  Keyed per file this cost
    // 1.3us each on an 800-file project, which is a linear term next to a scan
    // this is supposed to be cutting work out of.
    // The key is owned rather than a view into the caller's path: one string per
    // distinct directory is nothing next to the scan, and a view would tie the
    // memo's correctness to every caller having passed a string that outlives
    // the request.
    std::unordered_map<std::string, std::string> project_root_by_dir;
    const auto project_of = [&](const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        const std::string dir = slash == std::string::npos ? std::string{} : path.substr(0, slash);
        if (auto it = project_root_by_dir.find(dir); it != project_root_by_dir.end())
            return it->second;
        std::string root;
        if (parse_inputs)
            root = parse_inputs->project_root_for(std::filesystem::path(path)).string();
        project_root_by_dir.emplace(dir, root);
        return root;
    };

    const std::string declaration_path =
        normalize_filesystem_path(path_from_file_uri(target_def->uri)).string();
    const std::string declaration_project = project_of(declaration_path);
    const std::string asking_project = project_of(state->normalized_path);

    // Whether an occurrence *written in* @p path can mean the declaration we
    // resolved.
    //
    // A SymbolID is `module::fifo` with no project in it, because the shard
    // indexer is syntactic and cannot know which file declares the `fifo` a use
    // site means -- that binding is what the union snapshot decides at request
    // time.  So two projects that both declare `fifo` share one SymbolID, and
    // the scans below would report, and rename would rewrite, the other
    // project's declaration.
    //
    // This rejects only what it can prove: all three projects known, and the
    // occurrence's is neither the declaration's nor the asking file's.  Both
    // escapes matter.  A file under no project -- shared IP outside every root,
    // routine in hardware -- is never rejected, so a union index keeps answering
    // where a split one would go silent.  And the asking file's own project is
    // always admitted, or clicking in the project that *borrows* a module would
    // return results that omit the file under the cursor.
    //
    // Per file, not per occurrence: the answer is the same for every reference
    // in a shard, so a shard that cannot see the declaration is skipped whole.
    //
    // The prefix test in front is not an optimization detail: in a single-project
    // session every file is under the one root, so it answers without consulting
    // the resolver at all and this whole rule costs two string compares per file.
    // It can only ever *admit*, which is the safe direction -- a nested project
    // inside one of these roots is admitted by its parent's prefix rather than
    // rejected on its own account, the same answer this gave before the rule
    // existed.
    const auto under = [](const std::string& path, const std::string& root) {
        return path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
               (path[root.size()] == '/' || path[root.size()] == '\\');
    };
    const auto file_can_mean_target = [&](const std::string& path) {
        if (declaration_project.empty() || asking_project.empty())
            return true;
        if (under(path, declaration_project) || under(path, asking_project))
            return true;
        const std::string project = project_of(path);
        return project.empty() || project == declaration_project || project == asking_project;
    };

    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open_state_by_uri;
    std::unordered_set<std::string> open_uris;
    for (const auto& [state_uri, state] : open_states) {
        open_state_by_uri[state_uri] = state;
        // Compare against extra.uri's canonical spelling below, not the raw
        // client URI: a client can open a file through a symlinked path while
        // the filelist indexer reaches the same file through its canonical
        // path (uri_from_path() resolves symlinks via weakly_canonical()).  A
        // raw string mismatch here would fail to skip the file's own closed
        // shard, double-counting every reference in it.
        open_uris.insert(state ? uri_from_path(state->normalized_path) : state_uri);
    }

    // A class method is one link of an override chain: the base declaration,
    // every override, `super.m()` and every call that can dispatch to any of
    // them.  Renaming one link alone silently breaks the override.  The class
    // table is built once per published snapshot; a request overlays the open
    // buffers and walks only this chain.
    if (target_symbol_debug.starts_with("class_method::")) {
        const std::string_view rest =
            std::string_view(target_symbol_debug).substr(std::string_view("class_method::").size());
        if (const auto sep = rest.rfind("::"); sep != std::string_view::npos) {
            const std::string member(rest.substr(sep + 2));
            override_table = override_class_table(extra_idx, open_uris);
            auto& view = override_view.emplace(*override_table, open_uris);
            // The dynamic index carries imports, which an open subclass's
            // `extends drv` needs to pick the imported drv.  It is cached per
            // document snapshot, so highlight builds another file's once per
            // edit of that file, and the references scan builds it anyway.
            for (const auto& [state_uri, open] : open_states)
                if (open)
                    view.overlay(get_dynamic_index(*open), state_uri);
            override_member = member;
            const std::string start_class = base_class_lookup_name(rest.substr(0, sep));
            // A call site such as `h.run()` with two same-named `drv`s in reach
            // starts from the class its own occurrence resolves to, with the
            // ranking every other occurrence gets -- so the cursor's own
            // occurrence is always in the chain.
            const OverrideClassNode* start = nullptr;
            static const std::vector<MethodEntry> kNoMethods;
            if (view.named(start_class).size() > 1) {
                const auto& asking = get_dynamic_index(*state);
                // The class whose method the cursor leads to.
                for (const auto* node : view.named(start_class)) {
                    std::unordered_set<std::string> walked;
                    for (const auto* cls = node;
                         !start && cls && walked.insert(OverrideClassView::key(*cls)).second;
                         cls = view.base_of(*cls))
                        for (const auto& m : cls->cls->methods) {
                            auto m_uri = cls->index->source_uri(m.file_id);
                            if (m_uri.empty())
                                m_uri = cls->uri;
                            if (m.name == member && m_uri == target_def->uri &&
                                to_lsp_line(m.line) == target_def->line && m.col == target_def->col)
                                start = cls;
                        }
                }
                for (const auto& ref : start ? std::vector<ReferenceEntry>{} : asking.references)
                    if (ref.line == line + 1 && ref.col <= col && col < ref.end_col &&
                        ref.name == member && override_spelled_class(ref) == start_class) {
                        start = override_resolve_at(uri, asking, ref, asking.imports, start_class);
                        break;
                    }
                // The tree walk below keeps tokens resolving to target_def, so
                // point it at the class the chain starts from, or an open pa.sv
                // would have its unrelated `run` renamed.  definition_of() ranks
                // with the same resolve() and normally agrees; this pins the
                // chain's own answer where its package guess differs.
                for (const auto& m : start ? start->cls->methods : kNoMethods) {
                    if (m.name != member || m.line <= 0)
                        continue;
                    auto m_uri = start->index->source_uri(m.file_id);
                    if (m_uri.empty())
                        m_uri = start->uri;
                    const int m_line = to_lsp_line(m.line);
                    target_def = Location{m_uri, m_line, m.col, m_line,
                                          m.col + lsp_column_width(m.name)};
                    break;
                }
            }
            static const std::vector<ImportEntry> kNoImports;
            if (!start)
                start = view.resolve(start_class, target_def->uri,
                                     path_from_file_uri(target_def->uri), {}, kNoImports);
            const auto chain =
                start ? override_chain(view, *start, member, !this_file_only) : OverrideChain{};
            if (this_file_only && chain.root) {
                override_upward = true;
                override_root_key = OverrideClassView::key(*chain.root);
            }
            override_chain_keys = chain.keys;
            override_chain_names = chain.names;
            for (const auto& declaration : chain.declarations)
                override_declarations.push_back(declaration.location);
            const auto spellings = [&](const std::string& name) {
                return std::array{
                    SymbolID::from_canonical(symbol_canonical("class_method", name, member)),
                    SymbolID::from_canonical(symbol_canonical("class_member", name, member))};
            };
            for (const auto& name : chain.names) {
                for (const auto& id : spellings(name))
                    override_chain_ids.emplace(id, name);
                std::unordered_set<std::string> keys;
                for (const auto* node : view.named(name))
                    keys.insert(OverrideClassView::key(*node));
                if (keys.size() > 1)
                    override_ambiguous.insert(name);
            }
            for (const auto& name : chain.through) {
                for (const auto& id : spellings(name))
                    override_chain_ids.emplace(id, name);
                override_ambiguous.insert(name);
            }
            auto above = chain.above;
            if (!chain.unseen_base.empty())
                above.push_back(chain.unseen_base);
            for (const auto& name : above)
                for (const auto& id : spellings(name))
                    override_above_ids.insert(id);
            override_unseen_base = chain.unseen_base;
            override_unseen_from = chain.unseen_from;

            // Who may edit a declaration: the asking file's own project, or the
            // asking file itself.  Another project, a file under no project and
            // a library outside the root all fail.  An asker under no project
            // has no project to protect, the rule file_can_mean_target()
            // follows; and without a resolver nothing knows who owns a file.
            const bool knows_projects =
                parse_inputs && parse_inputs->has_resolver() && !asking_project.empty();
            const auto editable = [&](const std::string& decl_uri) {
                if (!knows_projects)
                    return true;
                const auto path = normalize_filesystem_path(path_from_file_uri(decl_uri)).string();
                return path == state->normalized_path || project_of(path) == asking_project;
            };
            if (rename_refusal) {
                for (const auto& decl : chain.declarations) {
                    if (editable(decl.location.uri))
                        continue;
                    *rename_refusal =
                        "`" + member + "` is one link of an override chain that includes `" +
                        decl.class_name + "::" + member + "`, declared outside this project at " +
                        path_from_file_uri(decl.location.uri) + ":" +
                        std::to_string(decl.location.line + 1) +
                        "; renaming it here would break the override, so it is not renamed";
                    break;
                }
                // An interface class's method and its implementations are not
                // one chain, so renaming either would leave the other behind.
                for (const auto& name : chain.names) {
                    const auto refuse = [&](const std::string& cls, const std::string& iface) {
                        *rename_refusal = "`" + cls + "` implements the interface class `" + iface +
                                          "`, which has to declare `" + member +
                                          "` under the same name; not renaming it";
                    };
                    for (const auto* node : view.named(name)) {
                        if (!chain.keys.contains(OverrideClassView::key(*node)))
                            continue;
                        for (const auto& iface : node->cls->implements)
                            if (rename_refusal->empty() &&
                                interface_class_declares(view, iface, member))
                                refuse(name, iface);
                    }
                    const auto users = view.implementing(name);
                    if (!users.empty() && rename_refusal->empty())
                        refuse(users.front()->cls->name, name);
                }
            }
        }
    }

    if (rename_refusal && !rename_refusal->empty())
        return {};
    const bool override_active = !override_member.empty();

    // Whether a member use's receiver is of a type parameter of the class
    // around it: which class that is depends on who specializes it.
    std::optional<Location> through_type_parameter;
    // Each question walks the file for them, and a file is asked many.
    struct {
        std::shared_ptr<slang::syntax::SyntaxTree> tree;
        std::unordered_map<std::string, std::vector<ObjectTypeDeclaration>> by_name;
    } declared_objects;
    const auto objects_named = [&](const DocumentState& doc, const std::string& name)
        -> const std::vector<ObjectTypeDeclaration>& {
        if (declared_objects.tree != doc.tree) {
            declared_objects.by_name.clear();
            declared_objects.tree = doc.tree;
        }
        const auto [it, added] = declared_objects.by_name.try_emplace(name);
        if (added)
            it->second = object_type_declarations(*doc.tree, doc.uri, name);
        return it->second;
    };
    const auto receiver_declarations = [&](const DocumentState& doc, const DefinitionTarget& use,
                                           const std::string& name, int line) {
        // Those @p line sees, and of these the innermost.
        auto found = objects_named(doc, name);
        // Those of `task C::run()` outside C have no owner, only its lines.
        std::erase_if(found, [&](const ObjectTypeDeclaration& declaration) {
            return (!declaration.in_subroutine &&
                    declaration.owner !=
                        (use.scope_class.empty() ? use.scope_module : use.scope_class)) ||
                   (declaration.scope.first != 0 &&
                    (line + 1 < declaration.scope.first || line + 1 > declaration.scope.second));
        });
        size_t depth = 0;
        for (const auto& declaration : found)
            depth = std::max(depth, declaration.depth);
        std::erase_if(found, [&](const ObjectTypeDeclaration& declaration) {
            return declaration.depth < depth;
        });
        return found;
    };
    const auto type_parameter_receiver = [&](const DocumentState& doc, const DefinitionTarget& use,
                                             int line) {
        if (use.scope_class.empty())
            return false;
        std::unordered_set<std::string_view> parameters;
        for (const auto& cls : get_dynamic_index(doc).classes)
            if (cls.name == use.scope_class)
                for (const auto& parameter : cls.params)
                    parameters.insert(parameter.name);
        if (parameters.empty())
            return false;
        if (use.kind == DefinitionTargetKind::PackageMember)
            return !use.qualifier_path.empty() && parameters.contains(use.qualifier_path.front());
        if (use.kind != DefinitionTargetKind::ClassMember || use.object_path.empty())
            return false;
        const auto& object = use.object_path.front() == "this" && use.object_path.size() > 1
                                 ? use.object_path[1]
                                 : use.object_path.front();
        for (const auto& declaration : receiver_declarations(doc, use, object, line))
            if (parameters.contains(base_type_identifier(declaration.type)))
                return true;
        return false;
    };

    // Whether `C` of a `C::name` can be the target's class.  The answer of most:
    // `type_id` is no class, and every typedef of that name is of a registry.
    std::unordered_map<std::string, bool> qualifier_answers;
    const std::function<bool(const std::string&)> qualifier_may_mean_target =
        [&](const std::string& name) {
            if (!override_active)
                return true;
            const auto [it, added] = qualifier_answers.try_emplace(name, true);
            if (!added)
                return it->second;
            bool declared = false, may = false;
            for (const auto* node : override_view->named(name)) {
                declared = true;
                may |= override_chain_keys.contains(OverrideClassView::key(*node));
            }
            std::unordered_set<std::string> aliased;
            for (const auto& shard : hierarchy_shards)
                if (shard.index->typedef_by_name.contains(name))
                    for (const auto& td : shard.index->typedefs)
                        if (td.name == name)
                            aliased.insert(base_class_lookup_name(td.resolved));
            for (const auto& base : aliased) {
                declared = true;
                const auto nodes = override_view->named(base);
                may |= nodes.empty(); // another typedef, or a type parameter
                for (const auto* node : nodes)
                    may |= override_chain_keys.contains(OverrideClassView::key(*node));
            }
            return qualifier_answers[name] = !declared || may;
        };
    const bool method_target = target_symbol_debug.starts_with("class_method::");
    const auto is_enum_type = [&](const std::string& name) {
        return std::any_of(hierarchy_shards.begin(), hierarchy_shards.end(),
                           [&](const ClassLookupShard& shard) {
                               return shard.index->typedef_by_name.contains(name) &&
                                      std::any_of(shard.index->typedefs.begin(),
                                                  shard.index->typedefs.end(),
                                                  [&](const TypedefEntry& td) {
                                                      return td.name == name && td.is_enum;
                                                  });
                           });
    };
    // What the project declares under a name, for one scan per name.
    struct MemberKinds {
        bool clocking = false, interface_field = false, other_field = false;
    };
    std::unordered_map<std::string, MemberKinds> kinds_of_member;
    const auto member_kinds = [&](const std::string& name) -> const MemberKinds& {
        const auto [it, added] = kinds_of_member.try_emplace(name);
        if (added)
            for (const auto& shard : hierarchy_shards) {
                for (const auto& value : shard.index->values)
                    it->second.clocking |= value.kind == "clocking" && value.name == name;
                for (const auto& cls : shard.index->classes)
                    for (const auto& field : cls.fields)
                        if (field.name == name)
                            (field.type.starts_with("virtual ") ? it->second.interface_field
                                                                : it->second.other_field) = true;
            }
        return it->second;
    };
    // Whether the receiver @p use names is of a type no class of the project is:
    // a built-in class, an enum, or a type parameter that defaults to an enum.
    const auto foreign_receiver = [&](const DocumentState& doc, const DefinitionTarget& use,
                                      int line) {
        auto path = use.object_path;
        if (path.empty())
            path.push_back(use.object_name);
        if (path.size() > 1 && path.front() == "this")
            path.erase(path.begin());
        // `vif.cb.data`: a clocking block inside an interface.
        for (size_t i = 1;
             target_symbol_debug.starts_with("class_") && i < path.size(); ++i)
            if (const auto& found = member_kinds(path[i]);
                found.clocking && !found.interface_field && !found.other_field)
                return true;
        // `cntxt.vif.data`: no class has a `vif` that is not an interface.
        if (path.size() > 1 && target_symbol_debug.starts_with("class_"))
            if (const auto& found = member_kinds(path.back());
                found.interface_field && !found.other_field)
                return true;
        if (path.size() != 1)
            return false;
        const auto declarations = receiver_declarations(doc, use, path.front(), line);
        // `cg.sample()` of a covergroup, by its own name or by a variable's.
        if (method_target && (declarations.empty()
                                  ? declares_covergroup(doc.text, path.front())
                                  : std::all_of(declarations.begin(), declarations.end(),
                                                [&](const ObjectTypeDeclaration& declaration) {
                                                    return declares_covergroup(
                                                        doc.text,
                                                        base_type_identifier(declaration.type));
                                                })))
            return true;
        bool foreign = false;
        for (const auto& declaration : declarations) {
            std::string type(base_type_identifier(declaration.type));
            bool parameter_type = false;
            for (const auto& cls : get_dynamic_index(doc).classes)
                if (cls.name == use.scope_class)
                    for (const auto& parameter : cls.params)
                        if (parameter.name == type) {
                            type = base_type_identifier(parameter.value);
                            parameter_type = true;
                            break;
                        }
            // `type IMP = int` is only what it is when nothing is given.
            foreign = (is_built_in_type(type) &&
                       (!parameter_type || type == "mailbox" || type == "semaphore" ||
                        type == "process")) ||
                      is_enum_type(type) ||
                      (method_target && !parameter_type && !qualifier_may_mean_target(type));
            if (!foreign)
                return false;
        }
        return foreign;
    };
    // `receiver.name` through the receiver's type, whichever file declares it;
    // nullopt for any other token and for a receiver of unknown type.
    // The candidate files are ranked once per file asking, not per token.
    std::map<std::string, std::shared_ptr<const std::vector<const ExtraFileInfo*>>> ranked_for;
    auto resolve_member = [&](const std::string& candidate_uri, int ref_line,
                              int ref_col) -> std::optional<Location> {
        const auto queries = tree_queries.find(candidate_uri);
        if (queries == tree_queries.end() ||
            queries->second->target_at(ref_line, ref_col).kind != DefinitionTargetKind::ClassMember)
            return std::nullopt;
        const auto& doc = queries->second->state;
        auto& ranked = ranked_for[candidate_uri];
        if (!ranked)
            ranked = ranked_extra_files(doc);
        auto def = definition_of_state(doc, candidate_uri, ref_line, ref_col, *ranked,
                                       &candidate_uri, queries->second.get(),
                                       DefinitionUse::Member);
        if (rename_refusal && def && same_location(*def, *target_def) &&
            type_parameter_receiver(doc, queries->second->target_at(ref_line, ref_col), ref_line))
            through_type_parameter = Location{candidate_uri, ref_line, ref_col, ref_line, ref_col};
        return def;
    };
    auto resolve_snapshot = [&](const std::string& candidate_uri, int ref_line,
                                int ref_col) -> std::optional<Location> {
        if (auto it = open_state_by_uri.find(candidate_uri); it != open_state_by_uri.end()) {
            if (!it->second)
                return std::nullopt;
            const auto queries = tree_queries.find(candidate_uri);
            // `o.set(.cfg(cfg))`: the argument, not this class's field.
            if (target_symbol_debug.starts_with("class_field::")) {
                const auto dot = dot_before(
                    it->second->text, lsp_position_to_byte_offset(it->second->text, ref_line, ref_col));
                if (dot.dot && !dot.receiver)
                    return std::nullopt;
            }
            // The type of a receiver is often declared in another file, and
            // without it `cfg.active` would settle for this file's own `active`.
            if (auto member = resolve_member(candidate_uri, ref_line, ref_col))
                return member;
            // This file's own `get` is no answer for `box.get()` of a mailbox,
            // and `list.size()` of a `T list[$]` is settled below.
            if (queries != tree_queries.end())
                if (const auto use = queries->second->target_at(ref_line, ref_col);
                    use.kind == DefinitionTargetKind::ClassMember &&
                    (foreign_receiver(*it->second, use, ref_line) ||
                     ((rename_refusal || is_builtin_method_name(target->name)) &&
                      type_parameter_receiver(*it->second, use, ref_line))))
                    return std::nullopt;
            return definition_of_state(*it->second, candidate_uri, ref_line, ref_col, {}, nullptr,
                                       queries == tree_queries.end() ? nullptr
                                                                     : queries->second.get());
        }
        return std::nullopt;
    };
    auto prefetch_snapshot = [&](const std::string& candidate_uri,
                                 std::vector<std::pair<int, int>> positions) {
        const auto it = open_state_by_uri.find(candidate_uri);
        if (it == open_state_by_uri.end() || !it->second || !it->second->tree)
            return;
        auto& queries = tree_queries[candidate_uri];
        queries = std::make_unique<DefinitionTreeQueries>(*it->second, candidate_uri);
        queries->prefetch(std::move(positions));
    };

    auto add_indexed_reference = [&](const std::string& file_uri, const SyntaxIndex& index,
                                     const ReferenceEntry& ref) {
        // `file_uri` is the parsed shard / open document URI.  Reference
        // occurrences can originate from an included header inside that shard,
        // so prefer the per-token URI when the index captured one:
        //
        //   memory.sv     `include "params.svh"
        //   params.svh    task add_number; endtask
        //
        // Without this, the params.svh line/column would be reported against
        // memory.sv and could appear to point at an unrelated token such as an
        // input port named `address`.
        const auto actual_uri = index.source_uri(ref.file_id);
        const std::string& result_uri = actual_uri.empty() ? file_uri : actual_uri;
        const int ref_line = to_lsp_line(ref.line);
        if (!include_declaration && result_uri == target_def->uri &&
            ref_line == target_def->line && ref.col == target_def->col)
            return;

        auto key = std::make_tuple(result_uri, ref_line, ref.col);
        if (!seen.insert(key).second)
            return;
        result.push_back(Location{
            .uri = result_uri,
            .line = ref_line,
            .col = ref.col,
            .end_line = ref_line,
            .end_col = ref.end_col,
            .form = ref.form == RefForm::ViaInterface ? RefForm::Plain : ref.form,
        });
    };

    for (const auto& [state_uri, state] : open_states) {
        if (!state || !state->tree || (this_file_only && state_uri != uri))
            continue;

        // The SymbolID scan only.  visit_tree() below resolves every candidate
        // token through definition_of_state() and keeps it only when it lands on
        // this very declaration, so it already answers per project and needs no
        // help deciding.
        if (target_symbol_id && file_can_mean_target(state->normalized_path)) {
            // For owner-qualified symbols (module / port / parameter), use the
            // same compact occurrence representation for open files that closed
            // project files use.  This is important for cross-file open buffers:
            //
            //   memory.sv      module memory; endmodule
            //   memory_top.sv  memory u_mem();
            //
            // Resolving `memory` in memory_top.sv through definition_of_state()
            // would require closed/project-file ASTs in the resolver.  The
            // SymbolID path avoids that by matching `module:memory` directly.
            // By reference, for the reason above; `state` is the loop's own
            // snapshot handle and outlives every use below.
            const auto& open_index = get_structural_index(*state);
            // The structural index deliberately omits imports; the dynamic
            // shard is the cached view that carries them.  The class-member
            // alias needs them too: admits_class_member_alias() proves a
            // `handle.member` occurrence really means *this* package's class by
            // finding the import that makes the class visible, so with an empty
            // import list it refuses the occurrence and a use in an open buffer
            // is dropped -- including the one under the cursor.  The dynamic
            // index is cached per immutable DocumentState, so asking for it here
            // is a lookup, not a rebuild.
            const auto& open_imports = (import_bridge_name_id || class_member_alias_id)
                                           ? get_dynamic_index(*state).imports
                                           : open_index.imports;
            for (const auto& ref : open_index.references) {
                const auto chain = override_active ? override_chain_match(state_uri, open_index,
                                                                          ref, open_imports)
                                                   : std::nullopt;
                if (chain ? *chain : reference_matches_target(state_uri, open_index, ref, open_imports))
                    add_indexed_reference(state_uri, open_index, ref);
            }
        }

        if (!target_symbol_id ||
            (target_info.kind == DefinitionTargetKind::ClassMember &&
             target_symbol_debug.starts_with("class_method::")) ||
            target_symbol_debug.starts_with("class_field::"))
            // A class field is written both bare inside the class body and as
            // `handle.field` elsewhere.  Only the first form carries the scoped
            // `class_field::` identity in a shard: the second is indexed as an
            // unresolved name, because the shard cannot type the receiver.
            // Verifying candidate tokens against the declaration recovers those
            // uses without widening the SymbolID match to every same-named
            // symbol in the project.
            visit_tree(*state->tree, state_uri, prefetch_snapshot, resolve_snapshot);
        else if (!class_member_class.empty() && !target_symbol_debug.starts_with("typedef_field::"))
            // `vif.valid` through a `vif` the class inherits: the shard cannot
            // type it either.
            visit_tree(*state->tree, state_uri, prefetch_snapshot, resolve_member);
    }

    // Closed project files are represented by compact reference-occurrence
    // shards.  We intentionally do not load or walk their full SyntaxTrees here.
    for (const auto& extra : *extra_idx) {
        if (this_file_only || open_uris.contains(extra.uri))
            continue;
        if (!target_symbol_id && !fallback_symbol_id && !include_bridge_name_id &&
            !import_bridge_name_id && !scoped_member_alias_id)
            continue;
        // Whole shard, before its references are scanned at all: every
        // occurrence in it was written in the same file and gets the same
        // answer.
        if (!file_can_mean_target(extra.path))
            continue;

        // SyntaxIndex intentionally no longer stores SymbolID -> reference
        // acceleration buckets.  That keeps initial project indexing lighter and
        // closer to the v1.0.4 model; explicit references / rename requests pay
        // the linear scan cost over compact ReferenceEntry records instead.
        // Two loops, so a request with no override chain -- nearly all of
        // them -- scans with no chain test at all (one per reference cost a
        // quarter of a control request's time).
        const auto& shard = extra.index_ref();
        if (override_active) {
            for (const auto& ref : shard.references) {
                // The name test first, here: a call per reference costs.
                const auto chain = ref.name == override_member
                                       ? override_chain_match(extra.uri, shard, ref, shard.imports)
                                       : std::nullopt;
                if (chain ? *chain : reference_matches_target(extra.uri, shard, ref, shard.imports))
                    add_indexed_reference(extra.uri, shard, ref);
            }
        } else {
            for (const auto& ref : shard.references)
                if (reference_matches_target(extra.uri, shard, ref, shard.imports))
                    add_indexed_reference(extra.uri, shard, ref);
        }
    }

    // What the scans above could not attribute: `C::m`, `a.b.m`, `f().m` in a
    // file whose shard knows neither the class nor the receiver.  Each is
    // resolved the way go-to-definition would there.  A closed file that writes
    // one is parsed for this request only.
    // An interface's signal is one too: `vif.data` is spelled like a member.
    const bool class_target = !class_member_class.empty();
    const bool signal_target = target_symbol_debug.starts_with("module_signal::") ||
                               target_symbol_debug.starts_with("module_port::");
    const bool rename = rename_refusal != nullptr;
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> parsed_states;
    bool parse_limit_hit = false;
    const auto parse_for_request = [&](const std::string& file, const std::string& text) {
        auto parsed = make_state(file, text);
        if (parsed)
            parsed->declarations_only = true;
        return parsed;
    };
    const auto tree_of = [&](const std::string& file) -> std::shared_ptr<const DocumentState> {
        if (const auto it = open_state_by_uri.find(file); it != open_state_by_uri.end())
            return it->second;
        const auto [it, added] = parsed_states.try_emplace(file);
        if (!added)
            return it->second;
        if (parsed_states.size() > kMaxReferenceParses) {
            parse_limit_hit = true;
            return nullptr;
        }
        if (auto text = read_file_text_optional(path_from_file_uri(file)))
            it->second = parse_for_request(file, *text);
        return it->second;
    };
    const size_t workers = std::clamp(available_cpu_count(), 1u, 8u);
    const auto in_parallel = [](size_t count, const auto& work) {
        std::atomic<size_t> next{0};
        const auto drain = [&] {
            for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1))
                try {
                    work(i);
                } catch (const std::exception& e) {
                    std::cerr << "[lazyverilog] references parse: " << e.what() << "\n";
                }
        };
        std::vector<std::thread> threads;
        for (size_t i = 1; i < count; ++i)
            try {
                threads.emplace_back(drain);
            } catch (const std::system_error&) {
                break; // this thread does the rest
            }
        drain();
        for (auto& thread : threads)
            thread.join();
    };
    // Parses the first of @p files that are not yet, as many as there are
    // processors to do it.
    std::unordered_map<std::string, std::unique_ptr<DefinitionTreeQueries>> prepared_queries;
    const auto prepared = [&](const DocumentState& doc, const std::string& file,
                              const std::vector<std::pair<int, int>>& asked) {
        auto queries = std::make_unique<DefinitionTreeQueries>(doc, file, method_target);
        queries->want_identifiers = true;
        queries->prefetch(asked);
        get_dynamic_index(doc);
        get_structural_index(doc);
        return queries;
    };
    // @p asked_in gives the places to be asked about in one of them.
    const auto parse_ahead = [&](std::span<const std::string> files, const auto& asked_in) {
        std::vector<std::string> wanted;
        for (const auto& file : files) {
            if (wanted.size() == workers ||
                parsed_states.size() + wanted.size() >= kMaxReferenceParses)
                break;
            if (!open_state_by_uri.contains(file) && !parsed_states.contains(file))
                wanted.push_back(file);
        }
        if (wanted.size() < 2)
            return;
        std::vector<std::shared_ptr<const DocumentState>> parsed(wanted.size());
        std::vector<std::unique_ptr<DefinitionTreeQueries>> queries(wanted.size());
        in_parallel(wanted.size(), [&](size_t i) {
            if (const auto text = read_file_text_optional(path_from_file_uri(wanted[i])))
                parsed[i] = parse_for_request(wanted[i], *text);
            if (const auto asked = asked_in(wanted[i]);
                !asked.empty() && parsed[i] && parsed[i]->tree)
                queries[i] = prepared(*parsed[i], wanted[i], asked);
        });
        for (size_t i = 0; i < wanted.size(); ++i) {
            parsed_states.emplace(wanted[i], std::move(parsed[i]));
            if (queries[i])
                prepared_queries.emplace(wanted[i], std::move(queries[i]));
        }
    };
    std::optional<Location> unknown_use = through_type_parameter;
    // Every declaration and use found so far: what an occurrence has to lead to.
    auto proven = seen;
    proven.emplace(target_def->uri, target_def->line, target_def->col);
    for (const auto& at : override_declarations)
        proven.emplace(at.uri, at.line, at.col);
    // Whether the project declares the type @p text names, or it is a type
    // parameter of the class around @p use.
    const auto may_be_declared = [&](const DocumentState& doc, const DefinitionTarget& use,
                                     const std::string& text) {
        const std::string type(base_type_identifier(text));
        if (type.empty())
            return true;
        for (const auto& cls : get_dynamic_index(doc).classes)
            if (cls.name == use.scope_class)
                for (const auto& parameter : cls.params)
                    if (parameter.name == type)
                        return true;
        return std::any_of(hierarchy_shards.begin(), hierarchy_shards.end(),
                           [&](const ClassLookupShard& shard) {
                               return shard.index->class_by_name.contains(type) ||
                                      shard.index->typedef_by_name.contains(type) ||
                                      shard.index->interface_names.contains(type);
                           });
    };
    // Whether a class of the project has a field @p name, which another may
    // inherit through a base nobody can name (`extends BASE`).
    const auto is_field_name = [&](const std::string& name) {
        return std::any_of(hierarchy_shards.begin(), hierarchy_shards.end(),
                           [&](const ClassLookupShard& shard) {
                               return std::any_of(
                                   shard.index->classes.begin(), shard.index->classes.end(),
                                   [&](const ClassEntry& cls) {
                                       return std::any_of(cls.fields.begin(), cls.fields.end(),
                                                          [&](const FieldEntry& field) {
                                                              return field.name == name;
                                                          });
                                   });
                           });
    };
    // Whether @p text writes the name of the target's class, of one that
    // extends it, or of a typedef of either.
    std::unordered_set<std::string> target_class_names;
    const auto names_target_class = [&](std::string_view text) {
        if (target_class_names.empty()) {
            target_class_names.insert(class_member_class);
            target_class_names.insert(override_chain_names.begin(), override_chain_names.end());
            for (bool grown = true; grown;) {
                grown = false;
                const auto add = [&](const std::string& name, const std::string& of) {
                    if (!of.empty() && target_class_names.contains(base_class_lookup_name(of)))
                        grown |= target_class_names.insert(name).second;
                };
                for (const auto& shard : hierarchy_shards) {
                    for (const auto& cls : shard.index->classes)
                        add(cls.name, cls.base_class);
                    for (const auto& td : shard.index->typedefs)
                        add(td.name, td.resolved);
                }
            }
        }
        const auto word = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
        };
        for (size_t at = 0; at < text.size();) {
            size_t end = at;
            while (end < text.size() && word(text[end]))
                ++end;
            if (end > at && target_class_names.contains(std::string(text.substr(at, end - at))))
                return true;
            at = end + 1;
        }
        return false;
    };
    enum class Meaning {
        Target,
        Other,
        Unknown,   ///< a member of something whose type is not known
        Unresolved ///< a bare name nothing seen from there declares
    };
    // The module or interface of a signal.
    const auto signal_owner = [&]() -> std::string {
        for (const std::string_view prefix : {"module_signal::", "module_port::"})
            if (target_symbol_debug.starts_with(prefix)) {
                const auto owner = std::string_view(target_symbol_debug).substr(prefix.size());
                return std::string(owner.substr(0, owner.find("::")));
            }
        return {};
    }();
    const auto any_index = [&](const auto& test) {
        return std::any_of(open_states.begin(), open_states.end(),
                           [&](const auto& open) {
                               return open.second && open.second->tree &&
                                      test(get_dynamic_index(*open.second));
                           }) ||
               std::any_of(extra_idx->begin(), extra_idx->end(), [&](const ExtraIndexInfo& extra) {
                   return !open_uris.contains(extra.uri) && test(extra.index_ref());
               });
    };
    std::unordered_map<std::string, bool> known_interfaces;
    const auto is_interface = [&](const std::string& name) {
        const auto [it, added] = known_interfaces.try_emplace(name, false);
        if (added)
            it->second = any_index(
                [&](const SyntaxIndex& index) { return index.interface_names.contains(name); });
        return it->second;
    };
    // Whether another interface than @p owner declares the target's name.
    std::unordered_map<std::string, bool> known_shared;
    const auto shared_by_interfaces = [&](const std::string& owner) {
        const auto [it, added] = known_shared.try_emplace(owner, false);
        if (added)
            it->second = any_index([&](const SyntaxIndex& index) {
            return std::any_of(index.values.begin(), index.values.end(),
                               [&](const ValueEntry& value) {
                                   return value.name == target->name && value.parent_scope != owner &&
                                          index.interface_names.contains(value.parent_scope);
                               });
        });
        return it->second;
    };
    const bool subroutine_target = signal_target && any_index([&](const SyntaxIndex& index) {
        return std::any_of(index.values.begin(), index.values.end(), [&](const ValueEntry& value) {
            return value.name == target->name && value.parent_scope == signal_owner &&
                   (value.kind == "function" || value.kind == "task");
        });
    });
    // The one class of the project named @p name, and the file it is in.
    const auto only_class_named =
        [&](std::string_view name) -> std::pair<const ClassEntry*, std::string> {
        std::pair<const ClassEntry*, std::string> found{};
        const std::string base(base_type_identifier(name));
        for (const auto& shard : hierarchy_shards) {
            if (!shard.index->class_by_name.contains(base))
                continue;
            for (const auto& cls : shard.index->classes) {
                if (cls.name != base)
                    continue;
                auto in = shard.index->source_uri(cls.file_id);
                if (in.empty())
                    in = *shard.uri;
                if (found.first && (found.second != in || found.first->line != cls.line))
                    return {};
                found = {&cls, std::move(in)};
            }
        }
        return found;
    };
    // The type of the field @p name of the class @p type names, or of one that it
    // extends; empty when that is not known.
    const auto type_of_field = [&](std::string type, std::string_view name) -> std::string {
        for (int depth = 0; depth < 16 && !type.empty(); ++depth) {
            const auto cls = only_class_named(type).first;
            if (!cls)
                return {};
            const auto field = std::ranges::find(cls->fields, name, &FieldEntry::name);
            if (field != cls->fields.end())
                return field->type;
            type = cls->base_class;
        }
        return {};
    };
    // The interface `vif.cb.data` goes through, as its handle is declared;
    // empty when that is not known.
    const auto interface_of_receiver = [&](const DocumentState& doc,
                                           const DefinitionTarget& use, int line) -> std::string {
        auto path = use.object_path;
        if (path.empty())
            path.push_back(use.object_name);
        if (path.size() > 1 && path.front() == "this")
            path.erase(path.begin());
        std::vector<std::string> types;
        for (const auto& declaration : receiver_declarations(doc, use, path.front(), line))
            types.push_back(declaration.type);
        if (types.empty() && !use.scope_class.empty()) // a field it inherits
            for (const auto& shard : hierarchy_shards)
                for (const auto& cls : shard.index->classes)
                    for (const auto& field : cls.fields)
                        if (field.name == path.front() &&
                            class_derives_from(hierarchy_shards, use.scope_class, cls.name))
                            types.push_back(field.type);
        std::string found;
        for (auto& declared : types) {
            // `cntxt.agent.vif.data`: the handle is a field of a field.
            for (size_t i = 1; i < path.size(); ++i) {
                auto next = type_of_field(declared, path[i]);
                // Past the handle only its clocking blocks are known, not an
                // interface inside the interface.
                if (next.empty()) {
                    if (std::any_of(path.begin() + std::ptrdiff_t(i), path.end(),
                                    [&](const std::string& step) {
                                        return !member_kinds(step).clocking;
                                    }))
                        return {};
                    break;
                }
                declared = std::move(next);
            }
            // `typedef virtual bus_if bus_vif;`
            const std::string alias(base_type_identifier(declared));
            for (const auto& shard : hierarchy_shards)
                if (shard.index->typedef_by_name.contains(alias))
                    for (const auto& td : shard.index->typedefs)
                        if (td.name == alias && is_interface(std::string(base_type_identifier(td.resolved))))
                            declared = td.resolved;
            std::string_view type = declared;
            for (const std::string_view word : {"virtual", "interface"}) {
                while (!type.empty() && std::isspace(static_cast<unsigned char>(type.front())))
                    type.remove_prefix(1);
                if (type.starts_with(word) && type.size() > word.size() &&
                    std::isspace(static_cast<unsigned char>(type[word.size()])))
                    type.remove_prefix(word.size());
            }
            while (!type.empty() && std::isspace(static_cast<unsigned char>(type.front())))
                type.remove_prefix(1);
            const std::string name(type.substr(0, type.find_first_of(".#[ \t\r\n")));
            if ((!found.empty() && found != name) || !is_interface(name))
                return {};
            found = name;
        }
        return found;
    };
    const auto after_dot = [](const DocumentState& doc, const std::pair<int, int>& at) {
        return dot_before(doc.text, lsp_position_to_byte_offset(doc.text, at.first, at.second))
            .receiver;
    };
    // Whether the package that `include`s @p file is or imports the target's.
    const auto included_where_visible = [&](const std::string& file) {
        return std::any_of(extra_idx->begin(), extra_idx->end(), [&](const ExtraIndexInfo& extra) {
            const auto& index = extra.index_ref();
            return (index.package_symbols.contains(target_package) ||
                    imports_target_package(index.imports)) &&
                   std::find(index.include_dependencies.begin(), index.include_dependencies.end(),
                             file) != index.include_dependencies.end();
        });
    };
    const auto is_target = [&](const Location& def) {
        return proven.contains({def.uri, def.line, def.col}) ||
               seen.contains({def.uri, def.line, def.col});
    };
    // Whether @p cls or a class it extends has a member of the target's name.
    std::map<std::string, bool> has_member_of_name;
    const auto class_has_member = [&](const DocumentState& doc, const std::string& cls) {
        if (cls.empty())
            return false;
        const auto [it, added] = has_member_of_name.try_emplace(doc.uri + '\n' + cls);
        if (added) {
            std::vector<ClassLookupShard> shards{{&get_structural_index(doc), &doc.uri}};
            for (const auto& extra : *extra_idx)
                shards.push_back(ClassLookupShard{&extra.index_ref(), &extra.uri});
            it->second = find_class_member_in_hierarchy(shards, cls, target->name).has_value();
        }
        return it->second;
    };
    const bool names_package_item = [&] {
        for (const std::string_view kind : {"class::", "typedef::", "enum_member::",
                                            "package_value::", "package_subroutine::",
                                            "unit_subroutine::"})
            if (target_symbol_debug.starts_with(kind))
                return true;
        return false;
    }();
    // What a package, a class body or a module declares is no argument and no
    // variable of a block, and no tree has to say so.
    const bool may_be_local = [&] {
        for (const std::string_view kind :
             {"class::", "class_method::", "class_field::", "typedef::", "typedef_field::",
              "enum_member::", "package_value::", "package_subroutine::", "unit_subroutine::",
              "interface_subroutine::", "module::", "module_port::", "module_param::", "macro::"})
            if (target_symbol_debug.starts_with(kind))
                return false;
        return true;
    }();
    // For an argument: the subroutine that has it.
    const auto target_subroutine = [&]() -> std::optional<NamedToken> {
        if (!may_be_local)
            return std::nullopt;
        const auto declaring = this_file_only ? nullptr : tree_of(target_def->uri);
        return declaring && declaring->tree ? subroutine_with_formal(*declaring->tree, *target_def)
                                            : std::nullopt;
    }();
    if (may_be_argument)
        *may_be_argument = target_subroutine.has_value();
    // The covergroup whose argument it is; its `new` has no name of its own.
    const auto target_covergroup = [&]() -> std::string {
        if (!target_subroutine || target_subroutine->name != "new")
            return {};
        const auto declaring = tree_of(target_subroutine->at.uri);
        if (!declaring || !declaring->tree)
            return {};
        const auto name = identifier_in_state(*declaring, declaring->uri, target_subroutine->at.line,
                                              target_subroutine->at.col);
        return name && name->name != "new" ? name->name : std::string{};
    }();
    // How many covergroups of the project have a name: they are not in the index.
    std::unordered_map<std::string, int> covergroup_counts;
    const auto covergroups_named = [&](const std::string& name) {
        const auto [it, added] = covergroup_counts.try_emplace(name, 0);
        if (!added)
            return it->second;
        const auto count = [&](std::string_view text) {
            for (const auto& written : written_names(text, name))
                if (text.substr(0, skip_blanks_and_comments_back(text, written.offset))
                        .ends_with("covergroup"))
                    ++it->second;
        };
        for (const auto& [file, open] : open_states)
            if (open)
                count(open->text);
        for (const auto& extra : *extra_idx) {
            const auto& index = extra.index_ref();
            if (open_uris.contains(extra.uri) ||
                (index.lists_unlisted_names &&
                 !std::ranges::binary_search(index.unlisted_names, name) &&
                 std::ranges::none_of(index.references,
                                      [&](const ReferenceEntry& ref) { return ref.name == name; })))
                continue;
            if (const auto text = read_file_text_optional(path_from_file_uri(extra.uri)))
                count(*text);
        }
        return it->second;
    };
    // Whether text of @p file can be in the target's file's module: one includes
    // the other, or a third both.
    std::unordered_map<std::string, bool> scope_shared;
    const auto may_share_scope = [&](const std::string& file) {
        const auto [it, added] = scope_shared.try_emplace(file, file == target_def->uri);
        if (!added)
            return it->second;
        const auto joins = [&](const std::string& root, const auto& dependencies) {
            const auto has = [&](const std::string& each) {
                return root == each || std::ranges::find(dependencies, each) != dependencies.end();
            };
            return has(file) && has(target_def->uri);
        };
        for (const auto& [open_uri, open] : open_states)
            it->second = it->second || (open && joins(open_uri, open->include_dependencies));
        for (const auto& extra : *extra_idx)
            it->second = it->second || joins(extra.uri, extra.index_ref().include_dependencies);
        return it->second;
    };
    const auto meaning_of = [&](const DocumentState& doc, DefinitionTreeQueries& queries,
                                const std::pair<int, int>& at) {
        const auto use = queries.target_at(at.first, at.second);
        const bool member = use.kind == DefinitionTargetKind::ClassMember;
        const auto dot =
            dot_before(doc.text, lsp_position_to_byte_offset(doc.text, at.first, at.second));
        // `list.size()` is no argument `size`: nothing leads to one by a dot.
        if (target_subroutine && dot.receiver)
            return Meaning::Other;
        // `.a(1)` is an argument of what is called.
        if (target_subroutine && dot.dot && !dot.receiver)
            if (std::string created;
                const auto callee = callee_of_named_argument(*doc.tree, queries.uri, at.first,
                                                             at.second, &created)) {
                if (!callee->name.empty() && callee->name != target_subroutine->name)
                    return Meaning::Other;
                if (!target_covergroup.empty()) {
                    // `cp = new(.a(1))`, with `cg_a cp;` or cp the covergroup itself.
                    if (created.empty())
                        return Meaning::Unknown;
                    const auto types = written_types_of(doc.text, created);
                    const std::set<std::string> kinds =
                        !types           ? std::set<std::string>{}
                        : types->empty() ? std::set<std::string>{created}
                                         : std::set<std::string>(types->begin(), types->end());
                    if (kinds.size() != 1 || covergroups_named(*kinds.begin()) != 1)
                        return Meaning::Unknown;
                    return *kinds.begin() == target_covergroup ? Meaning::Target : Meaning::Other;
                }
                const auto called = callee->name.empty()
                                        ? std::nullopt
                                        : called_subroutine(doc, queries.uri, callee->at);
                if (!called)
                    return Meaning::Unknown;
                const auto& own = target_subroutine->at;
                return called->uri == own.uri && called->line == own.line && called->col == own.col
                           ? Meaning::Target
                           : Meaning::Other;
            }
        // `.cfg(c)`: an argument or a port, where a class, a type, a value or a
        // subroutine of a package is asked for; so is no member, nor what a class
        // inherits under that name.
        if (names_package_item &&
            (dot.dot || (use.kind == DefinitionTargetKind::Generic &&
                         class_has_member(doc, use.scope_class))))
            return Meaning::Other;
        // Nor is the argument a field of the class around the call.
        if (class_target && !method_target && use.kind == DefinitionTargetKind::Generic &&
            dot.dot && !dot.receiver)
            return Meaning::Other;
        const auto def = definition_of_state(
            doc, queries.uri, at.first, at.second, *ranked_extra_files(doc), &queries.uri, &queries,
            method_target ? DefinitionUse::Callee
            : member      ? DefinitionUse::Member
                          : DefinitionUse::Navigation);
        // `INCR` of a package where another class of the file has a field `INCR`.
        if (def && !member && !class_target && !target_package.empty() && def->uri == queries.uri &&
            use.kind != DefinitionTargetKind::PackageMember)
            if (const auto id = symbol_id_for_index_location(get_structural_index(doc), *def);
                id && id->starts_with("class_field::")) {
                const auto owner = std::string_view(*id).substr(13, id->rfind("::") - 13);
                if (base_class_lookup_name(owner) != use.scope_class)
                    return imports_target_package(get_dynamic_index(doc).imports) ||
                                   included_where_visible(queries.uri)
                               ? Meaning::Target
                               : Meaning::Unresolved;
            }
        if (def && !member && !target_package.empty() && !is_target(*def) &&
            def->uri != queries.uri && use.kind == DefinitionTargetKind::Generic &&
            outside_any_package(*def) &&
            (imports_target_package(get_dynamic_index(doc).imports) ||
             included_where_visible(queries.uri)))
            return Meaning::Target;
        if (def)
            // Or a declaration that is renamed with it: `input data;` of a
            // clocking block for the interface's signal `data`.
            return is_target(*def)
                       ? type_parameter_receiver(doc, use, at.first) ? Meaning::Unknown : Meaning::Target
                   // `list[0].path` looked up as a bare `path`.
                   : use.kind == DefinitionTargetKind::Generic &&
                           (class_target || target_symbol_debug.starts_with("typedef_field::")) &&
                           after_dot(doc, at)
                       ? Meaning::Unknown
                       : Meaning::Other;
        // `mode.name()`, `list.size()`: a call, and a signal or a field is not one.
        if (((signal_target && !subroutine_target) || (class_target && !method_target)) &&
            (member || after_dot(doc, at))) {
            auto end = lsp_position_to_byte_offset(doc.text, at.first, at.second) +
                       target->name.size();
            while (end < doc.text.size() &&
                   std::isspace(static_cast<unsigned char>(doc.text[end])))
                ++end;
            if (end < doc.text.size() && doc.text[end] == '(')
                return Meaning::Other;
        }
        // `C #(4)::WIDTH`: a parameter or an enum value is in no class's index.
        if (!member && use.kind == DefinitionTargetKind::PackageMember &&
            use.qualifier_path.size() == 1) {
            std::string type = use.qualifier_path.front();
            for (int depth = 0; depth < 16 && !type.empty(); ++depth) {
                const auto [cls, in] = only_class_named(type);
                const auto declaring = cls ? tree_of(in) : nullptr;
                if (!declaring || !declaring->tree)
                    break;
                if (const auto own = find_class_scoped_declaration_in_tree(
                        *declaring->tree, in, cls->name, target->name))
                    return is_target(*own) ? Meaning::Target : Meaning::Other;
                type = cls->base_class;
            }
        }
        if (!member && use.kind == DefinitionTargetKind::PackageMember)
            return !use.qualifier_path.empty() &&
                           !qualifier_may_mean_target(use.qualifier_path.back())
                       ? Meaning::Other
                       : Meaning::Unknown;
        if (!member) {
            // `bins ra = {1};`, `err: coverpoint item.err`: names of their own.
            if (labels_coverage(doc.text, lsp_position_to_byte_offset(doc.text, at.first, at.second),
                                target->name.size()))
                return Meaning::Other;
            // `coverpoint item.data` outside a class: a member all the same.
            if (after_dot(doc, at))
                return Meaning::Unknown;
            // `foreach (list[id])`: the loop's own `id`.
            if (class_target && !method_target) {
                const auto& locals = objects_named(doc, target->name);
                if (std::any_of(locals.begin(), locals.end(),
                                [&](const ObjectTypeDeclaration& local) {
                                    return local.in_subroutine && local.scope.first <= at.first + 1 &&
                                           at.first + 1 <= local.scope.second;
                                }))
                    return Meaning::Other;
            }
            // No formal or local of the body, so a field its class inherits.
            if (class_target && !method_target && !use.body_class.empty())
                for (const auto& shard : hierarchy_shards)
                    for (const auto& cls : shard.index->classes)
                        if (std::any_of(cls.fields.begin(), cls.fields.end(),
                                        [&](const FieldEntry& field) {
                                            return field.name == target->name;
                                        }) &&
                            class_derives_from(hierarchy_shards, use.body_class, cls.name))
                            return cls.name == class_member_class ? Meaning::Target
                                                                  : Meaning::Other;
            // `randomize() with { data == 1; }` of an object whose type is not
            // known here.
            return class_target && !method_target && names_target_class(doc.text)
                       ? Meaning::Unknown
                       : Meaning::Unresolved;
        }
        const auto& values = get_dynamic_index(doc).values;
        const auto& head = use.object_path.empty() ? use.object_name : use.object_path.front();
        // Of a base class no shard declares, which the target's class is not.
        if (use.object_path.size() < 2 && (head == "super" || head == "this"))
            return Meaning::Unresolved;
        // `cb.data` of a clocking block here is no member of a class.
        if (std::any_of(values.begin(), values.end(), [&](const ValueEntry& value) {
                return value.kind == "clocking" && value.name == head;
            })) {
            // It is the signal's of this module.
            const auto signal = !signal_target
                                    ? std::nullopt
                                    : definition_of_state(doc, queries.uri, at.first, at.second,
                                                          *ranked_extra_files(doc), &queries.uri,
                                                          &queries, DefinitionUse::Navigation);
            return signal && is_target(*signal) ? Meaning::Target : Meaning::Other;
        }
        if (signal_target ||
            (!class_target && !target_symbol_debug.starts_with("typedef_field::"))) {
            // A signal, through an interface or a clocking block.
            const auto signal = definition_of_state(
                doc, queries.uri, at.first, at.second, *ranked_extra_files(doc), &queries.uri,
                &queries, DefinitionUse::Navigation);
            // It takes the first interface that has the name.
            if (signal_target && is_interface(signal_owner)) {
                const auto through = interface_of_receiver(doc, use, at.first);
                if (!through.empty())
                    return through == signal_owner ? Meaning::Target : Meaning::Other;
                if (signal && doc.uri != target_def->uri && shared_by_interfaces(signal_owner))
                    return Meaning::Unknown;
            }
            // `missing_if u(); u.data`: of something else, though not known.
            if (!signal && use.object_path.size() < 2) {
                bool instance = false, owner = false;
                for (const auto& each : get_structural_index(doc).instances)
                    if (each.instance_name == head) {
                        instance = true;
                        owner |= each.module_name == signal_owner;
                    }
                if (instance && !owner)
                    return Meaning::Other;
            }
            if (!signal || (signal->uri == target_def->uri && !is_target(*signal)))
                return foreign_receiver(doc, use, at.first) ? Meaning::Other : Meaning::Unknown;
            return is_target(*signal) ? Meaning::Target : Meaning::Other;
        }
        if (foreign_receiver(doc, use, at.first))
            return Meaning::Other;
        // The project does not declare the receiver, or not its type: a base
        // class whose library is not in the filelist, a macro nothing expands.
        // Any class can override a method; a field is the target's only if the
        // file names a class that has it.
        if (!method_target) {
            const auto& declarations = objects_named(doc, head);
            if (std::none_of(declarations.begin(), declarations.end(),
                             [&](const ObjectTypeDeclaration& declaration) {
                                 return may_be_declared(doc, use, declaration.type);
                             }) &&
                !(declarations.empty() && is_field_name(head)) && !names_target_class(doc.text))
                return Meaning::Unresolved;
        }
        return Meaning::Unknown;
    };
    // What a class declares besides fields and methods: a parameter, an enum.
    const bool in_class =
        class_target || target_symbol_debug.starts_with("class_member::") ||
        (target_package.empty() && target_symbol_debug.starts_with("enum_member::"));
    const bool module_target =
        std::any_of(kModuleMemberPrefixes.begin(), kModuleMemberPrefixes.end(),
                    [&](std::string_view prefix) { return target_symbol_debug.starts_with(prefix); }) ||
        target_symbol_debug.starts_with("module::") || target_symbol_debug.starts_with("macro::");
    // A module's own names are settled by the index, but for those to ask about.
    const bool ask_all = class_target || !module_target || target_subroutine;
    // `vif.master.cb.gnt`, and `cb.gnt` in the interface itself: the index does
    // not know which interface or clocking block is meant.
    const bool interface_target = !signal_owner.empty() && is_interface(signal_owner);
    if (rename && state->tree && interface_target &&
        target_info.kind == DefinitionTargetKind::ClassMember && target_def->uri != uri) {
        const auto through = interface_of_receiver(*state, target_info, line);
        if (through.empty() ? shared_by_interfaces(signal_owner) : through != signal_owner) {
            *rename_refusal = "cannot tell whose `" + target->name + "` is used at " +
                              path_from_file_uri(uri) + ":" + std::to_string(line + 1) +
                              "; not renaming it";
            return {};
        }
    }
    // A loop's `i` is no other file's.
    const bool local_target = [&] {
        if (this_file_only || !(target_subroutine || target_symbol_debug.empty() ||
                                target_symbol_debug.starts_with("module_signal::")))
            return false;
        const auto declaring = tree_of(target_def->uri);
        return declaring && declaring->tree && is_local_variable(*declaring->tree, *target_def);
    }();
    if (!this_file_only) {
        // Positions the index does not settle, by file.
        enum class Known { No, Yes, SaysNothing };
        std::map<std::string, std::map<std::pair<int, int>, bool>> open_questions;
        // How the index spells them.
        std::map<std::tuple<std::string, int, int>, std::vector<std::string_view>> spelled_as;
        std::unordered_map<std::string, bool> declared_types;
        const auto declares_type = [&](const std::string& name) {
            const auto [it, added] = declared_types.try_emplace(name, false);
            if (added)
                for (const auto& shard : hierarchy_shards)
                    if (shard.index->class_by_name.contains(name) ||
                        shard.index->interface_names.contains(name) ||
                        std::any_of(shard.index->typedefs.begin(), shard.index->typedefs.end(),
                                    [&](const TypedefEntry& td) {
                                        // An alias may be of the target's class.
                                        return td.name == name && (td.is_struct || td.is_enum);
                                    })) {
                        it->second = true;
                        break;
                    }
            return it->second;
        };
        // A bare name in a class is spelled as the class's own, also inside
        // `randomize() with { name == 1; }`, where it is the object's.
        std::unordered_map<std::string, bool> member_answers;
        const auto has_member = [&](const std::string& owner) {
            const auto [it, added] = member_answers.try_emplace(owner, false);
            if (!added)
                return it->second;
            std::unordered_set<std::string> visited;
            std::vector<std::string> todo{owner};
            const auto named = [&](const auto& members) {
                return std::any_of(members.begin(), members.end(),
                                   [&](const auto& m) { return m.name == target->name; });
            };
            while (!todo.empty() && !it->second) {
                const auto name = std::move(todo.back());
                todo.pop_back();
                if (name.empty() || !visited.insert(name).second)
                    continue;
                // Inherited from the target's class: the target itself.
                if (name == class_member_class) {
                    it->second = false;
                    break;
                }
                for (const auto& shard : hierarchy_shards) {
                    for (const auto& cls : shard.index->classes)
                        if (cls.name == name) {
                            it->second |= named(cls.fields) || named(cls.methods) || named(cls.params);
                            todo.push_back(base_class_lookup_name(cls.base_class));
                        }
                    for (const auto& td : shard.index->typedefs)
                        if (td.name == name)
                            it->second |= named(td.fields);
                    it->second |= shard.index->interface_names.contains(name);
                }
            }
            return it->second;
        };
        const auto settled = [&](const std::string& file, const SyntaxIndex& index,
                                 const ReferenceEntry& ref) {
            const std::string_view id = ref.symbol_debug;
            const auto known = [](bool yes) { return yes ? Known::Yes : Known::No; };
            if (id.starts_with("name:")) {
                if (target_symbol_debug.empty() || interface_target)
                    return Known::No;
                // A bare name can mean what a package declares; what a class
                // does is spelled with the class.
                if (!class_target && target_package.empty())
                    return Known::SaysNothing;
                // `vif.cb.item` as well as `vif.proxy.item`: the path tells.
                return Known::No;
            }
            if (id.starts_with("scoped_member::")) {
                auto scope = id.substr(15);
                scope.remove_suffix(std::min(scope.size(), ref.name.size() + 2));
                return known(!qualifier_may_mean_target(base_class_lookup_name(scope)));
            }
            if (in_class_fragment && id.starts_with("unit_subroutine::"))
                return Known::No;
            // `list[i].item` is taken for a local `item` of the subroutine.
            if (class_target && !signal_target && id.starts_with("module_signal::") &&
                id.find('.') != std::string_view::npos)
                return Known::No;
            // The same without the package, as a header read alone spells it.
            if (id.starts_with("class_field::") && class_target &&
                id.substr(13) == class_member_class + "::" + class_member_name)
                return Known::No;
            if (!id.starts_with("class_member::"))
                return Known::Yes;
            const auto owner =
                std::string(id.substr(14, id.size() - 14 - std::min(id.size() - 14,
                                                                  ref.name.size() + 2)));
            // `vif.gnt` of a `wire gnt;`, which the index gives no identity.
            if (!class_target)
                return target_symbol_debug.empty() && is_interface(owner) ? Known::No
                                                                          : Known::SaysNothing;
            if (override_active)
                return known(override_resolve_at(file, index, ref, index.imports, owner) != nullptr);
            return known(owner != class_member_class && declares_type(owner) &&
                         has_member(owner));
        };
        // Uses in files of another project, which are never edited.
        std::map<std::string, std::vector<std::pair<int, int>>> elsewhere;
        const auto collect_elsewhere = [&](const std::string& file, const SyntaxIndex& index) {
            if (!rename || !class_target)
                return;
            for (const auto& ref : index.references)
                if (ref.name == target->name &&
                    (reference_matches_target(file, index, ref, index.imports) ||
                     (override_active &&
                      override_chain_match(file, index, ref, index.imports).value_or(false)) ||
                     settled(file, index, ref) == Known::No)) {
                    auto actual = index.source_uri(ref.file_id);
                    if (actual.empty())
                        actual = file;
                    if (!file_can_mean_target(path_from_file_uri(actual)))
                        elsewhere[actual].emplace_back(to_lsp_line(ref.line), ref.col);
                }
        };
        // `u.a_sig`, `top.u.a_sig`, `defparam u.W = 4`: no index says which module's
        // that is.  The text does whether an instance of the target's is named.
        std::unordered_set<std::string_view> leads_to_module;
        if (!ask_all && !local_target && !interface_target &&
            std::ranges::any_of(kModuleMemberPrefixes, [&](std::string_view prefix) {
                return target_symbol_debug.starts_with(prefix);
            })) {
            // Not from the symbol: a use's is spelled with the path it takes.
            std::string_view owner;
            any_index([&](const SyntaxIndex& index) {
                const auto here = [&](const auto& entry) {
                    return entry.name == target->name && to_lsp_line(entry.line) == target_def->line &&
                           entry.col == target_def->col &&
                           index.source_uri(entry.file_id) == target_def->uri;
                };
                for (const auto& module : index.modules)
                    if (std::ranges::any_of(module.ports, here))
                        owner = module.name;
                for (const auto& value : index.values)
                    if (here(value))
                        owner = value.parent_scope;
                return !owner.empty();
            });
            if (!owner.empty())
                leads_to_module.insert(owner);
            any_index([&](const SyntaxIndex& index) {
                for (const auto& instance : index.instances)
                    if (instance.module_name == owner)
                        leads_to_module.insert(instance.instance_name);
                return false;
            });
        }
        std::set<std::tuple<std::string, int, int>> through_instance;
        std::unordered_map<std::string, std::string> hierarchy_texts;
        const auto selects_from_module = [&](const std::string& file, int line, int col) {
            const auto [it, added] = hierarchy_texts.try_emplace(file);
            if (added) {
                if (const auto open = open_state_by_uri.find(file); open != open_state_by_uri.end())
                    it->second = open->second->text;
                else if (auto text = read_file_text_optional(path_from_file_uri(file)))
                    it->second = std::move(*text);
            }
            const auto path =
                path_before(it->second, lsp_position_to_byte_offset(it->second, line, col));
            return std::ranges::any_of(
                path, [&](std::string_view name) { return leads_to_module.contains(name); });
        };
        const auto collect = [&](const std::string& file, const SyntaxIndex& index) {
            for (const auto& ref : index.references) {
                if (ref.name != target->name)
                    continue;
                auto actual = index.source_uri(ref.file_id);
                if (actual.empty())
                    actual = file;
                if (local_target && actual != target_def->uri)
                    continue;
                const int ref_line = to_lsp_line(ref.line);
                if (seen.contains({actual, ref_line, ref.col}))
                    continue;
                const bool by_name = override_by_name.contains({actual, ref_line, ref.col});
                if (!leads_to_module.empty() && ref.form == RefForm::Plain &&
                    selects_from_module(actual, ref_line, ref.col)) {
                    open_questions[actual][{ref_line, ref.col}] = false;
                    through_instance.emplace(actual, ref_line, ref.col);
                    continue;
                }
                if (!ask_all && !by_name &&
                    !(interface_target &&
                      (ref.form == RefForm::ViaInterface ||
                       (actual == target_def->uri && ref.symbol_debug.starts_with("name:")))))
                    continue;
                const auto answer = settled(file, index, ref);
                if (answer == Known::SaysNothing && !by_name)
                    continue;
                auto& known = open_questions[actual][{ref_line, ref.col}];
                known = !by_name && (known || answer == Known::Yes);
                spelled_as[{actual, ref_line, ref.col}].push_back(ref.symbol_debug);
            }
        };
        for (const auto& [file, open] : open_states)
            if (open && open->tree)
                file_can_mean_target(open->normalized_path)
                    ? collect(file, get_dynamic_index(*open))
                    : collect_elsewhere(file, get_dynamic_index(*open));
        for (const auto& extra : *extra_idx)
            if (!open_uris.contains(extra.uri))
                file_can_mean_target(extra.path) ? collect(extra.uri, extra.index_ref())
                                                 : collect_elsewhere(extra.uri, extra.index_ref());

        std::optional<std::vector<const MacroEntry*>> macros_by_need;
        const auto all_macros = [&]() -> const std::vector<const MacroEntry*>& {
            if (!macros_by_need) {
                macros_by_need.emplace();
                for (const auto& [file, open] : open_states)
                    if (open && open->tree)
                        for (const auto& macro : get_dynamic_index(*open).macros)
                            macros_by_need->push_back(&macro);
                for (const auto& extra : *extra_idx)
                    if (!open_uris.contains(extra.uri))
                        for (const auto& macro : extra.index_ref().macros)
                            macros_by_need->push_back(&macro);
            }
            return *macros_by_need;
        };
        // Whether a macro call around @p name could make it a member of something.
        std::unordered_map<std::string, bool> plain_macros;
        const auto in_plain_macros = [&](std::string_view text, const WrittenName& name) {
            return std::all_of(name.macro_calls.begin(), name.macro_calls.end(), [&](size_t tick) {
                auto end = tick + 1;
                while (end < text.size() && syntax_fragment_edge_is_wordlike(text[end]))
                    ++end;
                const std::string macro(text.substr(tick + 1, end - tick - 1));
                const auto [it, added] = plain_macros.try_emplace(macro, false);
                if (added)
                    it->second = macro_keeps_arguments(all_macros(), macro);
                return it->second;
            });
        };
        // Whether nothing but the target can be meant by its bare name where its
        // package is visible, unless that file declares the name: no other
        // package has it, and no class, which another could inherit it from.
        std::optional<bool> only_in_package;
        const auto only_target_visible = [&] {
            if (!only_in_package)
                only_in_package = !any_index([&](const SyntaxIndex& index) {
                    const auto named = [&](const auto& members) {
                        return std::any_of(members.begin(), members.end(),
                                           [&](const auto& m) { return m.name == target->name; });
                    };
                    const auto in_class = [&](const std::string& scope) {
                        return !scope.empty() && !index.package_symbols.contains(scope);
                    };
                    return std::any_of(index.package_symbols.begin(), index.package_symbols.end(),
                                       [&](const auto& package) {
                                           return package.first != target_package &&
                                                  std::find(package.second.begin(),
                                                            package.second.end(),
                                                            target->name) != package.second.end();
                                       }) ||
                           std::any_of(index.classes.begin(), index.classes.end(),
                                       [&](const ClassEntry& cls) {
                                           return named(cls.fields) || named(cls.methods) ||
                                                  named(cls.params) ||
                                                  (cls.name == target->name &&
                                                   in_class(cls.parent_scope));
                                       }) ||
                           std::any_of(index.typedefs.begin(), index.typedefs.end(),
                                       [&](const TypedefEntry& td) {
                                           return (td.name == target->name ||
                                                   named(td.enum_members)) &&
                                                  in_class(td.parent_scope);
                                       }) ||
                           std::any_of(index.values.begin(), index.values.end(),
                                       [&](const ValueEntry& value) {
                                           return value.name == target->name &&
                                                  index.class_by_name.contains(value.parent_scope);
                                       });
                });
            return *only_in_package;
        };
        // And nothing else in the project is called so, which a macro could make
        // of an argument.
        std::optional<bool> only_one;
        const auto only_target_named = [&] {
            if (!only_one)
                only_one =
                    only_target_visible() && !any_index([&](const SyntaxIndex& index) {
                        const auto named = [&](const auto& member) {
                            return member.name == target->name;
                        };
                        return std::any_of(index.values.begin(), index.values.end(),
                                           [&](const ValueEntry& value) {
                                               return named(value) &&
                                                      value.parent_scope != target_package;
                                           }) ||
                               std::any_of(index.typedefs.begin(), index.typedefs.end(),
                                           [&](const TypedefEntry& td) {
                                               return std::any_of(td.fields.begin(),
                                                                  td.fields.end(), named);
                                           }) ||
                               std::any_of(index.modules.begin(), index.modules.end(),
                                           [&](const ModuleEntry& module) {
                                               return std::any_of(module.ports.begin(),
                                                                  module.ports.end(), named);
                                           });
                    });
            return *only_one;
        };
        // Whether what is called @p receiver can be of the target's class or of
        // one that extends it, wherever in the project it is declared.  A variable
        // of a subroutine is not in the index: its file writes the class then.
        std::unordered_map<std::string, bool> receivers;
        const auto may_be_of_target = [&](const std::string& receiver) {
            const auto [it, added] = receivers.try_emplace(receiver, false);
            if (!added)
                return it->second;
            bool declared = false;
            // A type nothing declares may be a parameter, given the target's class.
            const std::function<bool(const std::string&, int)> may_be = [&](const std::string& type,
                                                                            int depth) {
                if (depth > 8 || names_target_class(type))
                    return true;
                const std::string base(base_type_identifier(type));
                static constexpr std::string_view kBuiltIn[] = {
                    "bit",     "logic",    "reg",    "int",   "integer",  "byte",      "shortint",
                    "longint", "time",     "real",   "event", "string",   "shortreal", "realtime",
                    "chandle", "process",  "signed", "wire",  "unsigned", "semaphore", "mailbox"};
                if (std::ranges::find(kBuiltIn, base) != std::end(kBuiltIn))
                    return false;
                if (type.starts_with("virtual "))
                    return false;
                bool found = false;
                for (const auto& each : hierarchy_shards) {
                    if (each.index->class_by_name.contains(base) ||
                        each.index->interface_names.contains(base))
                        found = true;
                    if (each.index->typedef_by_name.contains(base))
                        for (const auto& td : each.index->typedefs)
                            if (td.name == base) {
                                found = true;
                                if (!td.is_struct && !td.is_enum &&
                                    (td.resolved == base || may_be(td.resolved, depth + 1)))
                                    return true;
                            }
                    for (const auto& cls : each.index->classes)
                        for (const auto& param : cls.params)
                            if (param.name == base)
                                return true;
                }
                return !found;
            };
            const auto look = [&](const std::string& type) {
                declared = true;
                it->second = it->second || may_be(type, 0);
            };
            for (const auto& each : hierarchy_shards) {
                for (const auto& cls : each.index->classes) {
                    for (const auto& field : cls.fields)
                        if (!it->second && field.name == receiver)
                            look(field.type);
                    for (const auto& method : cls.methods)
                        if (method.name == receiver)
                            it->second = true; // `f.x` of what it returns
                }
                for (const auto& value : each.index->values)
                    if (!it->second && value.name == receiver) {
                        if (value.kind == "function")
                            it->second = true;
                        else if (value.kind != "task" && value.kind != "clocking" &&
                                 value.kind != "clockvar")
                            look(value.type);
                    }
                if (it->second)
                    return true;
            }
            // Of a library that is not in the filelist.
            if (!declared && method_target)
                it->second = true;
            return it->second;
        };
        // Whether @p text writes the name of something that can be of it.
        const auto names_object_of_target = [&](std::string_view text) {
            for (size_t at = 0; at < text.size();) {
                const auto start = at;
                while (at < text.size() && syntax_fragment_edge_is_wordlike(text[at]))
                    ++at;
                if (at == start)
                    ++at;
                else if (!std::isdigit(static_cast<unsigned char>(text[start])) &&
                         may_be_of_target(std::string(text.substr(start, at - start))))
                    return true;
            }
            return false;
        };
        std::unordered_map<std::string, bool> macros_of_target;
        const std::function<bool(const std::string&)> macro_names_object_of_target =
            [&](const std::string& macro) {
                const auto [it, added] = macros_of_target.try_emplace(macro, false);
                if (!added)
                    return it->second;
                bool declared = false, names = false;
                for (const auto* entry : all_macros()) {
                    if (names || entry->name != macro)
                        continue;
                    declared = true;
                    names = names_object_of_target(entry->body);
                    for (auto at = entry->body.find('`'); !names && at != std::string::npos;
                         at = entry->body.find('`', at + 1)) {
                        auto end = at + 1;
                        while (end < entry->body.size() &&
                               syntax_fragment_edge_is_wordlike(entry->body[end]))
                            ++end;
                        names = end > at + 1 &&
                                macro_names_object_of_target(entry->body.substr(at + 1, end - at - 1));
                    }
                }
                // Built-in directives and macros nobody defined say nothing.
                return macros_of_target[macro] = names || !declared;
            };
        // Whether the member of the target's name that an object of a type has is
        // the target: nothing when the index cannot tell.
        struct NamedTypes {
            std::unordered_map<std::string, std::vector<std::pair<const ClassEntry*, std::string>>>
                classes; ///< and the file each is in
            std::unordered_map<std::string, std::vector<const TypedefEntry*>> typedefs;
            std::unordered_set<std::string> parameters;
            std::unordered_set<std::string> packages;
        };
        std::optional<NamedTypes> named_types;
        const auto types_of_project = [&]() -> const NamedTypes& {
            if (!named_types) {
                named_types.emplace();
                for (const auto& each : hierarchy_shards) {
                    for (const auto& cls : each.index->classes) {
                        auto in = each.index->source_uri(cls.file_id);
                        auto& known = named_types->classes[cls.name];
                        if (in.empty())
                            in = *each.uri;
                        // The shard of a package has its headers' classes again.
                        if (std::none_of(known.begin(), known.end(), [&](const auto& other) {
                                return other.second == in && other.first->line == cls.line &&
                                       other.first->fields.size() == cls.fields.size() &&
                                       other.first->methods.size() == cls.methods.size();
                            }))
                            known.emplace_back(&cls, std::move(in));
                        for (const auto& param : cls.params)
                            named_types->parameters.insert(param.name);
                    }
                    for (const auto& td : each.index->typedefs)
                        named_types->typedefs[td.name].push_back(&td);
                    for (const auto& package : each.index->package_symbols)
                        named_types->packages.insert(package.first);
                }
            }
            return *named_types;
        };
        // The classes a file specializes with something else than defaults, and
        // what it gives parameter @p at of class @p cls, its @p name.
        std::unordered_map<std::string, std::string> texts_read;
        const auto text_of = [&](const std::string& file) -> const std::string& {
            const auto [it, added] = texts_read.try_emplace(file);
            if (added) {
                if (const auto open = open_state_by_uri.find(file); open != open_state_by_uri.end())
                    it->second = open->second->text;
                else if (auto text = read_file_text_optional(path_from_file_uri(file)))
                    it->second = std::move(*text);
            }
            return it->second;
        };
        // The file whose names are asked about, and its index.
        std::pair<const std::string*, const SyntaxIndex*> asked_about{};
        std::function<bool(const std::string&, const SyntaxIndex&, const std::string&)>
            parameter_is_never_target;
        std::unordered_map<std::string, std::optional<bool>> member_of_types;
        const std::function<std::optional<bool>(const std::string&, const std::string&, int)>
            member_of_type = [&](const std::string& type, const std::string& of,
                                 int depth) -> std::optional<bool> {
            const std::string base(base_type_identifier(type));
            if (base.empty() || depth > 16)
                return std::nullopt;
            if (type.starts_with("virtual ") || is_built_in_type(base))
                return false;
            const auto& project = types_of_project();
            if (project.parameters.contains(base)) // `T item;` in `class C #(type T)`
                return rename && depth == 0 && asked_about.first &&
                               parameter_is_never_target(*asked_about.first, *asked_about.second,
                                                         base)
                           ? std::optional<bool>(false)
                           : std::nullopt;
            const auto [it, added] = member_of_types.try_emplace(of + "::" + base);
            if (!added)
                return it->second; // itself, when a class is its own base
            std::optional<bool> answer;
            bool first = true, unsure = false;
            const auto add = [&](std::optional<bool> one) {
                unsure = unsure || !one || (!first && one != answer);
                answer = one;
                first = false;
            };
            if (const auto classes = project.classes.find(base);
                !unsure && classes != project.classes.end())
                for (const auto& [cls, in] : classes->second) {
                    bool declared = false;
                    const auto look = [&](const auto& members) {
                        for (const auto& member : members)
                            if (!declared && member.name == target->name) {
                                declared = true;
                                add(proven.contains({in, to_lsp_line(member.line), member.col}));
                            }
                    };
                    look(cls->methods);
                    look(cls->fields);
                    if (!declared)
                        // Nothing leads from it to the target's class.
                        add(cls->base_class.empty()
                                ? std::optional<bool>(false)
                                : member_of_type(cls->base_class, {}, depth + 1));
                    if (unsure)
                        break;
                }
            if (const auto typedefs = project.typedefs.find(base);
                !unsure && typedefs != project.typedefs.end()) {
                // `C::type_id` is the one that C declares.
                const auto in_that_class = [&](const TypedefEntry* td) {
                    return td->parent_scope == of || td->parent_scope.ends_with("::" + of);
                };
                const bool own = !of.empty() && std::any_of(typedefs->second.begin(),
                                                            typedefs->second.end(), in_that_class);
                for (const auto* td : typedefs->second) {
                    if (own && !in_that_class(td))
                        continue;
                    // `typedef class C;`
                    if (!td->is_struct && !td->is_enum &&
                        (td->resolved.empty() || base_type_identifier(td->resolved) == base)) {
                        if (!project.classes.contains(base))
                            unsure = true;
                        continue;
                    }
                    add(td->is_struct || td->is_enum
                            ? std::optional<bool>(false)
                            : member_of_type(td->resolved, {}, depth + 1));
                    if (unsure)
                        break;
                }
            }
            if (first && !unsure)
                for (const auto& each : hierarchy_shards)
                    if (each.index->interface_names.contains(base)) {
                        add(false);
                        break;
                    }
            if (first || unsure)
                answer = std::nullopt;
            // The recursion may have moved it.
            return member_of_types[of + "::" + base] = answer;
        };
        // Whether every class of the project that gives the type parameter @p name
        // of a class of @p file something gives it what has no such member or
        // another one.  Files are read for it, so only a rename asks, which would
        // be refused without it.
        std::unordered_map<std::string, bool> never_target;
        parameter_is_never_target = [&](const std::string& file, const SyntaxIndex& index,
                                        const std::string& name) {
            const auto [it, added] = never_target.try_emplace(file + "\n" + name, true);
            if (!added)
                return it->second;
            const auto answer = [&](bool never) { return never_target[file + "\n" + name] = never; };
            const auto other = [&](const std::string& type, const std::string& in,
                                   const SyntaxIndex& in_index) {
                const auto asked = std::exchange(asked_about, {&in, &in_index});
                // `this_type` is one of the classes of that file.
                bool settled = true;
                bool scoped = false;
                const auto& typedefs = types_of_project().typedefs;
                if (const auto found = typedefs.find(std::string(base_type_identifier(type)));
                    found != typedefs.end())
                    for (const auto& cls : in_index.classes)
                        if (std::ranges::any_of(found->second, [&](const TypedefEntry* td) {
                                return td->parent_scope == cls.name ||
                                       td->parent_scope.ends_with("::" + cls.name);
                            })) {
                            scoped = true;
                            settled = settled && member_of_type(type, cls.name, 0) == false;
                        }
                if (!scoped)
                    settled = member_of_type(type, {}, 0) == false;
                asked_about = asked;
                return settled;
            };
            bool found = false;
            for (const auto& cls : index.classes) {
                const auto param = std::ranges::find(cls.params, name, &ClassParamEntry::name);
                if (param == cls.params.end())
                    continue;
                found = true;
                const auto at = size_t(param - cls.params.begin());
                if (!param->value.empty() && !other(param->value, file, index))
                    return answer(false);
                for (const auto* macro : all_macros())
                    if (writes_whole_name(macro->body, cls.name))
                        return answer(false); // given what the macro is given
                for (const auto& each : hierarchy_shards) {
                    const bool names =
                        std::ranges::any_of(each.index->references, [&](const ReferenceEntry& ref) {
                            return ref.name == cls.name;
                        });
                    if (!names && each.index->lists_unlisted_names &&
                        !std::ranges::binary_search(each.index->unlisted_names, cls.name))
                        continue;
                    const std::string_view text = text_of(*each.uri);
                    for (const auto& use : written_names(text, cls.name)) {
                        auto open = text.find_first_not_of(" \t\r\n", use.offset + cls.name.size());
                        if (open == std::string_view::npos || text[open] != '#')
                            continue; // the defaults
                        open = text.find_first_not_of(" \t\r\n", open + 1);
                        size_t comma = 0;
                        const auto end = open == std::string_view::npos || text[open] != '('
                                             ? std::string_view::npos
                                             : past_closing_parenthesis(text, open, comma);
                        if (end == std::string_view::npos)
                            return answer(false);
                        const auto before = skip_blanks_and_comments_back(text, use.offset);
                        if (text.substr(0, before).ends_with("class"))
                            continue; // its own declaration
                        const auto given =
                            specialization_argument(text.substr(open + 1, end - open - 2), name, at);
                        if (!given.empty() && !other(given, *each.uri, *each.index))
                            return answer(false);
                    }
                }
            }
            return answer(found);
        };
        // The same for what a function called @p name returns, whoever declares it.
        const auto member_of_result = [&](const std::string& name) -> std::optional<bool> {
            std::optional<bool> answer;
            bool first = true;
            const auto add = [&](const std::string& type) {
                const auto one = member_of_type(type, {}, 1);
                const bool same = one && (first || one == answer);
                answer = one;
                first = false;
                return same;
            };
            for (const auto& each : hierarchy_shards) {
                for (const auto& cls : each.index->classes)
                    for (const auto& method : cls.methods)
                        if (method.name == name && !add(method.return_type))
                            return std::nullopt;
                for (const auto& value : each.index->values)
                    if (value.name == name && value.kind == "function" && !add(value.type))
                        return std::nullopt;
            }
            return first ? std::nullopt : answer;
        };
        // `uvm_declare_p_sequencer(C)`: the type a macro called in @p text
        // declares @p name with, if every class of that file calls one.
        const auto declared_by_macro = [&](const std::string& name, std::string_view text,
                                           const SyntaxIndex& own) -> std::optional<std::string> {
            std::set<std::string> types;
            std::set<size_t> looked;
            size_t calls = 0;
            for (const auto* macro : all_macros()) {
                if (!contains_identifier(macro->body, name))
                    continue;
                const auto written = written_types_of(macro->body, name);
                if (written && written->empty())
                    continue;
                const auto call = "`" + macro->name;
                for (auto at = text.find(call); at != std::string_view::npos;
                     at = text.find(call, at + 1)) {
                    const auto past = at + call.size();
                    if (past < text.size() && syntax_fragment_edge_is_wordlike(text[past]))
                        continue;
                    if (!written || written->size() != 1)
                        return std::nullopt;
                    auto type = written->front();
                    if (const auto formal = std::ranges::find(macro->params, type);
                        formal != macro->params.end()) {
                        const auto open =
                            text.find_first_not_of(" \t\r\n", past);
                        size_t comma = 0;
                        const auto end = open == std::string_view::npos || text[open] != '('
                                             ? std::string_view::npos
                                             : past_closing_parenthesis(text, open, comma);
                        if (end == std::string_view::npos)
                            return std::nullopt;
                        type = specialization_argument(text.substr(open + 1, end - open - 2), {},
                                                       size_t(formal - macro->params.begin()));
                    }
                    types.insert(type);
                    // Several shards can have the macro.
                    calls += looked.insert(at).second;
                }
            }
            return types.size() == 1 && !types.begin()->empty() && calls >= own.classes.size()
                       ? std::optional(*types.begin())
                       : std::nullopt;
        };
        // The same for what is called @p receiver in the file with @p text and
        // @p own index: a variable that text declares, a field of its classes
        // and of those they extend, or a package's.  Behind another dot it can be
        // a field of any class.
        const auto of_receiver = [&](const std::string& receiver, std::string_view text,
                                     const SyntaxIndex& own, bool of_object,
                                     const auto& of_type) -> std::optional<bool> {
            const auto& project = types_of_project();
            std::optional<bool> answer;
            bool first = true, unsure = false;
            const auto add = [&](const std::string& type) {
                bool none = false; // not of this type: that has no such member
                const std::optional<bool> one = of_type(type, none);
                if (none)
                    return;
                unsure = unsure || !one || (!first && one != answer);
                answer = one;
                first = false;
            };
            bool any_class = of_object;
            if (!of_object) {
                const auto written = written_types_of(text, receiver);
                if (!written)
                    return std::nullopt;
                for (const auto& type : *written)
                    add(type);
                if (const auto type = declared_by_macro(receiver, text, own)) {
                    add(*type);
                    return unsure ? std::nullopt : answer;
                }
                std::unordered_set<std::string> visited;
                std::vector<std::string> todo;
                for (const auto& cls : own.classes)
                    todo.push_back(cls.name);
                while (!todo.empty() && !unsure && !any_class) {
                    const auto name = std::move(todo.back());
                    todo.pop_back();
                    if (!visited.insert(name).second)
                        continue;
                    const auto classes = project.classes.find(name);
                    const auto typedefs = project.typedefs.find(name);
                    if (project.parameters.contains(name) ||
                        (classes == project.classes.end() && typedefs == project.typedefs.end())) {
                        any_class = true; // which it extends is not known
                        break;
                    }
                    if (classes != project.classes.end())
                        for (const auto& [cls, in] : classes->second) {
                            for (const auto& field : cls->fields)
                                if (field.name == receiver)
                                    add(field.type);
                            for (const auto& method : cls->methods)
                                unsure = unsure || method.name == receiver;
                            if (!cls->base_class.empty())
                                todo.emplace_back(base_type_identifier(cls->base_class));
                        }
                    if (typedefs != project.typedefs.end())
                        for (const auto* td : typedefs->second)
                            todo.emplace_back(base_type_identifier(td->resolved));
                }
            }
            if (any_class && !unsure)
                for (const auto& each : hierarchy_shards) {
                    for (const auto& cls : each.index->classes) {
                        for (const auto& field : cls.fields)
                            if (field.name == receiver)
                                add(field.type);
                        for (const auto& method : cls.methods)
                            unsure = unsure || method.name == receiver;
                    }
                    for (const auto& td : each.index->typedefs)
                        for (const auto& field : td.fields)
                            if (field.name == receiver)
                                add(field.type);
                    if (unsure)
                        break;
                }
            for (const auto& each : hierarchy_shards)
                for (const auto& value : each.index->values) {
                    if (unsure)
                        return std::nullopt;
                    if (value.name != receiver)
                        continue;
                    if (value.kind == "function")
                        unsure = true;
                    else if (value.kind != "task" && value.kind != "clocking" &&
                             value.kind != "clockvar")
                        add(value.type);
                }
            return unsure || first ? std::nullopt : answer;
        };
        const auto member_of_receiver = [&](const std::string& receiver, std::string_view text,
                                            const SyntaxIndex& own, bool of_object) {
            return of_receiver(receiver, text, own, of_object, [&](const std::string& type, bool&) {
                return member_of_type(type, {}, 0);
            });
        };
        // The same for what @p path, fields and functions, leads to from an object
        // of @p type.  Another class of that name that has no such member, nor
        // inherits one, is not the one meant: @p none says that all are so.
        const std::function<std::optional<bool>(const std::string&, std::span<const std::string>,
                                                int, bool&)>
            member_through = [&](const std::string& type, std::span<const std::string> path,
                                 int depth, bool& none) -> std::optional<bool> {
            none = false;
            if (path.empty())
                return member_of_type(type, {}, 1);
            const auto& project = types_of_project();
            const std::string base(base_type_identifier(type));
            if (is_built_in_type(base) && !type.starts_with("virtual ")) {
                none = true;
                return std::nullopt;
            }
            const auto classes = project.classes.find(base);
            const auto typedefs = project.typedefs.find(base);
            if (depth > 16 || project.parameters.contains(base) ||
                (classes == project.classes.end() && typedefs == project.typedefs.end()))
                return std::nullopt;
            std::optional<bool> answer;
            if (typedefs != project.typedefs.end())
                for (const auto* td : typedefs->second) {
                    bool lacks = td->is_enum;
                    std::optional<bool> one;
                    if (td->is_struct) {
                        const auto field =
                            std::ranges::find(td->fields, path.front(), &FieldEntry::name);
                        lacks = field == td->fields.end();
                        if (!lacks)
                            one = member_through(field->type, path.subspan(1), depth + 1, lacks);
                    } else if (!lacks) {
                        // `typedef class C;` is C's own.
                        if ((td->resolved.empty() || base_type_identifier(td->resolved) == base) &&
                            classes != project.classes.end())
                            continue;
                        one = member_through(td->resolved, path, depth + 1, lacks);
                    }
                    if (lacks)
                        continue;
                    if (!one || (answer && one != answer))
                        return std::nullopt;
                    answer = one;
                }
            static const std::vector<std::pair<const ClassEntry*, std::string>> kNoClasses;
            for (const auto& [cls, in] :
                 classes == project.classes.end() ? kNoClasses : classes->second) {
                const auto field = std::ranges::find(cls->fields, path.front(), &FieldEntry::name);
                const auto method =
                    std::ranges::find(cls->methods, path.front(), &MethodEntry::name);
                bool lacks = false;
                std::optional<bool> one;
                if (field != cls->fields.end())
                    one = member_through(field->type, path.subspan(1), depth + 1, lacks);
                else if (method != cls->methods.end())
                    one = member_through(method->return_type, path.subspan(1), depth + 1, lacks);
                else if (cls->base_class.empty())
                    lacks = true;
                else
                    one = member_through(cls->base_class, path, depth + 1, lacks);
                if (lacks)
                    continue;
                if (!one || (answer && one != answer))
                    return std::nullopt;
                answer = one;
            }
            none = !answer;
            return answer;
        };
        std::map<std::tuple<std::string, std::string, bool>, std::optional<bool>> of_receivers;
        // The places that a file's text and the index settle: most of them, and
        // what is left is what a parse is worth.
        const auto settle_by_text = [&](const std::string& file, const std::string& text,
                                       const std::vector<WrittenName>& names,
                                       const std::string& index_of) {
            const auto questions = open_questions.find(file);
            if (questions == open_questions.end() ||
                std::all_of(questions->second.begin(), questions->second.end(),
                            [](const auto& question) { return question.second; }))
                return;
            // A macro's own text, listed where the macro is used.
            for (auto& [at, known] : questions->second)
                known = known || (!std::ranges::binary_search(names, at, {}, &WrittenName::at) &&
                                  std::string_view(text).substr(
                                      lsp_position_to_byte_offset(text, at.first, at.second),
                                      target->name.size()) != target->name);
            const SyntaxIndex* shard = nullptr;
            if (const auto open = open_state_by_uri.find(index_of); open != open_state_by_uri.end())
                shard = &get_dynamic_index(*open->second);
            else if (const auto extra =
                         std::find_if(extra_idx->begin(), extra_idx->end(),
                                      [&](const auto& each) { return each.uri == index_of; });
                     extra != extra_idx->end())
                shard = &extra->index_ref();
            // A piece `include`d in a class does not say which.
            if (!shard || (shard->classes.empty() && shard->modules.empty() &&
                           shard->package_symbols.empty()))
                return;
            const auto& own = *shard;
            asked_about = {&index_of, shard};
            const bool member =
                !in_class_fragment &&
                (method_target || target_symbol_debug.starts_with("class_field::"));
            // Bare, a member is only written in its class and those that extend it.
            const bool in_its_class =
                !member || names_target_class(text) ||
                std::any_of(own.classes.begin(), own.classes.end(), [&](const ClassEntry& cls) {
                    return target_class_names.contains(cls.name);
                });
            // A local of such a type is not in the index.
            const bool own_type_parameters =
                std::any_of(own.classes.begin(), own.classes.end(),
                            [](const ClassEntry& cls) { return !cls.params.empty(); });
            std::optional<bool> only_uses;
            const auto package_item_here = [&] {
                if (!only_uses)
                    only_uses =
                        names_package_item && !target_package.empty() && only_target_visible() &&
                        (own.package_symbols.contains(target_package) ||
                         imports_target_package(own.imports) || included_where_visible(file)) &&
                        std::all_of(names.begin(), names.end(), [&](const WrittenName& name) {
                            const auto offset = name.offset;
                            const auto before = std::string_view(text).substr(
                                0, skip_blanks_and_comments_back(text, offset));
                            return before.ends_with('.') || before.ends_with("::") ||
                                   is_plain_use(text, offset, target->name.size());
                        });
                return *only_uses;
            };
            for (const auto& name : names) {
                const auto question = questions->second.find(name.at);
                if (question == questions->second.end() || question->second)
                    continue;
                const std::tuple at{file, name.at.first, name.at.second};
                const auto offset = name.offset;
                const auto before =
                    std::string_view(text).substr(0, skip_blanks_and_comments_back(text, offset));
                const bool scoped = before.ends_with("::");
                const bool dot = before.ends_with('.');
                const auto ids = spelled_as.find(at);
                const auto all_ids = [&](const auto& test) {
                    return ids != spelled_as.end() &&
                           std::all_of(ids->second.begin(), ids->second.end(), test);
                };
                std::optional<bool> is;
                if (names_package_item && dot) {
                    is = false; // an argument, a port or a member
                } else if (member && !dot && !scoped && !name.in_with &&
                           !override_by_name.contains(at) && in_plain_macros(text, name)) {
                    if (!in_its_class || all_ids([](std::string_view id) {
                            return id.starts_with("module_signal::") &&
                                   id.find('.') != std::string_view::npos; // a local variable
                        }))
                        is = false;
                } else if (member && !dot && !scoped && !name.in_with && !in_its_class &&
                           !override_by_name.contains(at) && !own.classes.empty() &&
                           std::all_of(own.classes.begin(), own.classes.end(),
                                       [&](const ClassEntry& cls) {
                                           return member_of_type(cls.name, {}, 0) == false;
                                       })) {
                    is = false; // `uvm_info("", $sformatf("%p", cfg), UVM_LOW)`: its own
                } else if (member && !method_target && !dot && !scoped && name.in_with &&
                           !in_its_class && !own_type_parameters &&
                           !override_by_name.contains(at)) {
                    // `obj.randomize() with { cfg == 1; }`: of an object that is not
                    // of the target's class, or else of this one.
                    const auto statement = text.rfind(';', name.with_at) + 1;
                    if (std::all_of(name.macro_calls.begin(), name.macro_calls.end(),
                                    [&](size_t tick) {
                                        size_t comma = 0;
                                        const auto open = text.find('(', tick);
                                        const auto close =
                                            past_closing_parenthesis(text, open, comma);
                                        return !names_object_of_target(
                                                   std::string_view(text).substr(open, close - open)) &&
                                               !macro_names_object_of_target(
                                                   std::string(base_type_identifier(
                                                       std::string_view(text).substr(tick + 1))));
                                    }) &&
                        (name.with_at == 0 || statement > name.with_at ||
                         !names_object_of_target(std::string_view(text).substr(
                             statement, name.with_at - statement))))
                        is = false;
                } else if (member && dot && !name.in_with && !override_by_name.contains(at) &&
                           in_plain_macros(text, name)) {
                    auto end = skip_blanks_and_comments_back(text, before.size() - 1);
                    if (end > 0 && text[end - 1] == ')') {
                        // `agent.get_config().get_width()`
                        const auto call = word_before_parentheses(text, end);
                        if (!call.empty())
                            is = member_of_result(std::string(call));
                    } else if (skip_select_backward(text, end)) {
                        auto start = end;
                        while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
                            --start;
                        const auto receiver = text.substr(start, end - start);
                        if (receiver == "this" || receiver == "super") {
                            if (!in_its_class)
                                is = false;
                        } else if (!receiver.empty()) {
                            const auto left = std::string_view(text).substr(
                                0, skip_blanks_and_comments_back(text, start));
                            const bool of_object = left.ends_with('.');
                            const auto [known, added] =
                                of_receivers.try_emplace({file, receiver, of_object});
                            if (added && !left.ends_with(':') && !left.ends_with('`'))
                                known->second = member_of_receiver(receiver, text, own, of_object);
                            is = known->second;
                            // `list.size()` is the list's, whatever is in it.
                            if (is && *is && method_target && end + 1 == before.size() &&
                                is_builtin_method_name(target->name))
                                is.reset();
                            // `T list[$];`, `typedef T list_t[$]; list_t list;`
                            if (!is && method_target && !of_object && end + 1 == before.size() &&
                                is_builtin_method_name(target->name)) {
                                bool arrays = false;
                                const auto types = written_types_of(text, receiver, &arrays);
                                if (types && !types->empty() &&
                                    (arrays ||
                                     std::ranges::all_of(*types, [&](const std::string& type) {
                                         return is_array_typedef(text, type);
                                     })))
                                    is = false;
                            }
                            if (!is && !in_its_class && !own_type_parameters &&
                                !may_be_of_target(receiver))
                                is = false;
                        }
                    }
                    // Members of that name differ: `mon.config.get_txn()` is the one
                    // of the class `mon` is of.
                    if (!is)
                        if (auto path = object_path_before(text, before.size() - 1);
                            path.size() > 1) {
                            std::vector<std::string> steps;
                            for (const auto& step : std::span(path).subspan(1))
                                steps.emplace_back(step.name);
                            is = of_receiver(std::string(path.front().name), text, own, false,
                                             [&](const std::string& type, bool& none) {
                                                 return member_through(type, steps, 0, none);
                                             });
                            if (is && *is && method_target && !path.back().selected &&
                                is_builtin_method_name(target->name))
                                is.reset();
                        }
                } else if (member && scoped && !name.in_with && !override_by_name.contains(at) &&
                           in_plain_macros(text, name)) {
                    // `C::m()`, `C #(T)::m()`, `C::type_id::m()`
                    const auto word_before = [&](size_t end) {
                        auto start = end;
                        while (start > 0 && syntax_fragment_edge_is_wordlike(text[start - 1]))
                            --start;
                        return start;
                    };
                    const auto past_parameters = [&](size_t end) {
                        end = skip_blanks_and_comments_back(text, end);
                        if (end == 0 || text[end - 1] != ')')
                            return end;
                        int depth = 0;
                        while (end > 0) {
                            --end;
                            depth += text[end] == ')' ? 1 : text[end] == '(' ? -1 : 0;
                            if (depth == 0)
                                break;
                        }
                        end = skip_blanks_and_comments_back(text, end);
                        return end > 0 && text[end - 1] == '#'
                                   ? skip_blanks_and_comments_back(text, end - 1)
                                   : 0;
                    };
                    const auto end = past_parameters(before.size() - 2);
                    const auto start = word_before(end);
                    const auto left = skip_blanks_and_comments_back(text, start);
                    std::string outer;
                    if (std::string_view(text).substr(0, left).ends_with("::")) {
                        const auto outer_end = past_parameters(left - 2);
                        const auto outer_start = word_before(outer_end);
                        outer = text.substr(outer_start, outer_end - outer_start);
                    }
                    if (start < end)
                        is = member_of_type(text.substr(start, end - start), outer, 0);
                } else if (names_package_item && scoped && name.macro_calls.empty() &&
                           before.size() > target_package.size() + 2 &&
                           !target_package.empty() &&
                           before.substr(0, before.size() - 2).ends_with(target_package)) {
                    const auto left = before.substr(0, before.size() - 2 - target_package.size());
                    if (!syntax_fragment_edge_is_wordlike(left.back()) && !left.ends_with(':') &&
                        !left.ends_with('.') && !left.ends_with('`') &&
                        !types_of_project().classes.contains(target_package))
                        is = true;
                } else if (names_package_item && !dot && !scoped &&
                           (all_ids([](std::string_view id) {
                                return id.starts_with("name:") ||
                                       id.starts_with("class_member::");
                            }) ||
                            (ids == spelled_as.end() && !name.macro_calls.empty())) &&
                           package_item_here() &&
                           (in_plain_macros(text, name) || only_target_named())) {
                    is = true;
                }
                if (!is)
                    continue;
                question->second = true;
                if (*is && seen.insert(at).second)
                    result.push_back(Location{file, name.at.first, name.at.second, name.at.first,
                                              name.at.second + lsp_column_width(target->name)});
            }
        };
        // The same for one place of @p text, which is written in or for @p file.
        const auto meaning_by_text = [&](const std::string& file, const std::string& text,
                                         const std::vector<WrittenName>& names,
                                         const std::pair<int, int>& at) {
            const auto apart = file + "#text";
            open_questions[apart] = {{at, false}};
            settle_by_text(apart, text, names, file);
            auto meaning = open_questions[apart].begin()->second ? Meaning::Other : Meaning::Unknown;
            if (seen.erase({apart, at.first, at.second}) > 0) {
                result.pop_back();
                meaning = Meaning::Target;
            }
            open_questions.erase(apart);
            return meaning;
        };
        // The index does not list a name in the arguments of a macro it could
        // not expand.  The text shows it.
        std::map<std::string, std::set<size_t>> unread_macro_calls;
        std::set<std::tuple<std::string, int, int>> in_constraint;
        std::set<std::tuple<std::string, int, int>> in_macro_call;
        {
            std::map<std::string, std::set<std::pair<int, int>>> listed;
            // Files whose shard says that they do not write the name.
            std::unordered_set<std::string> without_name;
            const auto list = [&](const std::string& file, const SyntaxIndex& index) {
                listed[file];
                for (const auto& ref : index.references)
                    if (ref.name == target->name) {
                        const auto actual = index.source_uri(ref.file_id);
                        listed[actual.empty() ? file : actual].emplace(to_lsp_line(ref.line),
                                                                       ref.col);
                    }
            };
            for (const auto& [file, open] : open_states)
                if (open && open->tree)
                    list(file, get_dynamic_index(*open));
            for (const auto& extra : *extra_idx)
                if (!open_uris.contains(extra.uri)) {
                    const auto& index = extra.index_ref();
                    list(extra.uri, index);
                    if (index.lists_unlisted_names &&
                        !std::ranges::binary_search(index.unlisted_names, target->name))
                        without_name.insert(extra.uri);
                }
            for (const auto& [file, positions] : listed) {
                const auto path = path_from_file_uri(file);
                if (((!ask_all || local_target) && file != target_def->uri) ||
                    !file_can_mean_target(path) ||
                    (positions.empty() && without_name.contains(file)))
                    continue;
                const auto open = open_state_by_uri.find(file);
                const auto text = open != open_state_by_uri.end()
                                      ? std::optional<std::string>(open->second->text)
                                      : read_file_text_optional(path);
                if (!text)
                    continue;
                // Another file can only name an argument as `.a(1)`.
                if (target_subroutine && file != target_def->uri)
                    open_questions.erase(file);
                const auto names = written_names(*text, target->name);
                for (const auto& [at, macro_calls, in_with, offset, with_at] : names) {
                    // `DO_CB(cbs, post(1))` that calls `cb.post(1)`: of an object
                    // only the macro names.
                    if (rename && method_target && !unknown_use)
                        for (const auto tick : macro_calls) {
                            auto end = tick + 1;
                            while (end < text->size() &&
                                   syntax_fragment_edge_is_wordlike((*text)[end]))
                                ++end;
                            const auto index = starts_macro_argument(*text, tick, offset);
                            if (index &&
                                macro_calls_argument(
                                    all_macros(), std::string_view(*text).substr(tick + 1, end - tick - 1),
                                    *index))
                                unknown_use = Location{file, at.first, at.second, at.first, at.second};
                        }
                    if (target_subroutine) {
                        const auto dot = dot_before(*text, offset);
                        if (dot.dot && !dot.receiver)
                            open_questions[file][at] = false;
                        else if (file != target_def->uri)
                            continue;
                    }
                    // Another shard may list a name this file's own parse has not.
                    unread_macro_calls[file].insert(macro_calls.begin(), macro_calls.end());
                    if (!macro_calls.empty())
                        in_macro_call.emplace(file, at.first, at.second);
                    if (in_with && class_target && !signal_target && !method_target) {
                        // The index files it under the class around it.
                        open_questions[file][at] = false;
                        in_constraint.emplace(file, at.first, at.second);
                    } else if (!positions.contains(at) &&
                               !seen.contains({file, at.first, at.second})) {
                        open_questions[file].emplace(at, false);
                    }
                }
                settle_by_text(file, *text, names, file);
            }
        }

        const auto field_of_class_around = [&](const DocumentState& doc, const std::string& file,
                                               const std::pair<int, int>& at) {
            const auto& index = get_dynamic_index(doc);
            const ClassEntry* around = nullptr;
            for (const auto& cls : index.classes) {
                const auto uri = index.source_uri(cls.file_id);
                if ((uri.empty() || uri == file) && to_lsp_line(cls.line) <= at.first &&
                    (!around || cls.line > around->line))
                    around = &cls;
            }
            if (!around)
                return Meaning::Unknown;
            if (around->name == class_member_class ||
                class_derives_from(hierarchy_shards, around->name, class_member_class))
                return Meaning::Target;
            return has_member(around->name) ? Meaning::Other : Meaning::Unknown;
        };

        // Like an argument it is no other subroutine's.
        if (target_subroutine || target_symbol_debug.empty() ||
            target_symbol_debug.starts_with("module_signal::"))
            if (const auto declaring = tree_of(target_def->uri); declaring && declaring->tree) {
                const auto lines = local_target || target_subroutine
                                       ? subroutine_lines(*declaring->tree, *target_def)
                                       : std::nullopt;
                if (const auto own = open_questions.find(target_def->uri);
                    lines && own != open_questions.end())
                    std::erase_if(own->second, [&](const auto& question) {
                        const auto [line, col] = question.first;
                        if (lines->first <= line && line <= lines->second)
                            return false;
                        const auto dot = dot_before(
                            declaring->text, lsp_position_to_byte_offset(declaring->text, line, col));
                        return local_target || !dot.dot || dot.receiver;
                    });
            }
        std::vector<std::string> to_read;
        for (const auto& [file, positions] : open_questions)
            if (std::any_of(positions.begin(), positions.end(),
                            [](const auto& position) { return !position.second; }))
                to_read.push_back(file);
        const auto asked_in = [&](const std::string& file) {
            std::vector<std::pair<int, int>> asked;
            for (const auto& [at, known] : open_questions.at(file))
                if (!known)
                    asked.push_back(at);
            return asked;
        };
        for (const auto& [file, positions] : open_questions) {
            const auto asked = asked_in(file);
            if (asked.empty())
                continue;
            const auto by_name = [&](const std::pair<int, int>& at) {
                const auto it = override_by_name.find({file, at.first, at.second});
                return it != override_by_name.end() && it->second;
            };
            const auto add = [&](const std::pair<int, int>& at) {
                if (seen.emplace(file, at.first, at.second).second)
                    result.push_back(Location{file, at.first, at.second, at.first,
                                              at.second + lsp_column_width(target->name)});
            };
            if (rename && unknown_use)
                break; // refused already
            if (!open_state_by_uri.contains(file) && !parsed_states.contains(file))
                parse_ahead(std::span<const std::string>(to_read)
                                .subspan(size_t(std::find(to_read.begin(), to_read.end(), file) -
                                                to_read.begin())),
                            asked_in);
            const auto doc = tree_of(file);
            if (!doc || !doc->tree) {
                for (const auto& at : asked)
                    if (by_name(at))
                        add(at);
                if (!unknown_use)
                    unknown_use = Location{file, asked.front().first, asked.front().second,
                                           asked.front().first, asked.front().second};
                continue;
            }
            auto ready = prepared_queries.extract(file);
            const auto own_queries =
                ready ? std::move(ready.mapped()) : prepared(*doc, file, asked);
            auto& queries = *own_queries;
            // The file with the macro calls nothing expands read as calls of a
            // system task, `$uvm_info(...)`: the same columns, and arguments that
            // are expressions of the scope they are written in.
            std::shared_ptr<const DocumentState> as_calls;
            std::optional<DefinitionTreeQueries> call_queries;
            const auto read_as_calls = [&] {
                if (as_calls || !unread_macro_calls.contains(file))
                    return;
                // An open file was read with the macros of whatever `include`s it.
                const auto alone = open_state_by_uri.contains(file)
                                       ? parse_for_request(file, doc->text)
                                       : doc;
                if (!alone || !alone->tree)
                    return;
                auto text = without_unknown_macros(*alone, unread_macro_calls[file]);
                for (const auto tick : unread_macro_calls[file])
                    if (tick < text.size() && text[tick] == '`')
                        text[tick] = '$';
                as_calls = parse_for_request(file, text);
                if (as_calls && as_calls->tree) {
                    call_queries.emplace(*as_calls, file, method_target);
                    call_queries->want_identifiers = true;
                    call_queries->prefetch(asked);
                }
            };
            // `obj.randomize() with { addr == local::addr; }`: ask what `obj.addr`
            // is, by writing it so.
            struct Rewritten {
                std::map<std::pair<int, int>, std::pair<int, int>> places;
                std::shared_ptr<const DocumentState> state;
                std::optional<DefinitionTreeQueries> queries;
            };
            Rewritten as_members, as_macro_members;
            const auto read_rewritten = [&](Rewritten& rewritten, std::string text) {
                if (rewritten.places.empty())
                    return;
                std::vector<std::pair<int, int>> places;
                for (const auto& [at, place] : rewritten.places)
                    places.push_back(place);
                rewritten.state = parse_for_request(file, text);
                if (rewritten.state && rewritten.state->tree) {
                    rewritten.queries.emplace(*rewritten.state, file, method_target);
                    rewritten.queries->prefetch(places);
                }
            };
            if (std::any_of(asked.begin(), asked.end(), [&](const auto& at) {
                    return in_constraint.contains({file, at.first, at.second});
                })) {
                std::string text;
                size_t copied = 0;
                int line = -1, shift = 0;
                for (const auto& [at, object] : named_objects(*doc, file, target->name)) {
                    if (at.first != line) {
                        line = at.first;
                        shift = 0;
                    }
                    const auto offset = lsp_position_to_byte_offset(doc->text, at.first,
                                                                    at.second - object.length);
                    if (offset < copied)
                        continue;
                    text.append(doc->text, copied, offset - copied);
                    text += object.text;
                    copied = lsp_position_to_byte_offset(doc->text, at.first, at.second);
                    shift += lsp_column_width(object.text) - object.length;
                    as_members.places[at] = {at.first, at.second + shift};
                }
                text.append(doc->text, copied);
                read_rewritten(as_members, std::move(text));
                auto spelled_out =
                    macro_constraints_as_members(doc->text, target->name, as_macro_members.places);
                // An expanded macro's constraints are in the tree.
                std::vector<std::pair<int, int>> places;
                for (const auto& [at, place] : as_macro_members.places)
                    places.push_back(at);
                const auto tokens = identifier_tokens_at(*doc->tree, file, places);
                for (size_t i = 0; i < places.size(); ++i)
                    if (tokens[i] && as_members.places.contains(places[i]))
                        as_macro_members.places.erase(places[i]);
                read_rewritten(as_macro_members, std::move(spelled_out));
            }
            std::optional<std::vector<WrittenName>> written;
            for (const auto& at : asked) {
                bool decided = false;
                for (auto* rewritten : {&as_members, &as_macro_members}) {
                    const auto it = rewritten->places.find(at);
                    if (decided || !rewritten->queries || it == rewritten->places.end())
                        continue;
                    const auto meaning =
                        meaning_of(*rewritten->state, *rewritten->queries, it->second);
                    decided = meaning == Meaning::Target || meaning == Meaning::Other;
                    if (meaning == Meaning::Target) {
                        add(at);
                    } else if (meaning == Meaning::Other) {
                        if (seen.erase({file, at.first, at.second}) > 0)
                            std::erase_if(result, [&](const Location& found) {
                                return found.uri == file && found.line == at.first &&
                                       found.col == at.second;
                            });
                    }
                }
                if (decided)
                    continue;
                // A macro's own text, listed as if it were written in this file.
                if (std::string_view(doc->text)
                        .substr(lsp_position_to_byte_offset(doc->text, at.first, at.second),
                                target->name.size()) != target->name)
                    continue;
                auto meaning = meaning_of(*doc, queries, at);
                if (through_instance.contains({file, at.first, at.second}) &&
                    meaning != Meaning::Target) {
                    // The walk takes the first `u` of the file, whatever module
                    // that is in.
                    const auto path = path_before(
                        doc->text, lsp_position_to_byte_offset(doc->text, at.first, at.second));
                    std::set<std::string_view> modules;
                    for (const auto& instance : get_structural_index(*doc).instances)
                        if (!path.empty() && instance.instance_name == path.back())
                            modules.insert(instance.module_name);
                    if (const auto leads = hierarchical_definition(*doc, file, at.first, at.second);
                        leads && modules.size() < 2)
                        meaning = is_target(*leads) ? Meaning::Target : Meaning::Other;
                }
                // Nothing in the tree is there: switched off, or in a macro's
                // arguments that this parse could not expand either.
                const bool in_tree = queries.in_tree(at);
                // The arguments of a macro this parse does not know are read as
                // whatever can follow it, and can end the class they are in.
                if ((meaning == Meaning::Unresolved || meaning == Meaning::Unknown) && in_tree &&
                    (class_target || in_macro_call.contains({file, at.first, at.second})) &&
                    queries.target_at(at.first, at.second).scope_class.empty()) {
                    read_as_calls();
                    if (call_queries && call_queries->in_tree(at))
                        meaning = meaning_of(*as_calls, *call_queries, at);
                }
                if ((meaning == Meaning::Unresolved || meaning == Meaning::Unknown) && !in_tree) {
                    if (in_disabled_text(*doc,
                                         lsp_position_to_byte_offset(doc->text, at.first, at.second)))
                        continue;
                    read_as_calls();
                    if (call_queries && call_queries->in_tree(at)) {
                        meaning = meaning_of(*as_calls, *call_queries, at);
                    } else {
                        if (class_target && !method_target && !after_dot(*doc, at))
                            // `uvm_field_int(data, UVM_ALL_ON) between the members.
                            meaning = field_of_class_around(*doc, file, at);
                        if (meaning == Meaning::Unresolved)
                            meaning = Meaning::Unknown;
                    }
                }
                // An open file has not been read as text yet.
                if (meaning == Meaning::Unknown) {
                    if (!written)
                        written = written_names(doc->text, target->name);
                    meaning = meaning_by_text(file, doc->text, *written, at);
                }
                // `.clk_i(clk)` this parse could not read: with no dot before it
                // it is no signal of another file's module, but for `bind`.
                if (meaning == Meaning::Unknown && signal_target && !may_share_scope(file) &&
                    written_names(doc->text, "bind").empty()) {
                    const auto dot = dot_before(
                        doc->text, lsp_position_to_byte_offset(doc->text, at.first, at.second));
                    if (!dot.dot && !in_macro_call.contains({file, at.first, at.second}))
                        meaning = Meaning::Other;
                }
                if (meaning == Meaning::Target ||
                    (meaning == Meaning::Unresolved && !target_package.empty() && !class_target &&
                     included_where_visible(file)))
                    add(at);
                else if (meaning == Meaning::Unresolved && in_class_fragment &&
                         file == target_def->uri)
                    add(at);
                else if ((meaning == Meaning::Unknown ||
                          (meaning == Meaning::Unresolved &&
                           through_instance.contains({file, at.first, at.second})) ||
                          (meaning == Meaning::Unresolved && !target_package.empty() &&
                           !class_target)) &&
                         !unknown_use)
                    unknown_use = Location{file, at.first, at.second, at.first, at.second};
                if (meaning != Meaning::Target && meaning != Meaning::Other && by_name(at))
                    add(at);
            }
        }
        for (auto& [file, positions] : elsewhere) {
            if (unknown_use || !rename_refusal->empty())
                break;
            const auto doc = tree_of(file);
            if (!doc || !doc->tree)
                continue;
            std::sort(positions.begin(), positions.end());
            positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
            DefinitionTreeQueries queries(*doc, file, method_target);
            queries.prefetch(positions);
            for (const auto& at : positions)
                if (meaning_of(*doc, queries, at) == Meaning::Target) {
                    *rename_refusal = "`" + target->name + "` is also used in another project, at " +
                                      path_from_file_uri(file) + ":" + std::to_string(at.first + 1) +
                                      "; not renaming it";
                    break;
                }
        }
        if (rename && rename_refusal->empty() && !unknown_use) {
            // A macro whose text writes the name: an edit at its use cannot change
            // that, and other uses of the macro may mean something else.
            std::vector<std::pair<std::string, const SyntaxIndex*>> indexes;
            for (const auto& [file, open] : open_states)
                if (open && open->tree)
                    indexes.emplace_back(file, &get_dynamic_index(*open));
            for (const auto& extra : *extra_idx)
                if (!open_uris.contains(extra.uri))
                    indexes.emplace_back(extra.uri, &extra.index_ref());
            std::unordered_set<std::string> writers;
            std::vector<std::pair<const MacroEntry*, std::vector<std::vector<std::string_view>>>> pasting;
            for (const auto& [file, index] : indexes)
                for (const auto& macro : index->macros) {
                    std::vector<std::vector<std::string_view>> calls;
                    if (macro_may_write(macro, target->name, qualifier_may_mean_target, calls))
                        writers.insert(macro.name);
                    else if (!calls.empty())
                        pasting.emplace_back(&macro, std::move(calls));
                }
            // And the macros that use one of those.
            for (bool grown = !writers.empty(); grown;) {
                grown = false;
                for (const auto& [macro, calls] : pasting)
                    if (!writers.contains(macro->name) &&
                        std::ranges::any_of(calls, [&](const auto& parts) {
                            return std::ranges::any_of(writers, [&](const std::string& name) {
                                return fits_paste(parts, name);
                            });
                        }))
                        grown = writers.insert(macro->name).second;
                for (const auto& [file, index] : indexes)
                    for (const auto& macro : index->macros)
                        if (!writers.contains(macro.name) &&
                            std::any_of(writers.begin(), writers.end(), [&](const std::string& name) {
                                const auto at = macro.body.find("`" + name);
                                return at != std::string::npos &&
                                       (at + name.size() + 1 == macro.body.size() ||
                                        !syntax_fragment_edge_is_wordlike(
                                            macro.body[at + name.size() + 1]));
                            }))
                            grown = writers.insert(macro.name).second;
            }
            std::set<std::string> users;
            const bool elsewhere = class_target || !target_package.empty();
            if (!writers.empty() && !target_symbol_debug.starts_with("macro::"))
                for (const auto& [file, index] : indexes) {
                    if (!file_can_mean_target(path_from_file_uri(file)))
                        continue;
                    for (const auto& ref : index->references)
                        if (ref.symbol_debug.starts_with("macro::") && writers.contains(ref.name)) {
                            auto actual = index->source_uri(ref.file_id);
                            if (actual.empty())
                                actual = file;
                            if (elsewhere || actual == target_def->uri)
                                users.insert(std::move(actual));
                        }
                }
            const std::vector<std::string> user_files(users.begin(), users.end());
            struct SpelledOut {
                ExpandedMacros expanded;
                std::shared_ptr<const DocumentState> state;
            };
            std::vector<SpelledOut> spelled(user_files.size());
            for (size_t i = 0; i < user_files.size(); ++i) {
                const auto& file = user_files[i];
                if (i % workers == 0) {
                    const auto batch = std::span<const std::string>(user_files)
                                           .subspan(i, std::min(workers, user_files.size() - i));
                    parse_ahead(batch, [](const std::string&) {
                        return std::vector<std::pair<int, int>>{};
                    });
                    std::vector<std::shared_ptr<const DocumentState>> docs;
                    for (const auto& each : batch)
                        docs.push_back(tree_of(each));
                    in_parallel(batch.size(), [&](size_t k) {
                        if (!docs[k] || !docs[k]->tree)
                            return;
                        auto& out = spelled[i + k];
                        out.expanded = expand_macros_writing(*docs[k], target->name);
                        if (!out.expanded.names.empty())
                            out.state = make_state(batch[k], out.expanded.text);
                    });
                }
                const auto& expanded = spelled[i].expanded;
                const auto spelled_out = std::move(spelled[i].state);
                if (!spelled_out || !spelled_out->tree)
                    continue;
                std::vector<std::pair<int, int>> asked;
                for (const auto& name : expanded.names)
                    asked.push_back(name.at);
                DefinitionTreeQueries queries(*spelled_out, file, method_target);
                queries.prefetch(asked);
                std::optional<std::vector<WrittenName>> written;
                for (const auto& name : expanded.names) {
                    auto meaning = meaning_of(*spelled_out, queries, name.at);
                    // `m_imp.get(t)` with the macro's argument for `m_imp`.
                    if (meaning == Meaning::Unknown) {
                        if (!written)
                            written = written_names(expanded.text, target->name);
                        meaning = meaning_by_text(file, expanded.text, *written, name.at);
                    }
                    // `inside {supported_isa}` in a file that does not say which
                    // package it sees: refused as a use written there would be.
                    if (meaning != Meaning::Target && !(meaning == Meaning::Unknown && in_class) &&
                        !(meaning == Meaning::Unresolved && !target_package.empty() && !class_target))
                        continue;
                    *rename_refusal = "the macro `" + name.macro + "`, used at " +
                                      path_from_file_uri(file) + ":" +
                                      std::to_string(name.use_line + 1) + ", writes `" + target->name +
                                      "` itself, which a rename cannot change; not renaming it";
                    break;
                }
                if (!rename_refusal->empty())
                    break;
            }
        }
    }
    // The declaration is an occurrence whatever its shard calls it.
    const bool declaration_found = std::any_of(seen.begin(), seen.end(), [&](const auto& at) {
        return std::get<0>(at) == target_def->uri && std::get<1>(at) == target_def->line;
    });
    if (include_declaration && !this_file_only && !result.empty() && !declaration_found &&
        seen.emplace(target_def->uri, target_def->line, target_def->col).second)
        result.push_back(Location{target_def->uri, target_def->line, target_def->col,
                                  target_def->line,
                                  target_def->col + lsp_column_width(target->name)});

    // An ancestor no shard declares (uvm_test with uvm-core not in the
    // filelist) is refused only on evidence: a `super.m()` in the chain shows
    // `m` overrides something there.  A brand-new method in such a class is
    // the chain's own and renames as before.
    // shortcut: an override that never calls super.m() of an unindexed base is
    // still renamed alone; index the base library to close that blind spot.
    if (rename_refusal && rename_refusal->empty() && !override_unseen_base.empty() &&
        override_outside_evidence)
        *rename_refusal = "`" + override_unseen_from + "` extends `" + override_unseen_base +
                          "`, which is not indexed, and a `super." + target->name +
                          "` call shows `" + target->name +
                          "` overrides a method declared there; not renaming it";

    if (rename && rename_refusal->empty() && unknown_use)
        *rename_refusal = "cannot tell whose `" + target->name + "` is used at " +
                          path_from_file_uri(unknown_use->uri) + ":" +
                          std::to_string(unknown_use->line + 1) +
                          "; not renaming it, because that use may have to change too";
    if (rename && rename_refusal->empty() && parse_limit_hit)
        *rename_refusal = "too many files use the name `" + target->name +
                          "` to check them all; not renaming it";

    std::sort(result.begin(), result.end(), [](const Location& a, const Location& b) {
        return std::tie(a.uri, a.line, a.col) < std::tie(b.uri, b.line, b.col);
    });
    return result;
}

std::vector<Location> Analyzer::rename_locations(const std::string& uri, int line, int col,
                                                 std::string& refusal) const {
    // An answer from before a file was parsed again, by the indexing of what
    // `include`s it, is asked for again.
    for (int attempt = 0; attempt < 5; ++attempt) {
        bool changed = false;
        auto locations = rename_locations_now(uri, line, col, refusal, changed);
        if (!changed)
            return locations;
        refusal.clear();
        if (!wait_until_read(uri))
            break;
    }
    refusal = "the project is still being read; try the rename again in a moment";
    return {};
}

std::vector<Location> Analyzer::rename_locations_now(const std::string& uri, int line, int col,
                                                     std::string& refusal, bool& changed) const {
    const auto state = get_state(uri);
    changed = state && !state->tree && !parse_failed(uri);
    const auto name = state ? identifier_in_state(*state, uri, line, col) : std::nullopt;
    if (!name)
        return {};
    const auto extra = extra_index_snapshot_ptr();
    const auto open_now = [&] {
        std::map<std::string, std::shared_ptr<const DocumentState>> open;
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [open_uri, open_state] : docs_)
            open.emplace(open_uri, open_state);
        return open;
    };
    const auto open = open_now();
    const auto same_open = [&](const auto& states) {
        return states.size() == open.size() &&
               std::all_of(states.begin(), states.end(), [&](const auto& entry) {
                   const auto it = open.find(entry.first);
                   return it != open.end() && it->second && it->second == entry.second.lock();
               });
    };
    {
        std::lock_guard<std::mutex> lock(last_rename_mutex_);
        if (last_rename_.uri == uri && last_rename_.line == name->line &&
            last_rename_.col == name->col && last_rename_.extra.lock() == extra &&
            Clock::now() - last_rename_.at < std::chrono::seconds(30) &&
            same_open(last_rename_.open)) {
            refusal = last_rename_.refusal;
            return last_rename_.locations;
        }
    }
    auto locations = find_references(uri, line, col, true, false, &refusal);
    if (open_now() != open || extra_index_snapshot_ptr() != extra) {
        changed = true;
        return {};
    }
    LastRename last{.uri = uri,
                    .line = name->line,
                    .col = name->col,
                    .open = {},
                    .extra = extra,
                    .at = Clock::now(),
                    .locations = locations,
                    .refusal = refusal};
    for (const auto& [open_uri, open_state] : open)
        last.open.emplace(open_uri, open_state);
    std::lock_guard<std::mutex> lock(last_rename_mutex_);
    last_rename_ = std::move(last);
    return locations;
}

void Analyzer::set_project_index_publish_debounce_ms(int debounce_ms) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    background_publish_debounce_ms_ = std::max(0, debounce_ms);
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
    auto explicit_files = std::make_shared<std::unordered_set<std::string>>();
    for (auto& project : inputs)
        for (auto& file : project.files) {
            file = normalize_filesystem_path(file).string();
            explicit_files->insert(file);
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
    clear_extra_cache_locked();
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
    clear_extra_cache_locked();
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
    clear_extra_cache_locked();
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

    clear_extra_cache_locked();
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
        if (!index_cache_storage_ || generation != background_generation_ ||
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

void Analyzer::reserve_shard_writes(size_t count) const {
    if (count == 0)
        return;
    // Called with map_mutex_ held, which fixes the lock order against
    // index_cache_writer_loop(): map_mutex_ first, then this one.
    std::lock_guard<std::mutex> lock(index_cache_write_mutex_);
    index_cache_writes_reserved_ += count;
}

bool Analyzer::shard_writes_need_inline_drain() const {
    // On a one-CPU slice there is no other core to move the write to, and a
    // second runnable thread only adds context switches and holds the shard
    // alive while it queues.  Measured on a 5953-shard project: handing writes
    // to a thread is 25% off a cold start with every CPU available and 19%
    // *onto* it with one, and one is the slice a batch-scheduled node grants.
    // So the writer exists exactly when there is somewhere for it to run.
    static const bool use_writer_thread = available_cpu_count() > 1;
    return !use_writer_thread;
}

void Analyzer::drain_shard_writes_inline() const {
    for (;;) {
        PendingShardWrite write;
        {
            std::lock_guard<std::mutex> lock(index_cache_write_mutex_);
            if (index_cache_write_queue_.empty())
                return;
            write = std::move(index_cache_write_queue_.front());
            index_cache_write_queue_.pop_front();
            index_cache_writing_ = true;
        }
        perform_shard_write(std::move(write));
    }
}

void Analyzer::perform_shard_write(PendingShardWrite write) const {
    // A generation bump means the config moved, so this shard would be
    // keyed on defines that are no longer current.  Dropping it costs one
    // reparse next launch; writing it would serve the wrong index.
    bool current_generation = false;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        current_generation = write.generation == background_generation_;
    }

    // `index_cache_writing_` is set, and wait_for_index_cache_writes_idle()
    // waits on it, so anything thrown here would park that caller forever --
    // after taking the process down, since both callers are thread functions
    // (on a one-CPU slice this runs on the indexing worker).  A write that
    // fails is a cache miss next launch, which is what a cache that cannot be
    // written has always meant.
    try {
        if (current_generation) {
            if (write.index)
                store_shard_in_cache(write.uri, *write.index, write.include_resolutions,
                                     write.extra_dependency_uris, write.stands_alone, write.role,
                                     write.config_uri);
            if (write.prune_only)
                prune_cache_once_per_generation(write.generation, write.live_uris);
        }
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] index cache write failed: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[lazyverilog] index cache write failed\n";
    }

    // Drop the shard before reporting idle.  Destroyed on return instead, it
    // outlived wait_for_index_cache_writes_idle(), so a caller could still see
    // a replaced shard alive after the wait.
    write = PendingShardWrite{};
    std::lock_guard<std::mutex> lock(index_cache_write_mutex_);
    index_cache_writing_ = false;
    index_cache_write_cv_.notify_all();
}

void Analyzer::queue_shard_write(PendingShardWrite write) const {
    std::lock_guard<std::mutex> lock(index_cache_write_mutex_);
    // Reservation to queue entry in one step: the wait counts both, so the
    // write is never invisible to it.
    if (index_cache_writes_reserved_ > 0)
        --index_cache_writes_reserved_;
    if (index_cache_writer_stop_) {
        index_cache_write_cv_.notify_all();
        return;
    }
    // The queue is the same either way; what differs is who empties it.  With a
    // core to spare a thread takes it; on a one-CPU slice it is drained inline
    // once the burst has published its index -- see drain_shard_writes_inline().
    //
    // The one-CPU case used to write here, on the indexing worker, which put
    // serialization and a write() in the middle of the parse loop the user is
    // waiting on: measured at +21 to +28% on a cold launch against the same
    // build with the cache off.  The work is identical on one core; what
    // changes is that it happens after the index is usable rather than before.
    //
    // Queueing it costs no memory worth counting: the SyntaxIndex held here is
    // the same object extra_cache_ already points at.
    if (!shard_writes_need_inline_drain() && !index_cache_writer_.joinable()) {
        index_cache_writer_ = std::thread([this] {
            // Same courtesy the index workers extend: a cache write is the
            // least urgent thing this process does.
            apply_background_thread_nice(10);
            index_cache_writer_loop();
        });
    }
    index_cache_write_queue_.push_back(std::move(write));
    index_cache_write_cv_.notify_all();
}

void Analyzer::index_cache_writer_loop() const {
    for (;;) {
        PendingShardWrite write;
        {
            std::unique_lock<std::mutex> lock(index_cache_write_mutex_);
            index_cache_write_cv_.wait(lock, [&] {
                return index_cache_writer_stop_ || !index_cache_write_queue_.empty();
            });
            if (index_cache_writer_stop_ && index_cache_write_queue_.empty())
                return;
            write = std::move(index_cache_write_queue_.front());
            index_cache_write_queue_.pop_front();
            index_cache_writing_ = true;
        }
        perform_shard_write(std::move(write));
    }
}

void Analyzer::wait_for_index_cache_writes_idle() const {
    const bool inline_drain = shard_writes_need_inline_drain();

    std::unique_lock<std::mutex> lock(index_cache_write_mutex_);
    while (true) {
        index_cache_write_cv_.wait(lock, [&] {
            if (index_cache_writes_reserved_ == 0 && index_cache_write_queue_.empty() &&
                !index_cache_writing_)
                return true;
            // With no writer thread behind the queue, waiting for it to empty
            // would be waiting on this thread to empty it.  Wake and do that.
            return inline_drain && !index_cache_write_queue_.empty();
        });
        if (!inline_drain || index_cache_write_queue_.empty())
            return;
        lock.unlock();
        drain_shard_writes_inline();
        lock.lock();
    }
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
                                    const std::vector<IncludeResolution>& include_resolutions,
                                    const std::vector<std::string>& extra_dependency_uris,
                                    bool stands_alone, IndexCache::ShardRole role,
                                    const std::string& config_uri) const {
    std::shared_ptr<IndexCacheStorage> storage;
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (!index_cache_storage_)
            return;
        storage = index_cache_storage_;
        parse_inputs = parse_inputs_;
        generation = background_generation_;
    }

    // Resolved outside the lock: this file's project decides the directory, and
    // finding it stats directories.  First, so a file whose directory could not
    // be created costs one cached lookup and nothing else.
    const IndexCache* cache = storage->for_uri(uri);
    if (cache == nullptr)
        return;

    // The digest this shard is keyed on is this file's project's, not the
    // session's.  Keying every shard on one digest would make a second project
    // invalidate the first one's shards on every launch.  A header shard was
    // parsed with its includer's inputs, which need not be its own project's,
    // so it is keyed on those.
    const auto config_digest =
        parse_inputs->for_uri(role == IndexCache::ShardRole::Header && !config_uri.empty()
                                  ? config_uri
                                  : uri)
            .config_digest;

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
    key.config = config_digest;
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
    uint64_t full_reindex_generation = std::numeric_limits<uint64_t>::max();
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        if (!index_cache_storage_ || generation != background_generation_)
            return;
        storage = index_cache_storage_;
        full_reindex_generation = background_full_reindex_generation_;
        // Per file from here on.  The burst can span projects, and both the
        // config digest a shard is keyed on and the include directories a
        // header search walks belong to the file being checked, not to the
        // burst.
        parse_inputs = parse_inputs_;
        files.assign(background_pending_files_.begin(), background_pending_files_.end());
    }

    // One digest per file for the whole burst, shared with the store path: a
    // header shared by hundreds of modules is hashed once, whether it is being
    // validated on the way in or recorded on the way out.
    const auto digest_of = [&](const std::string& uri) {
        return cached_file_digest(uri, generation);
    };

    // Re-run slang's header search, memoized on what decides it.  A design
    // includes a handful of distinct spellings from a handful of distinct
    // directories, so this collapses to a few stats for the whole burst rather
    // than one search per directive per file.
    //
    // Mirrors SourceManager::readHeader(): an absolute spelling is taken as
    // written; a system include searches only system directories, of which the
    // parse path configures none, so it resolves to nothing; everything else
    // tries the including file's own directory and then the configured include
    // directories in order.
    const auto resolved_uri_if_file = [](const std::filesystem::path& candidate) {
        std::error_code ec;
        return std::filesystem::is_regular_file(candidate, ec) ? uri_from_path(candidate)
                                                               : std::string{};
    };

    // Two memos, not one.  The include directories are searched identically for
    // every file, so their answer depends only on the spelling -- folding them
    // into a key that also carries the including directory recomputes the whole
    // ordered walk once per directory that spells the same header.  On a design
    // with a few dozen include directories that is the dominant cost of the
    // check.  Split, it is one stat per (directory, spelling) plus one walk per
    // distinct spelling.
    //
    // Both are read and written from every preload thread.  A hit is a hash
    // lookup and a miss is one stat, so a single mutex over both costs less
    // than per-thread memos would: the whole burst resolves a handful of
    // distinct spellings, and per-thread copies would turn "one stat per
    // (directory, spelling)" back into one per thread.
    std::mutex                                   resolution_mutex;
    std::unordered_map<std::string, std::string> incdir_resolution;
    std::unordered_map<std::string, std::string> local_resolution;

    const auto resolve_include = [&](const IncludeResolution& recorded) -> std::string {
        // Windows throws on a spelling that does not convert; it names no file.
        std::filesystem::path spelling;
        try {
            spelling = recorded.spelling;
        } catch (const std::exception&) {
            return {};
        }
        if (spelling.is_absolute())
            return resolved_uri_if_file(spelling);
        // System includes search system directories only, and the parse path
        // configures none, so they resolve to nothing.
        if (recorded.is_system)
            return {};

        // Look up under the lock, search with it released, then record.  The
        // memo is shared by every preload thread precisely because a hit is a
        // hash lookup and a miss is one stat -- but the lock has to cover the
        // lookup only.  Held across the search, one slow stat stands in front of
        // every other thread's hit, and on the shared filesystems this whole
        // check is aimed at that stat is a round trip.
        //
        // Two threads reaching the same spelling therefore both stat it.  That
        // is the trade cached_file_digest() already makes for the same reason:
        // duplicating the work is cheaper than either one waiting, and whichever
        // insert lands first is the answer both of them get.
        const auto memoized = [&](std::unordered_map<std::string, std::string>& memo,
                                  const std::string& key, auto&& search) -> std::string {
            {
                std::lock_guard<std::mutex> resolution_lock(resolution_mutex);
                if (const auto it = memo.find(key); it != memo.end())
                    return it->second;
            }
            std::string resolved = search();
            std::lock_guard<std::mutex> resolution_lock(resolution_mutex);
            return memo.emplace(key, std::move(resolved)).first->second;
        };

        // The including file's own directory comes first.
        const auto from_directory =
            std::filesystem::path(path_from_file_uri(recorded.from_uri)).parent_path().string();
        if (!from_directory.empty()) {
            auto local_key = from_directory;
            local_key += '\n';
            local_key += recorded.spelling;
            const auto local = memoized(local_resolution, local_key, [&] {
                return resolved_uri_if_file(std::filesystem::path(from_directory) / spelling);
            });
            if (!local.empty())
                return local;
        }

        // The including file's project decides the search path, so the memo has
        // to be keyed on it as well as the spelling.  Keyed on the spelling
        // alone, the first project to resolve `uvm_macros.svh` would answer for
        // every other project that spells it the same way and searches
        // somewhere else entirely.
        const auto& including_inputs = parse_inputs->for_uri(recorded.from_uri);
        auto incdir_key = including_inputs.config_digest.hex();
        incdir_key += '\n';
        incdir_key += recorded.spelling;
        return memoized(incdir_resolution, incdir_key, [&] {
            std::string resolved;
            for (const auto& directory : including_inputs.include_dir_paths) {
                resolved = resolved_uri_if_file(directory / spelling);
                if (!resolved.empty())
                    break;
            }
            return resolved;
        });
    };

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
            if (resolve_include(resolution) != resolution.resolved_uri)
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
        /// Per entry of `headers`: a filelist entry hit itself, standing alone
        /// and parsed with this file's inputs, so its own shard is the header's.
        std::vector<bool> header_is_own_shard;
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
        std::vector<std::thread> workers;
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

        reserve_shard_writes(1);
        queue_shard_write(PendingShardWrite{.prune_only = true,
                                            .generation = generation,
                                            .live_uris = std::move(live_uris)});
    }

    if (hits.empty())
        return;

    // The parse path keeps one shard for a standalone filelist entry that is
    // also `include`d (see ListedHeader); so does a warm start.  The stored
    // flag is trusted only when set: a shard written by an older build's
    // filelist path says "not standalone" either way.
    {
        std::unordered_map<std::string_view, const Hit*> by_uri;
        for (const auto& hit : hits)
            by_uri.emplace(hit.uri, &hit);
        for (auto& hit : hits) {
            hit.header_is_own_shard.assign(hit.headers.size(), false);
            for (size_t i = 0; i < hit.headers.size(); ++i) {
                const auto& [header_uri, header_index, stands_alone] = hit.headers[i];
                const auto own = by_uri.find(header_uri);
                hit.header_is_own_shard[i] =
                    stands_alone && own != by_uri.end() && own->second->stands_alone &&
                    own->second->index == header_index &&
                    parse_inputs->for_uri(header_uri).config_digest ==
                        parse_inputs->for_uri(hit.uri).config_digest;
            }
        }
    }

    std::lock_guard<std::mutex> lock(map_mutex_);
    if (generation != background_generation_)
        return;

    size_t installed = 0;
    for (auto& hit : hits) {
        // An open buffer is newer than anything on disk, exactly as in the
        // parse path: never let a cached shard replace one.
        if (const auto doc = docs_.find(hit.uri); doc != docs_.end() && doc->second)
            continue;
        put_extra_cache_locked(hit.uri, ExtraFileCacheEntry{
                                             .path = hit.path,
                                             .uri = hit.uri,
                                             .index = hit.index,
                                         });
        if (hit.stands_alone)
            listed_parse_stands_alone_[hit.uri] = {generation, true};
        for (size_t i = 0; i < hit.headers.size(); ++i) {
            auto& [header_uri, header_index, stands_alone] = hit.headers[i];
            if (hit.header_is_own_shard[i] && !docs_.contains(header_uri)) {
                standalone_header_uris_.insert(header_uri);
                continue;
            }
            // Claimed as well as committed.  The claim is what stops a worker
            // that parses some other includer from rebuilding a header this
            // pass already has.
            if (!background_header_claims_.insert(header_uri).second)
                continue;
            // Restored too: it is what lets an open buffer be served this
            // header's directives alone instead of re-reading it per keystroke.
            if (stands_alone)
                standalone_header_uris_.insert(header_uri);
            put_header_shard_locked(header_uri, ExtraFileCacheEntry{
                .path = path_from_file_uri(header_uri),
                .uri = header_uri,
                .index = header_index,
            });
        }
        background_pending_set_.erase(hit.path);
        ++installed;
    }

    if (installed == 0)
        return;

    // Rebuild the queue from what is left rather than erasing from the middle
    // of a deque once per hit.
    std::deque<std::string> remaining;
    for (auto& path : background_pending_files_) {
        if (background_pending_set_.count(path))
            remaining.push_back(std::move(path));
    }
    background_pending_files_ = std::move(remaining);
    invalidate_extra_snapshots_locked();

    // The publish is otherwise requested only when a worker finishes parsing a
    // file, and a project that is entirely unchanged has no such worker: every
    // file was installed from disk.  Without this, a fully cached start-up
    // produces no ProjectIndexSnapshot at all -- shards loaded, and nothing
    // able to see them.
    schedule_background_project_publish_locked();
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

    for (const auto& path : deleted_paths) {
        if (path.empty() || !extra_file_set_.contains(path))
            continue;
        erase_extra_cache_locked(uri_from_path(path));
        invalidate_extra_snapshots_locked();
        removed_deleted_file = true;
    }

    for (const auto& path : changed_paths) {
        if (path.empty() || !seen_changed_paths.insert(path).second)
            continue;

        if (extra_file_set_.contains(path)) {
            // Queue only the explicitly reported file.  This is the important HPC
            // property: a rename/workspace-edit notification does not trigger a
            // whole-design rescan and does not perform metadata checks for every
            // filelist entry.  The background worker will parse disk contents for a
            // closed file, or use the live DocumentState if the file is open.
            queue_background_file_locked(path, /*front=*/true);
            queued_changed_file = true;
            continue;
        }

        // A shared header is usually not a filelist entry, so the branch above
        // never queues it.  Its declarations reach the project index only
        // through the shard background_index_loop() builds for it, and that
        // shard is claimed once per generation: without dropping the claim the
        // header keeps serving whatever it contained when the claim was taken,
        // for the rest of the session.
        const auto header_uri = uri_from_path(path);
        const bool was_indexed_header = background_header_claims_.erase(header_uri) > 0;
        if (background_header_shards_.erase(header_uri) > 0)
            project_index_layout_dirty_ = true;
        standalone_header_uris_.erase(header_uri);
        if (!was_indexed_header)
            continue;
        invalidate_extra_snapshots_locked();

        // Nothing queues a header directly.  Re-queue the files that `include`
        // it instead; the first one to commit re-claims the header and rebuilds
        // its shard from that file's fresh tree.  By lookup rather than by
        // walking every shard's dependency list, which cost a full pass over
        // the project per changed header.
        const auto includers = extra_cache_includers_.find(header_uri);
        if (includers != extra_cache_includers_.end()) {
            for (const auto& includer_uri : includers->second) {
                const auto entry = extra_cache_.find(includer_uri);
                if (entry == extra_cache_.end())
                    continue;
                queue_background_file_locked(entry->second.path, /*front=*/true);
                queued_changed_file = true;
            }
        }
    }

    if (!queued_changed_file && !removed_deleted_file)
        return;

    // Invalidate any in-flight parse that started before the client reported
    // these edits.  Pending unrelated files remain queued and will parse under
    // the new generation when the worker reaches them.
    ++background_generation_;

    if (removed_deleted_file)
        schedule_background_project_publish_locked();
    if (queued_changed_file) {
        start_background_indexer_locked();
        background_cv_.notify_all();
    }
}

void Analyzer::wait_for_background_index_idle() const {
    std::unique_lock<std::mutex> lock(map_mutex_);
    background_cv_.wait(lock, [&] {
        return background_pending_files_.empty() && background_index_active_ == 0 &&
               !background_publish_requested_ && background_publish_building_ == 0;
    });
}

bool Analyzer::parse_failed(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    const auto failed = failed_version_.find(uri);
    const auto latest = latest_version_.find(uri);
    return failed != failed_version_.end() && latest != latest_version_.end() &&
           failed->second == latest->second;
}

bool Analyzer::wait_until_read(const std::string& uri) const {
    const auto deadline = std::chrono::steady_clock::now() + read_wait_limit_.load();
    const auto parsed = [&] {
        const auto state = get_state(uri);
        return !state || state->tree || parse_failed(uri);
    };
    // Both at one time: indexing an includer has its open header parsed again.
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0)
            return false;
        if (!parsed())
            get_parsed_state(uri, left);
        {
            std::unique_lock<std::mutex> lock(map_mutex_);
            // Somebody asks now: no reason to wait for more edits first.
            ++read_waiters_;
            if (background_publish_requested_) {
                background_publish_due_time_ = Clock::now();
                background_cv_.notify_all();
            }
            const bool idle = background_cv_.wait_until(lock, deadline, [&] {
                return background_pending_files_.empty() && background_index_active_ == 0 &&
                       !background_publish_requested_ && background_publish_building_ == 0;
            });
            --read_waiters_;
            if (!idle)
                return false;
        }
        if (parsed())
            return true;
    }
}

bool Analyzer::background_index_busy() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    return !background_pending_files_.empty() || background_index_active_ != 0 ||
           background_publish_requested_ || background_publish_building_ != 0;
}

std::vector<const Analyzer::ExtraFileCacheEntry*>
Analyzer::sorted_by_path(const std::unordered_map<std::string, ExtraFileCacheEntry>& entries) {
    std::vector<const ExtraFileCacheEntry*> sorted;
    sorted.reserve(entries.size());
    for (const auto& [key, entry] : entries)
        sorted.push_back(&entry);
    std::sort(sorted.begin(), sorted.end(),
              [](const ExtraFileCacheEntry* a, const ExtraFileCacheEntry* b) {
                  return a->path < b->path;
              });
    return sorted;
}

void Analyzer::invalidate_extra_snapshots_locked() const {
    // For a change to the *shards*: both snapshots summarize extra_cache_ and
    // background_header_shards_, so both go.  Must only be called while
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
    // Every change to docs_ comes through here, which is what the include graph
    // generation needs to see.
    note_open_include_graph_locked(uri);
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
    if (!extra_cache_.contains(uri) && !background_header_shards_.contains(uri))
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
            if (const auto it = extra_cache_.find(info.uri); it != extra_cache_.end())
                info.index = it->second.index;
            else if (const auto header = background_header_shards_.find(info.uri);
                     header != background_header_shards_.end())
                info.index = header->second.index;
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
    result->reserve(extra_cache_.size() + background_header_shards_.size());
    // Header shards belong here for the same reason they belong in the index
    // snapshot: a file's shard no longer carries what it `include`d, and an open
    // buffer past kDirectivesOnlySeedBytes does not carry it either.  Without
    // this, definition and every other feature reading this snapshot could only
    // find a header's declarations through some includer that happened to be
    // parsed before the projection was installed.
    const auto append = [&](const ExtraFileCacheEntry& entry) {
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
    for (const auto* entry : sorted_by_path(extra_cache_))
        append(*entry);
    for (const auto* entry : sorted_by_path(background_header_shards_)) {
        // A header that is also a filelist entry is already above; appending it
        // twice would give every by-name lookup two candidates for one file.
        if (!extra_cache_.contains(entry->uri))
            append(*entry);
    }
    return result;
}

std::shared_ptr<const std::vector<ExtraIndexInfo>>
Analyzer::build_extra_index_snapshot_locked() const {
    auto result = std::make_shared<std::vector<ExtraIndexInfo>>();
    result->reserve(extra_cache_.size() + background_header_shards_.size());
    const auto append = [&result](const ExtraFileCacheEntry& entry) {
        result->push_back(ExtraIndexInfo{
            .path = entry.path,
            .uri = entry.uri,
            .index = entry.index,
        });
    };
    // By path within each group; see build_extra_file_snapshot_locked().
    for (const auto* entry : sorted_by_path(extra_cache_))
        append(*entry);
    // A file's shard no longer carries what it `include`d, so header shards have
    // to appear here too or header declarations become invisible to every
    // feature reading this snapshot.
    for (const auto* entry : sorted_by_path(background_header_shards_))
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
            if (!doc || uri == state.uri || extra_cache_.contains(uri) ||
                background_header_shards_.contains(uri))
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
    return extra_cache_.contains(uri);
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
        if (const auto it = latest_version_.find(uri); it != latest_version_.end())
            snapshot.uri_versions[uri] = it->second;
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
    for (auto& [uri, diags] : diagnostics) {
        // Check version only for open buffers that have a tracked version.
        // Closed/filelist-only files have no entry in latest_version_ and
        // no entry in snapshot_versions — commit their diagnostics unconditionally.
        const auto snap_it = snapshot_versions.find(uri);
        const auto cur_it = latest_version_.find(uri);
        const bool is_open_buffer = (snap_it != snapshot_versions.end());
        if (is_open_buffer && cur_it != latest_version_.end()
            && snap_it->second != cur_it->second)
            continue;  // open buffer was edited since snapshot — stale
        semantic_diagnostics_[uri] = VersionedSemanticDiags{
            .version = (cur_it != latest_version_.end()) ? cur_it->second : 0,
            .diags = std::move(diags),
        };
    }
}

void Analyzer::clear_semantic_diagnostics(const std::string& uri) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    semantic_diagnostics_.erase(uri);
}

void Analyzer::clear_all_semantic_diagnostics() {
    std::lock_guard<std::mutex> lock(map_mutex_);
    semantic_diagnostics_.clear();
}

std::vector<ParseDiagInfo> Analyzer::semantic_diagnostics(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    const auto it = semantic_diagnostics_.find(uri);
    if (it == semantic_diagnostics_.end())
        return {};
    // Mirror set_semantic_diagnostics(): only open buffers are version-tracked.
    // Closed/filelist-only files (and files opened via the synchronous CLI
    // Analyzer::open() path, which does not register a version) have no
    // latest_version_ entry — publish their diagnostics unconditionally rather
    // than treating "untracked" the same as "stale".
    const auto cur_it = latest_version_.find(uri);
    if (cur_it != latest_version_.end() && it->second.version != cur_it->second)
        return {};  // stale cache entry — don't publish
    return it->second.diags;
}

std::vector<std::string> Analyzer::semantic_diagnostic_uris() const {
    std::lock_guard<std::mutex> lock(map_mutex_);
    std::vector<std::string> uris;
    uris.reserve(semantic_diagnostics_.size());
    for (const auto& [uri, _] : semantic_diagnostics_)
        uris.push_back(uri);
    return uris;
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
        queue_background_file_locked(other_state->normalized_path, /*front=*/true);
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
    background_header_claims_.erase(uri);
    standalone_header_uris_.erase(uri);

    // Straight to the shards that include this file.  This used to walk every
    // shard in the project and compare against each one's dependency list, on
    // *every* didChange and under the lock every request handler and index
    // worker contends for -- so an ordinary .sv file, which nothing includes,
    // paid a full scan per keystroke to be told so.  extra_cache_includers_ is
    // maintained alongside extra_cache_ and answers the same question by
    // lookup.
    const auto includers = extra_cache_includers_.find(uri);
    if (includers != extra_cache_includers_.end()) {
        // The smallest path among them, not whichever the set yields first.
        // Only one closed includer is re-queued, and which one decides which
        // shard carries this header's declarations afterwards -- so leaving it
        // to hash order makes the project index differ between two runs over an
        // identical tree.  One pass over the includers of this one header, not
        // over the project.
        const ExtraFileCacheEntry* chosen = nullptr;
        for (const auto& includer_uri : includers->second) {
            if (docs_.contains(includer_uri))
                continue;
            const auto entry = extra_cache_.find(includer_uri);
            if (entry == extra_cache_.end())
                continue;
            if (!chosen || entry->second.path < chosen->path)
                chosen = &entry->second;
        }
        if (chosen) {
            queue_background_file_locked(chosen->path, /*front=*/true);
            queued = true;
        }
    }
    return queued;
}

void Analyzer::queue_background_file_locked(std::string path, bool front) const {
    if (!background_pending_set_.insert(path).second)
        return;
    if (front)
        background_pending_files_.push_front(std::move(path));
    else
        background_pending_files_.push_back(std::move(path));
}

void Analyzer::start_background_indexer_locked() const {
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
    const auto queued = std::max<size_t>(background_pending_files_.size(), 1);
    const auto desired = static_cast<size_t>(std::min<size_t>(cpu_budget, queued));
    if (background_indexers_.size() >= desired)
        return;

    background_indexers_.reserve(desired);
    while (background_indexers_.size() < desired) {
        background_indexers_.emplace_back([this] {
            apply_background_thread_nice(kBackgroundIndexNiceValue);
            background_index_loop();
        });
    }
}

void Analyzer::schedule_background_reindex_locked() const {
    // A new generation invalidates parse results from older define/include/file
    // configurations.  The worker checks the generation again just before
    // committing each shard, so a slow parse can never overwrite newer project
    // state.
    ++background_generation_;
    // Include directories may have moved, so a path the previous parse resolved
    // an `include to is no longer evidence of what the same directive resolves
    // to now.  Size and mtime cannot catch that; only dropping the cache can.
    open_parse_header_texts_.clear();
    includer_walks_->clear();
    background_pending_files_.clear();
    background_pending_set_.clear();
    // Header shards belong to the generation that built them.  A changed header,
    // a changed define set and a changed filelist all land here, so dropping
    // both maps is what guarantees a header is re-indexed rather than served
    // from the previous configuration.
    background_header_shards_.clear();
    project_index_layout_dirty_ = true;
    background_header_claims_.clear();
    standalone_header_uris_.clear();
    listed_parse_stands_alone_.clear();
    // This burst carries the whole filelist, so its preload is in a position to
    // say which shards are still referenced.  Only such a burst may sweep the
    // shard directory; see background_full_reindex_generation_.
    background_full_reindex_generation_ = background_generation_;
    // Largest first; see extra_files_by_size_.  Falls back to filelist order for
    // a caller that set extra_files_ without it.
    const auto& queue_order =
        extra_files_by_size_.size() == extra_files_.size() ? extra_files_by_size_ : extra_files_;
    for (const auto& path : queue_order)
        queue_background_file_locked(path, /*front=*/false);
    start_background_indexer_locked();
    background_cv_.notify_all();
}

void Analyzer::schedule_background_project_publish_locked() const {
    background_publish_requested_ = true;
    background_publish_due_time_ = Clock::now() +
        std::chrono::milliseconds(
            read_waiters_ > 0 ? 0 : std::max(0, background_publish_debounce_ms_));
    start_background_indexer_locked();
    background_cv_.notify_all();
}

void Analyzer::background_index_loop() const {
    // Hold the parse-input table across files instead of copying vectors under
    // map_mutex_ once per filelist entry.  Every writer of it bumps the
    // background generation before any later work can be queued, so a matching
    // generation means the pointer is still current.
    std::shared_ptr<const ProjectParseInputs> parse_inputs;
    uint64_t config_generation = std::numeric_limits<uint64_t>::max();

    while (!background_stop_.load()) {
        std::string path_string;
        std::string uri;
        std::vector<OpenTextOverlay> open_overlays;
        std::shared_ptr<const DocumentState> live_doc;
        uint64_t generation = 0;
        // Whether this worker took the burst's warmup file; see
        // background_warmup_generation_.
        bool warmup_owner = false;
        // Whether this worker is still counted in background_index_active_.
        bool counted_active = false;
        // Filelist entries this worker took off the queue to parse as headers;
        // see ListedHeader::Adopted.  Emptied once they are committed, so any
        // left at the end were discarded and go back on the queue.
        std::vector<std::string> adopted_paths;

        {
            std::unique_lock<std::mutex> lock(map_mutex_);
            background_cv_.wait(lock, [&] {
                return background_stop_.load() || !background_pending_files_.empty() ||
                       background_publish_requested_;
            });
            if (background_stop_.load())
                break;

            if (background_publish_requested_ && background_pending_files_.empty()) {
                const auto now = Clock::now();
                if (background_publish_due_time_ > now) {
                    background_cv_.wait_until(lock, background_publish_due_time_, [&] {
                        return background_stop_.load() || !background_pending_files_.empty() ||
                               background_publish_due_time_ <= Clock::now();
                    });
                    continue;
                }

                background_publish_requested_ = false;
                // Only the shard list is gathered under map_mutex_.  The maps
                // are built from it with the lock released: they cost O(all
                // shards) per publish -- 16-20 ms at 7400 shards, once per
                // keystroke burst in a listed file -- and every request
                // handler contends for this lock.  The shards are immutable,
                // so the build needs nothing else.
                const auto gather_start = Clock::now();
                auto input = project_index_publish_input_locked();
                const auto epoch = ++project_index_snapshot_epoch_;
                ++background_publish_building_;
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
                    project_index_layout_dirty_ = true;
                    schedule_background_project_publish_locked();
                } else if (epoch == project_index_snapshot_epoch_) {
                    // Otherwise a later publish or a clear moved the epoch while
                    // this one built: installing it would put back what the
                    // clear dropped, or replace a newer snapshot with an older
                    // one.  Swapped, so the old snapshot dies below, off the lock.
                    project_index_snapshot_cache_.swap(snapshot);
                    project_index_installed_epoch_ = epoch;
                    publish_callback = project_index_publish_callback_;
                    installed = true;
                }
                background_cv_.notify_all();
                lock.unlock();
                if (project_index_install_hook_)
                    project_index_install_hook_();
                snapshot.reset();
                // Counted as building until here: the replaced snapshot holds
                // every shard it was built from, and a caller that waited for
                // idle expects a replaced shard to be gone.
                lock.lock();
                --background_publish_building_;
                background_cv_.notify_all();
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
                // Shards that arrived may include a header that is open: one
                // opened before any includer was known, or whose includer turned
                // out to be a step on another one's way to it.
                if (installed)
                    reparse_open_headers_after_publish_();
                // The burst is over and its index is published, so the shard
                // writes it produced are no longer in anybody's way.  On a
                // one-CPU slice this thread is the only one there is to do
                // them; with a core to spare the writer thread already has.
                if (shard_writes_need_inline_drain())
                    drain_shard_writes_inline();
                continue;
            }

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
            // Cache-preload gate.  One worker asks the on-disk cache which
            // files are unchanged and installs their shards; the rest wait,
            // because a worker that starts parsing a file the preload was about
            // to satisfy has already spent what the cache exists to save.
            if (index_cache_storage_ &&
                background_preload_generation_ != background_generation_) {
                if (background_preload_running_) {
                    background_cv_.wait(lock, [&] {
                        return background_stop_.load() || !background_preload_running_ ||
                               background_preload_generation_ == background_generation_;
                    });
                    continue;
                }
                background_preload_running_ = true;
                const auto preload_generation = background_generation_;
                lock.unlock();
                // The gate is armed, so anything thrown out of here would leave
                // every other worker parked on `background_preload_running_`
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
                background_preload_running_ = false;
                background_preload_generation_ = preload_generation;
                background_cv_.notify_all();
                // Back to the top: the preload may have emptied the queue
                // outright, which is the whole point on an unchanged project.
                continue;
            }

            if (background_warmup_generation_ != background_generation_) {
                if (background_warmup_running_) {
                    background_cv_.wait(lock, [&] {
                        return background_stop_.load() || !background_warmup_running_ ||
                               background_warmup_generation_ == background_generation_;
                    });
                    continue;
                }
                background_warmup_running_ = true;
                warmup_owner = true;
            }

            path_string = std::move(background_pending_files_.front());
            background_pending_files_.pop_front();
            // Drop membership before parsing, not after committing: an edit that
            // lands while this parse is in flight must be able to re-queue the
            // file rather than be swallowed as a duplicate.
            background_pending_set_.erase(path_string);
            ++background_index_active_;
            counted_active = true;
            const auto path = normalize_filesystem_path(path_string);
            path_string = path.string();
            uri = uri_from_path(path);
            generation = background_generation_;
            if (config_generation != generation) {
                // One pointer copy per generation instead of two vector copies,
                // and the per-file lookup below costs a resolved-directory hash
                // hit.  Copying each file's vectors under map_mutex_ would put
                // the lock every request handler contends for in the indexer's
                // inner loop.
                parse_inputs = parse_inputs_;
                config_generation = generation;
            }
            open_overlays.reserve(docs_.size());
            for (const auto& [open_uri, open_state] : docs_) {
                if (!open_state || open_uri == uri)
                    continue;
                if (open_state->normalized_path == path_string)
                    continue;
                open_overlays.push_back(OpenTextOverlay{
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
            if (const auto doc = docs_.find(uri); doc != docs_.end() && doc->second) {
                live_doc = doc->second;
            }
        }

        // Release the warmup gate.  Must run on every path that leaves this
        // iteration, or the workers waiting above never wake.  Called with
        // map_mutex_ held.  Recording this worker's own generation rather than
        // the current one is deliberate: if the generation moved on while this
        // file was parsing, the gate stays armed for the new burst.
        // Give the active-file count back, at most once.  Paired with the
        // warmup release above rather than folded into it: the shard-write
        // reservation below has to be countable *before* the decrement's wake,
        // so the two do not always happen at the same point.
        const auto release_active_locked = [&] {
            if (!counted_active)
                return;
            counted_active = false;
            --background_index_active_;
        };

        const auto release_warmup_locked = [&] {
            if (!warmup_owner)
                return;
            warmup_owner = false;
            background_warmup_running_ = false;
            background_warmup_generation_ = generation;
        };

        // A generation bump means this parse's result must not be committed,
        // but this file was popped from the queue before the bump, so nothing
        // else will parse it again: the bump only re-queues what it changed.
        // Put it back -- unless it has left the project meanwhile -- so it is
        // redone under the new generation.  The header claims this parse took
        // go too, or the redo would find them claimed and never build the
        // shards that were just dropped -- unless a full reindex since this
        // parse began already cleared them, in which case a claim held now
        // belongs to a newer worker.  Called with map_mutex_ held.
        const auto requeue_discarded_locked = [&](const std::vector<std::string>& claims) {
            const auto reindexed = background_full_reindex_generation_;
            if (reindexed == std::numeric_limits<uint64_t>::max() || reindexed <= generation) {
                for (const auto& header_uri : claims)
                    background_header_claims_.erase(header_uri);
            }
            if (extra_file_set_.contains(path_string) || docs_.contains(uri))
                queue_background_file_locked(path_string, /*front=*/true);
        };
        const auto requeue_adopted_locked = [&] {
            for (auto& path : adopted_paths) {
                if (extra_file_set_.contains(path))
                    queue_background_file_locked(std::move(path), /*front=*/true);
            }
            adopted_paths.clear();
        };

        // Everything from here on parses.  slang can throw, an allocation for a
        // generated register block can throw, and a filesystem that goes away
        // under the shard cache can throw -- and this is a thread function, so
        // anything that escapes is std::terminate with no diagnostic, taking
        // the editor's whole language server with it.  One file that cannot be
        // indexed must cost that file and nothing else, the way RequestPool
        // and BackgroundCompiler already treat their own work.
        //
        // The two releases below are idempotent, so the handler can run them
        // without knowing how far the body got.  Skipping them is what would
        // wedge the pool: the warmup gate would stay armed and the active count
        // would never reach zero, so no worker wakes and no index is published.
        try {
        if (live_doc) {
            // The queued path may represent an indirect include dependency
            // refresh, not a direct edit to this open document.  Reparse the
            // live text in the background so includes are resolved against the
            // latest open-buffer overlays, then atomically replace the stale
            // DocumentState if the user has not edited it meanwhile.
            auto reparsed_live_doc = make_state(uri, live_doc->text);
            auto live_index = get_dynamic_index(*reparsed_live_doc);
            std::vector<std::string> headers_to_build;
            {
                std::lock_guard<std::mutex> lock(map_mutex_);
                if (generation == background_generation_) {
                    if (const auto doc = docs_.find(uri);
                        doc != docs_.end() && doc->second == live_doc) {
                        docs_[uri] = reparsed_live_doc;
                        invalidate_open_file_snapshot_locked(uri);
                        if (extra_file_set_.contains(path_string)) {
                            put_extra_cache_locked(
                                uri, ExtraFileCacheEntry{
                                         .path = path_string,
                                         .uri = uri,
                                         .index = std::make_shared<SyntaxIndex>(
                                             std::move(live_index)),
                                     });
                            invalidate_extra_snapshots_locked();
                            schedule_background_project_publish_locked();
                        }
                    }

                    // Claim this buffer's headers too.  What makes an open buffer
                    // different is its unsaved text, and a header's shard is built
                    // from the header itself, so nothing about it is unsaved.
                    // Skipping the claim here left a header that only an open
                    // buffer includes without a shard of its own, which is both a
                    // gap in the project index and the one case the edit path
                    // cannot serve as directives alone.
                    for (const auto& dependency : reparsed_live_doc->include_dependencies) {
                        if (background_header_claims_.insert(dependency).second)
                            headers_to_build.push_back(dependency);
                    }
                } else {
                    requeue_discarded_locked({});
                }
            }

            const auto& inputs = parse_inputs->for_path(path_string);
            auto built_headers = build_header_shards(headers_to_build, *reparsed_live_doc,
                                                     inputs.defines,
                                                     inputs.include_dir_paths, open_overlays,
                                                     background_header_texts_, generation);
            {
                std::lock_guard<std::mutex> lock(map_mutex_);
                if (generation == background_generation_ && !built_headers.empty()) {
                    for (auto& header : built_headers) {
                        if (header.stands_alone)
                            standalone_header_uris_.insert(header.uri);
                        put_header_shard_locked(header.uri, ExtraFileCacheEntry{
                            .path = path_from_file_uri(header.uri),
                            .uri = header.uri,
                            .index = std::move(header.index),
                        });
                    }
                    invalidate_extra_snapshots_locked();
                }
                if (generation != background_generation_ && !headers_to_build.empty())
                    requeue_discarded_locked(headers_to_build);
                release_warmup_locked();
                release_active_locked();
                if (background_pending_files_.empty() && background_index_active_ == 0)
                    schedule_background_project_publish_locked();
                background_cv_.notify_all();
            }
            continue;
        }

        const auto& inputs = parse_inputs->for_path(path_string);
        auto state = make_file_state_with_options(path_string, inputs.defines,
                                                  inputs.include_dir_paths,
                                                  open_overlays, false,
                                                  &background_header_texts_, generation,
                                                  /*collect_diagnostics=*/false,
                                                  /*restrict_index_to_own_file=*/true);
        if (background_stop_.load() || !state || !state->tree) {
            std::lock_guard<std::mutex> lock(map_mutex_);
            release_warmup_locked();
            release_active_locked();
            background_cv_.notify_all();
            continue;
        }

        // Recorded before the warmup gate is released below, so a sibling
        // worker that parses next -- seeded with this parse's headers -- finds
        // their digests already there and can key its own shard on them.
        remember_parsed_digests(*state, generation);

        // The same test build_header_shards() applies to a header parsed on its
        // own, without formatting the diagnostics: this parse is exactly that
        // one when another file `include`s this one.
        const bool own_stands_alone = std::none_of(
            state->tree->diagnostics().begin(), state->tree->diagnostics().end(),
            [](const slang::Diagnostic& diag) {
                const auto severity = slang_diagnostic_severity(diag.code);
                return severity == slang::DiagnosticSeverity::Error ||
                       severity == slang::DiagnosticSeverity::Fatal;
            });

        // Take the shard out of the dying DocumentState and wrap it before
        // locking.  Copying it under map_mutex_ deep-copied every vector and
        // map in the index while all workers and request handlers waited.
        auto committed_index = std::make_shared<SyntaxIndex>(std::move(state->index));

        if (background_index_hook_)
            background_index_hook_(path_string, /*headers_built=*/false);

        // Which `include`d files are filelist entries parsed with this file's
        // inputs -- the ones a claim must not parse a second time.  Resolved
        // before locking: normalizing and finding a file's project both stat.
        std::vector<std::pair<std::string, std::string>> listed_dependencies; // uri, path
        for (const auto& dependency : state->include_dependencies) {
            auto dependency_path = normalize_filesystem_path(path_from_file_uri(dependency)).string();
            // Same URI spelling too, or the adopted shard would land under a
            // second name for the same file.
            if (uri_from_path(dependency_path) == dependency &&
                parse_inputs->for_path(dependency_path).config_digest == inputs.config_digest)
                listed_dependencies.emplace_back(dependency, std::move(dependency_path));
        }
        // Listed headers whose own shard already carries their declarations, so
        // nothing is built for them; only their projection is installed below.
        std::vector<std::string> served_by_own_shard;
        std::unordered_map<std::string, ListedHeader> listed_headers;

        std::vector<std::string> headers_to_build;
        // Shards to write to the on-disk cache once map_mutex_ is released:
        // storing hashes every file the shard depends on, which must not happen
        // under the lock every request handler contends for.
        std::shared_ptr<const SyntaxIndex> shard_to_cache;
        std::vector<std::tuple<std::string, std::shared_ptr<const SyntaxIndex>, bool>>
            headers_to_cache;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            if (generation != background_generation_) {
                requeue_discarded_locked({});
                release_warmup_locked();
                release_active_locked();
                background_cv_.notify_all();
                continue;
            }

            // If the user opened/edited this file while the disk parse was in
            // flight, the live buffer is newer and must win. The didOpen /
            // didChange path builds and commits that live shard outside this
            // mutex, so do not build it here while holding map_mutex_.
            const bool opened_mid_parse = [&] {
                const auto doc = docs_.find(uri);
                return doc != docs_.end() && doc->second;
            }();
            if (!opened_mid_parse) {
                put_extra_cache_locked(uri, ExtraFileCacheEntry{
                                                .path = path_string,
                                                .uri = uri,
                                                .index = committed_index,
                                            });
                invalidate_extra_snapshots_locked();
                shard_to_cache = std::move(committed_index);
            }
            listed_parse_stands_alone_[uri] = {generation, own_stands_alone};

            // Claim the headers this parse pulled in.  Claiming inside the same
            // critical section that commits the shard is what keeps two workers
            // from building the same header concurrently; the build itself
            // happens below, outside the lock.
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
            for (const auto& dependency : state->include_dependencies) {
                if (background_header_claims_.contains(dependency))
                    continue;
                const auto listed = std::find_if(
                    listed_dependencies.begin(), listed_dependencies.end(),
                    [&](const auto& entry) { return entry.first == dependency; });
                if (listed != listed_dependencies.end() &&
                    extra_file_set_.contains(listed->second) && !docs_.contains(dependency)) {
                    const auto known = listed_parse_stands_alone_.find(dependency);
                    if (known != listed_parse_stands_alone_.end() &&
                        known->second.first == generation) {
                        if (known->second.second) {
                            standalone_header_uris_.insert(dependency);
                            served_by_own_shard.push_back(dependency);
                            continue;
                        }
                        listed_headers.emplace(dependency, ListedHeader::KnownFragment);
                    } else if (background_pending_set_.erase(listed->second) > 0) {
                        std::erase(background_pending_files_, listed->second);
                        listed_headers.emplace(dependency, ListedHeader::Adopted);
                        adopted_paths.push_back(listed->second);
                    }
                }
                background_header_claims_.insert(dependency);
                headers_to_build.push_back(dependency);
            }
        }

        for (const auto& header_uri : served_by_own_shard)
            project_standalone_header(background_header_texts_, *state->source_manager,
                                      header_uri, generation);

        // Build the claimed headers outside map_mutex_ for the same reason the
        // file's own shard is built outside it.  This worker stays counted as
        // active until they are committed, so the publish below cannot fire on a
        // project index that is still missing header shards.
        auto built_headers = build_header_shards(headers_to_build, *state, inputs.defines,
                                                 inputs.include_dir_paths,
                                                 open_overlays, background_header_texts_,
                                                 generation, state.get(), &listed_headers);
        // Again, for the headers build_header_shards() parsed on their own.
        remember_parsed_digests(*state, generation);

        if (background_index_hook_)
            background_index_hook_(path_string, /*headers_built=*/true);

        // Adopted filelist entries' own shards, to write once the lock is gone:
        // uri, index, stands alone.
        std::vector<std::tuple<std::string, std::shared_ptr<const SyntaxIndex>, bool>>
            adopted_to_cache;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            if (generation != background_generation_ && !headers_to_build.empty())
                requeue_discarded_locked(headers_to_build);
            // Committed below, or discarded and so put back on the queue.
            if (generation != background_generation_)
                requeue_adopted_locked();
            adopted_paths.clear();
            if (generation == background_generation_ && !built_headers.empty()) {
                for (auto& header : built_headers) {
                    if (header.stands_alone)
                        standalone_header_uris_.insert(header.uri);
                    if (header.own_index) {
                        // An adopted filelist entry: commit what its queued parse
                        // would have, unless it was opened meanwhile -- then the
                        // live buffer's shard wins, as in the parse path above.
                        const auto listed = std::find_if(
                            listed_dependencies.begin(), listed_dependencies.end(),
                            [&](const auto& entry) { return entry.first == header.uri; });
                        const bool committed =
                            listed != listed_dependencies.end() && !docs_.contains(header.uri);
                        if (committed) {
                            put_extra_cache_locked(header.uri, ExtraFileCacheEntry{
                                                                   .path = listed->second,
                                                                   .uri = header.uri,
                                                                   .index = header.own_index,
                                                               });
                            // Written whether it stands alone or not: a
                            // fragment's derived header shard below is a file
                            // of its own (ShardRole::Header), and this is what
                            // the file's own entry in the index holds.
                            adopted_to_cache.emplace_back(header.uri, header.own_index,
                                                          header.stands_alone);
                        }
                        listed_parse_stands_alone_[header.uri] = {generation, header.stands_alone};
                        // Standing alone, the file's shard *is* the header's
                        // shard; a second copy is what this path exists to drop.
                        if (committed && header.stands_alone) {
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
                        headers_to_cache.emplace_back(header.uri, header.index,
                                                      header.stands_alone);
                    put_header_shard_locked(header.uri, ExtraFileCacheEntry{
                        .path = path_from_file_uri(header.uri),
                        .uri = header.uri,
                        .index = std::move(header.index),
                    });
                }
                invalidate_extra_snapshots_locked();
            }

            release_warmup_locked();

            // Claim the shard writes below while still holding map_mutex_.  The
            // handover happens after this block, but the wake that follows the
            // decrement is what a test takes as "indexing finished" -- so the
            // writes have to be countable before it, or the drain wait after it
            // sees an empty queue and reports a cache that is not written yet.
            {
                size_t reserved = (shard_to_cache ? 1 : 0) + adopted_to_cache.size();
                for (const auto& [header_uri, header_index, stands_alone] : headers_to_cache) {
                    (void)header_uri;
                    (void)stands_alone;
                    if (header_index)
                        ++reserved;
                }
                reserve_shard_writes(reserved);
            }

            // ProjectIndex is an immutable view derived from per-file shards.
            // Do not publish after every single file while the initial .f cache
            // is warming: that would repeatedly notify downstream features for
            // partially warmed snapshots.  Request one debounced publish only
            // after the queue drains so [design].project_index_publish_debounce_ms
            // applies consistently to disk-backed reindex and live edit paths.
            // With several workers draining the queue, "drained" also requires
            // that no sibling worker is still parsing a file.
            release_active_locked();
            if (background_pending_files_.empty() && background_index_active_ == 0)
                schedule_background_project_publish_locked();
            background_cv_.notify_all();
        }

        // Handed to the writer thread rather than written here: a cache write
        // is an optimization for the *next* launch and must never sit between
        // this one's last parse and its publish.
        if (shard_to_cache) {
            queue_shard_write(PendingShardWrite{
                .uri = uri,
                .index = std::move(shard_to_cache),
                .include_resolutions = resolutions_written_in(state->include_resolutions, uri),
                // Read back only when another file `include`s this one; see
                // preload_cached_shards().
                .stands_alone = own_stands_alone,
                .generation = generation,
            });
        }
        for (auto& [adopted_uri, adopted_index, stands_alone] : adopted_to_cache) {
            // Its own parse ran inside this file's header build, so this file's
            // tree recorded the resolutions written in it.
            queue_shard_write(PendingShardWrite{
                .uri = adopted_uri,
                .index = std::move(adopted_index),
                .include_resolutions =
                    resolutions_written_in(state->include_resolutions, adopted_uri),
                .stands_alone = stands_alone,
                .generation = generation,
            });
        }
        std::vector<std::string> includer_dependencies;
        if (!headers_to_cache.empty()) {
            includer_dependencies.reserve(state->include_dependencies.size() + 1);
            includer_dependencies.push_back(uri);
            includer_dependencies.insert(includer_dependencies.end(),
                                         state->include_dependencies.begin(),
                                         state->include_dependencies.end());
        }
        for (auto& [header_uri, header_index, stands_alone] : headers_to_cache) {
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
            queue_shard_write(PendingShardWrite{
                .uri = header_uri,
                .index = std::move(header_index),
                .include_resolutions =
                    resolutions_written_in(state->include_resolutions, header_uri),
                .extra_dependency_uris = stands_alone ? std::vector<std::string>{}
                                                      : includer_dependencies,
                .stands_alone = stands_alone,
                .role = IndexCache::ShardRole::Header,
                .config_uri = uri,
                .generation = generation,
            });
        }
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] background index of " << path_string
                      << " failed: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "[lazyverilog] background index of " << path_string << " failed\n";
        }

        if (counted_active || warmup_owner || !adopted_paths.empty()) {
            std::lock_guard<std::mutex> lock(map_mutex_);
            requeue_adopted_locked();
            release_warmup_locked();
            release_active_locked();
            if (background_pending_files_.empty() && background_index_active_ == 0)
                schedule_background_project_publish_locked();
            background_cv_.notify_all();
        }
    }
}

void Analyzer::note_shard_replaced_locked(const std::string& uri,
                                          const ExtraFileCacheEntry* previous,
                                          const ExtraFileCacheEntry& next, bool header) const {
    // Same path, a shard before and after: the shard keeps its slot, and the
    // next publish patches just that slot.  Anything else moves slots.
    if (previous && previous->index && next.index && previous->path == next.path)
        project_index_changed_shards_.emplace(uri, header);
    else if ((previous && previous->index) || next.index)
        project_index_layout_dirty_ = true;
}

void Analyzer::put_header_shard_locked(const std::string& uri, ExtraFileCacheEntry entry) const {
    const auto previous = background_header_shards_.find(uri);
    note_shard_replaced_locked(
        uri, previous != background_header_shards_.end() ? &previous->second : nullptr, entry,
        /*header=*/true);
    background_header_shards_[uri] = std::move(entry);
}

Analyzer::ProjectIndexPublishInput Analyzer::project_index_publish_input_locked() const {
    ProjectIndexPublishInput input;
    // Patch the installed snapshot when it is the result of the last gather
    // (nothing cleared it or is still building over it) and no shard has come
    // or gone since: only the changed shards are looked at here, under the
    // lock, instead of copying and sorting all of them.
    if (!project_index_layout_dirty_ && project_index_snapshot_cache_ &&
        project_index_installed_epoch_ == project_index_snapshot_epoch_) {
        input.base = project_index_snapshot_cache_;
        input.header_count = project_index_header_count_;
        for (const auto& [uri, header] : project_index_changed_shards_) {
            const auto& map = header ? background_header_shards_ : extra_cache_;
            const auto it = map.find(uri);
            if (it == map.end() || !it->second.index) {
                input.base.reset(); // not a replacement after all
                input.patches.clear();
                break;
            }
            input.patches.push_back(ProjectIndexPublishInput::Patch{
                .header = header,
                .shard = {.path = it->second.path, .uri = uri, .index = it->second.index},
            });
        }
    }
    project_index_changed_shards_.clear();
    project_index_layout_dirty_ = false;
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
    shards.reserve(extra_cache_.size() + background_header_shards_.size());
    const auto add = [&shards](const ExtraFileCacheEntry& entry) {
        if (entry.index)
            shards.push_back(ProjectIndexSnapshot::Shard{
                .path = entry.path,
                .uri = entry.uri,
                .index = entry.index,
            });
    };
    for (const auto* entry : sorted_by_path(background_header_shards_))
        add(*entry);
    input.header_count = shards.size();
    for (const auto* entry : sorted_by_path(extra_cache_))
        add(*entry);
    project_index_header_count_ = input.header_count;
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
        auto& shards = snapshot->shards;
        for (auto& patch : input.patches) {
            const auto run_begin = shards.begin() + (patch.header ? 0 : input.header_count);
            const auto run_end = patch.header ? shards.begin() + input.header_count : shards.end();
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
    }

    for (size_t shard_slot = 0; shard_slot < snapshot->shards.size(); ++shard_slot) {
        const auto& shard = snapshot->shards[shard_slot];
        const auto& index = *shard.index;
        for (size_t i = 0; i < index.classes.size(); ++i)
            snapshot->class_slots[index.classes[i].name].emplace_back(shard_slot, i);
        for (size_t i = 0; i < index.typedefs.size(); ++i)
            if (is_specialization_typedef(index, index.typedefs[i]))
                snapshot->specialization_slots[index.typedefs[i].name].emplace_back(shard_slot,
                                                                                    i);
        // `pa::base_t`: the package-scoped spellings, under package_scoped_key().
        for (const auto& [key, i] : index.package_class_by_scoped_name)
            if (i < index.classes.size())
                snapshot->class_slots[key].emplace_back(shard_slot, i);
        for (const auto& [key, i] : index.package_type_by_scoped_name)
            if (i < index.typedefs.size() && is_specialization_typedef(index, index.typedefs[i]))
                snapshot->specialization_slots[key].emplace_back(shard_slot, i);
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
}

void Analyzer::put_extra_cache_locked(const std::string& uri, ExtraFileCacheEntry entry) const {
    // A shard rebuilt with the includes it had changes no includer.
    const auto previous = extra_cache_.find(uri);
    const bool same_includes = previous != extra_cache_.end() && previous->second.index &&
                               entry.index &&
                               previous->second.index->include_dependencies ==
                                   entry.index->include_dependencies;
    const auto generation = include_graph_generation_;
    note_shard_replaced_locked(uri, previous != extra_cache_.end() ? &previous->second : nullptr,
                               entry, /*header=*/false);
    // The erase is half of a replacement, which the line above already judged.
    const bool layout_dirty = project_index_layout_dirty_;
    erase_extra_cache_locked(uri);
    project_index_layout_dirty_ = layout_dirty;
    if (same_includes)
        include_graph_generation_ = generation;
    if (entry.index) {
        if (!same_includes && !entry.index->include_dependencies.empty())
            ++include_graph_generation_;
        for (const auto& dependency : entry.index->include_dependencies)
            extra_cache_includers_[dependency].insert(uri);
    }
    extra_cache_[uri] = std::move(entry);
}

void Analyzer::erase_extra_cache_locked(const std::string& uri) const {
    const auto it = extra_cache_.find(uri);
    if (it == extra_cache_.end())
        return;
    if (it->second.index) {
        if (!it->second.index->include_dependencies.empty())
            ++include_graph_generation_;
        for (const auto& dependency : it->second.index->include_dependencies) {
            const auto includers = extra_cache_includers_.find(dependency);
            if (includers == extra_cache_includers_.end())
                continue;
            includers->second.erase(uri);
            if (includers->second.empty())
                extra_cache_includers_.erase(includers);
        }
    }
    if (it->second.index)
        project_index_layout_dirty_ = true;
    extra_cache_.erase(it);
}

void Analyzer::clear_extra_cache_locked() const {
    ++include_graph_generation_;
    extra_cache_.clear();
    project_index_layout_dirty_ = true;
    extra_cache_includers_.clear();
}

void Analyzer::update_extra_cache_for_live_state_locked(
    std::shared_ptr<const DocumentState> state, SyntaxIndex index) {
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
    const auto previous = extra_cache_.find(uri);
    const bool same_entry = previous != extra_cache_.end() && previous->second.path == path_string;
    put_extra_cache_locked(uri, ExtraFileCacheEntry{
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
    schedule_background_project_publish_locked();

}
