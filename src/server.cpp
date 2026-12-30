#include "server.hpp"
#include "analyzer.hpp"
#include "string_utils.hpp"
#include "background_compiler.hpp"
#include "client_watch.hpp"
#include "config.hpp"
#include "cpu_budget.hpp"
#include "dynamic_file_index.hpp"
#include "filelist.hpp"
#include "request_pool.hpp"

// LspCpp headers
#include "LibLsp/JsonRpc/Condition.h"
#include "LibLsp/JsonRpc/Endpoint.h"
#include "LibLsp/JsonRpc/RemoteEndPoint.h"
// JsonReader, and with it the rapidjson value a request arrived as.
// harden_request_parsing() repairs that value in place; see its definition.
#include "LibLsp/JsonRpc/json.h"
#include "LibLsp/JsonRpc/stream.h"
#include "LibLsp/lsp/ProtocolJsonHandler.h"
#include "LibLsp/lsp/general/exit.h"
#include "LibLsp/lsp/general/initialize.h"
#include "LibLsp/lsp/general/initialized.h"
#include "LibLsp/lsp/general/lsServerCapabilities.h"
#include "LibLsp/lsp/general/lsTextDocumentClientCapabilities.h"
#include "LibLsp/lsp/general/shutdown.h"
#include "LibLsp/lsp/textDocument/did_change.h"
#include "LibLsp/lsp/textDocument/did_close.h"
#include "LibLsp/lsp/textDocument/did_open.h"
#include "LibLsp/lsp/textDocument/did_save.h"
#include "LibLsp/lsp/workspace/did_change_configuration.h"
#include "LibLsp/lsp/workspace/did_change_watched_files.h"
#include "LibLsp/lsp/workspace/didChangeWorkspaceFolders.h"
// Feature handlers
#include "LibLsp/JsonRpc/serializer.h"
#include "LibLsp/lsp/textDocument/completion.h"
#include "LibLsp/lsp/textDocument/declaration_definition.h"
#include "LibLsp/lsp/textDocument/formatting.h"
#include "LibLsp/lsp/textDocument/willSave.h"
#include "LibLsp/lsp/textDocument/hover.h"
#include "LibLsp/lsp/textDocument/inlayHint.h"
#include "LibLsp/lsp/textDocument/prepareRename.h"
#include "LibLsp/lsp/textDocument/publishDiagnostics.h"
#include "LibLsp/lsp/textDocument/range_formatting.h"
#include "LibLsp/lsp/textDocument/references.h"
#include "LibLsp/lsp/textDocument/foldingRange.h"
#include "LibLsp/lsp/client/unregisterCapability.h"
#include "LibLsp/lsp/textDocument/rename.h"
#include "LibLsp/lsp/textDocument/signature_help.h"
#include "LibLsp/lsp/windows/MessageNotify.h"
#include "LibLsp/lsp/workspace/execute_command.h"
#include "LibLsp/lsp/workspace/symbol.h"
#include "features/completion.hpp"
#include "features/document_highlight.hpp"
#include "features/selection_range.hpp"
#include "features/autoarg.hpp"
#include "features/autoff.hpp"
#include "features/autofunc.hpp"
#include "features/autoinst.hpp"
#include "features/autowire.hpp"
#include "features/code_action.hpp"
#include "features/connect.hpp"
#include "features/definition.hpp"
#include "features/diagram.hpp"
#include "features/folding_range.hpp"
#include "features/formatter.hpp"
#include "features/hover.hpp"
#include "features/inlay_hints.hpp"
#include "features/lint.hpp"
#include "features/references.hpp"
#include "features/rename.hpp"
#include "features/signature_help.hpp"
#include "features/workspace_symbols.hpp"
#include "features/document_symbols.hpp"
#include "syntax_index.hpp"
#include "thread.hpp"
#include <rapidjson/document.h>
#include <rapidjson/pointer.h>
#include <slang/syntax/SyntaxTree.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <limits>
#include <ranges>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

DEFINE_REQUEST_RESPONSE_TYPE(wp_inlayHintRefresh, JsonNull, JsonNull,
                             "workspace/inlayHint/refresh");

// lspcpp's own WindowShowMessage names the method "window/showMessage" (the
// notification) and cannot read the `null` a dismissed question answers.
DEFINE_REQUEST_RESPONSE_TYPE(Req_ShowMessageRequest, ShowMessageRequestParams,
                             optional<MessageActionItem>, "window/showMessageRequest");

/// `workspace.inlayHint.refreshSupport` from an `initialize` message, or nullopt
/// for any other message.  Read off the wire because lspcpp's workspace client
/// capabilities have no `inlayHint` member.
static std::optional<bool> inlay_hint_refresh_support_from_initialize(std::string_view raw) {
    if (raw.find("\"initialize\"") == std::string_view::npos)
        return std::nullopt;
    rapidjson::Document doc;
    doc.Parse(raw.data(), raw.size());
    if (doc.HasParseError() || !doc.IsObject())
        return std::nullopt;
    const auto method = doc.FindMember("method");
    if (method == doc.MemberEnd() || !method->value.IsString() ||
        std::string_view(method->value.GetString(), method->value.GetStringLength()) != "initialize")
        return std::nullopt;
    const auto* flag =
        rapidjson::Pointer("/params/capabilities/workspace/inlayHint/refreshSupport").Get(doc);
    return flag && flag->IsBool() && flag->GetBool();
}

// Local types for client/registerCapability with file watcher options.
// LibLsp's Registration struct omits registerOptions, so we define our own.
struct FileSystemWatcher {
    std::string globPattern;
    MAKE_SWAP_METHOD(FileSystemWatcher, globPattern);
};
MAKE_REFLECT_STRUCT(FileSystemWatcher, globPattern);

struct DidChangeWatchedFilesRegistrationOptions {
    std::vector<FileSystemWatcher> watchers;
    MAKE_SWAP_METHOD(DidChangeWatchedFilesRegistrationOptions, watchers);
};
MAKE_REFLECT_STRUCT(DidChangeWatchedFilesRegistrationOptions, watchers);

struct RegistrationWithOptions {
    std::string id;
    std::string method;
    DidChangeWatchedFilesRegistrationOptions registerOptions;
    MAKE_SWAP_METHOD(RegistrationWithOptions, id, method, registerOptions);
};
MAKE_REFLECT_STRUCT(RegistrationWithOptions, id, method, registerOptions);

struct RegistrationParamsWithOptions {
    std::vector<RegistrationWithOptions> registrations;
    MAKE_SWAP_METHOD(RegistrationParamsWithOptions, registrations);
};
MAKE_REFLECT_STRUCT(RegistrationParamsWithOptions, registrations);

DEFINE_REQUEST_RESPONSE_TYPE(Req_ClientRegisterFileWatchers, RegistrationParamsWithOptions,
                             JsonNull, "client/registerCapability");

struct StdOutStream : lsp::base_ostream<std::ostream> {
    explicit StdOutStream() : base_ostream<std::ostream>(std::cout) {}
    std::string what() override { return {}; }
};
struct StdInStream : lsp::base_istream<std::istream> {
    explicit StdInStream() : base_istream<std::istream>(std::cin) {}
    std::string what() override { return {}; }
    int get() override { return ended_ ? EOF : base_istream::get(); }
    /// Nothing after the message being read is read.
    void end() { ended_ = true; }

private:
    std::atomic<bool> ended_{false};
};

// ── Incremental-sync helpers ──────────────────────────────────────────────────

// Advance past col UTF-16 code units from pos, staying on the current line.
// One implementation, shared with the feature layer -- incremental sync and the
// rename safety check must agree byte for byte on where a column lands.
static size_t advance_utf16_cols(const std::string& text, size_t pos, int col) {
    return lsp_col_to_byte_offset(text, pos, col);
}

// Convert (line, col) LSP position to byte offset in text.
static size_t lsp_offset(const std::string& text, int line, int col) {
    return lsp_position_to_byte_offset(text, line, col);
}

// Compute two byte offsets in a single scan. Positions must be in document order
// (start before end); if not they are swapped and the result pair is returned
// in swapped order so callers always get (start_offset, end_offset).
static std::pair<size_t, size_t> lsp_offset_pair(const std::string& text,
                                                 int line1, int col1,
                                                 int line2, int col2) {
    // Ensure we scan in document order while preserving the caller-visible
    // ordering at the end.  LSP ranges are normally ordered, but the helper is
    // used by generic range utilities, so accepting reversed positions makes
    // the function defensive.
    bool swapped = (line1 > line2 || (line1 == line2 && col1 > col2));
    if (swapped) {
        std::swap(line1, line2);
        std::swap(col1, col2);
    }

    // Walk to the start of the first requested line once.
    int cur = 0;
    size_t pos = 0;
    while (pos < text.size() && cur < line1) {
        if (text[pos] == '\n')
            ++cur;
        ++pos;
    }
    const size_t line1_start = pos;

    // Important: compute both same-line offsets from the original line start.
    // A previous implementation set the second line start to the already
    // advanced first offset.  For a zero-width same-line insertion at column C,
    // that turned (C, C) into offsets (C, 2*C), causing didChange to delete
    // existing text after the cursor.
    size_t off1 = advance_utf16_cols(text, line1_start, col1);

    if (line1 == line2) {
        size_t off2 = advance_utf16_cols(text, line1_start, col2);
        if (swapped)
            std::swap(off1, off2);
        return {off1, off2};
    }

    // Different-line case: continue scanning from line1 start to line2 start,
    // then compute col2 relative to that true second-line start.
    pos = line1_start;
    while (pos < text.size() && cur < line2) {
        if (text[pos] == '\n')
            ++cur;
        ++pos;
    }
    const size_t line2_start = pos;
    size_t off2 = advance_utf16_cols(text, line2_start, col2);

    if (swapped)
        std::swap(off1, off2);
    return {off1, off2};
}

static lsPosition document_end_position(const DocumentState& state) {
    return lsPosition(state.end_line, state.end_character);
}

static lsTextEdit whole_document_edit(const DocumentState& state, const std::string& new_text) {
    lsTextEdit edit;
    edit.range.start = lsPosition(0, 0);
    edit.range.end = document_end_position(state);
    edit.newText = new_text;
    return edit;
}

static std::string slice_lsp_range(const std::string& text, const lsRange& range) {
    auto [start, end] = lsp_offset_pair(text,
        range.start.line, range.start.character,
        range.end.line, range.end.character);
    if (start > text.size()) start = text.size();
    if (end > text.size()) end = text.size();
    if (start > end) start = end;
    return text.substr(start, end - start);
}

static lsPosition lsp_position_at(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    const size_t nl = offset == 0 ? std::string::npos : text.rfind('\n', offset - 1);
    const size_t line_begin = nl == std::string::npos ? 0 : nl + 1;
    const int line = static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(line_begin), '\n'));
    return lsPosition(line, lsp_column_width(std::string_view(text).substr(line_begin, offset - line_begin)));
}

// The edit formatting `range` makes, from the whole-document `formatted_text`
// (see formatted_span()), or nothing when the range is already formatted.
static optional<lsTextEdit> range_format_edit(const std::string& old_text, const std::string& formatted_text,
                                              const lsRange& range) {
    auto [begin, end] = lsp_offset_pair(old_text, range.start.line, range.start.character,
                                        range.end.line, range.end.character);
    if (begin > end)
        std::swap(begin, end);
    const auto span = formatted_span(old_text, formatted_text, begin, end);
    if (!span)
        return {};
    lsTextEdit edit;
    edit.range = lsRange(lsp_position_at(old_text, span->source_begin), lsp_position_at(old_text, span->source_end));
    edit.newText = formatted_text.substr(span->formatted_begin, span->formatted_end - span->formatted_begin);
    if (edit.newText == old_text.substr(span->source_begin, span->source_end - span->source_begin))
        return {};
    return edit;
}

static std::string did_change_config_file(lsp::Any settings_any) {
    // LspCpp stores arbitrary JSON as lsp::Any.  Avoid reflected nested structs
    // here: GetFromMap() is convenient for flat maps, but nested user structs
    // require full Reflect() overloads.  The didChangeConfiguration payload is
    // tiny, so explicit maps are clearer and more robust.
    //
    // Expected shape from lua/lazyverilog/lsp.lua:
    //   { "lazyverilog": { "configFile": "/proj/lazyverilog.toml" } }
    std::map<std::string, lsp::Any> settings;
    try {
        settings_any.Get(settings);
    } catch (...) {
        // Settings are client-provided and optional.  Malformed payloads should
        // not fail configuration reload; fall back to root-based config lookup.
        return {};
    }

    auto lazy_it = settings.find("lazyverilog");
    if (lazy_it == settings.end())
        return {};

    std::map<std::string, lsp::Any> lazyverilog;
    try {
        lazy_it->second.Get(lazyverilog);
    } catch (...) {
        // Same best-effort rule as above: ignore non-object lazyverilog
        // settings rather than rejecting the whole LSP notification.
        return {};
    }

    auto file_it = lazyverilog.find("configFile");
    if (file_it == lazyverilog.end())
        return {};

    std::string config_file;
    try {
        file_it->second.GetForMapHelper(config_file);
    } catch (...) {
        // configFile is a hint from our client.  If it is not a string, the
        // server can still reload from the established workspace root.
        return {};
    }
    return config_file;
}

/// What a client's `initializationOptions` say about implicit projects:
///   { "lazyverilog": { "implicitProject": "off" | "workspace" | "auto",
///                      "implicitProjectExclude": ["glob", ...] } }
/// Best effort, like did_change_config_file(): a malformed value is ignored.
struct ImplicitProjectOptions {
    std::optional<ImplicitProjectMode> mode;
    std::optional<std::vector<std::string>> exclude;
};

static ImplicitProjectOptions implicit_project_options(lsp::Any options_any) {
    ImplicitProjectOptions result;
    std::map<std::string, lsp::Any> options;
    std::map<std::string, lsp::Any> lazyverilog;
    try {
        options_any.Get(options);
        auto lazy_it = options.find("lazyverilog");
        if (lazy_it == options.end())
            return result;
        lazy_it->second.Get(lazyverilog);
    } catch (...) {
        return result;
    }
    if (auto it = lazyverilog.find("implicitProject"); it != lazyverilog.end()) {
        std::string mode;
        try {
            it->second.GetForMapHelper(mode);
            result.mode = parse_implicit_project_mode(mode);
        } catch (...) {
        }
        if (!result.mode)
            std::cerr << "[lazyverilog] ignoring implicitProject \"" << mode
                      << "\": expected off, workspace or auto\n";
    }
    if (auto it = lazyverilog.find("implicitProjectExclude"); it != lazyverilog.end()) {
        std::vector<std::string> exclude;
        try {
            if (it->second.GetForMapHelper(exclude))
                result.exclude = std::move(exclude);
        } catch (...) {
        }
    }
    return result;
}

static std::string workspace_edit_json(const std::string& uri, const lsTextEdit& edit) {
    return "{\"changes\":{" + json_quoted(uri) +
           ":[{\"range\":{\"start\":{\"line\":" + std::to_string(edit.range.start.line) +
           ",\"character\":" + std::to_string(edit.range.start.character) +
           "},\"end\":{\"line\":" + std::to_string(edit.range.end.line) +
           ",\"character\":" + std::to_string(edit.range.end.character) +
           "}},\"newText\":" + json_quoted(edit.newText) + "}]}}";
}

static void append_rtl_tree_json(std::string& out, const RtlTreeNode& node, bool show_file,
                                 bool show_instance_name, size_t depth = 0) {
    constexpr size_t kMaxRtlTreeJsonDepth = 512;
    out += "{\"name\":";
    out += json_quoted(node.name);
    // Always include navigation metadata.  `rtltree.show_file` and
    // `rtltree.show_instance_name` control the rendered label in the client,
    // not whether <CR> can jump to a definition when that label is hidden.
    out += ",\"inst\":";
    out += json_quoted(node.inst);
    out += ",\"file\":";
    out += json_quoted(node.file);
    out += ",\"line\":";
    out += std::to_string(node.line);
    out += ",\"col\":";
    out += std::to_string(node.col);
    if (depth == 0) {
        out += ",\"show_file\":";
        out += show_file ? "true" : "false";
        out += ",\"show_instance_name\":";
        out += show_instance_name ? "true" : "false";
    }
    out += ",\"children\":[";
    if (depth < kMaxRtlTreeJsonDepth) {
        for (size_t i = 0; i < node.children.size(); ++i) {
            if (i > 0)
                out += ",";
            append_rtl_tree_json(out, node.children[i], show_file, show_instance_name, depth + 1);
        }
    }
    out += "]";
    if (node.recursive)
        out += ",\"recursive\":true";
    if (node.truncated || depth >= kMaxRtlTreeJsonDepth)
        out += ",\"truncated\":true";
    out += "}";
}

static std::string rtl_tree_json(const RtlTreeNode& node, bool show_file,
                                 bool show_instance_name) {
    std::string out;
    // Start with a modest reserve; recursive appends grow this single buffer
    // instead of allocating and copying one completed child JSON string per
    // hierarchy node.
    out.reserve(1024);
    append_rtl_tree_json(out, node, show_file, show_instance_name);
    return out;
}

static std::string apply_incremental_change(std::string text,
                                            const lsTextDocumentContentChangeEvent& chg) {
    if (!chg.range)
        return chg.text; // full-document replacement fallback
    auto [start, end] = lsp_offset_pair(text,
        chg.range->start.line, chg.range->start.character,
        chg.range->end.line, chg.range->end.character);
    if (start > text.size()) start = text.size();
    if (end > text.size()) end = text.size();
    if (start > end) start = end;
    text.replace(start, end - start, chg.text);
    return text;
}

static std::string path_to_file_uri(const std::filesystem::path& path) {
    return uri_from_path(path);
}

// ─────────────────────────────────────────────────────────────────────────────

struct StderrLog : public lsp::Log {
    void log(Level, std::wstring&& msg) override { std::wcerr << msg << L"\n"; }
    void log(Level, const std::wstring& msg) override { std::wcerr << msg << L"\n"; }
    void log(Level, std::string&& msg) override { std::cerr << msg << "\n"; }
    void log(Level, const std::string& msg) override { std::cerr << msg << "\n"; }
};


/// Whether @p raw is the `exit` notification.  In a document's text the quotes
/// are escaped, so hardly any other message is parsed here.
static bool is_exit(const std::string& raw) {
    if (raw.find("\"exit\"") == std::string::npos)
        return false;
    rapidjson::Document message;
    message.Parse(raw.c_str(), raw.size());
    if (message.HasParseError() || !message.IsObject())
        return false;
    const auto method = message.FindMember("method");
    return method != message.MemberEnd() && method->value.IsString() &&
           std::string_view(method->value.GetString()) == "exit";
}

/// How long a save or a command, which the user waits for, waits for the parse of
/// its file.  See the willSaveWaitUntil handler for the bounds.
static constexpr std::chrono::milliseconds kUserParseWait{800};

struct LazyVerilogServer::Impl {
    StderrLog log;
    // Completion providers are immutable after construction.  Keep the engine
    // owned by this server instance instead of using a function-local static
    // (global shared lifetime) or rebuilding providers on every keystroke.
    CompletionEngine completion_engine;
    std::shared_ptr<lsp::ProtocolJsonHandler> json_handler =
        std::make_shared<lsp::ProtocolJsonHandler>();
    std::shared_ptr<GenericEndpoint> endpoint = std::make_shared<GenericEndpoint>(log);
    // No workers of its own: `dispatcher` below handles the messages.
    RemoteEndPoint remote_endpoint{json_handler, endpoint, log, lsp::JSONStreamStyle::Standard, 0};
    // Two is enough to keep a whole-file request from standing in front of the
    // next one while still leaving the machine to the indexer; on a single-core
    // slice there is nothing to overlap with, and one worker keeps the handoff
    // without oversubscribing.
    RequestPool request_pool{available_cpu_count() > 1 ? 2u : 1u};
    std::shared_ptr<StdOutStream> output = std::make_shared<StdOutStream>();
    std::shared_ptr<StdInStream> input = std::make_shared<StdInStream>();
    /// Makes run() return.  Shared with the thread that reads the input, which
    /// may still be in notify() when this object is gone.
    std::shared_ptr<Condition<bool>> input_ended = std::make_shared<Condition<bool>>();
    /// The last textDocument/selectionRange answer; see that handler.  Only
    /// the dispatch thread touches it.
    SelectionRanges last_selection_answer;
    /// The dispatch thread.  One: it keeps LSP request handling serialized,
    /// which avoids historical allocator/runtime races and keeps mutable server
    /// state such as diagnostics/config notifications simple.  Expensive project
    /// indexing and optional semantic compilation still run on their own
    /// background workers.  Last, so that it is joined before what it uses goes.
    Thread dispatcher;

    ~Impl() {
        // A server that never ran: its messages are dropped, not finished.
        if (dispatcher.joinable()) {
            remote_endpoint.stop();
            dispatcher.join();
        }
    }
};

LazyVerilogServer::LazyVerilogServer(ImplicitProjectMode implicit_mode)
    : implicit_mode_(implicit_mode), impl_(std::make_unique<Impl>()) {
    // Only a prefetch hint for initialize, and only when the client sends no
    // root of its own.  Nothing is read from here: a file's config comes from
    // config_for(), which resolves that file's own project.
    root_ = std::filesystem::current_path();
    // One resolver decides all three of a file's answers: which config it is
    // served with, which defines and include directories it parses under, and
    // which directory its shards live in.  Handing the same one to the analyzer
    // means a file's project is worked out by one walk, cached once.
    analyzer_.set_project_root_resolver(root_resolver_);
    // Mirrors read by the handlers that run on the worker pool; see the
    // declarations.
    analyzer_.set_project_index_publish_callback([this] {
        // Through the same idle rule as a stale inlayHint answer: while the
        // user types, each keystroke's live shard publishes, and a refresh per
        // publish made Neovim re-ask for every visible buffer per keystroke.
        // A publish while idle (another file's index changed) still refreshes
        // at once.
        schedule_inlay_hint_refresh();

        // A project-index publish can change lint results in already-open
        // documents even when the edited file is a different open/filelist
        // buffer.  Example: editing memory.sv removes a port; memory_top.sv is
        // still open and has stale-AutoInst lint enabled.  Re-publish foreground
        // diagnostics for all open documents so those cross-file diagnostics are
        // refreshed as soon as the merged project index catches up.
        std::vector<std::string> open_uris;
        analyzer_.for_each_state(
            [&](const std::string& uri, const std::shared_ptr<const DocumentState>& state) {
                if (state)
                    open_uris.push_back(uri);
            });
        for (const auto& uri : open_uris)
            publish_diagnostics(uri);
    });
    // Hardcoded 250 ms shard-merge cadence.  This coalesces rapid shard
    // completions without exposing a knob most users never tune.
    analyzer_.set_project_index_publish_debounce_ms(250);
    // Once per typing burst: the parse queue stayed empty for the idle delay.
    // Neovim re-requests hints for every visible buffer on a refresh, so one
    // per parse would recompute other windows' files on every keystroke.
    analyzer_.set_parse_idle_callback([this] {
        if (inlay_hint_refresh_pending_.exchange(false))
            request_inlay_hint_refresh();
    });
    analyzer_.set_parse_complete_callback([this](const std::string& uri) {
        publish_diagnostics(uri);
        schedule_background_compilation();
    });
    background_compiler_ = std::make_unique<BackgroundCompiler>(
        [this] { return analyzer_.compilation_snapshot(); },
        [this](BackgroundCompileResult result) {
            std::unordered_set<std::string> uris_to_publish;
            auto publish_if_open = [&](const std::string& uri) {
                if (analyzer_.get_state(uri))
                    uris_to_publish.insert(uri);
            };

            // Semantic compilation can produce diagnostics for every file in
            // the design filelist, but publishing all of those diagnostics can
            // flood clients and burn shared filesystem / UI resources on large
            // HPC projects. Keep the cache complete, but only publish URIs that
            // are currently open in the editor. Open URIs from the just-finished
            // snapshot are included so previous diagnostics can be cleared when
            // a new compile produces no diagnostics for that buffer.
            for (const auto& uri : result.open_uris)
                publish_if_open(uri);
            for (const auto& uri : analyzer_.semantic_diagnostic_uris())
                publish_if_open(uri);
            for (const auto& [uri, _] : result.diagnostics_by_uri)
                publish_if_open(uri);
            analyzer_.set_semantic_diagnostics(std::move(result.diagnostics_by_uri),
                                               result.uri_versions);
            for (const auto& uri : uris_to_publish)
                publish_diagnostics(uri);
        });
    configure_background_compiler();
    schedule_background_compilation();
    register_handlers();
    // Runs on the thread that drains stdin, before each message is queued for a
    // handler.  This is the only vantage point from which a keystroke that has
    // arrived but not yet been applied is visible; see EditWatermark.  It must
    // stay cheap -- whatever it does, the server is not reading input meanwhile.
    impl_->remote_endpoint.setIncomingMessagePreview([this](const std::string& raw) {
        if (is_exit(raw))
            impl_->input->end();
        edit_watermark_.observe(raw);
        cancelled_requests_.observe(raw);
        // Read here rather than from the parsed request, for two reasons.
        // lspcpp's lsClientCapabilities has no `general` member, so the offer is
        // not in the request object at all; and this runs before the message is
        // queued, which is before the `initialize` handler configures the
        // project and starts indexing.  The index stores columns, so the
        // encoding has to be settled before the first shard is built.
        if (const auto refresh = inlay_hint_refresh_support_from_initialize(raw))
            inlay_hint_refresh_supported_.store(*refresh);
        if (auto encoding = position_encoding_from_initialize(raw)) {
            set_negotiated_position_encoding(*encoding);
            std::cerr << "[lazyverilog] position encoding: "
                      << position_encoding_name(*encoding) << "\n";
        }
    });
    impl_->remote_endpoint.setInputEnded(
        [ended = impl_->input_ended] { ended->notify(std::make_unique<bool>(true)); });
    impl_->remote_endpoint.startProcessingMessages(impl_->input, impl_->output);
    impl_->dispatcher = Thread([this] { impl_->remote_endpoint.handleMessages(); });
}

LazyVerilogServer::~LazyVerilogServer() {
    // Before anything below runs.  A worker answering a deferred request reads
    // analyzer_ and the background compiler, and this destructor is reached as
    // soon as run() returns.  run() drains the pool itself; a server that never
    // ran gets the same guarantee from here.
    impl_->request_pool.shutdown();
    // Implicit scans apply their result through the analyzer and the endpoint.
    // Each reads `stopping_` as its cancel flag (an unbounded one has no time
    // limit), as does one waiting on the user's answer, and one finishing now
    // applies nothing.
    stopping_ = true;
    // The entries stay: a running worker looks its own up when it finishes.
    std::vector<Thread> scans;
    {
        std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
        for (auto& [root, worker] : scan_workers_)
            scans.push_back(std::move(worker.thread));
    }
    std::cerr << "[lazyverilog] joining " << scans.size() << " implicit scan workers\n";
    for (auto& scan : scans)
        if (scan.joinable())
            scan.join();
    // Then the threads that publish on their own initiative.  A parse worker
    // calls back into publish_diagnostics(), which writes through
    // impl_->remote_endpoint -- and impl_ is the last member declared, so it is
    // the first one destroyed, well before ~Analyzer would have joined that
    // worker.  Under load that is a worker writing through a freed endpoint;
    // it reproduces as a SIGSEGV in RemoteEndPoint::sendMsg() with the main
    // thread already inside ~Analyzer, joining the thread that is crashing.
    //
    // Joining here is also what makes clearing the callback below safe: a
    // std::function cannot be reassigned while another thread is calling it.
    if (background_compiler_)
        background_compiler_->stop();
    analyzer_.stop();
    analyzer_.set_project_index_publish_callback({});
    analyzer_.set_parse_complete_callback({});
    analyzer_.set_parse_idle_callback({});
}

void LazyVerilogServer::run() {
    // The input ended, with `exit` or because the client went away.  What was
    // sent before is answered first; the reader queues nothing more, so nothing
    // runs while this object is taken down.  (When the client has gone and its
    // pipe is still open, the reader may be waiting in a read; it stops at the
    // next byte, see StdInStream::end().)
    impl_->input_ended->wait();
    impl_->remote_endpoint.finishMessages();
    impl_->dispatcher.join();
    impl_->request_pool.shutdown();

    // Stopped here, on the thread that started it, and never from a handler.
    //
    // `RemoteEndPoint::startProcessingMessages()` starts its reader thread and
    // only then stores the handle, and `stop()` reads that handle to detach it.
    // A session whose input is already buffered -- every CLI smoke test, and a
    // client that writes `initialize` and `exit` back to back -- can dispatch
    // `exit` before the store lands, so a stop() called from the dispatch
    // thread finds no handle, detaches nothing, and ~RemoteEndPoint then
    // destroys a still-joinable std::thread: std::terminate, SIGABRT, no
    // diagnostic.  Reproduced under load as roughly one run in ninety of the
    // initialize-then-exit session, on Linux as well as macOS.
    //
    // This call is on the same thread as startProcessingMessages(), so the
    // handle is visible by construction and the reader is always detached.
    try {
        impl_->remote_endpoint.stop();
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] endpoint stop during exit failed: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[lazyverilog] endpoint stop during exit failed\n";
    }
}

std::shared_ptr<const Config> LazyVerilogServer::config_for(std::string_view uri) const {
    // The file decides, not the session.  Two buffers open at once can belong
    // to different projects, and before this each was served whichever config
    // the editor's guessed root happened to name.
    auto info = root_resolver_->project_info(path_from_file_uri(std::string(uri)),
                                             ProjectRootResolver::PathKind::File);
    // An implicit project has no config to read: built-in defaults, the same
    // answer as a file in no project.
    return config_for_root(info && !info->implicit ? info->source_root
                                                   : std::filesystem::path{});
}

std::shared_ptr<const Config>
LazyVerilogServer::config_for_root(const std::filesystem::path& source_root) const {
    std::string key = source_root.string();

    {
        std::lock_guard<std::mutex> lock(config_cache_mutex_);
        if (auto it = config_cache_.find(key); it != config_cache_.end())
            return it->second;
    }

    // Parsed outside the lock: reading and validating TOML is filesystem work,
    // and a burst of didOpens in one project would otherwise serialize on it.
    // Two threads reaching the same root both parse, and whichever insert lands
    // first is the config both of them get -- the same trade the resolver and
    // the digest memo make, for the same reason.
    auto loaded = std::make_shared<const Config>(
        key.empty() ? Config{} : load_config(source_root));

    std::lock_guard<std::mutex> lock(config_cache_mutex_);
    auto [it, inserted] = config_cache_.emplace(std::move(key), std::move(loaded));
    return it->second;
}

bool LazyVerilogServer::discover_project_for(std::string_view uri) {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    auto info = root_resolver_->project_info(path_from_file_uri(std::string(uri)),
                                             ProjectRootResolver::PathKind::File);
    if (!info) {
        consider_vcs_root_for(uri);
        return false;
    }
    if (info->implicit)
        return false;
    if (!fold_project_root(info->source_root))
        return false;
    apply_project_inputs();
    return true;
}

bool LazyVerilogServer::fold_project_root(const std::filesystem::path& source_root) {
    const auto key = source_root.string();
    if (!discovered_roots_.insert(key).second)
        return false;
    if (!std::filesystem::is_regular_file(source_root / ProjectRootResolver::kMarker)) {
        // Deleted since it was discovered.  Recorded as seen either way, so a
        // rebuild does not try it again on every open file.
        return false;
    }

    // The merged lists serve two jobs that genuinely are session-wide:
    //
    //   * `project_files_` is *which* files to index.  One index covers every
    //     open project, so this has to be the union -- replacing it with the
    //     newest project's would unindex the files the user was just
    //     navigating.
    //   * the merged defines and include directories become the analyzer's
    //     *default* parse inputs, used for a file under no known project and by
    //     semantic compilation, which builds one slang Compilation and so can
    //     only have one preprocessor.
    //
    // How each file actually parses is registered per root just below, and does
    // not come from here.
    auto config = load_config(source_root);
    auto vcode = load_vcode(source_root, config);
    for (const auto* list : {&config.design.source_extensions, &config.design.header_extensions})
        project_extensions_.insert(list->begin(), list->end());

    const auto append_new = [](std::vector<std::string>& into,
                               const std::vector<std::string>& from) {
        for (const auto& value : from) {
            if (std::find(into.begin(), into.end(), value) == into.end())
                into.push_back(value);
        }
    };
    append_new(project_defines_, config.design.define);
    append_new(project_include_dirs_, vcode.include_dirs);

    // Files carry a parallel size vector used to order the index burst largest
    // first, so the two have to stay in step -- appending to one without the
    // other silently reorders somebody else's burst.
    //
    // Deduplicated through `project_file_set_`, not a linear scan of what is
    // already there: a filelist is thousands of entries on a real design, and
    // scanning the accumulated list per candidate makes discovering one project
    // quadratic in its own size -- paid on the didOpen that discovers it, which
    // is now the ordinary path for a client that sends no rootUri.
    //
    // The set is a member and not a local for the same reason one level up.
    // Rebuilt here per call, it made a *reload* quadratic in the number of
    // projects instead: reload_all_projects() re-folds every known root, so the
    // k-th fold rehashed everything the first k-1 had accumulated, on every
    // lazyverilog.toml save.
    project_file_set_.reserve(project_files_.size() + vcode.files.size());
    for (size_t i = 0; i < vcode.files.size(); ++i) {
        if (!project_file_set_.insert(vcode.files[i]).second)
            continue;
        project_files_.push_back(vcode.files[i]);
        project_file_sizes_.push_back(i < vcode.file_sizes.size() ? vcode.file_sizes[i] : 0);
    }

    // This project's own list, *before* that dedup rather than after it.  A file
    // two projects share belongs to both compilations -- dropping it from the
    // second because the first got there first would leave that project unable
    // to resolve a module its filelist names.
    const size_t project_file_count = vcode.files.size();
    project_compilation_inputs_.push_back(ProjectCompilationInputs{
        .root = source_root,
        .files = std::move(vcode.files),
        .background_compilation = config.compilation.background_compilation,
    });

    // How files under this root preprocess.  This is the per-file half, and it
    // does not merge: a file under this root is parsed with exactly this
    // project's defines and include directories, whatever any other project
    // configures.
    //
    // Deferred, not because the burst is unwanted but because apply_project_inputs()
    // is the one that starts it.  Every caller folds and then applies, and a
    // generation scheduled here would parse the filelist as it stood *before*
    // this project joined it -- superseded before it could commit, but not
    // before its workers had spent a full reindex.
    analyzer_.set_parse_inputs_for_root(source_root, config.design.define, vcode.include_dirs,
                                        Analyzer::Reindex::Deferred);

    // Every filelist this project actually read, `-f` chain included.  The
    // client is asked to watch `.f` and `.vf`, and without this there was
    // nothing to compare a reported one against, so the report was dropped and
    // the project went on indexing the list as it stood at launch.
    //
    // This replaces a `project_vcode_path_` that recorded the filelist of
    // whichever project was folded last and was handed to the analyzer as
    // `filelist_path`, where it was stored in a member nothing ever read.  One
    // project's path could not answer this question anyway.
    project_filelists_.insert(vcode.filelists.begin(), vcode.filelists.end());

    std::cerr << "[lazyverilog] project " << key << " (" << project_file_count << " files)\n";
    return true;
}

void LazyVerilogServer::apply_project_inputs() {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    any_project_compiles_ = std::any_of(
        project_compilation_inputs_.begin(), project_compilation_inputs_.end(),
        [](const ProjectCompilationInputs& project) { return project.background_compilation; });
    // Compilation inputs first: they carry which files an explicit filelist
    // names, which the reindex set_project_config() starts parses with.
    analyzer_.set_project_compilation_inputs(project_compilation_inputs_);
    analyzer_.set_project_config(project_defines_, project_include_dirs_, project_files_,
                                 index_cache_storage_, project_file_sizes_);
    // A project with its own extensions (#215) changes what the client has to
    // watch.  Once per fold batch, never per request.
    if (auto watched = watched_extensions(project_extensions_); watched != watched_extensions_) {
        watched_extensions_ = std::move(watched);
        analyzer_.set_watched_extensions(watched_extensions_);
        if (file_watchers_registered_)
            register_file_watchers(true);
    }
    configure_background_compiler();
    schedule_background_compilation();
}

void LazyVerilogServer::reload_all_projects() {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    // Everything is re-derived, so the accumulators start empty.  Replacing
    // them with only the saved config's project is what this replaced: it
    // dropped every other open project's files from the index until one of its
    // buffers was opened again.
    const auto previously_known = discovered_roots_;
    discovered_roots_.clear();
    project_defines_.clear();
    project_include_dirs_.clear();
    project_files_.clear();
    project_file_sizes_.clear();
    project_file_set_.clear();
    project_compilation_inputs_.clear();
    project_filelists_.clear();
    project_extensions_.clear();

    // The prefetch root first, then every root discovered since.  Which one
    // leads is arbitrary but must be *stable*: fold order decides the order of
    // the merged defines and `+incdir+` below.  `root_` is fixed at initialize
    // and never moves, which is what makes this order the same on every reload.
    if (!root_.empty()) {
        if (auto info = root_resolver_->project_info(root_); info && !info->implicit)
            fold_project_root(info->source_root);
    }
    for (const auto& root : previously_known)
        fold_project_root(std::filesystem::path(root));

    // And the open buffers, last.  A lazyverilog.toml created just now makes a
    // project that no root in either set above names, and the buffer that now
    // belongs to it has long since sent its didOpen.
    //
    // Collected and sorted before folding, rather than folded as they are
    // visited: the open documents come out of a hash map, and fold order
    // decides the order of the merged defines and `+incdir+` entries.  Those
    // are the analyzer's *defaults*, whose digest keys every shard belonging to
    // a file under no project -- so an arbitrary order would invalidate a
    // different arbitrary subset of them on each save, and would let a header
    // searched for through the defaults resolve differently from one reload to
    // the next.  `previously_known` is ordered for the same reason.
    {
        std::set<std::string> open_roots;
        analyzer_.for_each_state([&](const std::string& open_uri,
                                     const std::shared_ptr<const DocumentState>& doc) {
            if (!doc)
                return;
            if (auto info = root_resolver_->project_info(path_from_file_uri(open_uri),
                                                        ProjectRootResolver::PathKind::File);
                info && !info->implicit)
                open_roots.insert(info->source_root.string());
        });
        for (const auto& root : open_roots)
            fold_project_root(std::filesystem::path(root));
    }

    // Implicit projects after every explicit one, so a file both name is
    // indexed once, in the explicit project's place.  A root a toml now
    // governs -- written at it or above it -- is released, and its shards in
    // the user's cache with it.
    {
        std::vector<std::filesystem::path> implicit_roots;
        for (auto it = implicit_scans_.begin(); it != implicit_scans_.end();) {
            const std::filesystem::path root(it->first);
            auto info = root_resolver_->project_info(root);
            if (info && !info->implicit) {
                std::cerr << "[lazyverilog] implicit project " << it->first << " released: "
                          << (info->source_root / ProjectRootResolver::kMarker).string()
                          << " governs it\n";
                if (auto shards = IndexCache::implicit_directory_for(root)) {
                    std::error_code ec;
                    std::filesystem::remove_all(*shards, ec);
                }
                it = implicit_scans_.erase(it);
                continue;
            }
            fold_implicit_root(it->first, it->second);
            implicit_roots.push_back(root);
            ++it;
        }
        // Before the reindex apply_project_inputs() starts: its workers decide
        // each file's project, and so its shard directory, through this.
        root_resolver_->set_implicit_roots(std::move(implicit_roots));
    }

    apply_project_inputs();
}

void LazyVerilogServer::fold_implicit_root(const std::string& root, const ImplicitScan& scan) {
    project_file_set_.reserve(project_files_.size() + scan.files.size());
    for (size_t i = 0; i < scan.files.size(); ++i) {
        if (!project_file_set_.insert(scan.files[i]).second)
            continue;
        project_files_.push_back(scan.files[i]);
        project_file_sizes_.push_back(scan.file_sizes[i]);
    }
    // Defines are never guessed: a wrong one flips an `ifdef and parses a
    // different design.  The include path is every directory holding a header.
    analyzer_.set_parse_inputs_for_root(root, {}, scan.include_dirs,
                                        Analyzer::Reindex::Deferred);
}

void LazyVerilogServer::consider_implicit_root(const std::filesystem::path& root) {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    if (implicit_mode_ == ImplicitProjectMode::Off || stopping_)
        return;
    std::error_code ec;
    if (root.empty() || !std::filesystem::is_directory(root, ec))
        return;
    const auto normalized = normalize_filesystem_path(root);
    const auto key = normalized.string();
    if (!implicit_considered_.insert(key).second)
        return;
    if (is_refused_implicit_root(normalized)) {
        // Logged, not shown: launching the editor in the home directory is
        // ordinary, and a popup on every such session would be noise.
        std::cerr << "[lazyverilog] not scanning " << key
                  << " as an implicit project: a home directory, filesystem root or cache\n";
        return;
    }
    if (auto info = root_resolver_->project_info(normalized); info && !info->implicit)
        return; // a lazyverilog.toml at or above it already makes it a project
    // Asked for again: rebuilt, whatever the scan finds.
    request_implicit_scan(key, /*rebuild=*/true);
}

uint64_t LazyVerilogServer::request_implicit_scan(const std::string& key, bool rebuild) {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    const auto request = ++scan_requests_;
    // Join the workers that finished.  Each set `done` as its last act under
    // this lock, so the join does not wait on anything.
    for (auto it = scan_workers_.begin(); it != scan_workers_.end();) {
        if (!it->second.done) {
            ++it;
            continue;
        }
        if (it->second.thread.joinable())
            it->second.thread.join();
        it = scan_workers_.erase(it);
    }
    const auto [entry, starts] = scan_workers_.try_emplace(key);
    auto& worker = entry->second;
    worker.requested = request;
    worker.rebuild |= rebuild;
    if (!starts)
        return request; // it scans once more when this pass ends
    worker.thread = Thread([this, key, exclude = implicit_exclude_] {
        const auto set_asking = [this, &key](bool asking) {
            std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
            scan_workers_.at(key).asking = asking;
            scan_cv_.notify_all();
        };
        for (;;) {
            ImplicitScanLimits limits;
            limits.cancel = &stopping_;
            uint64_t serving = 0;
            bool rebuild = false;
            {
                std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
                auto& self = scan_workers_.at(key);
                serving = self.requested;
                rebuild = std::exchange(self.rebuild, false);
                // The limits are for a folder nobody knows.  One that is indexed
                // must not drop out, or put the question, because a file was
                // added to it; only the user's own rescan asks again.
                limits.unbounded = !rebuild && implicit_scans_.contains(key);
            }
            // A link that became a file still has its target's path there.
            invalidate_normalized_path_cache();
            auto scan = scan_implicit_root_with_consent(
                key, exclude, limits, implicit_consent_, [&](const std::string& reason) {
                    set_asking(true);
                    auto answer = ask_to_index_past_limit(key, reason);
                    set_asking(false);
                    return answer;
                });
            const auto unreadable = scan.unreadable;
            apply_implicit_scan(key, std::move(scan), rebuild);
            std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
            auto& self = scan_workers_.at(key);
            self.unreadable = unreadable;
            self.served = serving;
            self.done = self.requested == serving || stopping_;
            scan_cv_.notify_all();
            if (self.done)
                return;
        }
    });
    return request;
}

void LazyVerilogServer::rescan_for_files(const std::vector<std::filesystem::path>& paths) {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    std::set<std::string> roots;
    for (const auto& path : paths) {
        for (const auto& [root, worker] : scan_workers_)
            if (!worker.done && path_is_within(path, std::filesystem::path(root)) &&
                !implicit_scan_skips(path.lexically_relative(root).generic_string(),
                                     implicit_exclude_))
                roots.insert(root);
        const auto info = root_resolver_->project_info(path, ProjectRootResolver::PathKind::File);
        if (!info || !info->implicit)
            continue;
        const auto scan = implicit_scans_.find(info->source_root.string());
        if (scan == implicit_scans_.end() || roots.contains(scan->first))
            continue;
        std::error_code ec;
        const bool exists = std::filesystem::is_regular_file(path, ec);
        if (exists == scan->second.lists(path.string()))
            continue;
        if (exists && implicit_scan_skips(path.lexically_relative(info->source_root).generic_string(),
                                          implicit_exclude_))
            continue;
        roots.insert(scan->first);
    }
    for (const auto& root : roots)
        request_implicit_scan(root, /*rebuild=*/false);
}

void LazyVerilogServer::refresh_implicit_projects_for_rename(const std::filesystem::path& path) {
    constexpr std::chrono::seconds kLongest{30};
    const auto normalized = normalize_filesystem_path(path);
    if (const auto info =
            root_resolver_->project_info(normalized, ProjectRootResolver::PathKind::File);
        info && !info->implicit)
        return;
    std::unique_lock<std::recursive_mutex> lock(projects_mutex_);
    // Every indexed folder, not only that of the file: what is renamed can be
    // declared in another one, or be used there.
    std::map<std::string, uint64_t> awaited;
    for (const auto& [root, scan] : implicit_scans_)
        awaited[root] = request_implicit_scan(root, /*rebuild=*/false);
    // And one that is listed for the first time and will hold the file.
    for (const auto& [root, worker] : scan_workers_)
        if (!worker.done && !awaited.contains(root) &&
            path_is_within(normalized, std::filesystem::path(root)))
            awaited[root] = worker.requested;

    const auto asked = [&](const auto& each) {
        const auto worker = scan_workers_.find(each.first);
        return worker != scan_workers_.end() && worker->second.asking;
    };
    const auto served = [&](const auto& each) {
        const auto worker = scan_workers_.find(each.first);
        return worker == scan_workers_.end() || worker->second.served >= each.second;
    };
    const bool settled = scan_cv_.wait_for(lock, kLongest, [&] {
        return stopping_ || std::ranges::any_of(awaited, asked) ||
               std::ranges::all_of(awaited, served);
    });
    if (const auto root = std::ranges::find_if(awaited, asked); root != awaited.end())
        throw RenameRefused("whether to index " + root->first +
                            " is still to be answered; not renaming before that");
    if (!settled)
        throw RenameRefused(Analyzer::kStillReading);
    for (const auto& [root, request] : awaited)
        if (const auto worker = scan_workers_.find(root);
            worker != scan_workers_.end() && !worker->second.unreadable.empty())
            throw RenameRefused("cannot read the directory " + worker->second.unreadable +
                                "; not renaming, because uses there would be left behind");
}

Analyzer::NotIndexed
LazyVerilogServer::not_indexed_for_rename(const std::filesystem::path& path) {
    Analyzer::NotIndexed result;
    const auto normalized = normalize_filesystem_path(path);
    const auto add = [&](const std::vector<std::string>& files) {
        result.files.insert(result.files.end(), files.begin(), files.end());
    };
    std::set<std::string> explicit_roots, beside;
    std::vector<std::string> exclude;
    {
        std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
        for (const auto& [root, scan] : implicit_scans_) {
            add(scan.files); // one the parser gave up on has no index
            add(scan.headers);
            add(scan.others);
            if (!scan.denied.empty())
                result.unlisted.emplace_back(root, "cannot read the directory " + scan.denied);
        }
        const auto info =
            root_resolver_->project_info(normalized, ProjectRootResolver::PathKind::File);
        if (!info)
            for (const auto& [root, reason] : implicit_over_limit_)
                if (path_is_within(normalized, std::filesystem::path(root)))
                    result.unlisted.emplace_back("", root + " is not indexed (" + reason + ")");
        explicit_roots = discovered_roots_;
        // A filelist can name files and folders to include from beside its
        // project's folder.  Of those only
        // the folders themselves: what is under one can be anything, up to a home.
        exclude = implicit_exclude_;
        const auto add_beside = [&](const std::filesystem::path& dir) {
            if (beside.contains(dir.string()))
                return;
            const auto within = [&](const auto& root) {
                return path_is_within(dir, std::filesystem::path(root));
            };
            if (std::ranges::none_of(explicit_roots, within) &&
                std::ranges::none_of(implicit_scans_ | std::views::keys, within))
                beside.insert(dir.string());
        };
        for (const auto& file : project_files_)
            add_beside(std::filesystem::path(file).parent_path());
        for (const auto& dir : resolve_include_dirs(project_include_dirs_))
            add_beside(dir);
    }
    const auto list = [&](const std::string& root, const DesignConfig* design) {
        ImplicitScanLimits limits;
        limits.cancel = &stopping_;
        limits.explicit_root = design;
        limits.top_only = !design;
        // Only time ends it: a tree of any size may stand around a filelist.
        limits.max_source_files = limits.max_dir_entries = std::numeric_limits<size_t>::max();
        limits.max_time = std::chrono::seconds(30);
        const auto scan = scan_implicit_root(root, design ? exclude : std::vector<std::string>{}, limits);
        const auto& of = design ? root : std::string();
        if (scan.over_limit)
            result.unlisted.emplace_back(of, "cannot list " + root + " (" +
                                                 scan.over_limit_reason + ")");
        else if (const auto& dir = scan.denied.empty() ? scan.unreadable : scan.denied;
                 !dir.empty())
            result.unlisted.emplace_back(of, "cannot read the directory " + dir);
        add(scan.files);
        add(scan.headers);
        add(scan.others);
    };
    for (const auto& root : explicit_roots)
        list(root, &config_for_root(root)->design);
    for (const auto& dir : beside)
        list(dir, nullptr);
    return result;
}

void LazyVerilogServer::consider_vcs_root_for(std::string_view uri) {
    if (implicit_mode_ != ImplicitProjectMode::Auto)
        return;
    const auto dir = std::filesystem::path(path_from_file_uri(std::string(uri))).parent_path();
    if (dir.empty() || !vcs_checked_dirs_.insert(dir.string()).second)
        return;
    if (auto vcs = find_vcs_root(dir))
        consider_implicit_root(*vcs);
}

void LazyVerilogServer::apply_implicit_scan(const std::string& root, ImplicitScan scan,
                                            bool rebuild) {
    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
    if (stopping_)
        return;
    // A workspace folder removed while the scan ran, or while the user was
    // asked about it, is no project any more.
    if (!implicit_considered_.count(root))
        return;
    if (scan.over_limit) {
        // The user was asked (ask_to_index_past_limit()) and said no, or will
        // be asked again.
        std::cerr << "[lazyverilog] not indexing " << root << " as an implicit project ("
                  << scan.over_limit_reason << ")\n";
        implicit_over_limit_[root] = scan.over_limit_reason;
        // A rescan that crossed a limit takes the earlier scan down with it.
        if (implicit_scans_.erase(root))
            reload_all_projects();
        return;
    }
    implicit_over_limit_.erase(root);
    if (const auto known = implicit_scans_.find(root);
        !rebuild && known != implicit_scans_.end() &&
        (!scan.unreadable.empty() || known->second.same_project(scan))) {
        known->second.others = std::move(scan.others);
        known->second.denied = std::move(scan.denied);
        return;
    }
    // Files came or went, perhaps unreported: see didChangeWatchedFiles.  One of
    // them can be a lazyverilog.toml, which the scan stops at.
    invalidate_config_cache();
    std::cerr << "[lazyverilog] implicit project " << root << " (" << scan.files.size()
              << " files, " << scan.include_dirs.size() << " include dirs)\n";
    implicit_scans_[root] = std::move(scan);
    reload_all_projects();
    // Open buffers under the root parsed before its include path existed, and
    // no edit is coming to parse them again.
    analyzer_.reparse_open_documents_under(std::filesystem::path(root));
}

std::optional<bool> LazyVerilogServer::ask_to_index_past_limit(const std::string& root,
                                                             const std::string& reason) {
    static const std::string kIndex = "Index anyway";
    static const std::string kSkip = "Skip";
    const std::string too_large =
        "lazyverilog: " + root + " is too large to index without a config (" + reason + ").";
    std::optional<lsp::future<lsp::ResponseOrError<Req_ShowMessageRequest::response>>> answer;
    {
        std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
        try {
            auto req = impl_->remote_endpoint.createRequest<Req_ShowMessageRequest::request>();
            req.params.type = lsMessageType::Warning;
            req.params.message = too_large + " Index it anyway? A lazyverilog.toml, or "
                                             "implicitProjectExclude, avoids this question.";
            MessageActionItem index;
            index.title = kIndex;
            MessageActionItem skip;
            skip.title = kSkip;
            req.params.actions = {index, skip};
            answer.emplace(impl_->remote_endpoint.send(req));
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] showMessageRequest error: " << e.what() << "\n";
        }
    }
    const std::string no_question =
        too_large + " Add a lazyverilog.toml, or narrow it with implicitProjectExclude.";
    if (!answer) {
        show_warning(no_question);
        return false;
    }
    // The scan worker waits for the user, however long; shutdown does not.
    while (answer->wait_for(std::chrono::milliseconds(200)) != lsp::future_status::ready)
        if (stopping_)
            return std::nullopt;
    const auto reply = answer->get();
    // A client that cannot ask: warn as before the question existed.
    if (reply.IsError()) {
        show_warning(no_question);
        return false;
    }
    // A dismissed question answers null: no.
    return reply.response.result && reply.response.result->title == kIndex;
}

void LazyVerilogServer::show_warning(const std::string& message) {
    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    try {
        Notify_ShowMessage::notify note;
        note.params.type = lsMessageType::Warning;
        note.params.message = message;
        impl_->remote_endpoint.sendNotification(note);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] showMessage error: " << e.what() << "\n";
    }
}

void LazyVerilogServer::register_file_watchers(bool replace) {
    // Register file watchers so the client sends workspace/didChangeWatchedFiles
    // when SV/V/header/filelist files change on disk (e.g. git revert, checkout).
    //
    // A client watches under the workspace folders it has when the
    // registration arrives (Neovim's _watchfiles.lua reads them there, once),
    // so a folder added later goes unwatched.  `replace` drops the old
    // registration and makes a new one that covers every current folder, or
    // the extensions a newly folded project adds.  (Dynamic registration is
    // only ruled out for folding/inlay hints; watchers have always used it.)
    std::lock_guard<std::recursive_mutex> projects_lock(projects_mutex_);
    file_watchers_registered_ = true;
    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    if (replace) {
        try {
            auto req =
                impl_->remote_endpoint.createRequest<Req_ClientUnregisterCapability::request>();
            Unregistration unreg;
            unreg.id = "lazyverilog-file-watcher";
            unreg.method = "workspace/didChangeWatchedFiles";
            req.params.unregisterations = {std::move(unreg)};
            (void)impl_->remote_endpoint.send(req);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] unregisterCapability error: " << e.what() << "\n";
        }
    }
    try {
        auto req =
            impl_->remote_endpoint.createRequest<Req_ClientRegisterFileWatchers::request>();
        RegistrationWithOptions reg;
        reg.id = "lazyverilog-file-watcher";
        reg.method = "workspace/didChangeWatchedFiles";
        // Built from the same list OpenParseHeaderCache caches by: an
        // extension the client is not asked to watch is one nothing would
        // ever report a change for.
        for (const auto& ext : watched_extensions_)
            reg.registerOptions.watchers.push_back({"**/*" + ext});
        // The config itself.  ProjectRootResolver's freshness windows say
        // they are a backstop and that "the client's watcher fires
        // invalidate()" for a config that appears or moves -- but no
        // watcher asked for one, so nothing ever did.  A lazyverilog.toml
        // written by a git checkout, a branch switch or a terminal reached
        // the server only once one of its buffers was saved from an editor
        // that sends didChangeConfiguration, and until then every file
        // under it kept the config it was resolved with.
        reg.registerOptions.watchers.push_back(
            {"**/" + std::string(ProjectRootResolver::kMarker)});
        req.params.registrations = {std::move(reg)};
        (void)impl_->remote_endpoint.send(req);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] registerCapability error: " << e.what() << "\n";
    }
}

void LazyVerilogServer::invalidate_config_cache() {
    root_resolver_->invalidate();
    // The other process-wide memo of a filesystem answer.  A config appearing or
    // moving means the tree has been rearranged, which is exactly when a
    // remembered path resolution can have stopped being true.
    invalidate_normalized_path_cache();
    // And `include completion's directory listings, under the same rule.
    invalidate_include_dir_listings();
    {
        std::lock_guard<std::mutex> lock(config_cache_mutex_);
        config_cache_.clear();
    }
    // Which projects are known is not cleared here: reload_all_projects() owns
    // that, and it re-derives the accumulated inputs at the same time.  Clearing
    // it here instead left the analyzer holding a filelist no longer backed by
    // any recorded root.
}

void LazyVerilogServer::schedule_inlay_hint_refresh() {
    if (!inlay_hint_refresh_supported_.load())
        return;
    inlay_hint_refresh_pending_.store(true);
    analyzer_.request_parse_idle_notification();
}

void LazyVerilogServer::request_inlay_hint_refresh() {
    // No `[inlay_hint].enable` guard: there is no one config to read it from,
    // and asking the client to re-request costs a round trip that the handler
    // answers with nothing when the file's own project has hints off.  Guarding
    // on any single project's setting would suppress the refresh for every
    // other project's files.
    //
    // A client that did not offer `workspace.inlayHint.refreshSupport` may not
    // handle the request at all.
    if (!impl_ || !inlay_hint_refresh_supported_.load())
        return;

    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    try {
        auto req = impl_->remote_endpoint.createRequest<wp_inlayHintRefresh::request>();
        req.params = JsonNull{};
        (void)impl_->remote_endpoint.send(req);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] inlayHint refresh error: " << e.what() << "\n";
    }
}

bool LazyVerilogServer::any_project_compiles() const {
    // `[compilation]` is per project like every other per-file answer, but the
    // *worker* is one: it is a debounce timer and a thread, not a policy.  So it
    // runs when anybody wants it and each project's switch is honoured where the
    // work actually happens -- the group it contributes, and the publish for its
    // own buffers.
    //
    // The projects are the whole answer.  A session config used to be ORed in
    // here as well, read from whichever directory the server happened to be
    // launched in when the client sent no rootUri -- so the same tree compiled
    // or did not depending on where the editor was started from.
    //
    // Read from the atomic apply_project_inputs() publishes: parse workers ask
    // this after every parse, and the accumulators are not theirs to read.
    return any_project_compiles_;
}

std::vector<ParseDiagInfo> LazyVerilogServer::semantic_diagnostics_for(const std::string& uri,
                                                                       const Config& config) const {
    if (!config.compilation.background_compilation)
        return {};
    return analyzer_.semantic_diagnostics(uri);
}

void LazyVerilogServer::configure_background_compiler() {
    if (!background_compiler_)
        return;

    const bool enabled = any_project_compiles();
    // Whether to run at all is the only thing the projects decide here.  The
    // coalescing window is the compiler's own kCompilationDebounce: one timer
    // serves every project, so a per-project setting for it could only ever
    // have meant "whichever project's config was read last".
    background_compiler_->configure(BackgroundCompilerConfig{.enabled = enabled});

    if (!enabled)
        analyzer_.clear_all_semantic_diagnostics();
}

void LazyVerilogServer::schedule_background_compilation() {
    // One Compilation per project, each over that project's own filelist and
    // its own defines -- see compilation_snapshot() in analyzer.cpp.  A run is
    // scheduled when any project wants one; which projects it actually compiles
    // is decided there.
    if (!background_compiler_ || !any_project_compiles())
        return;
    background_compiler_->schedule();
}

void LazyVerilogServer::publish_config_diagnostic(const ConfigWarning* warning) {
    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    try {
        if (!config_diagnostic_uri_.empty()) {
            Notify_TextDocumentPublishDiagnostics::notify clear;
            clear.params.uri.raw_uri_ = config_diagnostic_uri_;
            impl_->remote_endpoint.sendNotification(clear);
            config_diagnostic_uri_.clear();
        }

        if (!warning || warning->message.empty() || warning->path.empty())
            return;

        Notify_TextDocumentPublishDiagnostics::notify notif;
        notif.params.uri.raw_uri_ = path_to_file_uri(warning->path);
        config_diagnostic_uri_ = notif.params.uri.raw_uri_;

        lsDiagnostic diag;
        const auto line = warning->line > 0 ? static_cast<int>(warning->line - 1) : 0;
        const auto column = warning->column > 0 ? static_cast<int>(warning->column - 1) : 0;
        diag.range.start = lsPosition(line, column);
        diag.range.end = lsPosition(line, column + 1);
        diag.severity = lsDiagnosticSeverity::Warning;
        diag.source = std::string("lazyverilog");
        diag.message = warning->message;
        notif.params.diagnostics.push_back(std::move(diag));
        impl_->remote_endpoint.sendNotification(notif);
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] config diagnostic error: " << e.what() << "\n";
    }
}

void LazyVerilogServer::publish_diagnostics(const std::string& uri) {
    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    try {
        auto state = analyzer_.get_state(uri);
        // This file's config: every answer below is a per-document question,
        // and two buffers open at once can belong to different projects.
        const auto file_config = config_for(uri);
        std::unordered_map<std::string, std::vector<ParseDiagInfo>> diags_by_uri;
        diags_by_uri[uri];
        if (state) {
            auto add_diag = [&](ParseDiagInfo diag) {
                auto target_uri = diag.uri.empty() ? uri : diag.uri;
                diag.uri.clear();
                diags_by_uri[target_uri].push_back(std::move(diag));
            };
            for (auto diag : state->parse_diagnostics)
                add_diag(std::move(diag));

            // Most lint rules need only the current file's live SyntaxTree.
            // The stale AutoInst check also needs module declarations from
            // closed/project files.  Current/open-file facts are derived from
            // the AST inside run_lint(); closed/project facts come from the
            // latest immutable background-published index snapshot.  Do not
            // synchronously parse, copy, or merge the full design filelist on
            // every edit.
            std::shared_ptr<const ProjectIndexSnapshot> project_lint_index;
            if (file_config->lint.instance.enable &&
                file_config->lint.instance.stale_instance_diagnostic)
                project_lint_index = analyzer_.project_index_snapshot();

            auto lint_diags = std::make_shared<const std::vector<ParseDiagInfo>>(
                run_lint(*state, file_config->lint, project_lint_index.get()));
            for (auto diag : *lint_diags)
                add_diag(std::move(diag));
            std::lock_guard<std::mutex> lock(published_lint_mutex_);
            published_lint_[uri] = {state, std::move(lint_diags)};
        }

        // Gated on this file's own project, inside semantic_diagnostics_for().
        auto semantic_diags = semantic_diagnostics_for(uri, *file_config);
        auto& semantic_target = diags_by_uri[uri];
        semantic_target.insert(semantic_target.end(),
                               std::make_move_iterator(semantic_diags.begin()),
                               std::make_move_iterator(semantic_diags.end()));

        auto& previously_published = diagnostic_uris_by_owner_[uri];
        for (const auto& old_uri : previously_published)
            diags_by_uri.try_emplace(old_uri);
        previously_published.clear();

        for (auto& [target_uri, all_diags] : diags_by_uri) {
            // One macro invocation expands its body N times, and slang reports
            // a problem inside that body once per expansion at the same
            // invocation location.  Publish each distinct problem once.
            dedup_parse_diagnostics(all_diags);

            Notify_TextDocumentPublishDiagnostics::notify notif;
            notif.params.uri.raw_uri_ = target_uri;
            for (const auto& d : all_diags) {
                lsDiagnostic ld;
                ld.range.start = lsPosition(d.line, d.col);
                ld.range.end = ld.range.start;
                switch (d.severity) {
                case 1:
                    ld.severity = lsDiagnosticSeverity::Error;
                    break;
                case 2:
                    ld.severity = lsDiagnosticSeverity::Warning;
                    break;
                default:
                    ld.severity = lsDiagnosticSeverity::Information;
                    break;
                }
                ld.source = std::string("lazyverilog");
                ld.message = d.message;
                notif.params.diagnostics.push_back(std::move(ld));
            }
            impl_->remote_endpoint.sendNotification(notif);
            previously_published.insert(target_uri);
        }
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] publishDiagnostics error: " << e.what() << "\n";
    }
}


void LazyVerilogServer::clear_published_diagnostics_for_owner(const std::string& owner_uri) {
    std::lock_guard<std::mutex> outbound_lock(outbound_mutex_);
    // LSP diagnostics are client-owned state: once the server has published a
    // diagnostic for a URI, many clients keep displaying it until the same
    // server publishes an empty diagnostics array for that URI.  Closing the
    // owner document removes our local DocumentState, so this helper snapshots
    // every URI that the owner previously published (including include-file /
    // semantic diagnostics routed to a different target URI) before erasing the
    // ownership record.
    std::unordered_set<std::string> uris_to_clear;
    uris_to_clear.insert(owner_uri);

    {
        std::lock_guard<std::mutex> lock(published_lint_mutex_);
        published_lint_.erase(owner_uri);
    }
    if (auto it = diagnostic_uris_by_owner_.find(owner_uri);
        it != diagnostic_uris_by_owner_.end()) {
        uris_to_clear.insert(it->second.begin(), it->second.end());
        diagnostic_uris_by_owner_.erase(it);
    }

    for (const auto& target_uri : uris_to_clear) {
        Notify_TextDocumentPublishDiagnostics::notify notif;
        notif.params.uri.raw_uri_ = target_uri;
        // Intentionally leave diagnostics empty: this is the LSP "clear"
        // operation for diagnostics previously published by this server.
        impl_->remote_endpoint.sendNotification(notif);
    }
}

/// An answer the client shows as an error, with the reason.
static Rsp_Error request_failed(std::string reason) {
    Rsp_Error failed;
    failed.error.code = static_cast<lsErrorCodes>(-32803); // LSP RequestFailed
    failed.error.message = std::move(reason);
    return failed;
}

void LazyVerilogServer::register_handlers() {
    auto* remote = &impl_->remote_endpoint;
    auto& ep = *remote;
    auto show_warning = [remote](const std::string& message) {
        Notify_ShowMessage::notify note;
        note.params.type = lsMessageType::Warning;
        note.params.message = message;
        remote->sendNotification(note);
    };

    // ── initialize ────────────────────────────────────────────────────────────
    ep.registerHandler([&, show_warning](const td_initialize::request& req) {
        td_initialize::response rsp;
        rsp.id = req.id;
        // Before the answer, so a client that has it is watched.
        if (req.params.processId)
            watch_client(*req.params.processId, [input = impl_->input, ended = impl_->input_ended] {
                input->end();
                ended->notify(std::make_unique<bool>(true));
            });
        try {
            // Identify the server.  This is the only place a client can learn
            // what it is talking to: Neovim assigns `client.server_info` from
            // this field and nothing revises it later, so an absent one leaves
            // `:LspInfo` printing "? (no serverInfo.version response)" for the
            // whole session.  The version is the same string `--version`
            // prints, so a bug report and a health check name one build.
            //
            // Set first, before anything below can throw: a capability that
            // fails to build is caught and logged, and the client should still
            // get an answer that says which build produced it.
            lsServerInfo server_info;
            server_info.name    = "lazyverilog";
            server_info.version = std::string(LAZYVERILOG_VERSION);
            rsp.result.serverInfo = std::move(server_info);

            auto& caps = rsp.result.capabilities;

            // Answer the client's `general.positionEncodings` offer, which the
            // preview hook resolved before this handler was queued.
            //
            // Stated unconditionally, including when the answer is the UTF-16
            // default.  Saying it costs nothing -- every client must support
            // UTF-16, and one too old to know the field ignores it -- while
            // leaving it out makes "negotiated UTF-16" and "never looked"
            // indistinguishable from the outside, which is exactly the question
            // to ask first when columns come out wrong.
            caps.positionEncoding =
                std::string(position_encoding_name(negotiated_position_encoding()));

            // Text document sync: incremental + open/close notifications, and
            // willSaveWaitUntil, which is the only save path: format-on-save and
            // AutoArg-on-save run there, so textDocument/formatting can always
            // format and the client needs no save hook of its own.
            lsTextDocumentSyncOptions sync_opts;
            sync_opts.openClose = true;
            sync_opts.change = lsTextDocumentSyncKind::Incremental;
            sync_opts.willSaveWaitUntil = true;
            // didSave only for `include completion's directory listings, for a
            // client that reports no watcher events (#214); no text is sent.
            sync_opts.save = lsSaveOptions{};
            caps.textDocumentSync = std::make_pair(optional<lsTextDocumentSyncKind>{},
                                                   optional<lsTextDocumentSyncOptions>(sync_opts));

            // Simple bool providers
            caps.hoverProvider = true;
            caps.documentFormattingProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.documentRangeFormattingProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.definitionProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.referencesProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.documentHighlightProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.selectionRangeProvider =
                std::make_pair(optional<bool>(true), optional<StaticRegistrationOptions>{});
            caps.workspaceSymbolProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});
            caps.documentSymbolProvider =
                std::make_pair(optional<bool>(true), optional<WorkDoneProgressOptions>{});

            // Completion triggers are intentionally conservative.
            //
            // Earlier versions advertised several very common typing
            // characters, such as `(`, `#`, `"`, and `=`.  That made clients
            // which automatically request completion on trigger characters
            // enter the completion engine during ordinary RTL editing:
            //
            //   u_foo (       // `(` is typed constantly in instantiations/calls
            //   #(.W(32))     // `#` is common in parameterized instantiations
            //   assign a =    // `=` appears in normal expressions
            //   `include "    // `"` appears in strings/includes
            //
            // In HPC/shared-resource environments those extra requests are
            // especially painful because even a cached completion path still
            // burns shared CPU.  Manual completion remains available in all
            // contexts; only automatic trigger-based requests are reduced.
            //
            // Keep only the triggers that strongly indicate a SystemVerilog
            // completion context:
            //   "."  member / named-port style contexts
            //   ":"  package/class scope completion via "::" (LSP triggers are
            //        single strings, so ":" is the practical trigger)
            //   "`"  macro completion
            lsCompletionOptions comp_opts;
            comp_opts.triggerCharacters = std::vector<std::string>{".", ":", "`"};
            comp_opts.resolveProvider = false;
            caps.completionProvider = comp_opts;

            // Signature help: trigger on '(' and ','
            lsSignatureHelpOptions sig_opts;
            sig_opts.triggerCharacters = {"(", ","};
            caps.signatureHelpProvider = sig_opts;

            // Rename: advertise prepareRename support
            RenameOptions rename_opts;
            rename_opts.prepareProvider = true;
            caps.renameProvider =
                std::make_pair(optional<bool>{}, optional<RenameOptions>(rename_opts));

            // Code action
            caps.codeActionProvider =
                std::make_pair(optional<bool>(true), optional<CodeActionOptions>{});

            // Extract workspace root from initialize params
            auto uri_to_path = [](const std::string& uri) -> std::filesystem::path {
                return {path_from_file_uri(uri)};
            };

            // Apply the workspace root selected by either the modern LSP
            // `rootUri` field or the legacy `rootPath` fallback.  Keep all
            // side effects in one place so a future change cannot accidentally
            // update only one initialize branch.
            //
            // This is a prefetch hint and nothing else now.  The client's root
            // decides no config -- `config_for(uri)` resolves every file's own
            // -- so all it can do is fold a project the server would otherwise
            // have waited for a didOpen to find.  That is worth keeping for the
            // case where the first didOpen lands somewhere else entirely: a
            // restored VS Code tab in shared IP outside the workspace would
            // otherwise leave the workspace project unindexed, and
            // go-to-definition into it answering nothing.
            std::lock_guard<std::recursive_mutex> projects_lock(projects_mutex_);
            auto initialize_workspace_root = [&](const std::filesystem::path& p) {
                if (!std::filesystem::exists(p))
                    return;

                root_ = p;

                // Which project the client's root is *in*, which is not always
                // the directory it named: an editor launched in a subdirectory
                // sends that subdirectory, and the config it should be read
                // with sits above it.
                const std::optional<ProjectInfo> info = root_resolver_->project_info(root_);
                if (!info)
                    return;

                // A malformed config is reported here and nowhere else along
                // this path -- fold_project_root() loads every project's config
                // without asking for the warning, so a project found by didOpen
                // is still silent about a broken TOML.  That gap predates this
                // and is not closed here.
                std::string warn;
                ConfigWarning warning_detail;
                (void)load_config(info->source_root, &warn, &warning_detail);
                if (!warn.empty())
                    show_warning(warn);
                publish_config_diagnostic(warn.empty() ? nullptr : &warning_detail);

                // Seed the accumulators through the same fold every later
                // project goes through, so the eager root and a discovered one
                // cannot drift apart.  Folding also records the root as seen:
                // without that the first didOpen in this same project would
                // load its filelist a second time and schedule a redundant
                // full reindex.
                //
                // Only if the config really is here -- hence the early return
                // above.  Recording a root that holds no lazyverilog.toml would
                // suppress the discovery of the real one above it.
                if (fold_project_root(info->source_root))
                    apply_project_inputs();
            };

            if (req.params.rootUri && !req.params.rootUri->raw_uri_.empty()) {
                initialize_workspace_root(uri_to_path(req.params.rootUri->raw_uri_));
            } else if (req.params.rootPath && !req.params.rootPath->empty()) {
                initialize_workspace_root(std::filesystem::path(*req.params.rootPath));
            } else {
                // No workspace root from the client -- the shape the Neovim
                // plugin sends.  Fall back to the working directory, which is
                // now only a guess at what to prefetch: it folds a project only
                // if one really sits at or above it, and every per-file answer
                // comes from that file's own root either way.
                initialize_workspace_root(root_);
            }

            // Implicit projects: the client's options, then the CLI flag the
            // server was started with, then `auto`.
            if (req.params.initializationOptions) {
                auto options = implicit_project_options(*req.params.initializationOptions);
                if (options.mode)
                    implicit_mode_ = *options.mode;
                if (options.exclude)
                    implicit_exclude_ = std::move(*options.exclude);
            }
            std::cerr << "[lazyverilog] implicit projects: "
                      << implicit_project_mode_name(implicit_mode_) << "\n";
            // The folders the user opened, else the single root the client
            // named.  Never the working directory: that is where the server
            // was started, not something the user pointed at.
            if (req.params.workspaceFolders && !req.params.workspaceFolders->empty()) {
                for (const auto& folder : *req.params.workspaceFolders)
                    consider_implicit_root(uri_to_path(folder.uri.raw_uri_));
            } else if (req.params.rootUri && !req.params.rootUri->raw_uri_.empty()) {
                consider_implicit_root(uri_to_path(req.params.rootUri->raw_uri_));
            } else if (req.params.rootPath && !req.params.rootPath->empty()) {
                consider_implicit_root(std::filesystem::path(*req.params.rootPath));
            }
            WorkspaceServerCapabilities workspace_caps;
            workspace_caps.workspaceFolders.supported = true;
            workspace_caps.workspaceFolders.changeNotifications =
                std::make_pair(optional<std::string>{}, optional<bool>(true));
            caps.workspace = std::move(workspace_caps);

            // Inlay hints and folding ranges are advertised unconditionally,
            // the way clangd does it:
            //
            //     {"foldingRangeProvider", true},
            //     {"inlayHintProvider", true},
            //
            // `[inlay_hint].enable` and `[folding].enable` are answered in the
            // handlers instead, by returning nothing.  This is clangd's
            // `InlayHints.Enabled`, whose comment is exactly that -- "if false,
            // inlay hints are completely disabled" -- while the capability
            // stays true.  (clangd has no folding option at all; this one is
            // kept because it is what users already configure.)
            //
            // Capabilities are exchanged once, before any file is open, so they
            // cannot depend on config: with the root resolved per file there is
            // no single `[folding].enable` at initialize to answer from.  What
            // the config decides is the reply, which is per file and always
            // current.
            //
            // The cost is real and was measured: turning a capability off is
            // what stops the client asking at all -- 0 requests against 4-6
            // over five keystrokes in headless Neovim -- and that lever is
            // gone.  A disabled feature now costs a round trip per keystroke
            // that returns nothing.  See docs/dev/edit-perf.md.
            caps.inlayHintProvider =
                std::make_pair(optional<bool>(true), optional<InlayHintOptions>{});
            caps.foldingRangeProvider =
                std::make_pair(optional<bool>(true), optional<FoldingRangeOptions>{});

            // Execute command — server-side commands
            lsExecuteCommandOptions exec_opts;
            exec_opts.commands = {
                "lazyverilog.format",
                "lazyverilog.rtlTree",
                "lazyverilog.rtlTreeReverse",
                "lazyverilog.autowire",
                "lazyverilog.autowirepreview",
                "lazyverilog.connectInfo",
                "lazyverilog.connectHierarchyChildren",
                "lazyverilog.connectApply",
                "lazyverilog.connectApplyPreview",
                "lazyverilog.autoffPreview",
                "lazyverilog.autoffApply",
                "lazyverilog.autoffAllPreview",
                "lazyverilog.autoffAllApply",
                "lazyverilog.interface",
                "lazyverilog.interfaceConnect",
                "lazyverilog.interfaceDisconnect",
                "lazyverilog.singleInterface",
                "lazyverilog.lint",
                "lazyverilog.lintAll",
                "lazyverilog.rescan",
                "lazyverilog.autoinstRefused",
                "lazyverilog.macroRoleRegistered",
                "lazyverilog.diagram",
            };
            caps.executeCommandProvider = exec_opts;
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] initialize error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── initialized ───────────────────────────────────────────────────────────
    ep.registerHandler([&](const Notify_InitializedNotification::notify&) {
        register_file_watchers(false);
    });

    // ── shutdown ──────────────────────────────────────────────────────────────
    ep.registerHandler([&](const td_shutdown::request& req) {
        td_shutdown::response rsp;
        rsp.id = req.id;
        // LSP spec: shutdown result must be null, not omitted
        lsp::Any null_result;
        null_result.SetJsonString("null", lsp::Any::kNullType);
        rsp.result = std::move(null_result);
        return rsp;
    });

    // `exit` has no handler: it ends the input (StdInStream::end()), and run()
    // returns once everything sent before it is answered.

    // ── workspace/didChangeConfiguration ─────────────────────────────────────
    ep.registerHandler(
        [&, show_warning](const Notify_WorkspaceDidChangeConfiguration::notify& note) {
            try {
                // The payload names the config that changed.  It used to also
                // *move* the server's root -- the client and the server each
                // had a guess at which project was open, and configFile was how
                // a disagreement got repaired.  Neither guesses now: every file
                // resolves its own config, so the only thing this path has to
                // do is forget what it had cached.
                //
                // Both the resolver and the per-root configs are dropped, not
                // just the named file's: creating a lazyverilog.toml changes
                // which project *other* files belong to, and nothing in a
                // cached answer records that it was reached by not finding
                // this one.
                invalidate_config_cache();

                // Re-read the config that was named, for its warning only --
                // nothing here holds a Config any more.  `root_` is left where
                // initialize put it: moving it to the saved file's directory
                // used to reorder reload_all_projects()' folds, which decides
                // the order of the merged defines and `+incdir+`.  Those are
                // the analyzer's defaults, their digest keys every shard of a
                // file under no project, and their order is the header search
                // order -- so saving a config in one project silently
                // invalidated an arbitrary subset of another's fallback shards.
                std::string warn;
                ConfigWarning warning_detail;
                {
                    std::string config_file = did_change_config_file(note.params.settings);
                    if (!config_file.empty()) {
                        if (config_file.starts_with("file://"))
                            config_file = path_from_file_uri(config_file);
                        std::filesystem::path config_path(config_file);
                        if (config_path.is_relative())
                            config_path = root_ / config_path;
                        if (config_path.filename() == ProjectRootResolver::kMarker) {
                            (void)load_config(config_path.parent_path(), &warn, &warning_detail);
                            std::cerr << "[lazyverilog] reloaded config from "
                                      << config_path.string() << "\n";
                        }
                    }
                }

                if (!warn.empty())
                    show_warning(warn);
                // Unconditional, including when the payload named no config: it
                // is also what *clears* a warning already on screen, and a
                // deleted or repaired lazyverilog.toml has to take its
                // diagnostic down with it.
                publish_config_diagnostic(warn.empty() ? nullptr : &warning_detail);

                // Every known project, not just the one that was saved, and in
                // one analyzer transaction so a single save schedules at most
                // one full-project reindex generation.
                reload_all_projects();
            } catch (const std::exception& e) {
                std::cerr << "[lazyverilog] didChangeConfiguration error: " << e.what() << "\n";
            }
        });

    // ── workspace/didChangeWatchedFiles ─────────────────────────────────────
    ep.registerHandler([&](const Notify_WorkspaceDidChangeWatchedFiles::notify& note) {
        try {
            std::vector<std::string> changed_uris;
            std::vector<std::string> deleted_uris;
            changed_uris.reserve(note.params.changes.size());
            deleted_uris.reserve(note.params.changes.size());

            std::vector<std::filesystem::path> reported;
            bool config_changed = false;
            bool tree_layout_changed = false;
            for (const auto& change : note.params.changes) {
                const auto& uri = change.uri.raw_uri_;
                if (uri.empty())
                    continue;
                // A config is not a source file: it decides which project every
                // *other* file belongs to, so it cannot be handled by the
                // per-file refresh below.  Creating one makes a project no
                // recorded root names, and deleting one hands its files back to
                // whatever is above.
                const auto path = path_from_file_uri(uri);
                if (std::filesystem::path(path).filename() == ProjectRootResolver::kMarker) {
                    config_changed = true;
                    continue;
                }
                // A filelist is not a source file either: it decides *which*
                // files the project has.  `.f` and `.vf` are in the watcher
                // globs, so the client has always reported these -- there was
                // simply nothing that knew which paths were filelists, so the
                // report fell through to the per-file refresh, which looked the
                // path up as a project source, found nothing, and dropped it.
                // A filelist rewritten by a branch switch or a generator was
                // invisible for the rest of the session.
                const auto normalized = normalize_filesystem_path(path);
                bool is_filelist = false;
                {
                    std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
                    is_filelist = project_filelists_.contains(normalized.string());
                }
                if (is_filelist) {
                    config_changed = true;
                    continue;
                }
                reported.push_back(normalized);
                if (change.type == lsFileChangeType::Deleted)
                    deleted_uris.push_back(uri);
                else
                    changed_uris.push_back(uri);
                // A file appearing or disappearing can change what a path
                // resolves to -- a symlink repointed by a branch switch, a real
                // file replacing one, a directory that now exists.  Editing a
                // file cannot, so a save does not land here: clearing the memo
                // on every change would make each keystroke's successor re-walk
                // the project.
                if (change.type != lsFileChangeType::Changed) {
                    tree_layout_changed = true;
                    // The one listing that can now be wrong is the parent's.
                    invalidate_include_dir_listing(normalized.parent_path());
                }
            }

            // Once per batch, not once per event.  A branch switch reports
            // hundreds of creates and deletes together, and they are one
            // rearrangement.
            if (tree_layout_changed)
                invalidate_normalized_path_cache();

            if (config_changed) {
                // The same two steps didChangeConfiguration takes, and for the
                // same reason: which file a config governs is the resolver's
                // answer and the answer can now be different, and every known
                // project is rebuilt rather than only the one that changed.
                invalidate_config_cache();
                reload_all_projects();
            }

            // Event-driven project-shard refresh.  This deliberately avoids
            // workspace scans, mtime polling, and per-request stat() calls; the
            // client/watcher tells us exactly which files changed.  Closed files
            // are reparsed by the background indexer, while open files use their
            // current DocumentState when the worker reaches them.
            analyzer_.refresh_changed_extra_files(changed_uris, deleted_uris);
            rescan_for_files(reported);
            for (const auto& uri : changed_uris)
                analyzer_.clear_semantic_diagnostics(uri);
            for (const auto& uri : deleted_uris)
                analyzer_.clear_semantic_diagnostics(uri);
            schedule_background_compilation();
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didChangeWatchedFiles error: " << e.what() << "\n";
        }
    });

    // ── workspace/didChangeWorkspaceFolders ──────────────────────────────────
    ep.registerHandler([&](const Notify_WorkspaceDidChangeWorkspaceFolders::notify& note) {
        try {
            std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
            bool removed_any = false;
            for (const auto& folder : note.params.event.removed) {
                const auto key =
                    normalize_filesystem_path(path_from_file_uri(folder.uri.raw_uri_)).string();
                implicit_considered_.erase(key);
                implicit_over_limit_.erase(key);
                removed_any |= implicit_scans_.erase(key) > 0;
            }
            if (removed_any)
                reload_all_projects();
            for (const auto& folder : note.params.event.added)
                consider_implicit_root(path_from_file_uri(folder.uri.raw_uri_));
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didChangeWorkspaceFolders error: " << e.what() << "\n";
        }
        if (!note.params.event.added.empty())
            register_file_watchers(true);
    });

    // ── textDocument/didOpen ──────────────────────────────────────────────────
    ep.registerHandler([&](const Notify_TextDocumentDidOpen::notify& note) {
        try {
            const auto& td = note.params.textDocument;
            // Opening a file is how a project is found now.  The client no
            // longer names one -- the Neovim plugin stopped sending root_dir --
            // so without this a session started outside a project would index
            // whatever the server's working directory happened to hold.
            discover_project_for(td.uri.raw_uri_);
            note_include_dir_file(td.uri.raw_uri_);
            analyzer_.enqueue_parse(td.uri.raw_uri_, td.text);
            document_versions_[td.uri.raw_uri_] = td.version;
            {
                std::lock_guard<std::mutex> lock(last_folding_result_mutex_);
                folding_result_live_uris_.insert(td.uri.raw_uri_);
            }
            analyzer_.clear_semantic_diagnostics(td.uri.raw_uri_);
            schedule_background_compilation();
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didOpen error: " << e.what() << "\n";
        }
    });

    // ── textDocument/didChange ────────────────────────────────────────────────
    ep.registerHandler([&](const Notify_TextDocumentDidChange::notify& note) {
        try {
            const auto& uri = note.params.textDocument.uri.raw_uri_;
            // Before the stale/duplicate check below: the watermark's two counts
            // only mean anything while they describe the same stream of
            // messages, and the reader counted this one whatever we do with it.
            edit_watermark_.on_dispatch(uri);
            if (note.params.textDocument.version) {
                const int incoming_version = *note.params.textDocument.version;
                const auto known = document_versions_.find(uri);
                if (known != document_versions_.end() && incoming_version <= known->second) {
                    // Drop stale/duplicate notifications.  For WorkspaceEdit
                    // application (rename, code action, etc.) the client is
                    // authoritative: once it sends a newer didChange below, we
                    // reparse from the reported text and refresh dependents.
                    return;
                }
                document_versions_[uri] = incoming_version;
            }
            if (!note.params.contentChanges.empty()) {
                auto state = analyzer_.get_state(uri);
                // Not open: applying the change to "" would install a buffer of
                // fragments that shadows the file's shard until a real didOpen.
                if (!state)
                    return;
                std::string text = state->text;
                for (const auto& chg : note.params.contentChanges)
                    text = apply_incremental_change(std::move(text), chg);
                analyzer_.enqueue_parse(uri, std::move(text));
            }
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didChange error: " << e.what() << "\n";
        }
    });

    // ── textDocument/didSave ──────────────────────────────────────────────────
    // A file saved for the first time exists only now; a client without
    // watcher events says so here alone.
    ep.registerHandler([&](const Notify_TextDocumentDidSave::notify& note) {
        try {
            const auto& uri = note.params.textDocument.uri.raw_uri_;
            note_include_dir_file(uri);
            rescan_for_files({normalize_filesystem_path(path_from_file_uri(uri))});
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didSave error: " << e.what() << "\n";
        }
    });

    // ── textDocument/didClose ─────────────────────────────────────────────────
    ep.registerHandler([&](const Notify_TextDocumentDidClose::notify& note) {
        try {
            const auto& uri = note.params.textDocument.uri.raw_uri_;
            analyzer_.close(uri);
            document_versions_.erase(uri);
            edit_watermark_.forget(uri);
            {
                std::lock_guard<std::mutex> lock(last_folding_result_mutex_);
                folding_result_live_uris_.erase(uri);
                last_folding_result_.erase(uri);
            }
            clear_published_diagnostics_for_owner(uri);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] didClose error: " << e.what() << "\n";
        }
    });

    // ── textDocument/formatting ───────────────────────────────────────────────
    // Always formats: this is the user's explicit "Format Document".  What
    // happens on save -- [format].enable_format_on_save, AutoArg-on-save -- is
    // willSaveWaitUntil's job below.
    ep.registerHandler([&, show_warning](const td_formatting::request& req) {
        td_formatting::response rsp;
        rsp.id = req.id;
        try {
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            auto state = analyzer_.get_state(uri);
            if (state) {
                // This file's project's formatter options, not the session's.
                std::string text = format_source(state->text, config_for(uri)->format);
                if (text != state->text)
                    rsp.result.push_back(whole_document_edit(*state, text));
            }
        } catch (const SafeModeError& e) {
            show_warning(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] formatting error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/willSaveWaitUntil ────────────────────────────────────────
    ep.registerHandler([&, show_warning](const td_willSaveWaitUntil::request& req) {
        td_willSaveWaitUntil::response rsp;
        rsp.id = req.id;
        try {
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            auto state = analyzer_.get_state(uri);
            if (state) {
                std::string text = state->text;
                // This file's project's formatter options.  Two buffers open at
                // once can be in projects that disagree about indent_size, and
                // formatting one with the other's config is a diff nobody asked
                // for.
                const auto file_config = config_for(uri);
                FormatOptions save_format = file_config->format;
                // AutoArg needs a tree for *this* text, and willSaveWaitUntil
                // arrives right on save -- right behind the didChange that
                // carried the last keystroke -- so `state` is routinely the
                // text-only placeholder and `state->tree` is null.  Testing it
                // there made AutoArg-on-save run or not run depending on
                // whether the parse had landed, which the user experiences as
                // it working intermittently.
                //
                // So wait for the parse, and check that what came back is a
                // parse of the text being formatted.  It is not enough that it
                // has a tree: get_parsed_state() falls back to the snapshot one
                // keystroke old when the wait times out, and generating a port
                // list from that would place edits at offsets this text does
                // not have.  Formatting itself needs no tree and still runs on
                // the current text either way, which is what happened before.
                //
                // A much longer wait than a keystroke-rate request takes.  The
                // default 150 ms is sized for hover and signature help, where
                // the user is typing and a late answer is worse than a slightly
                // stale one; this is a save, the user is not typing, and the
                // client is blocking on the reply anyway.  150 ms is also less
                // than a 12k-line file's parse, which is exactly the size where
                // AutoArg-on-save was dropping out.  But clients drop a late
                // willSaveWaitUntil reply whole (Neovim after 1000 ms, VS Code
                // after 1500 ms), formatting included, so stay under both: a
                // parse that misses costs AutoArg for this save, not the save.
                // Only AutoArg needs the tree; a save that does not run it
                // never waits.
                std::shared_ptr<const DocumentState> parsed;
                if (file_config->autoarg.autoarg_on_save)
                    parsed = analyzer_.get_parsed_state(uri, kUserParseWait);
                const DocumentState* ast =
                    parsed && parsed->tree && parsed->text == state->text ? parsed.get()
                                                                          : nullptr;
                if (ast) {
                    auto results = autoarg_all_modules(*ast);
                    // apply back-to-front so earlier offsets stay valid
                    std::sort(results.begin(), results.end(),
                              [](const AutoargResult& a, const AutoargResult& b) {
                                  return a.open_line > b.open_line;
                              });
                    for (const auto& result : results) {
                        size_t line_start = lsp_offset(text, result.open_line, 0);
                        size_t open = lsp_offset(text, result.open_line, result.open_col);
                        std::string line_prefix = text.substr(line_start, open - line_start);
                        // Generate the AutoArg port list.  If whole-document formatting is
                        // enabled, leave the fragment unformatted here and let the single final
                        // document pass normalize both the generated ports and the surrounding
                        // source.  Formatting each fragment first is wasted work on save because
                        // the full pass immediately reformats the same text again.
                        std::string replacement =
                            line_prefix +
                            format_autoarg(result, file_config->autoarg, save_format);
                        if (!save_format.enable_format_on_save)
                            replacement = format_emit_text(replacement, save_format);
                        size_t end = lsp_offset(text, result.end_line, result.end_col);
                        text.replace(line_start, end - line_start, replacement);
                    }
                }

                if (save_format.enable_format_on_save)
                    text = format_source(text, save_format);

                if (text != state->text)
                    rsp.result.push_back(whole_document_edit(*state, text));
            }
        } catch (const SafeModeError& e) {
            show_warning(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] willSaveWaitUntil error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/rangeFormatting ──────────────────────────────────────────
    ep.registerHandler([&, show_warning](const td_rangeFormatting::request& req) {
        td_rangeFormatting::response rsp;
        rsp.id = req.id;
        try {
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            auto state = analyzer_.get_state(uri);
            if (state) {
                // Format the full document so the formatter has surrounding context, but return
                // an edit restricted to the requested range.
                std::string formatted =
                    format_source(state->text, config_for(uri)->format);
                if (auto edit = range_format_edit(state->text, formatted, req.params.range))
                    rsp.result.push_back(std::move(*edit));
            }
        } catch (const SafeModeError& e) {
            show_warning(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] range formatting error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/hover ────────────────────────────────────────────────────
    ep.registerHandler([&](const td_hover::request& req) {
        td_hover::response rsp;
        rsp.id = req.id;
        try {
            if (auto hover = provide_hover(analyzer_, req.params))
                rsp.result = std::move(*hover);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] hover error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/definition ───────────────────────────────────────────────
    ep.registerHandler([&](const td_definition::request& req) {
        td_definition::response rsp;
        rsp.id = req.id;
        try {
            auto loc = provide_definition(analyzer_, req.params);
            if (loc) {
                rsp.result =
                    std::make_pair(optional<std::vector<lsLocation>>(std::vector<lsLocation>{*loc}),
                                   optional<std::vector<LocationLink>>{});
            }
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] definition error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/references ───────────────────────────────────────────────
    ep.registerHandler([&](const td_references::request& req) {
        td_references::response rsp;
        rsp.id = req.id;
        try {
            rsp.result = provide_references(analyzer_, req.params);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] references error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/documentHighlight ────────────────────────────────────────
    ep.registerHandler([&](const td_highlight::request& req) {
        td_highlight::response rsp;
        rsp.id = req.id;
        try {
            rsp.result = provide_document_highlight(analyzer_, req.params);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] documentHighlight error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/prepareRename ────────────────────────────────────────────
    ep.registerHandler([&](const td_prepareRename::request& req)
                           -> lsp::ResponseOrError<td_prepareRename::response> {
        td_prepareRename::response rsp;
        rsp.id = req.id;
        try {
            const auto info = root_resolver_->project_info(
                path_from_file_uri(req.params.textDocument.uri.raw_uri_),
                ProjectRootResolver::PathKind::File);
            if (auto prepared =
                    prepare_rename(analyzer_, req.params, info && info->implicit))
                rsp.result = std::make_pair(optional<lsRange>{},
                                            optional<PrepareRenameResult>(std::move(*prepared)));
        } catch (const RenameRefused& e) {
            // An error, not a null result, so the client shows why.
            return request_failed(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] prepareRename error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/rename ───────────────────────────────────────────────────
    ep.registerHandler([&](const td_rename::request& req)
                           -> lsp::ResponseOrError<td_rename::response> {
        td_rename::response rsp;
        rsp.id = req.id;
        try {
            const auto path = path_from_file_uri(req.params.textDocument.uri.raw_uri_);
            refresh_implicit_projects_for_rename(path);
            if (analyzer_.wait_until_read())
                analyzer_.read_again_what_changed();
            const auto info =
                root_resolver_->project_info(path, ProjectRootResolver::PathKind::File);
            const auto not_indexed = not_indexed_for_rename(path);
            rsp.result =
                provide_rename(analyzer_, req.params, info && info->implicit, &not_indexed);
        } catch (const std::exception& e) {
            // Answer with an error: the default response has no result, which
            // lspcpp cannot serialize, so the client got no reply at all.
            std::cerr << "[lazyverilog] rename error: " << e.what() << "\n";
            return request_failed(e.what());
        }
        return rsp;
    });

    // ── textDocument/foldingRange ─────────────────────────────────────────────
    ep.registerHandler([&](const td_foldingRange::request& req) {
        td_foldingRange::response rsp;
        rsp.id = req.id;
        try {
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            // An edit to this buffer that the transport has read but this thread
            // has not applied yet means the folds computed here describe a
            // document the user has already moved past -- and the client has a
            // fold request for the newer text queued directly behind this one.
            // Computing the obsolete answer costs the whole file scan and delays
            // every request behind it, including the completion the user is
            // actually waiting on.
            //
            // Answer from the last folds instead.  Not an error: a server is
            // explicitly told not to report ContentModified for a change it
            // spots in its own unprocessed messages, because "the result even
            // computed on an older state might still be useful for the client".
            // For folds that holds strongly -- a keystroke inside a block moves
            // no fold boundary -- and the last request of a burst is never
            // superseded, so the buffer always settles on folds for its real
            // text.
            // `[folding].enable = false` is answered here and nowhere else:
            // foldingRangeProvider is advertised unconditionally, so this is
            // the only thing standing between a disabled feature and a
            // whole-file fold computation on every keystroke.  Read from the
            // file's own config, because two open buffers can disagree about
            // it.
            if (!config_for(uri)->folding.enable)
                return rsp;

            if (edit_watermark_.superseded(uri)) {
                std::shared_ptr<const std::vector<FoldingRange>> cached;
                {
                    std::lock_guard<std::mutex> lock(last_folding_result_mutex_);
                    if (const auto it = last_folding_result_.find(uri);
                        it != last_folding_result_.end())
                        cached = it->second;
                }
                if (cached) {
                    rsp.result = *cached;
                    return rsp;
                }
            }
            // The snapshot already holds these as a shared vector, so take a
            // reference to it rather than a copy: the response needs its own,
            // and that is the only copy there is a reason to make.
            auto folds = provide_folding_range_shared(analyzer_, req.params);
            if (!folds)
                return rsp;
            {
                // Only for a buffer still open.  This handler runs on the
                // request pool, so didClose can have taken the entry back on the
                // dispatch thread while this fold was being computed; writing
                // unconditionally re-added it, with nothing left to remove it.
                std::lock_guard<std::mutex> lock(last_folding_result_mutex_);
                if (folding_result_live_uris_.contains(uri))
                    last_folding_result_[uri] = folds;
            }
            rsp.result = *folds;
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] foldingRange error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/selectionRange ───────────────────────────────────────────
    ep.registerHandler([&](const td_selectionRange::request& req) {
        // The response holds raw pointers into the answer's parent list, and
        // LspCpp serializes it on this thread right after the handler returns.
        // Keeping the last answer alive until the next request is what makes
        // those pointers valid at serialization time.  A server member, not a
        // thread_local: MinGW's emulated TLS frees a thread's storage before
        // its thread_local destructors run.
        auto& last_answer = impl_->last_selection_answer;
        td_selectionRange::response rsp;
        rsp.id = req.id;
        try {
            last_answer = provide_selection_range(analyzer_, req.params);
            rsp.result = last_answer.result;
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] selectionRange error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/completion ───────────────────────────────────────────────
    ep.registerHandler([&](const td_completion::request& req) {
        td_completion::response rsp;
        rsp.id = req.id;
        try {
            auto state = completion_document_state(analyzer_, req.params);
            if (!state) {
                rsp.result = CompletionList{};
                return rsp;
            }
            CancellationToken tok;
            rsp.result = impl_->completion_engine.complete(
                req.params, state, analyzer_, tok,
                config_for(req.params.textDocument.uri.raw_uri_)->design);
        } catch (const CompletionCancelled&) {
            rsp.result = CompletionList{};
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] completion error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/signatureHelp ────────────────────────────────────────────
    ep.registerHandler([&](const td_signatureHelp::request& req) {
        td_signatureHelp::response rsp;
        rsp.id = req.id;
        try {
            if (auto help = provide_signature_help(analyzer_, req.params))
                rsp.result = std::move(*help);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] signatureHelp error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/inlayHint ────────────────────────────────────────────────
    ep.registerHandler([&](const td_inlayHint::request& req) {
        td_inlayHint::response rsp;
        rsp.id = req.id;
        try {
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            const auto options = config_for(uri)->inlay_hint;
            if (!options.enable)
                return rsp;
            // A client that can be told to re-ask is answered at once, from
            // the last parsed tree, and refreshed once the typing burst's
            // parses have landed.  One that cannot would keep a stale answer
            // after typing stops, so it still waits a bounded time for the parse.
            if (!inlay_hint_refresh_supported_.load()) {
                rsp.result = provide_inlay_hints(analyzer_, uri, req.params.range.start.line,
                                                 req.params.range.end.line, nullptr,
                                                 std::chrono::milliseconds(150),
                                                 options.argument_names);
                return rsp;
            }
            bool stale = false;
            rsp.result = provide_inlay_hints(analyzer_, uri, req.params.range.start.line,
                                             req.params.range.end.line, &stale,
                                             std::chrono::milliseconds(0),
                                             options.argument_names);
            if (stale)
                schedule_inlay_hint_refresh();
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] inlayHint error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── workspace/symbol ──────────────────────────────────────────────────────
    ep.registerHandler([&](const wp_symbol::request& req) {
        wp_symbol::response rsp;
        rsp.id = req.id;
        try {
            rsp.result = provide_workspace_symbols(analyzer_, req.params);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] workspaceSymbol error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/documentSymbol ───────────────────────────────────────────
    ep.registerHandler([&](const td_symbol::request& req) {
        td_symbol::response rsp;
        rsp.id = req.id;
        try {
            rsp.result = provide_document_symbols(analyzer_, req.params);
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] documentSymbol error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── textDocument/codeAction ───────────────────────────────────────────────
    ep.registerHandler([&, show_warning](const td_codeActionCode::request& req) {
        td_codeActionCode::response rsp;
        rsp.id = req.id;
        try {
            // This file's config, like every other per-document handler.  It
            // read the session's until now, so a code action offered in one
            // project was gated on another project's `[lint]` and `[format]`
            // -- and with no rootUri, on whatever sat above the working
            // directory.
            const auto& uri = req.params.textDocument.uri.raw_uri_;
            // Most actions read the tree.  An edit is made for the text as it is
            // now, so provide_code_actions() takes no older one.
            analyzer_.get_parsed_state(uri);
            // The publish's lint, if it was computed from the current state.
            std::shared_ptr<const std::vector<ParseDiagInfo>> published;
            if (auto state = analyzer_.get_state(uri)) {
                std::lock_guard<std::mutex> lock(published_lint_mutex_);
                if (auto it = published_lint_.find(uri);
                    it != published_lint_.end() && it->second.state.lock() == state)
                    published = it->second.diags;
            }
            rsp.result =
                provide_code_actions(analyzer_, *config_for(uri), req.params, published.get());
        } catch (const SafeModeError& e) {
            show_warning(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] codeAction error: " << e.what() << "\n";
        }
        return rsp;
    });

    // ── workspace/executeCommand ──────────────────────────────────────────────
    ep.registerHandler([&, show_warning](const wp_executeCommand::request& req)
                           -> lsp::ResponseOrError<wp_executeCommand::response> {
        wp_executeCommand::response rsp;
        rsp.id = req.id;
        // executeCommand result is optional in the protocol, but LspCpp serializes an unset Any as
        // invalid JSON (`"result":}`). Default to null so error/no-op paths stay parseable.
        rsp.result.SetJsonString("null", lsp::Any::kNullType);
        try {
            const auto& cmd = req.params.command;
            const auto& args = req.params.arguments;

            auto get_string = [&](size_t i) -> std::string {
                if (!args || i >= args->size())
                    return {};
                std::string s;
                auto value = (*args)[i];
                value.Get(s);
                return s;
            };
            auto get_int = [&](size_t i) -> int {
                if (!args || i >= args->size())
                    return 0;
                int v = 0;
                auto value = (*args)[i];
                value.Get(v);
                return v;
            };

            auto get_string_list = [&](size_t i) -> std::vector<std::string> {
                std::vector<std::string> out;
                std::string packed = get_string(i);
                size_t start = 0;
                while (start <= packed.size()) {
                    size_t end = packed.find('\n', start);
                    std::string item = packed.substr(start, end == std::string::npos ? std::string::npos
                                                                                      : end - start);
                    if (!item.empty())
                        out.push_back(std::move(item));
                    if (end == std::string::npos)
                        break;
                    start = end + 1;
                }
                return out;
            };

            // The user asks once, often right behind the didOpen or the edit
            // that started the parse, and most commands read the tree: without
            // it they found nothing.  A first argument that names no open file
            // waits for nothing.  Formatting reads only the text.
            if (cmd != "lazyverilog.format")
                analyzer_.get_parsed_state(get_string(0), kUserParseWait);

            auto lint_result_json =
                [&](const std::vector<std::shared_ptr<const DocumentState>>& states) {
                auto severity_text = [](int severity) -> std::string_view {
                    switch (severity) {
                    case 1:
                        return "Error";
                    case 2:
                        return "Warning";
                    case 4:
                        return "Hint";
                    default:
                        return "Information";
                    }
                };

                auto uri_to_file = [](std::string uri) {
                    return path_from_file_uri(uri);
                };

                std::vector<std::pair<std::string, ParseDiagInfo>> diagnostics;
                std::unordered_set<std::string> seen_uris;

                // :LintAll is intentionally a manual, potentially slow command:
                // it receives temporary DocumentState snapshots for all .f
                // files so AST-based lint can run without retaining those ASTs
                // or mutating the persistent project index.  Cross-file rules
                // still consult the current published ProjectIndexSnapshot; the
                // command does not perform hidden reindexing as a side effect.
                // Built once if *any* project asks for it.  The snapshot is
                // project-wide and shared; the per-file decision below is which
                // rules run, not which index they consult.
                std::shared_ptr<const ProjectIndexSnapshot> project_lint_index;

                auto add_diag = [&](const std::string& fallback_uri, ParseDiagInfo diag) {
                    const std::string target_uri = diag.uri.empty() ? fallback_uri : diag.uri;
                    diag.uri.clear();
                    diagnostics.emplace_back(target_uri, std::move(diag));
                };

                for (const auto& state : states) {
                    if (!state)
                        continue;
                    const auto& uri = state->uri;
                    if (!seen_uris.insert(uri).second)
                        continue;

                    for (auto diag : state->parse_diagnostics)
                        add_diag(uri, std::move(diag));

                    // :LintAll walks the merged filelist, which in a
                    // multi-project session spans projects that can disagree
                    // about which rules are enabled and at what severity.
                    const auto file_config = config_for(uri);
                    if (file_config->lint.instance.enable &&
                        file_config->lint.instance.stale_instance_diagnostic &&
                        !project_lint_index)
                        project_lint_index = analyzer_.project_index_snapshot();

                    auto lint_diags = run_lint(*state, file_config->lint,
                                               project_lint_index.get());
                    for (auto diag : lint_diags)
                        add_diag(uri, std::move(diag));

                    // This file's config, for the same reason the lint rules
                    // above use it; semantic_diagnostics_for() holds the gate.
                    for (auto& diag : semantic_diagnostics_for(uri, *file_config))
                        add_diag(uri, std::move(diag));
                }

                std::string json = "[";
                for (size_t i = 0; i < diagnostics.size(); ++i) {
                    if (i > 0)
                        json += ",";
                    const auto& [diag_uri, diag] = diagnostics[i];
                    json += "{";
                    json += "\"uri\":" + json_quoted(diag_uri);
                    json += ",\"file\":" + json_quoted(uri_to_file(diag_uri));
                    json += ",\"line\":" + std::to_string(diag.line + 1);
                    json += ",\"col\":" + std::to_string(diag.col + 1);
                    json += ",\"severity\":" + json_quoted(severity_text(diag.severity));
                    json += ",\"message\":" + json_quoted(diag.message);
                    json += "}";
                }
                json += "]";
                rsp.result.SetJsonString(json, lsp::Any::kArrayType);
            };

            auto preview_ff_result = [&](const AutoffResult& result) {
                // The Neovim client-side AutoFF command expects a small JSON object:
                //   { "pairs": [{ "src": "...", "dst": "...", ... }] }
                // or, for errors/warnings:
                //   { "error": "...", "warn": true }
                // Keep this separate from autoffApply, which returns a WorkspaceEdit.
                std::string json;
                json.reserve(128 + result.pairs.size() * 150);
                json += "{";
                bool need_comma = false;
                auto comma = [&]() {
                    if (need_comma)
                        json += ",";
                    need_comma = true;
                };
                if (!result.error.empty()) {
                    comma();
                    json += "\"error\":" + json_quoted(result.error);
                }
                if (result.warn) {
                    comma();
                    json += "\"warn\":true";
                }
                if (result.has_error) {
                    comma();
                    json += "\"has_error\":true";
                }
                comma();
                json += "\"pairs\":[";
                for (size_t i = 0; i < result.pairs.size(); ++i) {
                    const auto& pair = result.pairs[i];
                    if (i > 0)
                        json += ",";
                    json += "{";
                    json += "\"src\":" + json_quoted(pair.src);
                    json += ",\"dst\":" + json_quoted(pair.dst);
                    json += ",\"missing_if\":" + std::string(pair.missing_if ? "true" : "false");
                    json += ",\"missing_else\":" + std::string(pair.missing_else ? "true" : "false");
                    json += "}";
                }
                json += "]}";
                rsp.result.SetJsonString(json, lsp::Any::kObjectType);
            };

            auto apply_ff_edits = [&](const AutoffResult& result, const std::string& uri,
                                       const std::string& /*source*/) {
                if (result.has_error || (result.edits.empty() && result.warn)) {
                    lsp::Any null_result;
                    null_result.SetJsonString("null", lsp::Any::kNullType);
                    rsp.result = std::move(null_result);
                    return;
                }
                if (result.edits.empty())
                    return;

                // Serialize AutoFF's own insertion strings directly.  An earlier
                // implementation inserted the strings into a temporary copy of the
                // document, formatted the whole temporary document, and then tried
                // to slice the newly inserted lines back out by line number.  That
                // was fragile: formatting can add/remove/reflow lines *before* the
                // always_ff block, so original-source insertion coordinates no
                // longer identify the inserted region in the formatted source.  The
                // visible preview was still correct because it came from AutoffPair,
                // but confirm/apply could then send a stale neighbouring line or an
                // empty string as newText.
                //
                // AutoFF already computes indentation from the actual begin/end
                // tokens of the selected always_ff block, and the edits are pure
                // zero-width insertions.  Keeping those exact strings preserves the
                // preview/apply contract and keeps edit ranges in the same coordinate
                // system as the client document.
                auto sorted_edits = result.edits;
                std::sort(sorted_edits.begin(), sorted_edits.end(),
                          [](const AutoffEdit& a, const AutoffEdit& b) {
                              if (a.line != b.line)
                                  return a.line < b.line;
                              return a.character < b.character;
                          });

                std::string json;
                json += "{\"changes\":{";
                json += json_quoted(uri);
                json += ":[";
                bool first = true;
                for (const auto& edit : sorted_edits) {
                    if (!first) json += ',';
                    first = false;
                    const auto line_str = std::to_string(edit.line);
                    const auto character_str = std::to_string(edit.character);
                    json += "{\"range\":{\"start\":{\"line\":";
                    json += line_str;
                    json += ",\"character\":";
                    json += character_str;
                    json += "},\"end\":{\"line\":";
                    json += line_str;
                    json += ",\"character\":";
                    json += character_str;
                    json += "}},\"newText\":";
                    json += json_quoted(edit.text);
                    json += '}';
                }
                json += "]}}";
                rsp.result.SetJsonString(json, lsp::Any::kObjectType);
            };

            if (cmd == "lazyverilog.lint") {
                std::vector<std::shared_ptr<const DocumentState>> states;
                if (auto state = analyzer_.get_state(get_string(0)))
                    states.push_back(std::move(state));
                lint_result_json(states);
            } else if (cmd == "lazyverilog.lintAll") {
                lint_result_json(analyzer_.project_file_states_sync());
            } else if (cmd == "lazyverilog.rescan") {
                // Scan every implicit root again and read its files anew, for
                // what no watcher reported.  The previous scan stays in effect
                // until the new one lands.
                std::lock_guard<std::recursive_mutex> lock(projects_mutex_);
                const auto roots = std::exchange(implicit_considered_, {});
                for (const auto& root : roots)
                    consider_implicit_root(std::filesystem::path(root));
            } else if (cmd == "lazyverilog.macroRoleRegistered") {
                // The macro role action's follow-up: saving the edited
                // lazyverilog.toml is the client's job (see macro_role.cpp);
                // a client that forwards it here gets nothing done.
            } else if (cmd == "lazyverilog.autoinstRefused") {
                // The code action's title, in full: menus cut long ones off.
                if (const auto reason = get_string(0); !reason.empty())
                    show_warning(reason);
            } else if (cmd == "lazyverilog.format") {
                std::string uri = get_string(0);
                std::string mode = get_string(1);
                auto state = analyzer_.get_state(uri);
                if (state) {
                    std::string formatted =
                        format_source(state->text, config_for(uri)->format);
                    optional<lsTextEdit> edit;
                    if (mode == "range") {
                        int start_line = get_int(2);
                        int end_line = get_int(3);
                        lsRange range(lsPosition(start_line, 0), lsPosition(end_line, 0));
                        edit = range_format_edit(state->text, formatted, range);
                    } else if (formatted != state->text) {
                        edit = whole_document_edit(*state, formatted);
                    }
                    if (edit)
                        rsp.result.SetJsonString(workspace_edit_json(uri, *edit),
                                                 lsp::Any::kObjectType);
                }
            } else if (cmd == "lazyverilog.autoffPreview") {
                std::string uri = get_string(0);
                int ff_line = get_int(1);
                auto state = analyzer_.get_state(uri);
                if (state) {
                    auto result =
                        preview_autoff(*state, ff_line, config_for(uri)->autoff.register_pattern);
                    preview_ff_result(result);
                }
            } else if (cmd == "lazyverilog.autoffApply") {
                std::string uri = get_string(0);
                int ff_line = get_int(1);
                auto state = analyzer_.get_state(uri);
                if (state) {
                    auto result =
                        autoff(*state, ff_line, config_for(uri)->autoff.register_pattern);
                    apply_ff_edits(result, uri, state->text);
                }
            } else if (cmd == "lazyverilog.autoffAllPreview") {
                std::string uri = get_string(0);
                auto state = analyzer_.get_state(uri);
                if (state) {
                    auto result =
                        preview_autoff_all(*state, config_for(uri)->autoff.register_pattern);
                    preview_ff_result(result);
                }
            } else if (cmd == "lazyverilog.autoffAllApply") {
                std::string uri = get_string(0);
                auto state = analyzer_.get_state(uri);
                if (state) {
                    auto result = autoff_all(*state, config_for(uri)->autoff.register_pattern);
                    apply_ff_edits(result, uri, state->text);
                }
            } else if (cmd == "lazyverilog.diagram") {
                // [uri, columns of the window, 1 for every wire on its own]
                const auto json = diagram::provide_diagram(
                    analyzer_, get_string(0), {.width = get_int(1), .full = get_int(2) != 0});
                if (json != "null")
                    rsp.result.SetJsonString(json, lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.rtlTree" || cmd == "lazyverilog.rtlTreeReverse") {
                std::string uri = get_string(0);
                // Asked before the tree is built: a file read meanwhile may be
                // missing from it.  Answered at once, since every request
                // behind this one would wait too.
                const bool pending = analyzer_.parse_pending(uri);
                const bool unread = analyzer_.files_unread();
                if (auto tree = cmd == "lazyverilog.rtlTree" ? analyzer_.rtl_tree(uri)
                                                             : analyzer_.rtl_tree_reverse(uri)) {
                    const auto file_config = config_for(uri);
                    rsp.result.SetJsonString(
                        rtl_tree_json(*tree, file_config->rtltree.show_file,
                                      file_config->rtltree.show_instance_name),
                        lsp::Any::kObjectType);
                    if (unread)
                        show_warning(std::string("The RTL tree may be incomplete: ") +
                                     Analyzer::kStillReading);
                } else if (pending) {
                    // Not a null result, which the client shows as no hierarchy.
                    return request_failed(Analyzer::kStillReading);
                }
            } else if (cmd == "lazyverilog.autowire" || cmd == "lazyverilog.autowirepreview") {
                std::string uri = get_string(0);
                int target_line = get_int(1);
                auto state = analyzer_.get_state(uri);
                if (state && state->tree) {
                    auto opened = analyzer_.opened_file_index_shards(uri);
                    auto project = analyzer_.project_index_snapshot();
                    std::span<const OpenIndexShard> opened_shards =
                        opened ? std::span<const OpenIndexShard>(*opened)
                               : std::span<const OpenIndexShard>{};
                    if (cmd == "lazyverilog.autowirepreview") {
                        auto preview =
                            autowire_preview(*state, opened_shards, project.get(),
                                             config_for(uri)->autowire, target_line);
                        // Return preview lines as JSON array of strings
                        std::string json = "[";
                        for (size_t i = 0; i < preview.size(); ++i) {
                            if (i > 0)
                                json += ",";
                            append_json_string(json, preview[i]);
                        }
                        json += "]";
                        rsp.result.SetJsonString(json, lsp::Any::kUnKnown);
                    } else {
                        const std::string new_source =
                            autowire_apply(*state, opened_shards, project.get(),
                                           config_for(uri)->autowire, target_line);
                        if (new_source != state->text) {
                            // Find insertion point: first line that differs old→new.
                            const auto old_sv = split_lines_view(state->text);
                            const auto new_sv = split_lines_view(new_source);
                            int first_ins = 0;
                            while (first_ins < (int)std::min(old_sv.size(), new_sv.size()) &&
                                   old_sv[first_ins] == new_sv[first_ins])
                                ++first_ins;
                            const int n_ins = (int)new_sv.size() - (int)old_sv.size();
                            if (n_ins > 0) {
                                lsTextEdit edit;
                                // Zero-width range = pure insertion in the client document.
                                edit.range = lsRange(lsPosition(first_ins, 0),
                                                     lsPosition(first_ins, 0));

                                // Keep the inserted declaration block in the same coordinate
                                // system used to find `first_ins`: the unformatted AutoWire
                                // result.  This mirrors the AutoFF fix above.  Formatting the
                                // temporary whole document before slicing is unsafe because the
                                // formatter may add/remove/reflow lines before the insertion
                                // point, causing this slice to return stale neighbouring text or
                                // an empty string even though the preview listed the right wires.
                                edit.newText = slice_lsp_range(
                                    new_source,
                                    lsRange(lsPosition(first_ins, 0),
                                            lsPosition(first_ins + n_ins, 0)));
                                rsp.result.SetJsonString(workspace_edit_json(uri, edit),
                                                         lsp::Any::kObjectType);
                            }
                        }
                    }
                }
            } else if (cmd == "lazyverilog.connectInfo") {
                std::string uri = get_string(0);
                const bool lazy_hierarchy = get_string(1) == "lazy";
                rsp.result.SetJsonString(connect_info_json(analyzer_, uri, lazy_hierarchy),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.connectHierarchyChildren") {
                std::string uri = get_string(0);
                std::string parent_path = get_string(1);
                rsp.result.SetJsonString(connect_hierarchy_children_json(analyzer_, uri, parent_path),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.connectApplyPreview" ||
                       cmd == "lazyverilog.connectApply") {
                std::string uri = get_string(0);
                std::string source_path = get_string(1);
                std::string source_port = get_string(2);
                std::string dest_path = get_string(3);
                std::string dest_port = get_string(4);
                std::string wire_name = get_string(5);
                auto source_boundary_ports = get_string_list(6);
                auto dest_boundary_ports = get_string_list(7);
                const auto to_json = cmd == "lazyverilog.connectApply" ? connect_apply_edit_json
                                                                       : connect_apply_preview_json;
                rsp.result.SetJsonString(to_json(analyzer_, uri, source_path, source_port,
                                                 dest_path, dest_port, wire_name,
                                                 source_boundary_ports, dest_boundary_ports),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.interface") {
                std::string uri = get_string(0);
                std::string inst1_name = get_string(1);
                std::string inst2_name = get_string(2);
                rsp.result.SetJsonString(interface_json(analyzer_, uri, inst1_name, inst2_name),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.interfaceConnect") {
                std::string uri = get_string(0);
                std::string inst1_name = get_string(1);
                std::string inst2_name = get_string(2);
                std::string inst1_port = get_string(3);
                std::string inst2_port = get_string(4);
                std::string wire_name = get_string(5);
                std::string wire_type = get_string(6);
                rsp.result.SetJsonString(interface_connect_edit_json(analyzer_, uri, inst1_name,
                                                                     inst2_name, inst1_port,
                                                                     inst2_port, wire_name,
                                                                     wire_type),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.interfaceDisconnect") {
                std::string uri = get_string(0);
                std::string inst1_name = get_string(1);
                std::string inst2_name = get_string(2);
                std::string inst1_port = get_string(3);
                std::string inst2_port = get_string(4);
                std::string signal_name = get_string(5);
                rsp.result.SetJsonString(interface_disconnect_edit_json(analyzer_, uri, inst1_name,
                                                                        inst2_name, inst1_port,
                                                                        inst2_port, signal_name),
                                         lsp::Any::kObjectType);
            } else if (cmd == "lazyverilog.singleInterface") {
                std::string uri = get_string(0);
                std::string inst_name = get_string(1);
                rsp.result.SetJsonString(single_interface_json(analyzer_, uri, inst_name),
                                         lsp::Any::kObjectType);
            } else {
                std::cerr << "[lazyverilog] unknown executeCommand: " << cmd << "\n";
            }
            if (rsp.result.GetType() == lsp::Any::Type::kUnKnown) {
                lsp::Any null_result;
                null_result.SetJsonString("null", lsp::Any::kNullType);
                rsp.result = std::move(null_result);
            }
        } catch (const SafeModeError& e) {
            show_warning(e.what());
        } catch (const std::exception& e) {
            std::cerr << "[lazyverilog] executeCommand error: " << e.what() << "\n";
        }
        return rsp;
    });

    harden_request_parsing();

    // The two whole-file requests an editor issues from every didChange.  Both
    // are pure functions of an immutable document snapshot, so neither needs the
    // ordering the dispatch thread provides -- and both are expensive enough
    // that standing in front of a completion is exactly what they must not do.
    answer_off_the_dispatch_thread(td_foldingRange::request::kMethodInfo);
    answer_off_the_dispatch_thread(td_inlayHint::request::kMethodInfo);
}

// ─────────────────────────────────────────────────────────────────────────────
// Every request that carries an id must get a response.
//
// The transport turns a request's JSON into a typed message before any handler
// of ours runs, and a member that does not fit its field throws out of that
// conversion.  The exception is caught one level up, logged, and the message
// dropped -- so the request is never answered at all, and the client's
// pending-request table keeps that entry for the life of the session.  Measured
// against the server with `position.character = -5`:
//
//     id=10  textDocument/definition    answered=NO
//     id=12  textDocument/hover         answered=NO
//     id=14  textDocument/completion    answered=NO
//     id=15  textDocument/references    answered=NO
//
// A negative character is malformed, but it is reachable: clients send -1 for
// "unknown", and any version mismatch or client bug produces the same shape.
//
// The fix is to make the conversion succeed rather than to report a failure,
// because the reply then goes out through the transport's own writer -- the
// server has no synchronized path of its own to the output stream, so
// hand-writing an error response could interleave with a reply in flight.
//
// Two layers, both installed over the per-method converters the transport
// built while the handlers above were registered:
//
//   * clamp an out-of-range position to the nearest valid one, so the request
//     is answered on its merits.  LSP positions are unsigned, and the rest of
//     this file already clamps positions that run past the end of a buffer.
//   * if the conversion still throws, convert the request again with empty
//     params.  The answer is then whatever the handler makes of a request that
//     names nothing -- an empty result, in practice -- which is a poor answer
//     but an answer, and the client's entry is released.
namespace {

// Clamp negative `line` / `character` members to 0, anywhere beneath `value`.
// Narrow on purpose: these are the LSP fields that are unsigned in the wire
// types and the ones a real client gets wrong.  Other members are left exactly
// as they arrived, so a genuinely malformed request still reaches layer two.
void clamp_position_members(rapidjson::Value& value) {
    if (value.IsArray()) {
        for (auto& element : value.GetArray())
            clamp_position_members(element);
        return;
    }
    if (!value.IsObject())
        return;
    for (auto& member : value.GetObject()) {
        const std::string_view name(member.name.GetString(), member.name.GetStringLength());
        if ((name == "line" || name == "character") && member.value.IsInt() &&
            member.value.GetInt() < 0) {
            member.value.SetInt(0);
            continue;
        }
        clamp_position_members(member.value);
    }
}

} // namespace

void LazyVerilogServer::answer_off_the_dispatch_thread(const char* method) {
    auto& handlers = impl_->endpoint->method2request;
    const auto it = handlers.find(method);
    if (it == handlers.end())
        return;

    // The handler registered above already builds the response and sends it,
    // and `RemoteEndPoint::send()` takes the transport's own mutex -- the same
    // guarantee clangd gets from its `TranspWriter` lock.  So moving the work
    // is all this does: the body is unchanged and still replies exactly once.
    handlers[method] = [this, inner = it->second](std::unique_ptr<LspMessage> message) {
        const auto* request = dynamic_cast<const RequestInMessage*>(message.get());
        if (!request) {
            // Not the shape this can defer; answer it here rather than drop it.
            return inner(std::move(message));
        }
        const auto id  = request->id;
        const auto key = id.type == lsRequestId::kString ? CancelledRequests::key(id.k_string)
                         : id.type == lsRequestId::kInt  ? CancelledRequests::key(id.value)
                                                         : std::string{};

        // std::function needs a copyable target, and the message is a
        // unique_ptr; hand it over through a shared_ptr and take it back once,
        // in the task that runs exactly once.
        auto owned = std::make_shared<std::unique_ptr<LspMessage>>(std::move(message));
        auto answer = [this, inner, owned, key, id]() mutable {
            if (!*owned)
                return;
            // Withdrawn before this got started.  LSP's answer is an error
            // rather than a fabricated result, and either way it releases the
            // entry the client is holding for this id.
            if (cancelled_requests_.take(key)) {
                Rsp_Error cancelled;
                cancelled.id            = id;
                cancelled.error.code    = lsErrorCodes::RequestCancelled;
                cancelled.error.message = "request cancelled";
                impl_->remote_endpoint.send(cancelled);
                return;
            }
            inner(std::move(*owned));
        };
        // A pool that is shutting down takes nothing, and a request that
        // carries an id must still be answered -- so answer it here instead.
        if (!impl_->request_pool.submit(answer))
            answer();
        return true;
    };
}

void LazyVerilogServer::harden_request_parsing() {
    auto& converters = impl_->json_handler->method2request;
    for (auto& [method, converter] : converters) {
        converters[method] = [inner = converter,
                              method](Reader& reader) -> std::unique_ptr<LspMessage> {
            auto* json = dynamic_cast<JsonReader*>(&reader);
            if (!json || !json->m_)
                return inner(reader); // not a shape this can repair
            rapidjson::Value* root = json->m_;

            if (root->IsObject()) {
                if (const auto params = root->FindMember("params"); params != root->MemberEnd())
                    clamp_position_members(params->value);
            }

            try {
                return inner(reader);
            } catch (const std::exception& e) {
                std::cerr << "[lazyverilog] " << method
                          << ": unusable params, answering with an empty request (" << e.what()
                          << ")\n";
            }

            // Layer two.  Replace params wholesale and convert again, so the
            // request is answered rather than dropped.  A second failure is out
            // of reach from here: let it propagate to the transport's logging,
            // which is the behaviour that existed before this.
            if (!root->IsObject())
                return inner(reader);
            rapidjson::Document empty;
            empty.SetObject();
            if (const auto params = root->FindMember("params"); params != root->MemberEnd())
                params->value.SetObject();
            else
                root->AddMember(rapidjson::Value("params", empty.GetAllocator()).Move(),
                                rapidjson::Value(rapidjson::kObjectType).Move(),
                                empty.GetAllocator());
            JsonReader retry(root);
            return inner(retry);
        };
    }
}
