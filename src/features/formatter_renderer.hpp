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
    out.newline_before = tok.mutable_.wrap.must_break_before || tok.mutable_.comment.force_own_line;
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

// The lines alignment should give way on next: of the lines that hold an
// aligned column and end past `column_limit` (a trailing `//` comment not
// counted), the one with the widest text of its own -- padding left out --
// in each run of such lines.  That line is what widens its group's columns;
// the others may fit once it has left.  Lines past the limit even without
// their padding leave first, all of a run at once; with `every` set (the
// caller's bound on rounds) every named line leaves.  A line whose indent an aligned line
// before it moved (a hanging list's later lines) names that aligned line.
// Lines are named by their first token (AlignPass::line_starts()).
inline std::vector<size_t> lines_to_give_way(const TokenStream& tokens, const FormatOptions& opts,
                                             bool every = false) {
    std::vector<size_t> out;
    if (std::none_of(tokens.begin(), tokens.end(),
                     [](const Tok& t) { return t.mutable_.align.enabled || t.mutable_.align.indent_shift != 0; }))
        return out;
    RenderTrace trace;
    const std::string text = render_tokens(tokens, &trace);
    std::vector<size_t> line_pos;
    std::vector<int> width;
    for (size_t pos = 0; pos <= text.size();) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        size_t end = nl;
        while (end > pos && (text[end - 1] == '\r' || text[end - 1] == ' ')) --end;
        line_pos.push_back(pos);
        width.push_back(text_columns(std::string_view(text).substr(pos, end - pos)));
        pos = nl + 1;
    }
    const size_t lines = width.size();
    auto on_line = [&](size_t k) {
        const int line = trace.line[k];
        return line >= 0 && static_cast<size_t>(line) < lines ? static_cast<size_t>(line) : lines;
    };
    // A trailing `//` comment does not count: the line ends where its code
    // does.
    for (size_t i = 0; i < tokens.size(); ++i) {
        const size_t line = on_line(i);
        if (tokens[i].lex.comment_kind != CommentLexemeKind::Line || line == lines || trace.column[i] >= width[line])
            continue;
        const size_t next = line + 1 < lines ? line_pos[line + 1] : text.size() + 1;
        const std::string_view whole = std::string_view(text).substr(line_pos[line], next - 1 - line_pos[line]);
        size_t end = byte_at_column(whole, trace.column[i]);
        while (end > 0 && whole[end - 1] == ' ') --end;
        if (end > 0)
            width[line] = std::min(width[line], text_columns(whole.substr(0, end)));
    }
    // The padding alignment put on each line: blanks past a token's own
    // spacing before an aligned column, and a moved indent.
    std::vector<int> padding(lines, 0);
    for (size_t k = 1; k < tokens.size(); ++k) {
        const size_t line = on_line(k);
        if (line == lines)
            continue;
        const auto& a = tokens[k].mutable_.align;
        if (a.indent_shift != 0 && (k == 0 || on_line(k - 1) != line))
            padding[line] += a.indent_shift;
        if (!a.enabled || on_line(k - 1) != line || is_passthrough(tokens[k - 1]))
            continue;
        // A trailing `//` comment's width does not count, nor its padding.
        if (tokens[k].lex.comment_kind == CommentLexemeKind::Line)
            continue;
        const int gap = trace.column[k] - (trace.column[k - 1] + token_width(tokens[k - 1]));
        padding[line] += std::max(0, gap - compose(tokens[k]).spaces_before);
    }
    const std::vector<size_t> starts = AlignPass::line_starts(tokens);
    // The aligned line each rendered line past the limit names.
    std::vector<size_t> names(lines, npos);
    for (size_t k = 0; k < tokens.size(); ++k) {
        const size_t line = on_line(k);
        if (line == lines || width[line] <= opts.line_limit() || names[line] != npos)
            continue;
        const auto& a = tokens[k].mutable_.align;
        if (a.enabled && a.target_column >= 0) {
            names[line] = starts[k];
        } else if (starts[k] == k && a.indent_shift != 0) {
            // Follow the anchors back to the line whose padding moved this one.
            size_t anchor = tokens[k].mutable_.indent.anchor_token;
            for (int hops = 0; anchor != npos && anchor < tokens.size() && hops < 64; ++hops) {
                const size_t s = starts[anchor];
                bool aligned = false;
                for (size_t j = s; j <= anchor && !aligned; ++j)
                    aligned = tokens[j].mutable_.align.enabled && tokens[j].mutable_.align.target_column >= 0;
                if (aligned) {
                    names[line] = s;
                    break;
                }
                if (tokens[s].mutable_.align.indent_shift == 0)
                    break;
                anchor = tokens[s].mutable_.indent.anchor_token;
            }
        }
    }
    for (size_t line = 0; line < lines;) {
        if (names[line] == npos) {
            ++line;
            continue;
        }
        // The lines past the limit even unpadded leave first, all at once:
        // with them gone the others may fit.  Else the widest leaves.
        const size_t before = out.size();
        size_t best = line;
        size_t end = line;
        for (; end < lines && names[end] != npos; ++end) {
            if (every || width[end] - padding[end] > opts.line_limit())
                out.push_back(names[end]);
            if (width[end] - padding[end] > width[best] - padding[best])
                best = end;
        }
        if (out.size() == before)
            out.push_back(names[best]);
        line = end;
    }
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
    CommentPass comment; comment.run(tokens);
    SpacingPass spacing(opts); spacing.run(tokens);
    indent.run_lines(tokens);
}

inline void run_finish_passes(TokenStream& tokens, const FormatOptions& opts) {
    // Alignment gives way at the limit: a line its columns push past
    // `column_limit` leaves its group, which splits there, and the groups are
    // aligned again.  A line leaves at most once, so this ends.
    AlignPass align(opts);
    // The widest line leaves first, one per run a round; past 16 rounds every
    // overflowing line leaves at once, so a file renders a bounded number of
    // times.
    for (int round = 0;; ++round) {
        align.run(tokens);
        bool again = false;
        for (size_t line : lines_to_give_way(tokens, opts, round >= 16))
            again = align.yield_line(line) || again;
        if (!again)
            break;
    }
    BlankLinePass blank(opts); blank.run(tokens);
}

inline void run_format_passes(TokenStream& tokens, const FormatOptions& opts) {
    run_layout_passes(tokens, opts);
    run_finish_passes(tokens, opts);
}

} // namespace svfmt
