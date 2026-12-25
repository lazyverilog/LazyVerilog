#include "code_action.hpp"
#include "../lsp_position.hpp"
#include "../string_utils.hpp"
#include "../syntax_index.hpp"
#include "autoarg.hpp"
#include "autoff.hpp"
#include "autofunc.hpp"
#include "autoinst.hpp"
#include "autoinst_positional.hpp"
#include "autowire.hpp"
#include "formatter.hpp"
#include "lint.hpp"
#include "macro_role.hpp"
#include <algorithm>
#include <iostream>
#include <set>
#include <span>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;

// ── Helpers ───────────────────────────────────────────────────────────────────

static lsWorkspaceEdit make_range_edit(const std::string& uri, int start_line, int start_col,
                                       int end_line, int end_col, const std::string& new_text) {
    lsWorkspaceEdit we;
    lsTextEdit edit;
    edit.range.start = lsPosition(start_line, start_col);
    edit.range.end = lsPosition(end_line, end_col);
    edit.newText = new_text;
    we.changes = std::map<std::string, std::vector<lsTextEdit>>{};
    (*we.changes)[uri] = {edit};
    return we;
}

/// @p text formatted as if it started at @p column, every line after the first
/// indented by that much.  The snippet is formatted from column 0, so a set
/// column limit is lowered by @p column: the lines then end where they will
/// once shifted.  It cannot see what comes before it on its line (`x = `), so
/// it is only the fallback of format_edit_in_context().
static std::string format_replacement_at_column(
    const std::string& text,
    int column,
    const FormatOptions& options)
{
    if (column <= 0)
        return format_emit_text(text, options);

    FormatOptions at_column = options;
    if (options.column_limit > 0)
        at_column.column_limit = std::max(1, options.column_limit - column);
    std::string formatted = format_emit_text(text, at_column);

    std::string prefix(column, ' ');
    std::string out;
    out.reserve(formatted.size() + prefix.size());
    for (size_t i = 0; i < formatted.size(); ++i) {
        out += formatted[i];
        if (formatted[i] == '\n' && i + 1 < formatted.size())
            out += prefix;
    }
    return out;
}

static size_t line_start_of(const std::string& text, size_t at) {
    const size_t nl = at == 0 ? std::string::npos : text.rfind('\n', at - 1);
    return nl == std::string::npos ? 0 : nl + 1;
}

static lsPosition lsp_position_of(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    const size_t bol = line_start_of(text, offset);
    return lsPosition(static_cast<int>(std::count(text.begin(),
                                                  text.begin() + static_cast<std::ptrdiff_t>(bol), '\n')),
                      lsp_column_from_byte_offset(text, bol, offset));
}

/// @p edit of @p text (a generated call) as the formatter writes it in the
/// file: the call is spliced in, the whole file formatted as the range
/// formatter does, and the edit replaces the enclosing statement -- from its
/// first line (back over lines ending in an operator or `(` / `,`, so a
/// `x =` broken before the call is included) to its `;` -- with that
/// statement's formatted text (formatted_span()).  So the result is what
/// formatting the file would make of it, wherever the call sits: an
/// assignment whose arguments do not fit after its `=` breaks after the `=`.
/// nullopt when the statement cannot be mapped back.
static std::optional<lsTextEdit> format_edit_in_context(const std::string& text,
                                                        const lsTextEdit& edit,
                                                        const FormatOptions& options) {
    size_t cs = lsp_position_to_byte_offset(text, edit.range.start.line, edit.range.start.character);
    size_t ce = lsp_position_to_byte_offset(text, edit.range.end.line, edit.range.end.character);
    if (cs > ce || ce > text.size())
        return std::nullopt;
    const std::string spliced = text.substr(0, cs) + edit.newText + text.substr(ce);
    const size_t gen_end = cs + edit.newText.size();

    size_t begin = line_start_of(text, cs);
    while (begin > 0) {
        size_t last = begin - 1; // the previous line's '\n'
        while (last > 0 && std::isspace(static_cast<unsigned char>(text[last - 1])))
            --last;
        if (last == 0)
            break;
        const char c = text[last - 1];
        if (std::string_view("=+-*/%&|^~!<>?:,(").find(c) == std::string_view::npos)
            break;
        begin = line_start_of(text, last - 1);
    }
    size_t end = gen_end;
    if (end == 0 || spliced[end - 1] != ';') {
        const size_t semi = spliced.find(';', gen_end);
        if (semi != std::string::npos)
            end = semi + 1;
    }

    const std::string formatted = format_source(spliced, options);
    const auto span = formatted_span(spliced, formatted, begin, end);
    if (!span || span->source_begin > cs || span->source_end < gen_end)
        return std::nullopt;
    // Before the call the spliced text is the file's; after it, shifted by
    // how much longer the call got.
    const size_t orig_end = span->source_end - edit.newText.size() + (ce - cs);
    lsTextEdit out;
    out.range.start = lsp_position_of(text, span->source_begin);
    out.range.end = lsp_position_of(text, orig_end);
    out.newText =
        formatted.substr(span->formatted_begin, span->formatted_end - span->formatted_begin);
    return out;
}

/// Leading whitespace of a 0-based line, or "" when the line has none.
static std::string leading_whitespace_of_line(const std::string& text, int line) {
    size_t pos = 0;
    for (int cur = 0; cur < line && pos < text.size(); ++pos)
        if (text[pos] == '\n')
            ++cur;
    size_t end = pos;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t'))
        ++end;
    return text.substr(pos, end - pos);
}

/// Prefix every line of @p text with @p indent.
///
/// The formatter re-indents an isolated snippet from column 0 because the
/// snippet carries no enclosing module, so an emitted instance came out flush
/// left no matter how the original was indented.  This edit replaces whole
/// lines, so the first line needs the prefix too.
static std::string indent_replacement_lines(const std::string& text, const std::string& indent) {
    if (indent.empty() || text.empty())
        return text;
    std::string out;
    out.reserve(text.size() + indent.size() * 4);
    out += indent;
    for (size_t i = 0; i < text.size(); ++i) {
        out += text[i];
        if (text[i] == '\n' && i + 1 < text.size())
            out += indent;
    }
    return out;
}

/// The LSP position of a byte offset into @p text.
static lsPosition position_at(const std::string& text, size_t offset) {
    const auto head = std::string_view(text).substr(0, offset);
    const auto newline = head.rfind('\n');
    const size_t line_start = newline == std::string_view::npos ? 0 : newline + 1;
    return lsPosition((int)std::count(head.begin(), head.end(), '\n'),
                      lsp_column_from_byte_offset(text, line_start, offset));
}

/// AutoInst with positional connections: the edit, or an action that only says
/// why there is none.  Not CodeAction.disabled: VS Code hides those from the
/// quick fix menu, so nobody would read the reason.
static CodeAction positional_autoinst_action(const AutoinstPositional& result,
                                             const std::string& uri, const std::string& text,
                                             const FormatOptions& format) {
    CodeAction action;
    action.kind = optional<std::string>(std::string("refactor.rewrite"));
    if (!result.refusal.empty()) {
        action.title = valid_utf8("AutoInst: no positional connections for " +
                                  result.module_name + ": " + result.refusal);
        lsCommandWithAny cmd;
        cmd.title = action.title;
        cmd.command = "lazyverilog.autoinstRefused";
        lsp::Any reason;
        reason.SetJsonString(json_quoted(action.title), lsp::Any::kUnKnown);
        cmd.arguments = optional<std::vector<lsp::Any>>({reason});
        action.command = optional<lsCommandWithAny>(cmd);
        return action;
    }
    action.title = "AutoInst: expand " + result.module_name;
    const auto begin = position_at(text, result.begin);
    const auto end = position_at(text, result.end);
    const auto indent = leading_whitespace_of_line(text, begin.line);
    // The first line goes where the statement already starts.
    const auto formatted =
        indent_replacement_lines(format_emit_text(result.text, format), indent).substr(indent.size());
    action.edit = optional<lsWorkspaceEdit>(
        make_range_edit(uri, begin.line, begin.character, end.line, end.character, formatted));
    return action;
}

// True when `line` falls inside a class body.  The RTL generators below emit
// net declarations and always_ff/always_comb blocks, none of which are legal
// class items, so offering them there is pure noise.  Interfaces and programs
// do accept those constructs and are deliberately not excluded.
static bool line_inside_class_body(const SyntaxTree& tree, int line) {
    struct Visitor : public SyntaxVisitor<Visitor> {
        const SourceManager& sm;
        int line;
        bool found{false};

        Visitor(const SourceManager& sm, int line) : sm(sm), line(line) {}

        void handle(const ClassDeclarationSyntax& node) {
            auto first = node.getFirstToken();
            auto last = node.getLastToken();
            if (first && last && first.location().valid() && last.location().valid() &&
                token_line(sm, first) <= line && line <= token_line(sm, last))
                found = true;
            visitDefault(node);
        }
    } visitor(tree.sourceManager(), line);
    tree.root().visit(visitor);
    return visitor.found;
}

// ── Main ──────────────────────────────────────────────────────────────────────

std::vector<CodeAction> provide_code_actions(const Analyzer& analyzer, const Config& config,
                                             const lsCodeActionParams& params,
                                             const std::vector<ParseDiagInfo>* published_lint) {
    std::vector<CodeAction> actions;

    const std::string& uri = params.textDocument.uri.raw_uri_;
    int line = params.range.start.line;
    int col = params.range.start.character;

    auto state = analyzer.get_state(uri);
    if (!state)
        return actions;

    // Cross-file fallback for AutoInst.  The current file itself is resolved
    // AST-first inside autoinst_impl(); other open buffers and project files
    // stay as separate index layers so code actions do not materialize a flat
    // all-shard project index on request paths.
    std::shared_ptr<const std::vector<OpenIndexShard>> opened_shards;
    std::shared_ptr<const ProjectIndexSnapshot> project_index;
    if (state->tree) {
        opened_shards = analyzer.opened_file_index_shards(uri);
        project_index = analyzer.project_index_snapshot();
    }

    // The generators below produce module-level RTL, which a class body cannot
    // hold.  Offering them inside a class is noise on every UVM file.
    const bool in_class_body = state->tree && line_inside_class_body(*state->tree, line);

    // ── 1. AutoInst ──────────────────────────────────────────────────────────
    try {
        if (state->tree && !config.autoinst.use_named_arguments) {
            const auto parse_inputs = analyzer.parse_inputs();
            const auto result = autoinst_positional(
                *state, line, col,
                opened_shards ? std::span<const OpenIndexShard>(*opened_shards)
                              : std::span<const OpenIndexShard>{},
                project_index.get(), [&](const std::string& path) {
                    return parse_inputs ? parse_inputs->project_root_for(path).string()
                                        : std::string{};
                });
            if (result)
                actions.push_back(
                    positional_autoinst_action(*result, uri, state->text, config.format));
        } else if (state->tree) {
            auto result = autoinst_impl(*state, line, col,
                                        opened_shards ? std::span<const OpenIndexShard>(*opened_shards)
                                                      : std::span<const OpenIndexShard>{},
                                        project_index.get());
            if (result) {
                std::string formatted = indent_replacement_lines(
                    format_emit_text(format_autoinst(*result, state->text),
                                     config.format),
                    leading_whitespace_of_line(state->text, result->line_start));
                // Replace the instantiation range
                auto we = make_range_edit(uri, result->line_start, 0, result->line_end + 1, 0,
                                          formatted + "\n");
                CodeAction action;
                action.title = "AutoInst: expand " + result->module_name;
                action.kind = optional<std::string>(std::string("refactor.rewrite"));
                action.edit = optional<lsWorkspaceEdit>(we);
                actions.push_back(std::move(action));
            }
        }
    } catch (const SafeModeError&) {
        throw;
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction autoinst: " << e.what() << "\n";
    }

    // ── 2. AutoArg ───────────────────────────────────────────────────────────
    try {
        if (state->tree) {
            auto result = autoarg_impl(*state, line);
            if (result) {
                // AutoArg columns are LSP columns (UTF-16 by default), not bytes.
                size_t line_start = lsp_position_to_byte_offset(state->text, result->open_line, 0);
                size_t open =
                    lsp_position_to_byte_offset(state->text, result->open_line, result->open_col);
                std::string line_prefix = state->text.substr(line_start, open - line_start);
                // AutoArg's generator knows which ports belong in the non-ANSI module header,
                // but the project formatter owns final whitespace/layout decisions.  Format the
                // complete replacement header fragment instead of returning the raw generated
                // port list so AutoArg behaves like the other auto-code actions.
                FormatOptions autoarg_format = config.format;
                std::string formatted = format_emit_text(
                    line_prefix + format_autoarg(*result, config.autoarg, autoarg_format),
                    autoarg_format);
                auto we = make_range_edit(uri, result->open_line, 0,
                                          result->end_line, result->end_col, formatted);
                CodeAction action;
                action.title = "AutoArg: generate port list for " + result->module_name;
                action.kind = optional<std::string>(std::string("refactor.rewrite"));
                action.edit = optional<lsWorkspaceEdit>(we);
                actions.push_back(std::move(action));
            }
        }
    } catch (const SafeModeError&) {
        throw;
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction autoarg: " << e.what() << "\n";
    }

    // ── 3. AutoFunc ──────────────────────────────────────────────────────────
    try {
        auto we = autofunc(analyzer, uri, line, col, config.autofunc,
                           config.format.function_call);
        if (we) {
            if (we->changes) {
                for (auto& [_, edits] : *we->changes) {
                    for (auto& edit : edits) {
                        std::optional<lsTextEdit> in_context;
                        try {
                            in_context = format_edit_in_context(state->text, edit, config.format);
                        } catch (const SafeModeError&) {
                            // The spliced file did not format safely: format the call alone.
                        }
                        if (in_context)
                            edit = std::move(*in_context);
                        else
                            edit.newText = format_replacement_at_column(
                                edit.newText, edit.range.start.character, config.format);
                    }
                }
            }
            CodeAction action;
            action.title = "AutoFunc: expand function call";
            action.kind = optional<std::string>(std::string("refactor.rewrite"));
            action.edit = optional<lsWorkspaceEdit>(*we);
            actions.push_back(std::move(action));
        }
    } catch (const SafeModeError&) {
        throw;
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction autofunc: " << e.what() << "\n";
    }

    // ── 4. AutoFF (single) ───────────────────────────────────────────────────
    try {
        auto preview = preview_autoff(*state, line, config.autoff.register_pattern);
        if (!preview.has_error && !preview.pairs.empty()) {
            CodeAction action;
            action.title = "AutoFF: insert FF assignments";
            action.kind = optional<std::string>(std::string("refactor.rewrite"));
            // Return the preview command. The Neovim plugin shows the confirmation
            // floating window from preview data, then calls autoffApply if accepted.
            lsCommandWithAny cmd;
            cmd.title = "AutoFF: insert FF assignments";
            cmd.command = "lazyverilog.autoffPreview";
            // args: [uri, line] — encode as JSON
            lsp::Any uri_arg, line_arg;
            uri_arg.SetJsonString(json_quoted(uri), lsp::Any::kUnKnown);
            line_arg.SetJsonString(std::to_string(line), lsp::Any::kUnKnown);
            cmd.arguments = optional<std::vector<lsp::Any>>({uri_arg, line_arg});
            action.command = optional<lsCommandWithAny>(cmd);
            actions.push_back(std::move(action));
        }
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction autoff: " << e.what() << "\n";
    }

    // ── 5. AutoWire ──────────────────────────────────────────────────────────
    try {
        if (state->tree && !in_class_body) {
            CodeAction action;
            action.title = "AutoWire: declare missing signals";
            action.kind = optional<std::string>(std::string("refactor.rewrite"));
            lsCommandWithAny cmd;
            cmd.title = "AutoWire: declare missing signals";
            cmd.command = "lazyverilog.autowire";
            lsp::Any uri_arg, line_arg;
            uri_arg.SetJsonString(json_quoted(uri), lsp::Any::kUnKnown);
            line_arg.SetJsonString(std::to_string(line), lsp::Any::kUnKnown);
            cmd.arguments = optional<std::vector<lsp::Any>>({uri_arg, line_arg});
            action.command = optional<lsCommandWithAny>(cmd);
            actions.push_back(std::move(action));
        }
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction autowire: " << e.what() << "\n";
    }

    // ── 6. AutoFF All ────────────────────────────────────────────────────────
    try {
        if (!in_class_body) {
            CodeAction action;
            action.title = "AutoFF All: insert all FF assignments";
            action.kind = optional<std::string>(std::string("refactor.rewrite"));
            lsCommandWithAny cmd;
            cmd.title = "AutoFF All";
            cmd.command = "lazyverilog.autoffAllPreview";
            lsp::Any uri_arg;
            uri_arg.SetJsonString(json_quoted(uri), lsp::Any::kUnKnown);
            cmd.arguments = optional<std::vector<lsp::Any>>({uri_arg});
            action.command = optional<lsCommandWithAny>(cmd);
            actions.push_back(std::move(action));
        }
    } catch (...) {
    }

    // ── 6b. Register a macro's formatter role in lazyverilog.toml ──────────────
    try {
        if (auto action = macro_role_code_action(analyzer, config, *state, uri, line, col))
            actions.push_back(std::move(*action));
    } catch (const SafeModeError&) {
        throw;
    } catch (const std::exception& e) {
        std::cerr << "[lazyverilog] codeAction macro role: " << e.what() << "\n";
    }

    // ── 7. Quick-fixes the current diagnostics carry ─────────────────────────
    // A request diagnostic is matched to the current one by position and message
    // (the server publishes no code).  Semantic diagnostics are already dropped
    // by the analyzer once the buffer is edited past the compile.
    // Parse and semantic diagnostics are cached, lint ones come from the
    // publish; lint is walked here only without those, when a request
    // diagnostic matched neither (and never for an empty request).
    std::vector<ParseDiagInfo> current = state->parse_diagnostics;
    {
        auto semantic = analyzer.semantic_diagnostics(uri);
        current.insert(current.end(), std::make_move_iterator(semantic.begin()),
                       std::make_move_iterator(semantic.end()));
    }
    std::vector<ParseDiagInfo> lint_diags;
    const auto& lint_pool = published_lint ? *published_lint : lint_diags;
    bool lint_done = published_lint != nullptr;
    auto find_match = [&](const std::vector<ParseDiagInfo>& pool, const lsDiagnostic& diag) {
        std::vector<const ParseDiagInfo*> out;
        for (const auto& cur : pool)
            if ((cur.uri.empty() || cur.uri == uri) && cur.line == diag.range.start.line &&
                cur.col == diag.range.start.character && cur.message == diag.message)
                out.push_back(&cur);
        return out;
    };
    std::set<std::string> seen_fixes;
    std::vector<CodeAction> safe_fixes, unsafe_fixes;
    for (const auto& diag : params.context.diagnostics) {
        auto matched = find_match(current, diag);
        if (matched.empty() && !lint_done && state->tree) {
            lint_done = true;
            try {
                // Same inputs as the publish path, so the sets are equal.
                std::shared_ptr<const ProjectIndexSnapshot> lint_index;
                if (config.lint.instance.enable && config.lint.instance.stale_instance_diagnostic)
                    lint_index = analyzer.project_index_snapshot();
                lint_diags = run_lint(*state, config.lint, lint_index.get());
            } catch (const SafeModeError&) {
                throw;
            } catch (...) {
            }
        }
        if (matched.empty())
            matched = find_match(lint_pool, diag);
        for (const auto* cur : matched) {
            for (const auto& fix : cur->fixes) {
                lsWorkspaceEdit we;
                we.changes = std::map<std::string, std::vector<lsTextEdit>>{};
                auto& edits = (*we.changes)[uri];
                std::string key = fix.title + (fix.safe ? "|s" : "|u");
                for (const auto& e : fix.edits) {
                    lsTextEdit te;
                    te.range.start = lsPosition(e.start_line, e.start_col);
                    te.range.end = lsPosition(e.end_line, e.end_col);
                    te.newText = e.new_text;
                    edits.push_back(std::move(te));
                    key += "|" + std::to_string(e.start_line) + ":" + std::to_string(e.start_col) +
                           "-" + std::to_string(e.end_line) + ":" + std::to_string(e.end_col) +
                           "=" + e.new_text;
                }
                if (!seen_fixes.insert(std::move(key)).second)
                    continue;
                CodeAction action;
                action.title = valid_utf8(fix.safe ? fix.title : fix.title + " (may change behavior)");
                action.kind = optional<std::string>(std::string("quickfix"));
                action.edit = optional<lsWorkspaceEdit>(we);
                action.diagnostics = optional<std::vector<lsDiagnostic>>({diag});
                (fix.safe ? safe_fixes : unsafe_fixes).push_back(std::move(action));
            }
        }
    }
    for (auto* group : {&safe_fixes, &unsafe_fixes})
        for (auto& a : *group)
            actions.push_back(std::move(a));

    // ── 8. Template snippets ─────────────────────────────────────────────────
    if (!in_class_body) {
        CodeAction ff_snippet;
        ff_snippet.title = "Insert always_ff block";
        ff_snippet.kind = optional<std::string>(std::string("refactor.rewrite"));
        std::string ff_text = "always_ff @(posedge clk or negedge rst_n) begin\n"
                              "  if (!rst_n) begin\n"
                              "  end else begin\n"
                              "  end\n"
                              "end\n";
        auto ff_we = make_range_edit(uri, line, 0, line, 0, ff_text);
        ff_snippet.edit = optional<lsWorkspaceEdit>(ff_we);
        actions.push_back(std::move(ff_snippet));
    }
    if (!in_class_body) {
        CodeAction comb_snippet;
        comb_snippet.title = "Insert always_comb block";
        comb_snippet.kind = optional<std::string>(std::string("refactor.rewrite"));
        std::string comb_text = "always_comb begin\n"
                                "end\n";
        auto comb_we = make_range_edit(uri, line, 0, line, 0, comb_text);
        comb_snippet.edit = optional<lsWorkspaceEdit>(comb_we);
        actions.push_back(std::move(comb_snippet));
    }

    return actions;
}
