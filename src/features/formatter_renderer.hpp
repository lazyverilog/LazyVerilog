#pragma once

#include "formatter_passes.hpp"
#include <cctype>
#include <stdexcept>

namespace svfmt {

struct RenderDecision {
    bool newline_before{false};
    int indent{0};
    int spaces_before{1};
    int blank_lines{0};
    bool passthrough{false};
    int align_target{-1};
};

// Compose is the only place where semantic formatting metadata becomes concrete
// whitespace intent.  Individual passes never append spaces or newlines.
inline RenderDecision compose(const Tok& tok) {
    RenderDecision out;
    out.newline_before = tok.mutable_.wrap.must_break_before;
    out.indent = tok.mutable_.indent.base_indent + tok.mutable_.indent.continuation_indent +
                 tok.mutable_.align.indent_shift;
    out.spaces_before = tok.mutable_.space.spaces_before;
    out.blank_lines = tok.mutable_.blank.before;
    out.passthrough = is_passthrough(tok);
    out.align_target = tok.mutable_.align.enabled ? tok.mutable_.align.target_column : -1;
    return out;
}

// Emits a block comment with every line after its first moved by `shift`
// columns.  A line that would move left of column 0 stops there, and a line
// holding nothing but blanks is left as it is.
inline void append_shifted_comment(std::string& out, std::string_view text, int shift) {
    size_t pos = text.find('\n');
    if (pos == std::string_view::npos) {
        out += text;
        return;
    }
    out += text.substr(0, pos + 1);
    ++pos;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        end = end == std::string_view::npos ? text.size() : end + 1;
        const std::string_view line = text.substr(pos, end - pos);
        size_t lead = 0;
        while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t'))
            ++lead;
        const bool blank = lead == line.size() || line[lead] == '\n' || line[lead] == '\r';
        if (blank) {
            out += line;
        } else {
            out.append(static_cast<size_t>(std::max(0, static_cast<int>(lead) + shift)), ' ');
            out += line.substr(lead);
        }
        pos = end;
    }
}

inline void trim_trailing_spaces(std::string& out) {
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
}

// Where each token landed in the rendered text: its 0-based line and column.
// Filled only on request, for the invariant tests; -1 for a token that
// starts no visible text of its own (a passthrough's later lines).
struct RenderTrace {
    std::vector<int> line;
    std::vector<int> column;
};

inline std::string render_tokens(const TokenStream& tokens, RenderTrace* trace = nullptr) {
    std::string out;
    size_t scanned = 0;
    int line_no = 0;
    auto record = [&](size_t i, int c) {
        if (!trace) return;
        for (; scanned < out.size(); ++scanned)
            if (out[scanned] == '\n') ++line_no;
        trace->line[i] = line_no;
        trace->column[i] = c;
    };
    if (trace) {
        trace->line.assign(tokens.size(), -1);
        trace->column.assign(tokens.size(), -1);
    }
    size_t token_text_bytes = 0;
    for (const Tok& tok : tokens)
        token_text_bytes += tok.lex.text.size();
    // Rendering appends every immutable token text plus formatter-owned
    // whitespace.  Large generated register files can easily contain hundreds
    // of thousands of small tokens; without a reserve(), std::string growth
    // repeatedly reallocates and copies the partially-rendered output.  Reserve
    // the exact token-text payload plus a conservative whitespace allowance so
    // rendering remains linear in the final output size.
    out.reserve(token_text_bytes + tokens.size());
    int col = 0;
    bool at_line_start = true;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const Tok& tok = tokens[i];
        const RenderDecision d = compose(tok);

        if (i > 0 && d.newline_before && !at_line_start) {
            trim_trailing_spaces(out);
            out.push_back('\n');
            col = 0;
            at_line_start = true;
        }
        if (i > 0 && d.blank_lines > 0) {
            if (!at_line_start) {
                trim_trailing_spaces(out);
                out.push_back('\n');
                col = 0;
                at_line_start = true;
            }
            for (int b = 0; b < d.blank_lines; ++b) out.push_back('\n');
        }

        // Passthrough tokens are emitted verbatim.  This is used for disabled
        // regions and whitespace-sensitive macro bodies.  The renderer still
        // owns the surrounding newline decision.
        if (d.passthrough) {
            record(i, col);
            std::string_view text(tok.lex.text);
            out.append(text.data(), text.size());
            size_t last_nl = last_newline_offset(text);
            if (last_nl == std::string::npos) {
                col += text_columns(text);
                at_line_start = false;
            } else {
                col = last_line_columns(text);
                at_line_start = col == 0;
            }
            if (tok.mutable_.wrap.must_break_after && !at_line_start) {
                trim_trailing_spaces(out);
                out.push_back('\n');
                col = 0;
                at_line_start = true;
            }
            continue;
        }

        if (at_line_start) {
            out.append(std::max(0, d.indent), ' ');
            col = std::max(0, d.indent);
            at_line_start = false;
        } else {
            int spaces = d.spaces_before;
            if (d.align_target >= 0 && col < d.align_target) spaces = std::max(spaces, d.align_target - col);
            out.append(spaces, ' ');
            col += spaces;
        }
        record(i, col);

        // A block comment spanning lines: its later lines were written
        // relative to where the first one began, so they move with it.
        // Without this only `/**` was re-indented and the ` *` column under
        // it stayed where the source had it.
        const int shift = tok.immutable.comment.source_column < 0
                              ? 0 : col - tok.immutable.comment.source_column;
        if (shift != 0) {
            const size_t before = out.size();
            append_shifted_comment(out, tok.lex.text, shift);
            const size_t nl = out.rfind('\n');
            col = nl == std::string::npos || nl < before
                      ? col + text_columns(std::string_view(out).substr(before))
                      : text_columns(std::string_view(out).substr(nl + 1));
        } else {
            out += tok.lex.text;
            // It leaves the column after its last line break, as a
            // passthrough token does.
            const size_t nl = last_newline_offset(tok.lex.text);
            col = nl == std::string::npos ? col + token_width(tok) : last_line_columns(tok.lex.text);
        }

        if (tok.mutable_.wrap.must_break_after) {
            trim_trailing_spaces(out);
            out.push_back('\n');
            col = 0;
            at_line_start = true;
        }
    }

    trim_trailing_spaces(out);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    out.push_back('\n');
    return out;
}

// The required pass DAG.  Each pass has exclusive write ownership of one
// metadata family and may only read lexemes plus upstream metadata.
// IndentPass runs in two parts: the block indent, which no line break
// changes, before WrapPass measures lines with it; and the line indents,
// continuation lines and the ones WrapPass set on a broken list's lines,
// after it.
//
// The layout passes decide line breaks, indents and spaces; the finish
// passes align and set blank lines on the finished lines.  A file with
// conditional directives runs the layout passes once per branch selection
// and the finish passes once (formatter_branches.hpp).
inline void run_layout_passes(TokenStream& tokens, const FormatOptions& opts) {
    SyntaxPass syntax; syntax.run(tokens);
    MacroPass macro(opts); macro.run(tokens);
    IndentPass indent(opts); indent.run_blocks(tokens);
    WrapPass wrap(opts); wrap.run(tokens);
    SpacingPass spacing(opts); spacing.run(tokens);
    indent.run_lines(tokens);
}

inline void run_finish_passes(TokenStream& tokens, const FormatOptions& opts) {
    AlignPass align(opts); align.run(tokens);
    BlankLinePass blank(opts); blank.run(tokens);
}

inline void run_format_passes(TokenStream& tokens, const FormatOptions& opts) {
    run_layout_passes(tokens, opts);
    run_finish_passes(tokens, opts);
}

} // namespace svfmt
