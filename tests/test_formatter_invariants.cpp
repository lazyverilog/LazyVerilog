// Formatter invariants and option contracts, checked over a corpus.
//
// The example tests in test_formatter.cpp pin outputs one case at a time.
// These check properties every output must have, for every corpus file and
// for many option combinations, so a corner case shows up without anyone
// having written that case down first:
//   - idempotency: formatting the output again changes nothing
//   - alignment: every token AlignPass gave a column renders at that column
//   - tightness: an aligned column is no wider than its widest member, or
//     the section before it on a neighbouring line, needs
//   - line length: a call left on one line past the limit could not break
//   - call estimate: the width WrapPass predicts for a whole call's line is
//     the rendered width
//   - option contracts: an option changes only the output aspects it owns
//     (docs/dev/formatter-contracts.md)
#include <catch2/catch_test_macros.hpp>

#include "config.hpp"
#include "features/formatter.hpp"
#include "features/formatter_lexer.hpp"
#include "features/formatter_branches.hpp"
#include "formatter_corpus.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <regex>
#include <set>
#include <functional>
#include <map>
#include <cstdlib>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using lvtest::CorpusFile;
using lvtest::corpus;

// ---------------------------------------------------------------------------
// Option table.  One row per option: the values it can take and the output
// aspects it is allowed to change.  The random configs and the contract test
// both draw from it, so a new option added here is covered by both.

enum Aspect : unsigned {
    Breaks = 1, // which tokens share a line
    Blank = 2,  // blank lines between lines
    Indent = 4, // leading whitespace of a line
    Space = 8,  // whitespace between tokens on a line
};

struct Variant {
    std::string label;
    std::function<void(FormatOptions&)> apply;
};

struct Knob {
    std::string name;
    unsigned aspects;
    std::vector<Variant> variants;
};

#define LV_BOOL(field, aspects)                                                                  \
    Knob{#field, aspects,                                                                         \
         {{"true", [](FormatOptions& o) { o.field = true; }},                                    \
          {"false", [](FormatOptions& o) { o.field = false; }}}}
#define LV_VALUES(field, aspects, ...)                                                           \
    [] {                                                                                          \
        Knob k{#field, aspects, {}};                                                              \
        for (auto v : {__VA_ARGS__}) {                                                            \
            std::ostringstream label;                                                             \
            label << v;                                                                           \
            k.variants.push_back({label.str(), [v](FormatOptions& o) { o.field = v; }});          \
        }                                                                                         \
        return k;                                                                                 \
    }()

const std::vector<Knob>& knobs() {
    static const std::vector<Knob> table = {
        // Indent width also moves where lines end, so it may move breaks.
        LV_VALUES(indent_size, Breaks | Indent | Space, 2, 3, 4),
        LV_VALUES(blank_lines_between_items, Blank, 0, 1, 2),
        LV_VALUES(default_indent_level_inside_outmost_block, Breaks | Indent | Space, 0, 1),
        LV_BOOL(tab_align, Breaks | Space | Indent),

        // Alignment gives way at column_limit; it moves no line break.
        LV_BOOL(statement.align, Space | Indent),
        LV_BOOL(statement.align_adaptive, Space | Indent),
        LV_VALUES(statement.lhs_min_width, Space | Indent, 1, 8),
        LV_BOOL(statement.begin_newline, Breaks | Blank | Indent | Space),
        LV_BOOL(statement.wrap_end_else_clauses, Breaks | Blank | Indent | Space),

        LV_BOOL(port_declaration.align, Space | Indent),
        LV_BOOL(port_declaration.align_adaptive, Space | Indent),
        LV_VALUES(port_declaration.section1_min_width, Space | Indent, 0, 12),
        LV_VALUES(port_declaration.section2_min_width, Space | Indent, 0, 12),
        LV_VALUES(port_declaration.section3_min_width, Space | Indent, 0, 12),
        LV_VALUES(port_declaration.section4_min_width, Space | Indent, 0, 12),
        LV_VALUES(port_declaration.section5_min_width, Space | Indent, 0, 12),

        LV_BOOL(var_declaration.align, Space | Indent),
        LV_BOOL(var_declaration.align_adaptive, Space | Indent),
        LV_VALUES(var_declaration.section1_min_width, Space | Indent, 0, 10),
        LV_VALUES(var_declaration.section2_min_width, Space | Indent, 0, 30),
        LV_VALUES(var_declaration.section3_min_width, Space | Indent, 0, 30),
        LV_VALUES(var_declaration.section4_min_width, Space | Indent, 0, 10),

        // Aligned parameter overrides take a line each.
        LV_BOOL(instance.align, Breaks | Space | Indent),
        LV_BOOL(instance.align_adaptive, Space | Indent),
        LV_VALUES(instance.port_indent_level, Indent | Space, 1, 2),
        LV_VALUES(instance.instance_port_name_width, Space | Indent, 1, 16),
        LV_VALUES(instance.instance_port_between_paren_width, Space | Indent, 0, 16),

        // The second "auto" was "always", and the no-op row after
        // column_limit was arg_count: both kept so random_config() draws as
        // before.
        LV_VALUES(function_call.break_policy, Breaks | Indent | Space, "auto", "auto", "never"),
        LV_VALUES(column_limit, Breaks | Indent | Space, 40, 100, 0),
        Knob{"(removed function_call.arg_count)", 0, {{"-1", [](FormatOptions&) {}}, {"3", [](FormatOptions&) {}}}},
        LV_VALUES(function_call.layout, Breaks | Indent | Space, "block", "hanging"),
        // Spacing a call widens it, which may tip it past its line length.
        LV_BOOL(function_call.space_before_paren, Breaks | Indent | Space),
        LV_BOOL(function_call.space_inside_paren, Breaks | Indent | Space),

        LV_VALUES(function_declaration.layout, Breaks | Indent | Space, "block", "hanging"),
        // Was function_declaration.line_length.  Kept so random_config()
        // draws as before; calls and declarations share column_limit now.
        LV_VALUES(column_limit, Breaks | Indent | Space, 40, 100, 0),
        LV_BOOL(function_declaration.space_before_paren, Breaks | Indent | Space),

        LV_BOOL(module.non_ansi_port_per_line_enabled, Breaks | Indent | Space),
        LV_VALUES(module.non_ansi_port_per_line, Breaks | Indent | Space, 1, 3),
        LV_BOOL(module.non_ansi_port_max_line_length_enabled, Breaks | Indent | Space),
        LV_VALUES(module.non_ansi_port_max_line_length, Breaks | Indent | Space, 40, 80),
        LV_VALUES(module.parameter_layout, Breaks | Indent | Space, "block", "hanging"),

        LV_BOOL(enum_declaration.align, Space | Indent),
        LV_BOOL(enum_declaration.align_adaptive, Space | Indent),
        LV_VALUES(enum_declaration.enum_name_min_width, Space | Indent, 1, 12),
        LV_VALUES(enum_declaration.enum_value_min_width, Space | Indent, 0, 8),

        LV_BOOL(modport.align, Space | Indent),
        LV_BOOL(modport.align_adaptive, Space | Indent),
        LV_VALUES(modport.direction_min_width, Space | Indent, 1, 8),
        LV_VALUES(modport.signal_min_width, Space | Indent, 0, 12),

        // WrapPass measures every gap with spacing_gap(), the rule SpacingPass
        // prints with, so each spacing option can move a line break.
        LV_BOOL(spacing.control_keyword_space, Breaks | Space | Indent),
        LV_BOOL(spacing.space_inside_parens, Breaks | Space | Indent),
        LV_BOOL(spacing.space_inside_dimension_brackets, Breaks | Space | Indent),
        LV_BOOL(spacing.space_inside_event_control_parens, Breaks | Space | Indent),
        LV_VALUES(spacing.binary_operator_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.dimension_binary_operator_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.semicolon_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.range_colon_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.indexed_part_select_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.procedural_event_control_at_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),
        LV_VALUES(spacing.assignment_operator_spacing, Breaks | Space | Indent, "both", "none", "before", "after"),

        // New options go last: a row adds draws to random_config(), and one
        // further up changes every config a failure has named.
        // Padding an override list's line may tip it past its line length.
        LV_BOOL(instance.space_inside_paren, Breaks | Indent | Space),
        LV_VALUES(instance.parameter_layout, Breaks | Indent | Space, "block", "hanging"),
        LV_VALUES(instance.instance_parameter_name_width, Space | Indent, 1, 16),
        LV_VALUES(instance.instance_parameter_between_paren_width, Space | Indent, 0, 16),
    };
    return table;
}

#undef LV_BOOL
#undef LV_VALUES

struct RunConfig {
    FormatOptions opts;
    std::string label;
};

// Seeded random mixes per test.  The invariants test case is the one that
// scales with them; keep it near 10 s in RelWithDebInfo.
constexpr unsigned kRandomConfigs = 200;
constexpr unsigned kTightRandomConfigs = 8;

unsigned seed_base() {
    const char* e = std::getenv("LV_FORMAT_SEED_BASE");
    return e ? static_cast<unsigned>(std::strtoul(e, nullptr, 10)) : 0;
}

RunConfig random_config(unsigned seed) {
    seed += seed_base();
    std::mt19937 rng(seed);
    RunConfig c{FormatOptions{}, "random_config(" + std::to_string(seed) + ")"};
    // mt19937's output is the same everywhere, but uniform_int_distribution
    // is not: libc++ drew other configs than libstdc++ and MSVC, so a seed
    // named in a failure did not rebuild the same config on another OS.
    for (const Knob& k : knobs()) {
        if (rng() % 3 != 0)
            continue;
        const Variant& v = k.variants[rng() % k.variants.size()];
        v.apply(c.opts);
    }
    return c;
}

// Default, every aligner on, and seeded random mixes.
std::vector<RunConfig> configs(unsigned random_count) {
    std::vector<RunConfig> out{{FormatOptions{}, "default"}};
    RunConfig aligned{FormatOptions{}, "all-align"};
    aligned.opts.statement.align = aligned.opts.port_declaration.align = aligned.opts.var_declaration.align =
        aligned.opts.instance.align = aligned.opts.enum_declaration.align = aligned.opts.modport.align = true;
    out.push_back(aligned);
    for (unsigned s = 1; s <= random_count; ++s)
        out.push_back(random_config(s));
    return out;
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        pos = nl + 1;
    }
    return lines;
}

// Collects violations instead of failing at the first, so one run reports
// every broken file and config at once.
struct Report {
    std::vector<std::string> items;
    std::string text() const {
        std::string out;
        for (const auto& s : items) out += s + "\n";
        return out;
    }
    void add(const std::string& what, const CorpusFile& f, const RunConfig& c, int line, const std::string& detail) {
        if (items.size() < 40)
            items.push_back(what + " " + f.name + ":" + std::to_string(line + 1) + " [" + c.label + "]\n    " + detail);
        else if (items.size() == 40)
            items.push_back("...");
    }
};

struct Rendered {
    svfmt::TokenStream tokens;
    svfmt::RenderTrace trace;
    std::string text;
    std::vector<std::string> lines;
};

Rendered render(const std::string& source, const FormatOptions& opts) {
    Rendered r;
    r.tokens = svfmt::TokenCollector(source, opts).collect();
    svfmt::format_tokens(r.tokens, opts);
    r.text = svfmt::render_tokens(r.tokens, &r.trace);
    r.lines = split_lines(r.text);
    return r;
}

// The trace counts columns, which a character outside ASCII takes more
// bytes than.
size_t byte_of_column(const std::string& s, int col) { return svfmt::byte_at_column(s, col); }

bool at_line_start(const Rendered& r, size_t i) {
    const int line = r.trace.line[i], col = r.trace.column[i];
    if (line < 0 || static_cast<size_t>(line) >= r.lines.size())
        return true;
    const std::string& s = r.lines[line];
    const size_t end = byte_of_column(s, col);
    for (size_t k = 0; k < end; ++k)
        if (s[k] != ' ' && s[k] != '\t')
            return false;
    return true;
}

// Blanks rendered right before token `i` on its line.
int gap_before(const Rendered& r, size_t i) {
    const std::string& s = r.lines[r.trace.line[i]];
    const size_t at = byte_of_column(s, r.trace.column[i]);
    size_t k = at;
    while (k > 0 && s[k - 1] == ' ') --k;
    return static_cast<int>(at - k);
}

// A call-shaped `(` (an argument, port, formals or modport list, an
// instance's connections, a gate's terminals) and a `#(`.
bool opens_call_list(const svfmt::Tok& t) {
    const svfmt::BracketKind k = t.immutable.syntax.bracket;
    return t.lex.kind == svfmt::TK::OpenParenthesis &&
           (k == svfmt::BracketKind::ArgList || k == svfmt::BracketKind::PortList ||
            k == svfmt::BracketKind::SubroutineFormals || k == svfmt::BracketKind::ModportPorts ||
            k == svfmt::BracketKind::InstancePorts || k == svfmt::BracketKind::GateTerminals);
}

bool opens_parameter_list(const svfmt::Tok& t) {
    return t.lex.kind == svfmt::TK::OpenParenthesis && svfmt::is_parameter_list(t.immutable.syntax.bracket);
}

bool visible(const Rendered& r, size_t i) {
    return r.trace.line[i] >= 0 && !svfmt::is_passthrough(r.tokens[i]);
}

// AlignPass promised `target_column`; the renderer only pads up to it, so a
// token past its column means its group was measured too narrow.
void check_alignment(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const auto& a = r.tokens[i].mutable_.align;
        if (!a.enabled || a.target_column < 0 || !visible(r, i) || at_line_start(r, i))
            continue;
        if (r.trace.column[i] != a.target_column)
            rep.add("align-miss", f, c, r.trace.line[i],
                    "`" + r.tokens[i].lex.text + "` at column " + std::to_string(r.trace.column[i]) +
                        ", target " + std::to_string(a.target_column) + ": " + r.lines[r.trace.line[i]]);
        // tab_align: every column stands on the grid.  A comment that follows
        // a column is none.
        if (c.opts.tab_align && c.opts.indent_size > 0 && svfmt::is_code_token(r.tokens[i]) &&
            a.target_column % c.opts.indent_size != 0)
            rep.add("align-off-grid", f, c, r.trace.line[i],
                    "`" + r.tokens[i].lex.text + "` at column " + std::to_string(a.target_column) + ": " + r.lines[r.trace.line[i]]);
    }
}

// With no minimum widths, an aligned column must touch at least one member of
// its block: padding every member is wasted width.
//
// The port and declaration aligners lay a line out in sections (type, packed
// dimension, name, ...), each as wide as its widest member in the group.  A
// section may be widest on a line that has nothing in the next one:
//
//   input  alu_op_e       op_i,   <- the type section ends here
//   input  logic    [7:0] a_i,    <- so `[` starts after it on every line
//
// That column is not loose: the line that fills the section before it is
// in the same aligned block, just without a member of its own.  Nor need
// that line have any column past it, when the section is its last:
//
//   input logic [7:0]  cfg_i         [16],
//   input logic [31:0] longest_name_i,     <- the name section ends here
//
//   IDLE   ,
//   WRITE_B                                 <- the enum's names end here
//
// The lines of one list are one block, also across lines with no column of
// their own (`.clk_i,` between `.d (d),` lines), up to a line of it still past
// column_limit: that line gave way, and the aligners split the list there.
// Elsewhere a line of code between two rows ends the block, a later line of a
// broken row included; one that a comment over lines ends on does not.
//
// Not seen: a split at a line that gave way and fits without its columns, or
// at a nested struct.  The groups beside it count as one block, so a column
// loose in one may be hidden by the other.
void check_tightness(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    const int line_count = static_cast<int>(r.lines.size());
    // Per line: the tokens printed on it in order (code, and a block comment
    // between code: `logic /* x */` fills its section too), the columns they
    // were aligned to, and the widest of those.
    std::vector<std::vector<size_t>> line_tokens(r.lines.size());
    std::vector<std::vector<int>> columns(r.lines.size());
    std::vector<int> widest_target(r.lines.size(), -1);
    // A line holding only a comment does not end a run: `// .rst(rst),`
    // between two connections leaves them one column.
    std::vector<bool> code_line(r.lines.size(), false);
    // A comment begun after code above ends on the line.
    std::vector<bool> comment_goes_on(r.lines.size(), false);
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const int line = r.trace.line[i];
        if (line < 0)
            continue;
        if (svfmt::is_code_token(r.tokens[i]))
            code_line[line] = true;
        if (!visible(r, i))
            continue;
        // `x /* a` / `b */;` -- the comment's later lines, the `;` included.
        const std::string& text = r.tokens[i].lex.text;
        const int breaks = static_cast<int>(std::count(text.begin(), text.end(), '\n'));
        for (int k = line + 1; k <= line + breaks && k < line_count; ++k)
            comment_goes_on[k] = !line_tokens[line].empty();
        if (!svfmt::prints_inline(r.tokens[i]))
            continue;
        line_tokens[line].push_back(i);
        const auto& a = r.tokens[i].mutable_.align;
        if (a.enabled && a.target_column >= 0 && !at_line_start(r, i)) {
            columns[line].push_back(a.target_column);
            widest_target[line] = std::max(widest_target[line], a.target_column);
        }
    }
    // The bracket a line's first token stands in, or npos.
    auto list_of = [&](int line) {
        return line_tokens[line].empty() ? svfmt::npos
                                         : r.tokens[line_tokens[line].front()].immutable.syntax.enclosing_open;
    };
    // A line past the limit with no column gave way, and its group split
    // there.  A trailing `//` comment does not count.
    std::vector<bool> gave_way(r.lines.size(), false);
    for (int line = 0; line < line_count; ++line)
        if (!line_tokens[line].empty() && columns[line].empty()) {
            const size_t last = line_tokens[line].back();
            gave_way[line] = r.trace.column[last] + svfmt::token_width(r.tokens[last]) > c.opts.line_limit();
        }

    // A column: where it stands, the lines holding it, the smallest slack on
    // them, and the blanks a member keeps before it.
    struct Run { int target, last, start, slack, gap; };
    // Per line, the columns a member on it touches: a run split by lines
    // without the column (`logic a;` between two `logic [1:0] b;`) is still
    // filled by a member past the split.
    std::vector<std::vector<int>> touched(r.lines.size());
    std::map<std::pair<size_t, int>, Run> runs;
    std::vector<Run> done;
    auto adjacent = [&](int last, int line, size_t list) {
        for (int k = last + 1; k < line; ++k)
            if ((gave_way[k] && list_of(k) == list) || (list == svfmt::npos && code_line[k] && !comment_goes_on[k])) return false;
        return true;
    };
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const auto& a = r.tokens[i].mutable_.align;
        if (!a.enabled || a.target_column < 0 || !visible(r, i) || at_line_start(r, i))
            continue;
        const auto d = svfmt::compose(r.tokens[i]);
        // An aligned column keeps at least one blank from what precedes it
        // (`.d (`, `clk ;`), whatever the token's own spacing asks for.
        // A token that hugs what precedes it (`S1 =3'd4,` with
        // assignment_operator_spacing = "before") is touched too.
        const int keep = std::max(d.spaces_before, 1);
        const int slack = std::max(0, gap_before(r, i) - keep);
        const int line = r.trace.line[i];
        if (slack == 0)
            touched[line].push_back(a.target_column);
        const std::pair<size_t, int> key{list_of(line), a.target_column};
        auto it = runs.find(key);
        if (it != runs.end() && adjacent(it->second.last, line, key.first)) {
            it->second.last = line;
            it->second.slack = std::min(it->second.slack, slack);
            it->second.gap = std::min(it->second.gap, keep);
        } else {
            if (it != runs.end()) done.push_back(it->second);
            runs[key] = {a.target_column, line, line, slack, keep};
        }
    }
    for (const auto& [key, run] : runs) done.push_back(run);
    // Does `line` end a section exactly where the column's members keep
    // their blanks, or at the column itself (a `=` that hugs what precedes
    // it), and jump from there to a column aligned past it?  Text
    // that merely runs across the column (a comment, another aligner's
    // declaration) does not end a section there.
    auto ends_section_at = [&](int line, int target, int gap) {
        const auto& toks = line_tokens[line];
        for (size_t n = 0; n + 1 < toks.size(); ++n) {
            const size_t i = toks[n], j = toks[n + 1];
            const int end = r.trace.column[i] + svfmt::text_columns(r.tokens[i].lex.text);
            const auto& next = r.tokens[j].mutable_.align;
            if ((end == target - gap || end == target) && next.enabled && next.target_column > target &&
                r.trace.column[j] == next.target_column)
                return true;
        }
        return false;
    };
    // Does `line` hold the section before the run's column?  That is the
    // last column before it on the run's first line, or, in a list, where
    // the items start.
    auto shares_section = [&](int line, const Run& run) {
        int section = -1;
        for (int col : columns[run.start])
            if (col < run.target)
                section = std::max(section, col);
        if (section >= 0)
            return std::find(columns[line].begin(), columns[line].end(), section) != columns[line].end();
        const size_t list = list_of(run.start);
        return list != svfmt::npos && list_of(line) == list;
    };
    // Is that section the last on `line`, ending exactly at the column or
    // where the column's members keep their blanks?
    auto last_section_ends_at = [&](int line, const Run& run) {
        if (widest_target[line] >= run.target || !shares_section(line, run))
            return false;
        const auto& toks = line_tokens[line];
        for (size_t n = 0; n < toks.size(); ++n) {
            const size_t i = toks[n];
            const int end = r.trace.column[i] + svfmt::text_columns(r.tokens[i].lex.text);
            if (end != run.target && end != run.target - run.gap)
                continue;
            const auto next = n + 1 < toks.size() ? r.tokens[toks[n + 1]].lex.kind : svfmt::TK::Semicolon;
            return next == svfmt::TK::Comma || next == svfmt::TK::Semicolon;
        }
        return false;
    };
    auto section_filled = [&](const Run& run) {
        auto fills = [&](int k) {
            return code_line[k] &&
                   (std::find(touched[k].begin(), touched[k].end(), run.target) != touched[k].end() ||
                    ends_section_at(k, run.target, run.gap) || last_section_ends_at(k, run));
        };
        for (int k = run.start; k <= run.last; ++k)
            if (fills(k))
                return true;
        const size_t list = list_of(run.start);
        for (int step : {-1, 1}) {
            for (int k = (step < 0 ? run.start : run.last) + step; k >= 0 && k < line_count; k += step) {
                if (!code_line[k] || comment_goes_on[k])
                    continue;
                const size_t other = list_of(k);
                if (gave_way[k] && other == list)
                    break;
                // A list ends at its bracket; a list inside it does not end it.
                if (list != svfmt::npos && other != list) {
                    if (other == svfmt::npos || other < list || other > r.tokens[list].immutable.syntax.matching_token)
                        break;
                    continue;
                }
                if (fills(k))
                    return true;
                if (list == svfmt::npos && widest_target[k] <= run.target && !shares_section(k, run))
                    break;
            }
        }
        return false;
    };
    for (const Run& run : done) {
        if (run.slack <= 0 || run.last == run.start || section_filled(run))
            continue;
        rep.add("align-loose", f, c, run.start,
                "column " + std::to_string(run.target) + " padded by " + std::to_string(run.slack) +
                    " on every line " + std::to_string(run.start + 1) + "-" + std::to_string(run.last + 1));
    }
}

// break_policy "auto": a call still on one line past the limit is a miss
// when breaking it would have put its arguments inside the limit.  WrapPass
// runs before AlignPass and alignment moves no break, so alignment padding
// on the line is not counted.
void check_call_length(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    const auto& fc = c.opts.function_call;
    if (fc.break_policy != "auto")
        return;
    // A call inside another call's arguments or a bracket is not held to
    // its own width: the cost search breaks its statement as a whole, at the
    // enclosing list or an operator as readily as inside the call.
    std::vector<bool> nested(r.tokens.size(), false);
    std::vector<size_t> lists;
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const svfmt::Tok& t = r.tokens[i];
        if (!svfmt::is_code_token(t))
            continue;
        if (t.lex.kind == svfmt::TK::OpenParenthesis) {
            nested[i] = !lists.empty() || t.immutable.syntax.bracket_depth > 0;
            if (opens_call_list(t) || opens_parameter_list(t))
                lists.push_back(i);
        } else if (t.lex.kind == svfmt::TK::CloseParenthesis && !lists.empty() &&
                   lists.back() == t.immutable.syntax.matching_token) {
            lists.pop_back();
        }
    }
    for (size_t open = 0; open < r.tokens.size(); ++open) {
        const svfmt::Tok& t = r.tokens[open];
        if (!opens_call_list(t) || !visible(r, open))
            continue;
        const size_t close = t.immutable.syntax.matching_token;
        if (close == svfmt::npos || close >= r.tokens.size() || !visible(r, close) ||
            r.trace.line[close] != r.trace.line[open])
            continue;
        // shortcut: WrapPass lays these out by their own rules (a gate's
        // terminals stay put, a declaration's formals follow
        // [format.function_declaration]); mirrored here, not shared.
        if (t.immutable.syntax.bracket == svfmt::BracketKind::GateTerminals || nested[open])
            continue;
        bool is_decl = false;
        for (size_t k = open; k-- > 0;) {
            const auto kind = r.tokens[k].lex.kind;
            if (kind == svfmt::TK::Semicolon) break;
            if (kind == svfmt::TK::FunctionKeyword || kind == svfmt::TK::TaskKeyword) { is_decl = true; break; }
        }
        // `covergroup cg(string name)`, `sequence s(a, b)`, `property p(...)`,
        // `let max(a, b)`, `checker chk(logic clk)`: the formals right after
        // the declared name.  Not a call later in the header, such as one in
        // a covergroup's `@(e iff ok(a, b))`.
        if (const size_t name = svfmt::prev_code(r.tokens, open);
            !is_decl && name != svfmt::npos && r.tokens[name].lex.kind == svfmt::TK::Identifier) {
            const size_t kw = svfmt::prev_code(r.tokens, name);
            if (kw != svfmt::npos) {
                const auto k = r.tokens[kw].lex.kind;
                is_decl = k == svfmt::TK::SequenceKeyword || k == svfmt::TK::PropertyKeyword ||
                          k == svfmt::TK::LetKeyword || k == svfmt::TK::CoverGroupKeyword ||
                          k == svfmt::TK::CheckerKeyword;
            }
        }
        if (is_decl)
            continue;
        // A hanging list keeps its first argument after the `(` and hugs the
        // `)`, so a one-argument call has no break that shortens its line.
        if (fc.layout == "hanging") {
            const auto& d = t.immutable.syntax;
            bool comma = false;
            for (size_t k = open + 1; k < close && !comma; ++k) {
                const auto& s = r.tokens[k].immutable.syntax;
                comma = r.tokens[k].lex.kind == svfmt::TK::Comma && s.paren_depth == d.paren_depth + 1 &&
                        s.bracket_depth == d.bracket_depth && s.brace_depth == d.brace_depth;
            }
            if (!comma)
                continue;
        }
        int padding = 0;
        for (size_t k = open; k-- > 0 && r.trace.line[k] == r.trace.line[open];)
            if (r.tokens[k].mutable_.align.enabled && visible(r, k) && !at_line_start(r, k))
                padding += std::max(0, gap_before(r, k) - svfmt::compose(r.tokens[k]).spaces_before);
        const int end = r.trace.column[close] + 1 - padding;
        if (end > c.opts.line_limit() && r.trace.column[open] + 1 - padding < c.opts.line_limit())
            rep.add("call-too-long", f, c, r.trace.line[open],
                    "call ends at column " + std::to_string(end) + " > " + std::to_string(c.opts.column_limit) + ": " +
                        r.lines[r.trace.line[open]]);
    }
}

// The cost search (WrapPass) keeps or breaks a line by the columns
// LineGeometry predicts.  For every call left on one line, the predicted end
// of that line -- the column after its last token, the `;` and a trailing
// comment included, which the search counts -- must be the rendered one, or
// a line that fit breaks or one that did not stays whole.  Alignment padding
// is left out: WrapPass runs before AlignPass and does not count it.
void check_call_estimate(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    std::vector<int> lists_open(r.tokens.size(), 0);
    int depth = 0;
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const svfmt::Tok& t = r.tokens[i];
        lists_open[i] = depth;
        if (!svfmt::is_code_token(t))
            continue;
        if (opens_call_list(t) || opens_parameter_list(t))
            ++depth;
        else if (t.lex.kind == svfmt::TK::CloseParenthesis && t.immutable.syntax.matching_token != svfmt::npos &&
                 (opens_call_list(r.tokens[t.immutable.syntax.matching_token]) ||
                  opens_parameter_list(r.tokens[t.immutable.syntax.matching_token])))
            --depth;
    }
    for (size_t open = 0; open < r.tokens.size(); ++open) {
        const svfmt::Tok& t = r.tokens[open];
        // A call inside another list or a bracket is never measured alone.
        if (!opens_call_list(t) || !visible(r, open) || lists_open[open] > 0 ||
            t.immutable.syntax.bracket_depth > 0 || t.immutable.syntax.bracket == svfmt::BracketKind::GateTerminals)
            continue;
        const size_t close = t.immutable.syntax.matching_token;
        const int line = r.trace.line[open];
        // A broken call is the cost search's decision (formatter_line_breaker.hpp),
        // made for the whole statement, not for the call's own width: there
        // is no estimate to hold it to.
        if (t.mutable_.wrap.list_kind != svfmt::WrapListKind::None)
            continue;
        if (close == svfmt::npos || close >= r.tokens.size() || !visible(r, close) || r.trace.line[close] != line)
            continue;
        // The line's last token, after the `)`.
        size_t last = close;
        for (size_t k = close + 1; k < r.tokens.size(); ++k) {
            if (r.trace.line[k] < 0)
                continue;
            if (r.trace.line[k] != line || !svfmt::prints_inline(r.tokens[k]))
                break;
            last = k;
        }
        int padding = 0;
        for (size_t k = last + 1; k-- > 0 && r.trace.line[k] == line;)
            if (r.tokens[k].mutable_.align.enabled && visible(r, k) && !at_line_start(r, k))
                padding += std::max(0, gap_before(r, k) - svfmt::compose(r.tokens[k]).spaces_before);
        // A line whose indent alignment moved (a hanging list's later line
        // under an aligned one) is moved by that much more.
        for (size_t k = open + 1; k-- > 0 && r.trace.line[k] == line;)
            if (visible(r, k) && at_line_start(r, k)) {
                padding += r.tokens[k].mutable_.align.indent_shift;
                break;
            }
        const int width = static_cast<int>(svfmt::token_width(r.tokens[last]));
        const int rendered = r.trace.column[last] + width - padding;
        const int estimate = svfmt::LineGeometry(r.tokens, c.opts).column(last) + width;
        if (estimate != rendered)
            rep.add("call-estimate", f, c, line,
                    "estimated " + std::to_string(estimate) + ", rendered " + std::to_string(rendered) + ": " +
                        r.lines[line]);
    }
}

// Alignment gives way at column_limit: no line that holds an aligned column
// ends past the limit, a trailing `//` comment not counted.  A line already
// past it without its columns leaves its group too, so this holds for it.
void check_align_limit(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    std::vector<int> end(r.lines.size(), -1);
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const int line = r.trace.line[i];
        if (!visible(r, i) || line < 0 || static_cast<size_t>(line) >= r.lines.size())
            continue;
        // A trailing `//` comment does not count; a multi-line token ends on
        // another line.
        if ((r.tokens[i].lex.comment_kind == svfmt::CommentLexemeKind::Line && !at_line_start(r, i)) ||
            r.tokens[i].lex.text.find('\n') != std::string::npos)
            continue;
        end[line] = std::max(end[line], r.trace.column[i] + svfmt::token_width(r.tokens[i]));
    }
    std::vector<bool> reported(r.lines.size(), false);
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const auto& a = r.tokens[i].mutable_.align;
        const int line = r.trace.line[i];
        if (!a.enabled || a.target_column < 0 || !visible(r, i) || line < 0 ||
            static_cast<size_t>(line) >= r.lines.size() || reported[line] || end[line] <= c.opts.line_limit())
            continue;
        reported[line] = true;
        rep.add("align-past-limit", f, c, line,
                "ends at column " + std::to_string(end[line]) + " > " + std::to_string(c.opts.column_limit) + ": " +
                    r.lines[line]);
    }
}

// Comments are classified once, from the input's layout (CommentFacts): own
// line or trailing.  The output must give every comment the role it was
// formatted with; read again, one that moved from a line's end to its start
// formats differently, which is how comment layouts failed to settle in one
// run.  One that describes the item before its comma (`ends_item`) must still
// end its line, or it reads back as the next item's.
void check_comment_roles(const Rendered& r, const CorpusFile& f, const RunConfig& c, Report& rep) {
    svfmt::TokenStream again = svfmt::TokenCollector(r.text, c.opts).collect();
    svfmt::SyntaxPass syntax;
    syntax.run(again);
    // A different token stream is the safety check's to report.
    if (again.size() != r.tokens.size())
        return;
    auto name = [](svfmt::CommentRole role) { return role == svfmt::CommentRole::OwnLine ? "own-line" : "trailing"; };
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        const auto& was = r.tokens[i].immutable.comment;
        const auto& now = again[i].immutable.comment;
        if (r.tokens[i].lex.comment_kind == svfmt::CommentLexemeKind::None || svfmt::is_passthrough(r.tokens[i]))
            continue;
        const int line = std::max(0, r.trace.line[i]);
        if (was.role != now.role)
            rep.add("comment-role", f, c, line,
                    "`" + r.tokens[i].lex.text + "` formatted " + name(was.role) + ", reads back " +
                        name(now.role) + ": " + r.lines[line]);
        if (was.ends_item && !now.ends_item)
            rep.add("comment-role", f, c, line,
                    "`" + r.tokens[i].lex.text + "` no longer ends its item's line: " + r.lines[line]);
    }
}

} // namespace

// Idempotency and every check above, for one file under one config.
void check_invariants(const CorpusFile& f, const RunConfig& c, Report& rep) {
    std::string once;
    try {
        once = format_source(f.text, c.opts);
    } catch (const std::exception& e) {
        rep.add("throws", f, c, 0, e.what());
        return;
    }
    const std::string twice = format_source(once, c.opts);
    if (twice != once) {
        const auto a = split_lines(once), b = split_lines(twice);
        size_t k = 0;
        while (k < a.size() && k < b.size() && a[k] == b[k]) ++k;
        rep.add("not-idempotent", f, c, static_cast<int>(k),
                (k < a.size() ? a[k] : "<eof>") + "\n    became: " + (k < b.size() ? b[k] : "<eof>"));
    }
    const Rendered r = render(f.text, c.opts);
    check_alignment(r, f, c, rep);
    check_call_length(r, f, c, rep);
    check_call_estimate(r, f, c, rep);
    check_comment_roles(r, f, c, rep);
    check_align_limit(r, f, c, rep);
}

// Each aligner alone, in each of its modes, with no limit and a tight one: a
// fixed matrix, so every (aligner, mode, limit) runs on every corpus file.
// The random mixes reach a given pair only by chance.
enum class AlignMode { Adaptive, FixedZero, FixedDefault, TabAlign };

struct MatrixConfig {
    RunConfig run;
    // Fixed widths, minimum widths 0, no tab stops: columns must be tight.
    bool tight = false;
};

std::vector<MatrixConfig> matrix_configs() {
    struct Aligner {
        const char* name;
        std::function<void(FormatOptions&, bool adaptive, bool zero)> set;
    };
    const std::vector<Aligner> aligners{
        {"statement",
         [](FormatOptions& o, bool adaptive, bool zero) {
             o.statement.align = true;
             o.statement.align_adaptive = adaptive;
             if (zero) o.statement.lhs_min_width = 0;
         }},
        {"port_declaration",
         [](FormatOptions& o, bool adaptive, bool zero) {
             auto& p = o.port_declaration;
             p.align = true;
             p.align_adaptive = adaptive;
             if (zero)
                 p.section1_min_width = p.section2_min_width = p.section3_min_width = p.section4_min_width =
                     p.section5_min_width = 0;
         }},
        {"var_declaration",
         [](FormatOptions& o, bool adaptive, bool zero) {
             auto& v = o.var_declaration;
             v.align = true;
             v.align_adaptive = adaptive;
             if (zero) v.section1_min_width = v.section2_min_width = v.section3_min_width = v.section4_min_width = 0;
         }},
        {"instance",
         [](FormatOptions& o, bool adaptive, bool zero) {
             auto& i = o.instance;
             i.align = true;
             i.align_adaptive = adaptive;
             if (zero)
                 i.instance_port_name_width = i.instance_port_between_paren_width = i.instance_parameter_name_width =
                     i.instance_parameter_between_paren_width = 0;
         }},
        {"enum_declaration",
         [](FormatOptions& o, bool adaptive, bool zero) {
             auto& e = o.enum_declaration;
             e.align = true;
             e.align_adaptive = adaptive;
             if (zero) e.enum_name_min_width = e.enum_value_min_width = 0;
         }},
        {"modport",
         [](FormatOptions& o, bool adaptive, bool zero) {
             auto& m = o.modport;
             m.align = true;
             m.align_adaptive = adaptive;
             if (zero) m.direction_min_width = m.signal_min_width = 0;
         }},
    };
    const std::vector<std::pair<AlignMode, const char*>> modes{{AlignMode::Adaptive, "adaptive"},
                                                               {AlignMode::FixedZero, "fixed min 0"},
                                                               {AlignMode::FixedDefault, "fixed"},
                                                               {AlignMode::TabAlign, "tab_align"}};
    std::vector<MatrixConfig> out;
    for (const Aligner& a : aligners)
        for (const auto& [mode, mode_name] : modes)
            for (int limit : {0, 60}) {
                MatrixConfig m;
                FormatOptions& o = m.run.opts;
                a.set(o, mode == AlignMode::Adaptive || mode == AlignMode::TabAlign, mode == AlignMode::FixedZero);
                o.tab_align = mode == AlignMode::TabAlign;
                o.column_limit = limit;
                m.tight = mode == AlignMode::FixedZero;
                m.run.label = std::string(a.name) + " " + mode_name + (limit ? ", column_limit " + std::to_string(limit) : "");
                out.push_back(std::move(m));
            }
    return out;
}

namespace {

// Every aligner on and fixed, every minimum width off.
void tighten(FormatOptions& o) {
    o.statement.align = o.port_declaration.align = o.var_declaration.align = o.instance.align =
        o.enum_declaration.align = o.modport.align = true;
    o.statement.align_adaptive = o.port_declaration.align_adaptive = o.var_declaration.align_adaptive =
        o.instance.align_adaptive = o.enum_declaration.align_adaptive = o.modport.align_adaptive = false;
    o.statement.lhs_min_width = 0;
    o.port_declaration.section1_min_width = o.port_declaration.section2_min_width =
        o.port_declaration.section3_min_width = o.port_declaration.section4_min_width =
            o.port_declaration.section5_min_width = 0;
    o.var_declaration.section1_min_width = o.var_declaration.section2_min_width =
        o.var_declaration.section3_min_width = o.var_declaration.section4_min_width = 0;
    o.instance.instance_port_name_width = o.instance.instance_port_between_paren_width = 0;
    o.instance.instance_parameter_name_width = o.instance.instance_parameter_between_paren_width = 0;
    o.enum_declaration.enum_name_min_width = o.enum_declaration.enum_value_min_width = 0;
    o.modport.direction_min_width = o.modport.signal_min_width = 0;
    // tab_align moves every column to a tab stop: padding by design.
    o.tab_align = false;
}

RunConfig tight_config() {
    RunConfig c{FormatOptions{}, "tight"};
    tighten(c.opts);
    return c;
}

std::string tightness_of(const std::string& source, const RunConfig& c = tight_config()) {
    const Rendered r = render(source, c.opts);
    Report rep;
    check_tightness(r, {"snippet", source}, c, rep);
    return rep.text() + (rep.items.empty() ? "" : r.text);
}

std::string call_length_of(const std::string& source, const FormatOptions& opts) {
    const RunConfig c{opts, "snippet"};
    const Rendered r = render(source, opts);
    Report rep;
    check_call_length(r, {"snippet", source}, c, rep);
    return rep.text() + (rep.items.empty() ? "" : r.text);
}

} // namespace

TEST_CASE("call length: a covergroup's formals are a declaration's", "[formatter][invariants]") {
    // A hanging list keeps its first formal after the `(`, so neither list
    // of the header has a break that brings it inside the limit.
    FormatOptions opts;
    opts.column_limit = 40;
    opts.function_declaration.layout = "hanging";
    CHECK(call_length_of("class c;\n"
                         "covergroup cg_boot_address(string name) with function sample(cfg_c cfg);\n"
                         "endgroup\n"
                         "endclass\n",
                         opts) == "");
}

TEST_CASE("tightness: a section column may start at a name on a line without that section",
          "[formatter][invariants]") {
    // The widest name has no unpacked dimension, so every `[16]` is padded.
    CHECK(tightness_of("module m (\n"
                       "input logic [31:0] csr_mcounteren_we_i,\n"
                       "input logic [7:0] csr_pmpcfg_n_i [16],\n"
                       "input logic [7:0] csr_pmpcfg_q_i [16],\n"
                       "input logic [31:0] csr_mhpmcounter_long_name_i,\n"
                       "input logic a\n"
                       ");\nendmodule\n") == "");
    // The same with the widest name last, where no `,` follows it.
    CHECK(tightness_of("module m (\n"
                       "input logic [7:0] csr_pmpcfg_n_i [16],\n"
                       "input logic [7:0] csr_pmpcfg_q_i [16],\n"
                       "input logic [31:0] csr_mhpmcounter_long_name_i\n"
                       ");\nendmodule\n") == "");
}

TEST_CASE("tightness: a column is filled by any line of its block", "[formatter][invariants]") {
    // The last enum name has no `,` to align.
    CHECK(tightness_of("module m;\n"
                       "typedef enum logic [1:0] {\nIDLE,\nREAD,\nWRITE_B\n} s_t;\n"
                       "endmodule\n") == "");
    // Implicit connections stand between the two named ones and the widest.
    CHECK(tightness_of("module m;\n"
                       "sub u (\n.op_i (op),\n.tag_i (tag),\n.clk_i,\n.rst_ni,\n"
                       ".longest_port_i (longest_signal)\n);\n"
                       "endmodule\n") == "");
    // A comment spanning lines, its `;` on the last of them.
    CHECK(tightness_of("module m;\n"
                       "assign aa = b;\nassign cc = d /* e\n   f */;\nassign longest = g;\n"
                       "endmodule\n") == "");
    // A line without the column splits its members.
    CHECK(tightness_of("module m;\n"
                       "logic [1:0] a;\nlogic [1:0] b;\nlogic c;\nlogic signed [1:0] d;\n"
                       "endmodule\n") == "");
    // `=` keeps no blank before it, so the widest name ends at its column.
    RunConfig hug = tight_config();
    hug.opts.spacing.assignment_operator_spacing = "after";
    CHECK(tightness_of("module m;\n"
                       "integer stim_fd, expresp_fd;\nlogic a = 0;\nlogic bb = 0;\n"
                       "endmodule\n",
                       hug) == "");
    // A block comment fills the type section.
    CHECK(tightness_of("module m;\n"
                       "logic [1:0] a;\nlogic [1:0] b;\nlogic /* popped */ c;\n"
                       "endmodule\n") == "");
}

// Moves the columns on lines [first, last] standing at `from` or later by
// `by`, as a bug that measured their group too wide would.
void loosen(Rendered& r, int first, int last, int from, int by) {
    for (size_t i = 0; i < r.tokens.size(); ++i) {
        auto& a = r.tokens[i].mutable_.align;
        if (a.enabled && a.target_column >= from && r.trace.line[i] >= first && r.trace.line[i] <= last)
            a.target_column += by;
    }
    r.text = svfmt::render_tokens(r.tokens, &r.trace);
    r.lines = split_lines(r.text);
}

TEST_CASE("tightness: a line outside the block does not fill its column", "[formatter][invariants]") {
    // The `=` after the instance touches the column its `(` were moved to.
    const std::string source = "module m;\n"
                               "sub u (\n.aa (x),\n.bb (y)\n);\n"
                               "assign f = x;\nassign g = y;\n"
                               "endmodule\n";
    const RunConfig c = tight_config();
    Rendered r = render(source, c.opts);
    REQUIRE(r.lines[2] == "    .aa (x),");
    REQUIRE(r.lines[5] == "  assign f = x;");
    REQUIRE(tightness_of(source) == "");
    loosen(r, 2, 3, 8, 3);
    REQUIRE(r.lines[2].find('(') == r.lines[5].find('='));
    Report rep;
    check_tightness(r, {"snippet", source}, c, rep);
    INFO(r.text);
    CHECK_FALSE(rep.items.empty());
}

TEST_CASE("tightness: a group past a line that gave way does not fill a column", "[formatter][invariants]") {
    const std::string source = "module m (\n"
                               "input logic aa [2],\ninput logic b [2],\n"
                               "input logic a_name_that_runs_past_the_limit_of_the_line,\n"
                               "input logic cccc [2],\ninput logic d [2]\n"
                               ");\nendmodule\n";
    RunConfig c = tight_config();
    c.opts.column_limit = 40;
    Rendered r = render(source, c.opts);
    INFO(r.text);
    const int own = static_cast<int>(r.lines[1].find('[')), next = static_cast<int>(r.lines[4].find('['));
    REQUIRE(next > own);
    Report tight;
    check_tightness(r, {"snippet", source}, c, tight);
    CHECK(tight.items.empty());
    loosen(r, 1, 2, own, next - own);
    REQUIRE(r.lines[1].find('[') == r.lines[4].find('['));
    Report rep;
    check_tightness(r, {"snippet", source}, c, rep);
    CHECK_FALSE(rep.items.empty());
}

TEST_CASE("tightness: a line past the limit in a nested list splits no block", "[formatter][invariants]") {
    RunConfig c = tight_config();
    c.opts.column_limit = 40;
    CHECK(tightness_of("module m;\n"
                       "sub u (\n.aa (x),\n.bb (y),\n"
                       ".cc ({\na_name_that_runs_past_the_limit_of_the_line, // hi\nb}),\n"
                       ".longest_name (z)\n);\n"
                       "endmodule\n",
                       c) == "");
}

TEST_CASE("tightness: a column past every member is still loose", "[formatter][invariants]") {
    const std::string source = "module m (\n"
                               "input logic [7:0] aa [16],\n"
                               "input logic [7:0] bbbb [16],\n"
                               "input logic [7:0] cccccccc,\n"
                               "input logic d\n"
                               ");\nendmodule\n";
    const RunConfig c = tight_config();
    Rendered r = render(source, c.opts);
    // Move the unpacked dimension's column, and all that stands after it,
    // three to the right.
    int dimension = -1;
    for (size_t i = 0; i < r.tokens.size(); ++i)
        if (r.tokens[i].lex.text == "bbbb")
            dimension = r.tokens[i + 1].mutable_.align.target_column;
    REQUIRE(dimension > 0);
    for (auto& t : r.tokens)
        if (t.mutable_.align.enabled && t.mutable_.align.target_column >= dimension)
            t.mutable_.align.target_column += 3;
    r.text = svfmt::render_tokens(r.tokens, &r.trace);
    r.lines = split_lines(r.text);
    Report rep;
    check_tightness(r, {"snippet", source}, c, rep);
    INFO(r.text);
    CHECK_FALSE(rep.items.empty());
}

TEST_CASE("formatter: a comment on the line after a multi-line `define is an own-line comment",
          "[formatter][invariants]") {
    for (const std::string eol : {"\n", "\r\n"}) {
        std::string source;
        for (const char* line : {"`define A(x) \\", "  x", "// note", "`define B 1"})
            source += line + eol;
        const Rendered r = render(source, FormatOptions{});
        int comments = 0;
        for (const auto& t : r.tokens)
            if (t.lex.comment_kind != svfmt::CommentLexemeKind::None) {
                ++comments;
                CHECK(t.immutable.comment.role == svfmt::CommentRole::OwnLine);
            }
        CHECK(comments == 1);
    }
    RunConfig c{FormatOptions{}, "blank_lines_between_items 0"};
    c.opts.blank_lines_between_items = 0;
    Report rep;
    check_invariants({"snippet", "`define A(x) \\\n  x\n\n// note\n`define B 1\n"}, c, rep);
    INFO(rep.text());
    CHECK(rep.items.empty());
}

TEST_CASE("formatter: a format-off marker after a multi-line `define keeps its column", "[formatter][invariants]") {
    // The region keeps its text, so the marker stays in line with it.
    const std::string source = "module m;\n"
                               "`define A(x) \\\n"
                               "  x\n"
                               "      // verilog_format: off\n"
                               "      assign   a  =  b;\n"
                               "      // verilog_format: on\n"
                               "  assign c = d;\n"
                               "endmodule\n";
    CHECK(format_source(source, FormatOptions{}) == source);
}

TEST_CASE("formatter invariants hold over the corpus", "[formatter][invariants]") {
    REQUIRE(corpus().size() >= 18);
    Report rep;
    const std::vector<RunConfig> all = configs(kRandomConfigs);
    for (const RunConfig& c : all) {
        for (const CorpusFile& f : corpus()) {
            // A big generated file is slow and repeats itself: default only.
            if (f.text.size() >= 64 * 1024 && &c != &all.front())
                continue;
            check_invariants(f, c, rep);
        }
    }
    INFO(rep.text());
    CHECK(rep.items.empty());
}

namespace {

// Chains and pairs of blocks under every kind of header: what the corpus has
// few of.  Written plainly; the test formats it first.
std::vector<std::string> block_chains() {
    const std::string chains[] = {
        "if (a) begin\nx = 1;\nend else begin\nx = 2;\nend\n",
        "if (a) begin\nx = 1;\nend else if (b) begin\nx = 2;\nend else if (c) begin\nx = 3;\nend else begin\nx = 4;\nend\n",
        "if (a) for (int i = 0; i < 2; i++) begin\nx = 1;\nend else begin\nx = 2;\nend\n",
        "if (a) begin\nx = 1;\nend else for (int i = 0; i < 2; i++) begin\nx = 2;\nend\n",
        "do begin\nx = 1;\nend while (a);\n",
        "begin\nfork\nx = 1;\njoin\nfork\nx = 2;\njoin_any\ncase (s)\n1: x = 1;\nendcase\ncase (t)\n2: x = 2;\nendcase\n"
        "begin\nx = 3;\nend\nbegin\nx = 4;\nend\nif (a) begin\nx = 5;\nend\nif (b) begin\nx = 6;\nend\nend\n",
        "case (s)\n1: begin\nx = 1;\nend\n2: begin\nx = 2;\nend\ndefault: begin\nx = 3;\nend\nendcase\n",
    };
    const std::pair<const char*, const char*> headers[] = {
        {"", ""},        {"if (h) ", ""},        {"if (h) y = 1; else ", ""}, {"for (int j = 0; j < 2; j++) ", ""},
        {"forever ", ""}, {"case (h)\n1: ", "endcase\n"}, {"l1: ", ""},      {"if (h) forever ", ""},
        {"case (h)\n1: if (g) ", "2: y = 2;\nendcase\n"}, {"begin : b\n", "end\n"},
    };
    std::vector<std::string> out;
    for (const std::string& chain : chains)
        for (const auto& [before, after] : headers) {
            out.push_back("module m;\ninitial begin\n" + (before + chain) + after + "z = 1;\nend\nwire w;\nendmodule\n");
            out.push_back("module m;\nalways_ff @(posedge c) " + (before + chain) + after + "wire w;\nendmodule\n");
        }
    for (const std::string header : {"", "for (genvar i = 0; i < 2; i++) ", "if (P) ", "case (P)\n1: "})
        out.push_back("module m;\n" + header +
                      "if (A) begin\nwire a;\nend else if (B) begin\nwire b;\nend else begin\nwire c;\nend\n" +
                      (header.rfind("case", 0) == 0 ? "endcase\n" : "") + "wire w;\nendmodule\n");
    return out;
}

} // namespace

TEST_CASE("a macro in place of a block's keyword moves no other line", "[formatter][invariants][block-level]") {
    // One opener or closer at a time is replaced by a configured block macro,
    // and wrapped in a macro with no role (`` `W(begin) ``); a closer and the
    // opener on the next line are wrapped together (`` `W(end else begin) ``),
    // one pair at a time and all of them; and a header with its `begin`.  Not replaced: a case's or a
    // property's header, which says how its body reads, and a design unit's
    // end, whose block a block macro cannot close.  A line is its column and
    // its text without spaces: whether `a [4]` is a coverpoint's bin or a
    // declaration's dimension is not this test's question.
    const std::regex opener("(begin|fork|generate)( : \\w+)?|((static|automatic|virtual|local|protected) )*"
                            "(function|task) .*;|covergroup .*;");
    const std::regex wrapped_only("((unique|priority) )?case[xz]? \\([^()]*\\)|(virtual )?class .*;");
    const std::regex closer("(end|join|join_any|join_none|endcase|endfunction|endtask|endgenerate|endgroup|"
                            "endproperty|endsequence|endclocking)(: \\w+)?");
    const std::regex unit_end("(endclass|endpackage|endmodule|endinterface)(: \\w+)?");
    const std::regex joined("(if|for|foreach|while|repeat|always|always_ff|always_comb|initial|final|else|\\w+:)\\b.* begin");
    const std::regex labeled("\\w+:.*");
    FormatOptions opts;
    opts.macros.block_begin_like = {"PKG"};
    opts.macros.block_end_like = {"EE"};
    const auto where = [](const std::string& line) {
        const size_t indent = line.find_first_not_of(' ');
        std::string out = line.substr(0, indent == std::string::npos ? 0 : indent);
        for (const char c : line)
            if (c != ' ')
                out += c;
        return out;
    };
    const auto split = [](const std::string& text) {
        std::vector<std::string> lines;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        return lines;
    };
    struct Edit {
        size_t line, lines;  // replaces `lines` lines from `line`
        std::string text;
    };
    int replaced = 0, pairs = 0;
    std::string wrong;
    const auto check = [&](const std::string& name, const std::vector<std::string>& lines, const std::vector<Edit>& edits) {
        std::string text;
        size_t next = 0;
        for (const Edit& e : edits) {
            for (; next < e.line; ++next)
                text += lines[next] + "\n";
            text += lines[e.line].substr(0, lines[e.line].find_first_not_of(' ')) + e.text + "\n";
            next += e.lines;
        }
        for (; next < lines.size(); ++next)
            text += lines[next] + "\n";
        const std::vector<std::string> out = split(format_source(text, opts));
        // Each stretch between two edits, in order: the edited line may be
        // broken into several.
        size_t at = 0, from = 0;
        bool good = true;
        for (size_t e = 0; e <= edits.size() && good; ++e) {
            const size_t to = e < edits.size() ? edits[e].line : lines.size();
            const auto stands = [&](size_t o) {
                if (o + (to - from) > out.size())
                    return false;
                for (size_t l = from; l < to; ++l)
                    if (where(out[o + l - from]) != where(lines[l]))
                        return false;
                return true;
            };
            if (e == edits.size()) {
                good = out.size() >= at + (to - from) && stands(out.size() - (to - from));
                break;
            }
            for (size_t skipped = 0; e > 0 && skipped < 4 && !stands(at); ++skipped)
                ++at;
            good = stands(at);
            at += to - from + 1;
            from = to + edits[e].lines;
        }
        ++replaced;
        if (!good) {
            wrong += name + "\n";
            for (const Edit& e : edits)
                wrong += "  " + std::to_string(e.line + 1) + " " + e.text + "\n";
        }
    };
    const auto check_file = [&](const std::string& name, const std::string& source) {
        const std::vector<std::string> lines = split(format_source(source, opts));
        const auto word = [&](size_t i) {
            const size_t indent = lines[i].find_first_not_of(' ');
            return indent == std::string::npos ? std::string() : lines[i].substr(indent);
        };
        std::vector<Edit> all;
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string w = word(i), wrap = "`W(" + w + ")";
            const bool closes = std::regex_match(w, closer), opens = std::regex_match(w, opener);
            if (closes || opens)
                check(name, lines, {{i, 1, closes ? "`EE" : "`PKG(f)"}});
            if (closes || opens || std::regex_match(w, unit_end) || std::regex_match(w, wrapped_only))
                check(name, lines, {{i, 1, wrap}});
            else if (std::regex_match(w, joined)) {
                check(name, lines, {{i, 1, w.substr(0, w.size() - 5) + "`W(begin)"}});
                if (w.rfind("else if", 0) == 0)
                    check(name, lines, {{i, 1, "else `W(" + w.substr(5) + ")"}});
                else if (!std::regex_match(w, labeled) && w.rfind("else", 0) != 0)
                    check(name, lines, {{i, 1, wrap}});
            }
            if (!closes || i + 1 == lines.size())
                continue;
            const std::string next = word(i + 1);
            if (std::regex_match(next, joined) || std::regex_match(next, std::regex("begin|fork|case \\(\\w+\\)"))) {
                const Edit pair{i, 2, "`W(" + w + " " + next + ")"};
                check(name, lines, {pair});
                ++pairs;
                if (all.empty() || all.back().line + 1 < i)
                    all.push_back(pair);
            }
        }
        if (all.size() > 1)
            check(name, lines, all);
    };
    for (const CorpusFile& f : corpus())
        if (!f.external && f.text.size() < 64 * 1024)
            check_file(f.name, f.text);
    for (const std::string& text : block_chains())
        check_file(text, text);
    INFO(wrong);
    CHECK(wrong.empty());
    CHECK(replaced > 2000);
    CHECK(pairs > 200);
}

TEST_CASE("formatter invariants hold for each aligner in each mode", "[formatter][invariants][matrix]") {
    Report rep;
    const std::vector<MatrixConfig> all = matrix_configs();
    REQUIRE(all.size() == 48);
    for (const MatrixConfig& m : all)
        for (const CorpusFile& f : corpus()) {
            if (f.text.size() >= 64 * 1024)
                continue;
            check_invariants(f, m.run, rep);
            // A limit gives way: a column that yields is wider than its rest.
            if (m.tight && m.run.opts.column_limit == 0)
                check_tightness(render(f.text, m.run.opts), f, m.run, rep);
        }
    INFO(rep.text());
    CHECK(rep.items.empty());
}

TEST_CASE("aligned columns are no wider than needed", "[formatter][invariants]") {
    // Every minimum width off, so only the members set a column's width.
    // The other options come from the default and from random mixes: the
    // mixes found a spacing option that hid a loose column from this check.
    Report rep;
    std::vector<RunConfig> all{{FormatOptions{}, "tight"}};
    for (unsigned s = 1; s <= kTightRandomConfigs; ++s)
        all.push_back(random_config(s));
    for (RunConfig& tight : all) {
        auto& o = tight.opts;
        tighten(o);
        if (tight.label != "tight")
            tight.label = "tight " + tight.label;
        for (const CorpusFile& f : corpus())
            check_tightness(render(f.text, o), f, tight, rep);
    }
    INFO(rep.text());
    CHECK(rep.items.empty());
}

namespace {

// The aspects of an output that differ from a reference output.  Lines are
// matched by their text with all whitespace removed; once those differ the
// breaks changed and nothing finer can be compared.
unsigned changed_aspects(const std::string& a, const std::string& b, int& where) {
    struct Shape {
        std::vector<std::string> text;
        std::vector<int> blank, indent;
        std::vector<std::string> body;
    };
    auto shape = [](const std::string& s) {
        Shape out;
        int blanks = 0;
        for (const std::string& line : split_lines(s)) {
            size_t lead = line.find_first_not_of(" \t");
            if (lead == std::string::npos) { ++blanks; continue; }
            std::string squeezed;
            for (char ch : line) if (ch != ' ' && ch != '\t') squeezed += ch;
            out.text.push_back(squeezed);
            out.blank.push_back(blanks);
            out.indent.push_back(static_cast<int>(lead));
            out.body.push_back(line.substr(lead));
            blanks = 0;
        }
        return out;
    };
    const Shape x = shape(a), y = shape(b);
    if (x.text != y.text) {
        size_t k = 0;
        while (k < x.text.size() && k < y.text.size() && x.text[k] == y.text[k]) ++k;
        where = static_cast<int>(k);
        return Breaks;
    }
    unsigned out = 0;
    where = -1;
    for (size_t k = 0; k < x.text.size(); ++k) {
        unsigned here = (x.blank[k] != y.blank[k] ? Blank : 0) | (x.indent[k] != y.indent[k] ? Indent : 0) |
                        (x.body[k] != y.body[k] ? Space : 0);
        if (here & ~out && where < 0) where = static_cast<int>(k);
        out |= here;
    }
    return out;
}

std::string aspect_names(unsigned a) {
    std::string s;
    for (auto [bit, name] : {std::pair{Breaks, "breaks"}, {Blank, "blank"}, {Indent, "indent"}, {Space, "space"}})
        if (a & bit) s += s.empty() ? name : std::string(",") + name;
    return s;
}

} // namespace

namespace {

// External files where a blank line stands inside a construct: between a
// module header's `)` and `(`, and between two port connections.  The blank
// line kept there breaks the line; removed, the construct joins again.  It
// has to: the output holds no trace of the blank line, so a break kept in its
// place would be joined by the next format.  So these two are checked without
// those blank lines, and with every other one.
std::string without_blank_lines_in_constructs(const CorpusFile& f) {
    auto named = [&](std::string_view name) {
        return f.external && f.name.size() >= name.size() &&
               f.name.compare(f.name.size() - name.size(), name.size(), name) == 0;
    };
    if (!named("uvmt_cva6_dut_wrap.sv") && !named("other_bindings.sv"))
        return f.text;
    const std::vector<std::string> lines = split_lines(f.text);
    std::string out;
    char last = 0; // the last character of the last line with text
    for (size_t k = 0; k < lines.size(); ++k) {
        if (const size_t end = lines[k].find_last_not_of(" \t\r"); end != std::string::npos) {
            last = lines[k][end];
        } else {
            size_t n = k;
            while (n < lines.size() && lines[n].find_first_not_of(" \t\r") == std::string::npos) ++n;
            const char next = n < lines.size() ? lines[n][lines[n].find_first_not_of(" \t\r")] : 0;
            if (last == ',' || (last == ')' && next == '('))
                continue;
        }
        out += lines[k] + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("every option changes only the aspects it owns", "[formatter][contracts]") {
    // docs/dev/formatter-contracts.md lists the same table in prose.
    Report rep;
    // The small style files only: every option times every file is the
    // slowest test here, and the generated blocks add no new shapes.
    std::vector<CorpusFile> files;
    for (const CorpusFile& f : corpus())
        if (f.name.rfind("hpc_", 0) != 0 && f.text.size() < 64 * 1024) {
            files.push_back(f);
            files.back().text = without_blank_lines_in_constructs(f);
        }
    for (const RunConfig& base : configs(6)) {
        std::vector<std::string> reference;
        for (const CorpusFile& f : files) reference.push_back(format_source(f.text, base.opts));
        for (const Knob& k : knobs()) {
            for (const Variant& v : k.variants) {
                FormatOptions opts = base.opts;
                v.apply(opts);
                for (size_t n = 0; n < files.size(); ++n) {
                    int where = -1;
                    const unsigned changed = changed_aspects(reference[n], format_source(files[n].text, opts), where);
                    if (changed & ~k.aspects)
                        rep.add("contract", files[n], base, where,
                                k.name + "=" + v.label + " changed " + aspect_names(changed & ~k.aspects) +
                                    " (owns " + aspect_names(k.aspects) + ")");
                }
            }
        }
    }
    INFO(rep.text());
    CHECK(rep.items.empty());
}


// ---------------------------------------------------------------------------
// Consumers do not classify tokens.  What a token is -- its role, its
// bracket's kind, its keyword traits -- is decided once, by SyntaxPass, and
// the passes after it read those facts.  This reads formatter_passes.hpp and
// fails on a classification written inside a consumer: a raw walk to a
// neighbour (`prev_code(` / `next_code(`; a consumer that needs a neighbour
// for layout says so with layout_prev() / layout_next() / bracket_owner()),
// or a call to a predicate whose answer is now a fact.  It reads the consumer
// classes and every free function of that file they reach.  It is a lexical
// check, not a proof: a neighbour's kind read through a variable passes.
//
// The predicates that asked where an item or a statement starts or ends are
// the item parser's facts now (spec part 3): no allowlist exempts one.

namespace consumer_guard {

// The text with every comment and string or character literal blanked out
// (newlines kept), so a name in either is never read as a call.
std::string strip_comments_and_literals(const std::string& s) {
    std::string out = s;
    size_t i = 0;
    auto blank = [&](size_t from, size_t to) {
        for (size_t k = from; k < to && k < out.size(); ++k)
            if (out[k] != '\n' && out[k] != '\r')
                out[k] = ' ';
    };
    while (i < s.size()) {
        if (s.compare(i, 2, "//") == 0) {
            size_t e = s.find('\n', i);
            if (e == std::string::npos) e = s.size();
            blank(i, e);
            i = e;
        } else if (s.compare(i, 2, "/*") == 0) {
            size_t e = s.find("*/", i + 2);
            e = e == std::string::npos ? s.size() : e + 2;
            blank(i, e);
            i = e;
        } else if (s[i] == '"' || (s[i] == '\'' && i + 2 < s.size() && (s[i + 1] == '\\' || s[i + 2] == '\''))) {
            const char q = s[i];
            size_t e = i + 1;
            while (e < s.size() && s[e] != q && s[e] != '\n')
                e += s[e] == '\\' ? 2 : 1;
            blank(i + 1, e);
            i = e + 1;
        } else {
            ++i;
        }
    }
    return out;
}

size_t matching(const std::string& s, size_t open, char o, char c) {
    int depth = 0;
    for (size_t k = open; k < s.size(); ++k) {
        if (s[k] == o) ++depth;
        else if (s[k] == c && --depth == 0) return k;
    }
    return std::string::npos;
}

bool word_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

struct Span {
    std::string name;
    size_t begin; // the body's `{`
    size_t end;   // its `}`
    size_t name_pos{std::string::npos}; // where its name starts
};

// Every function body in the text: a name, its parameter list, optional
// qualifiers, then `{`.  Calls, declarations and control statements are not.
std::vector<Span> function_bodies(const std::string& s) {
    static const std::set<std::string> not_functions = {"if", "for", "while", "switch", "catch", "return",
                                                        "sizeof", "decltype", "alignof", "static_assert"};
    std::vector<Span> out;
    for (size_t p = s.find('('); p != std::string::npos; p = s.find('(', p + 1)) {
        size_t e = p;
        while (e > 0 && s[e - 1] == ' ') --e;
        size_t b = e;
        while (b > 0 && word_char(s[b - 1])) --b;
        if (b == e || not_functions.count(s.substr(b, e - b)))
            continue;
        const size_t close = matching(s, p, '(', ')');
        if (close == std::string::npos)
            continue;
        size_t k = close + 1;
        for (;;) {
            while (k < s.size() && std::isspace(static_cast<unsigned char>(s[k]))) ++k;
            bool qualifier = false;
            for (const char* q : {"const", "noexcept", "override"}) {
                const size_t n = std::strlen(q);
                if (s.compare(k, n, q) == 0 && (k + n >= s.size() || !word_char(s[k + n]))) {
                    k += n;
                    qualifier = true;
                }
            }
            if (!qualifier) break;
        }
        if (k < s.size() && s[k] == '{') {
            const size_t end = matching(s, k, '{', '}');
            if (end != std::string::npos)
                out.push_back({s.substr(b, e - b), k, end, b});
        }
    }
    return out;
}

std::optional<Span> class_body(const std::string& s, const std::string& name) {
    const std::regex re("\\bclass\\s+" + name + "\\b[^;{]*\\{");
    std::smatch m;
    if (!std::regex_search(s, m, re))
        return std::nullopt;
    const size_t open = static_cast<size_t>(m.position(0) + m.length(0)) - 1;
    const size_t end = matching(s, open, '{', '}');
    if (end == std::string::npos)
        return std::nullopt;
    return Span{name, open, end};
}

size_t line_of(const std::string& s, size_t pos) {
    return 1 + static_cast<size_t>(std::count(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(pos), '\n'));
}

std::string source_line(const std::string& s, size_t pos) {
    size_t b = s.rfind('\n', pos);
    b = b == std::string::npos ? 0 : b + 1;
    size_t e = s.find('\n', pos);
    if (e == std::string::npos) e = s.size();
    std::string line = s.substr(b, e - b);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    const size_t first = line.find_first_not_of(' ');
    return first == std::string::npos ? line : line.substr(first);
}

} // namespace consumer_guard

// What a comment is and where the lines around it break is decided in
// formatter_breaks.hpp: no other formatter source reads a comment's role, its
// ends_item, or whether it is a `//` or a block comment.  Whether a token is a
// comment at all (`comment_kind` against None) is free to ask.
TEST_CASE("invariant: only the break API reads a comment's kind and role", "[formatter][invariants]") {
    using namespace consumer_guard;
    struct Exception {
        std::string file;
        std::string cls; // the class exempt in `file`; "" for the whole file
        std::string reason;
    };
    const std::vector<Exception> exceptions = {
        {"formatter_breaks.hpp", "", "the API"},
        {"formatter_token.hpp", "", "declares the facts"},
        {"formatter_lexer.hpp", "", "sets a comment's kind"},
        {"formatter_log.hpp", "", "prints the facts"},
        {"formatter.cpp", "", "the safety net: the input's and the output's kinds must match"},
        {"formatter_passes.hpp", "SyntaxPass", "sets a comment's role"},
    };
    // A lexical check over src/features/formatter*, not a proof.  Reading the
    // facts through a reference counts (`const auto& c = t.immutable.comment`);
    // `comment.source_column` is a column, not what the comment is.  It cannot
    // see an alias of the kind's type, a kind passed in as a value, a pass that
    // looks at the comment's text or at `ends_source_line` on a comment, nor a
    // file outside that name pattern.
    const std::regex reads("\\bCommentRole\\b|\\bCommentFacts\\b|\\bcomment\\s*\\.\\s*(role|ends_item)\\b|"
                           "\\bimmutable\\s*\\.\\s*comment\\b(?!\\s*\\.\\s*source_column\\b)|"
                           "\\bcomment_kind\\b(?!\\s*[!=]=\\s*CommentLexemeKind::None\\b)|"
                           "\\bCommentLexemeKind::(Line|Block)\\b");
    std::vector<int> used(exceptions.size(), 0);
    std::string offenders;
    size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(std::string(LAZYVERILOG_SOURCE_DIR) + "/src/features")) {
        const std::string file = entry.path().filename().string();
        if (file.rfind("formatter", 0) != 0)
            continue;
        ++files;
        std::ifstream in(entry.path(), std::ios::binary);
        REQUIRE(in.good());
        std::stringstream buf;
        buf << in.rdbuf();
        const std::string original = buf.str();
        const std::string text = strip_comments_and_literals(original);
        for (std::sregex_iterator it(text.begin(), text.end(), reads), end; it != end; ++it) {
            const size_t pos = static_cast<size_t>(it->position(0));
            bool exempt = false;
            for (size_t e = 0; e < exceptions.size() && !exempt; ++e) {
                if (exceptions[e].file != file)
                    continue;
                const auto cls = exceptions[e].cls.empty() ? std::nullopt : class_body(text, exceptions[e].cls);
                exempt = exceptions[e].cls.empty() || (cls && pos > cls->begin && pos < cls->end);
                used[e] += exempt;
            }
            if (!exempt)
                offenders += "  " + file + ":" + std::to_string(line_of(text, pos)) + ": " +
                             source_line(original, pos) + "\n";
        }
    }
    CHECK(files > exceptions.size());
    for (size_t e = 0; e < exceptions.size(); ++e) {
        INFO("a stale exception: " << exceptions[e].file << " " << exceptions[e].cls << " (" << exceptions[e].reason
                                   << ")");
        CHECK(used[e] > 0);
    }
    INFO("ask formatter_breaks.hpp instead:\n" << offenders);
    CHECK(offenders.empty());
}

TEST_CASE("invariant: the alignment engine computes every column", "[formatter][invariants]") {
    // An aligner says which rows it owns and what its columns are
    // (formatter_align.hpp).  One that writes a column itself has a second
    // set of rules for widths, gaps and minimums, which drifts from the
    // engine's: the six aligners the engine replaced each had one.  The check
    // is lexical: it knows a column's writer by the member's name, and does
    // not see a write through a reference to the whole AlignMetadata.
    using namespace consumer_guard;
    // The functions that write AlignMetadata's columns, and why each may.
    const std::map<std::string, std::string> writers = {
        {"place_columns", "takes them from the engine"},
        {"shift_column_anchored_lines", "moves them with the line they stand on"},
    };
    const std::regex write("\\btarget_column\\s*([-+]?=)(?!=)|\\balign\\s*\\.\\s*enabled\\s*=(?!=)"
                           // All of it at once; `AlignMetadata{}` sets none.
                           "|\\.\\s*align\\s*=(?!=)(?!\\s*AlignMetadata\\s*\\{\\s*\\})");
    const std::regex engine("\\b(AlignEngine|AlignedColumn)\\b");
    std::vector<std::string> offenders;
    std::set<std::string> seen;
    int files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(std::string(LAZYVERILOG_SOURCE_DIR) + "/src/features")) {
        const std::string file = entry.path().filename().string();
        if (file.rfind("formatter", 0) != 0 || file == "formatter_align.hpp")
            continue;
        ++files;
        std::ifstream in(entry.path(), std::ios::binary);
        REQUIRE(in.good());
        std::stringstream buf;
        buf << in.rdbuf();
        const std::string original = buf.str();
        const std::string text = strip_comments_and_literals(original);
        const std::vector<Span> bodies = function_bodies(text);
        auto function_at = [&](size_t pos) {
            const Span* inner = nullptr;
            for (const Span& b : bodies)
                if (pos > b.begin && pos < b.end && (!inner || b.begin > inner->begin))
                    inner = &b;
            return inner ? inner->name : std::string();
        };
        auto check = [&](const std::regex& what, auto allowed) {
            for (std::sregex_iterator it(text.begin(), text.end(), what), end; it != end; ++it) {
                const size_t pos = static_cast<size_t>(it->position(0));
                const std::string fn = function_at(pos);
                if (allowed(fn))
                    seen.insert(fn);
                else
                    offenders.push_back(file + ":" + std::to_string(line_of(text, pos)) + " " + fn + ": " +
                                        source_line(original, pos));
            }
        };
        check(write, [&](const std::string& fn) { return writers.count(fn) != 0; });
        check(engine, [](const std::string& fn) { return fn == "place_columns"; });
    }
    std::string text;
    for (const std::string& o : offenders)
        text += o + "\n";
    INFO(text);
    CHECK(files >= 8);
    CHECK(offenders.empty());
    // An entry whose function is gone goes, too.
    for (const auto& [fn, why] : writers) {
        INFO(fn << " (" << why << ") writes no column");
        CHECK(seen.count(fn) == 1);
    }
}

TEST_CASE("invariant: consumers do not classify tokens", "[formatter][invariants]") {
    using namespace consumer_guard;
    // The passes, then the comment break API they call: its functions are
    // free functions a consumer reaches, checked like the others.
    std::string original;
    std::vector<std::pair<std::string, size_t>> files; // name, where its text begins
    for (const char* file : {"formatter_passes.hpp", "formatter_breaks.hpp"}) {
        std::ifstream in(std::string(LAZYVERILOG_SOURCE_DIR) + "/src/features/" + file, std::ios::binary);
        REQUIRE(in.good());
        std::stringstream buf;
        buf << in.rdbuf();
        files.emplace_back(file, original.size());
        original += buf.str();
    }
    const std::string text = strip_comments_and_literals(original);
    // `pos` as `file:line`, for the messages.
    auto place = [&](size_t pos) {
        const auto file = std::find_if(files.rbegin(), files.rend(), [&](const auto& f) { return f.second <= pos; });
        return file->first + ":" + std::to_string(line_of(text, pos) - line_of(text, file->second) + 1);
    };

    // The passes after SyntaxPass.
    const std::vector<std::string> consumer_classes = {
        "MacroPass", "IndentPass", "WrapPass", "SpacingPass", "AlignPass", "BlankLinePass",
        "LineGeometry",
    };
    // The free functions checked are not listed by hand: every one a
    // consumer class calls is checked, and so is every one those call, so a
    // new helper cannot slip in unchecked.  A helper SyntaxPass calls too is
    // checked the same way unless it is listed here, which exempts its body;
    // each needs the reason it is geometry -- where a token stands -- and
    // not a classification.  The test fails on an entry SyntaxPass no longer
    // reaches (then it is a consumer helper and gets checked) or no consumer
    // calls (stale).
    // (None now: macro_invocation_end(), an extent the passes share with the
    // item parser, lives in formatter_items.hpp.)
    const std::vector<std::string> shared_with_syntax_pass = {};
    // The sanctioned walks to a neighbour: their bodies are the raw walk.
    const std::vector<std::string> layout_walks = {"layout_prev", "layout_next", "bracket_owner"};
    // Predicates whose answer is a SyntaxPass fact now: SyntaxPass may call
    // the ones that still exist, a consumer reads the fact.  The deleted ones
    // stay listed so they do not come back in a consumer.
    const std::vector<std::string> retired = {
        // BracketKind
        "is_struct_or_union_body_brace", "is_expression_brace", "is_statement_block_list",
        "is_function_task_declaration_open", "is_multiline_brace_construct", "follows_coverpoint_expression",
        "class_header_parameter_list_owner", "is_class_header_parameter_list",
        // TokenRole
        "is_covergroup_event_at", "is_named_clocking_event_at", "dot_keeps_space_after", "closes_strength",
        "is_stream_operator_at", "opens_indent_scope_at", "closes_indent_scope_at", "is_fork_block_open",
        "is_procedural_block_at", "is_property_operator_keyword", "is_prototype_at", "opens_design_unit_at",
        "declares_clocking_block",
        // TopologyFacts::header_keyword
        "module_header_import_owner", "module_header_parameter_hash_owner", "is_module_header_import_semicolon",
        // Item parser roles and bracket kinds (part 3)
        "is_instance_port_open", "is_gate_terminal_open", "is_instance_parameter_open", "is_instance_connection_open",
        "follows_module_item_boundary", "is_relational_less_equal", "in_prefix_position",
        "is_var_declaration_trailing_dimension_open", "is_modport_typed_declarator",
        // Macro item ends (part 3): StructureParser's decision, TokenRole::MacroItemEnd
        // and MacroLineBreak.
        "macro_statement_end", "continues_after_macro_line", "at_statement_start", "starts_new_statement_keyword",
        "mark_statement_ends", "mark_case_items_and_macro_statements", "prefixed_item_start", "after_timing_control",
        "owns_line_break_after_macro", "continues_operand", "carries_on_item", "starts_declaration_keyword",
        // Brace-less body extents (part 3): items -- the body is the item
        // whose item_parent is its header.
        "procedural_body_start", "controlled_body_extents", "single_statement_control_body_start",
        "simple_statement_end_from", "begin_end_statement_end_from", "extend_over_conditional_branches",
        // Continuations (part 3): a line break inside an item continues it
        // (line_continues() reads starts_item, member_kind and the ItemComma /
        // ListComma roles).
        "continues_from_prev", "continuation_context",
        // Macro rows (part 3): TokenRole::ExpressionMacroEnd.
        "macro_row_in_expression", "macro_in_expression",
        // Declarations (part 3): TokenRole::DeclarationStart and
        // PackedDimensionOpen, which var_declaration's line reader and the
        // statement aligner read; a labelled statement's LabelColon.
        "starts_variable_declaration", "is_var_decl_line", "var_decl_item", "starts_qualified_declaration",
        "counts_as_declared_name", "is_var_decl_leading_keyword",
        // Block indentation: SyntaxFacts::block_level and in_outer_unit.
        "closer_matches", "scopes_closed_by", "is_declaration_scope", "brace_less_bodies",
    };
    // Part 3 (the item parser) answered every question of where an item or
    // a statement starts or ends that a consumer asked; there is no
    // allowlist of item predicates left, and a new question a consumer needs
    // answered is a SyntaxPass fact.

    const std::vector<Span> bodies = function_bodies(text);
    auto listed = [](const std::vector<std::string>& names, const std::string& n) {
        return std::find(names.begin(), names.end(), n) != names.end();
    };
    std::vector<Span> exempt;
    for (const Span& b : bodies)
        if (listed(shared_with_syntax_pass, b.name) || listed(layout_walks, b.name))
            exempt.push_back(b);
    // A definition's own name is no call; an exempt body is not read.
    auto skipped = [&](size_t pos) {
        return std::any_of(exempt.begin(), exempt.end(), [&](const Span& e) { return pos > e.begin && pos < e.end; }) ||
               std::any_of(bodies.begin(), bodies.end(), [&](const Span& b) { return b.name_pos == pos; });
    };

    // Free functions: bodies outside every class or struct.
    std::vector<std::pair<size_t, size_t>> class_spans;
    {
        const std::regex cls("\\b(class|struct)\\s+\\w+[^;{()]*\\{");
        for (std::sregex_iterator it(text.begin(), text.end(), cls), end; it != end; ++it) {
            const size_t open = static_cast<size_t>(it->position(0) + it->length(0)) - 1;
            const size_t close = matching(text, open, '{', '}');
            if (close != std::string::npos)
                class_spans.emplace_back(open, close);
        }
    }
    std::set<std::string> free_names;
    for (const Span& b : bodies)
        if (std::none_of(class_spans.begin(), class_spans.end(),
                         [&](const auto& c) { return b.begin > c.first && b.begin < c.second; }))
            free_names.insert(b.name);
    // The free functions called in [begin, end).  Calls inside a shared
    // helper or a layout walk are not followed (those bodies are
    // SyntaxPass's).
    auto inside = [&](size_t pos, const std::vector<std::string>& names) {
        return std::any_of(bodies.begin(), bodies.end(), [&](const Span& b) {
            return pos > b.begin && pos < b.end && listed(names, b.name);
        });
    };
    const std::regex call("\\b(\\w+)\\s*\\(");
    auto calls_in = [&](size_t begin, size_t end) {
        std::set<std::string> out;
        for (std::sregex_iterator it(text.begin() + static_cast<std::ptrdiff_t>(begin),
                                     text.begin() + static_cast<std::ptrdiff_t>(end), call), e; it != e; ++it) {
            const size_t pos = begin + static_cast<size_t>(it->position(0));
            const std::string n = (*it)[1].str();
            if (free_names.count(n) && !inside(pos, shared_with_syntax_pass) && !inside(pos, layout_walks) &&
                std::none_of(bodies.begin(), bodies.end(), [&](const Span& d) { return d.name_pos == pos; }))
                out.insert(n);
        }
        return out;
    };
    // Every free function reached from `roots`, following calls.
    auto reach = [&](std::vector<std::pair<size_t, size_t>> roots) {
        std::set<std::string> seen;
        while (!roots.empty()) {
            const auto [b, e] = roots.back();
            roots.pop_back();
            for (const std::string& n : calls_in(b, e))
                if (seen.insert(n).second)
                    for (const Span& s : bodies)
                        if (s.name == n)
                            roots.emplace_back(s.begin, s.end);
        }
        return seen;
    };

    std::vector<Span> regions;
    std::vector<std::string> missing;
    std::vector<std::pair<size_t, size_t>> consumer_roots;
    for (const std::string& c : consumer_classes) {
        if (auto span = class_body(text, c)) {
            regions.push_back(*span);
            consumer_roots.emplace_back(span->begin, span->end);
        } else {
            missing.push_back("class " + c);
        }
    }
    std::set<std::string> syntax_reach;
    if (auto span = class_body(text, "SyntaxPass"))
        syntax_reach = reach({{span->begin, span->end}});
    else
        missing.push_back("class SyntaxPass");
    // What consumers call, and what that calls.
    const std::set<std::string> consumer_reach = reach(consumer_roots);
    std::vector<std::string> bad_shared;
    for (const std::string& n : shared_with_syntax_pass)
        if (!syntax_reach.count(n) || !consumer_reach.count(n))
            bad_shared.push_back(n);
    size_t guarded_functions = 0;
    for (const std::string& n : consumer_reach) {
        if (listed(shared_with_syntax_pass, n) || listed(layout_walks, n))
            continue;
        ++guarded_functions;
        for (const Span& b : bodies)
            if (b.name == n)
                regions.push_back(b);
    }
    // The innermost function around `pos` inside a region, for the message.
    auto where = [&](const Span& region, size_t pos) {
        const Span* inner = nullptr;
        for (const Span& b : bodies)
            if (b.begin > region.begin && pos > b.begin && pos < b.end && (!inner || b.begin > inner->begin))
                inner = &b;
        return inner && inner->name != region.name ? region.name + "::" + inner->name : region.name;
    };

    auto alternation = [](std::vector<std::string> names) {
        std::string out;
        for (const std::string& n : names) out += (out.empty() ? "" : "|") + n;
        return out;
    };
    std::vector<std::string> banned_names = {"prev_code", "next_code"};
    banned_names.insert(banned_names.end(), retired.begin(), retired.end());
    const std::regex banned("\\b(" + alternation(banned_names) + ")\\s*\\(");
    // A layout neighbour's role and facts may be read, never its kind or its
    // keyword traits: that would be the classification the helpers' names
    // hide.  (Only the inline form: a neighbour first stored in a variable
    // is not caught -- spec part 3's checklist.)
    const std::regex neighbour_kind("\\b(kind_is|has_trait)\\s*\\(\\s*tokens\\s*\\[\\s*(layout_prev|layout_next|"
                                    "bracket_owner)\\s*\\(");

    std::vector<std::string> offenders;
    std::map<std::string, int> offenders_by_function;
    // Not checked, counted (spec part 3's checklist): a kind or trait read
    // through a variable, and those of them whose variable a layout walk set
    // somewhere in the same region (by name, so approximate).
    const std::regex indirect("\\b(kind_is|has_trait)\\s*\\(\\s*tokens\\s*\\[\\s*(\\w+)\\s*\\]");
    const std::regex walked("\\b(\\w+)\\s*=[^;=]*\\b(layout_prev|layout_next|bracket_owner)\\s*\\(");
    int indirect_total = 0, indirect_walked = 0;
    for (const Span& r : regions) {
        const auto first = text.begin() + static_cast<std::ptrdiff_t>(r.begin);
        const auto last = text.begin() + static_cast<std::ptrdiff_t>(r.end);
        std::set<std::string> walked_vars;
        for (std::sregex_iterator it(first, last, walked), end; it != end; ++it)
            walked_vars.insert((*it)[1].str());
        for (std::sregex_iterator it(first, last, indirect), end; it != end; ++it) {
            if (skipped(r.begin + static_cast<size_t>(it->position(0))))
                continue;
            ++indirect_total;
            indirect_walked += walked_vars.count((*it)[2].str()) ? 1 : 0;
        }
        for (std::sregex_iterator it(first, last, banned), end; it != end; ++it) {
            const size_t pos = r.begin + static_cast<size_t>(it->position(0));
            if (skipped(pos))
                continue;
            const std::string fn = where(r, pos);
            ++offenders_by_function[fn];
            offenders.push_back(fn + ": " + (*it)[1].str() + "( -- " + place(pos) + ": " + source_line(original, pos));
        }
        for (std::sregex_iterator it(first, last, neighbour_kind), end; it != end; ++it) {
            const size_t pos = r.begin + static_cast<size_t>(it->position(0));
            if (skipped(pos))
                continue;
            const std::string fn = where(r, pos);
            ++offenders_by_function[fn];
            offenders.push_back(fn + ": " + (*it)[1].str() + "(tokens[" + (*it)[2].str() + "( -- " + place(pos) + ": " +
                                source_line(original, pos));
        }
    }

    // IndentPass is arithmetic on the item parser's facts: it asks no
    // token's kind, trait, role or bracket, directly or by a predicate.  The
    // one question it asks is whether a line is a conditional directive.
    if (const auto indent = class_body(text, "IndentPass")) {
        const std::regex reads("\\bTK\\b|\\bTokenKind\\b|\\b(kind_is|has_trait|keyword_traits)\\b|"
                               "\\b(kind|role|macro_role|bracket|region_edges)\\b|"
                               "\\b(?!is_conditional_preprocessor_directive\\b)is_\\w+\\s*\\(");
        for (std::sregex_iterator it(text.begin() + static_cast<std::ptrdiff_t>(indent->begin),
                                     text.begin() + static_cast<std::ptrdiff_t>(indent->end), reads), end;
             it != end; ++it) {
            const size_t pos = indent->begin + static_cast<size_t>(it->position(0));
            offenders.push_back("IndentPass: " + it->str() + " -- " + place(pos) + ": " + source_line(original, pos));
        }
        for (const std::string& n : calls_in(indent->begin, indent->end))
            if (n != "is_conditional_preprocessor_directive")
                offenders.push_back("IndentPass calls " + n + "()");
    }

    // AlignPass measures what the roles say: it asks a token's kind, trait or
    // depth, directly or by a predicate, only where listed here (the function,
    // the text, how many times), and there for no decision an item makes.
    // What a comment, verbatim text or a blank line is the lexer says.
    if (const auto align = class_body(text, "AlignPass")) {
        std::map<std::pair<std::string, std::string>, int> sanctioned = {
            // `assign ` counts for the target's column (`lhs_min_width`).
            {{"AlignPass::assignment_row", "TK::AssignKeyword"}, 1},
            // A `{` of whatever kind left open at the line's end.
            {{"AlignPass::ends_in_brace", "TK::OpenBrace"}, 1},
            {{"AlignPass::ends_in_brace", "TK::ApostropheOpenBrace"}, 1},
        };
        const std::regex reads("\\bTK\\s*::\\s*\\w+|\\bTokenKind\\b|\\b(has_trait|keyword_traits)\\b|"
                               "\\b(paren|bracket|brace)_depth\\b|"
                               "\\b(?!is_(\\w*comment|passthrough|blank_line_boundary)\\b)is_\\w+\\s*\\(");
        for (std::sregex_iterator it(text.begin() + static_cast<std::ptrdiff_t>(align->begin),
                                     text.begin() + static_cast<std::ptrdiff_t>(align->end), reads), end;
             it != end; ++it) {
            const size_t pos = align->begin + static_cast<size_t>(it->position(0));
            const auto entry = sanctioned.find({where(*align, pos), it->str()});
            if (entry != sanctioned.end() && entry->second > 0)
                --entry->second;
            else
                offenders.push_back(where(*align, pos) + ": " + it->str() + " -- " + place(pos) + ": " +
                                    source_line(original, pos));
        }
        for (const auto& [entry, left] : sanctioned) {
            INFO(entry.first << " no longer reads " << entry.second);
            CHECK(left == 0);
        }
    }

    // The line breaker's cost model (formatter_line_breaker.hpp) is a
    // consumer too: it will run inside WrapPass (Task 3 wires it in) and
    // reads what SyntaxPass decided -- the ternary, `<=` and prefix roles,
    // the header `(` roles, the item facts -- so every function in it is
    // checked, with the checks the consumer regions above get (the banned
    // calls, a layout neighbour's kind) and the breaker's own retired
    // classifiers.  It walks no raw neighbour either, in any loop form: a
    // walk needs index arithmetic, so any `++`/`--`, `+= N`/`-= N`, `x - N` /
    // `x + N`, `std::prev`/`std::next`/`std::advance` or range-for over the
    // stream fails, except the occurrences listed below, each a fact-bounded
    // count or the break's own two tokens.
    {
        const std::string lb_path =
            std::string(LAZYVERILOG_SOURCE_DIR) + "/src/features/formatter_line_breaker.hpp";
        std::ifstream lb_in(lb_path, std::ios::binary);
        REQUIRE(lb_in.good());
        std::stringstream lb_buf;
        lb_buf << lb_in.rdbuf();
        const std::string lb_original = lb_buf.str();
        const std::string lb_text = strip_comments_and_literals(lb_original);
        std::vector<std::string> lb_banned = banned_names;
        for (const char* n : {"is_unary_operator", "ends_operand", "scan_statement_back", "is_ternary_colon",
                              "is_nonblocking_assignment", "in_for_header", "is_condition_paren"})
            lb_banned.push_back(n);
        const std::regex lb_call("\\b(" + alternation(lb_banned) + ")\\s*\\(");
        const std::regex walk("\\+\\+\\s*\\w+|\\w+\\s*\\+\\+|--\\s*\\w+|\\w+\\s*--|"
                              "[-+]=\\s*\\d|\\b\\w+\\s*[-+]\\s*\\d|"
                              "\\bstd\\s*::\\s*(prev|next|advance)\\s*\\(|"
                              "\\bfor\\s*\\([^;()]*[^:]:[^:]");
        // (function, the exact text matched, how many times): why each is
        // no neighbour walk.  The count is exact: one more of the same text
        // in the function fails, one fewer leaves the entry stale.
        struct Sanctioned {
            std::string fn;
            std::string text;
            int count;
        };
        const std::vector<Sanctioned> sanctioned = {
            // splitPenalty(Left, Right): the break's own two tokens, clang's input.
            {"split_penalty", "right - 1", 1},
            // clang OperatorIndex: a forward count from item_first /
            // enclosing_open (facts) to the `<<`, over one bracket level.
            {"shift_operator_index", "++j", 1},
            {"shift_operator_index", "++n", 1},
            // SegmentTokens::read(): the one place that reads a segment's
            // tokens in order, [Segment::first, Segment::last] -- bounds
            // WrapPass gives, from wrap_starts_line() and the item facts --
            // mapping each to a position (skipped tokens left out) and the
            // code position before and after it.  The search reads tokens
            // only through these positions.
            {"position", "after - 1", 1},            // placed_, not the stream
            {"read", "last + 1", 1},                 // the segment's end
            {"read", "for (const TokenRange& out : ", 1}, // Segment::skipped, a list not the stream
            {"read", "for (const size_t k : ", 1},   // Segment::fixed_starts, a list not the stream
            {"read", "++k", 1},                      // token index -> position
            {"read", "++p", 1},                      // widths, gaps, levels, code before
            {"read", "q--", 1},                      // code after
            {"read", "p - 1", 2},                    // single-line columns: a running sum, same pass
            // ExpressionShape: clang's ExpressionParser over the positions,
            // one forward pass; a fake paren count and the levels.
            {"add_fake_paren", "++rparens", 1},      // a count at a position, no step
            {"go_on", "level + 1", 2},               // the next precedence level, no position
            {"go_on", "++e", 1},                     // OperatorIndex of the next operator on a level
            {"first_code", "p = s_.code_after(p)", 1},       // past the comments the segment starts with
            {"advance", "cur_ = s_.code_after(cur_)", 1},    // the parser's cursor, one code token on
            // SegmentSearch: the state counters and the positions it places.
            {"solve", "++count", 1},                 // clang's tie break counter
            {"broken", "++l", 1},                    // the stack's levels, no position
            {"add", "++count", 1},                   // the states examined at a token
            {"cut_off", "for (const Key& k : ", 1},  // the states examined
            {"solve", "++expanded", 1},              // the state limit
            {"solve", "placed - 1", 1},              // the token the chosen break ends the line after
            {"solve", "next - 1", 1},                // the position just placed (a list's opener?)
            // read_lists(): WrapPass's ListCandidates (not the stream), the
            // positions inside one list -- bounded by its opener and its
            // matching close, both facts -- and its line starts.
            {"read_lists", "++c", 1},                // the candidates
            {"read_lists", "open + 1", 2},           // a fixed start inside the list; one besides the first item
            {"read_lists", "++p", 2},
            {"first_layout", "for (const ListLayout layout : ", 1}, // the layouts in order
            {"solve", "for (const ListLayout layout : ", 1},        // the other layouts of a list
            {"solve", "for (Node& other : ", 1},                    // ... enqueued after the first
            {"read_lists", "for (const size_t k : ", 1}, // ListCandidate::line_starts
            {"read_lists", "for (const size_t p : ", 1}, // the starts kept
            {"solve", "++p", 1},                     // every position once, for a fixed start
            {"mark_candidates", "++p", 1},           // every position once
            {"mark_case_labels", "++p", 1},          // every position once, up to the labels' `:`
            {"can_break_before", "p - 1", 1},        // canBreakBefore(Left, Right): a comment on the left
            {"new_line_column", "p - 1", 1},         // a comment's line before this one
            {"trailing_comment", "p + 1", 2},        // whether the line ends after a comment
            {"on_current_line", "p - 1", 2},         // the position just placed opened a bracket; is code
            {"advance", "p + 1", 1},                 // the next position to place
            {"past_fake_lparens", "++level", 1},     // the fake parens' levels, no position
            {"past_fake_rparens", "--k", 1},         // a fake paren count
            // alignChainedConditionals: over the plan's lines, by position.
            {"align_chained_conditionals", "++p", 1},
            {"align_chained_conditionals", "++start", 1},
            {"align_chained_conditionals", "for (const std::vector<size_t>& marks : ", 1}, // a chain's sequences
            {"align_marks", "for (const size_t m : ", 3}, // a sequence's members
            {"align_marks", "for (auto& entry : ", 1},    // BreakPlan::indents
        };
        std::map<std::pair<std::string, std::string>, int> sanctioned_seen;
        // A position neighbour's kind inside the search (`s_.kind(p - 1)`,
        // `tok(p + 1)`): the breaker's form of a layout neighbour's kind,
        // never sanctioned.
        // A walk through the code positions: a variable stepped to its own
        // code_before()/code_after() (`q = s_.code_before(q)`), which no
        // index arithmetic shows.  Sanctioned like a walk.
        const std::regex code_walk("\\b(\\w+)\\s*=\\s*s_\\s*\\.\\s*code_(before|after)\\s*\\(\\s*\\1\\s*\\)");
        const std::regex position_kind("\\b(s_\\s*\\.\\s*)?(kind|tok)\\s*\\(\\s*\\w+\\s*[-+]\\s*1\\s*\\)");
        const std::vector<Span> lb_bodies = function_bodies(lb_text);
        auto lb_inner = [&](size_t pos) {
            const Span* inner = nullptr;
            for (const Span& b : lb_bodies)
                if (pos > b.begin && pos < b.end && (!inner || b.begin > inner->begin))
                    inner = &b;
            return inner ? inner->name : std::string("?");
        };
        auto is_definition = [&](size_t pos) {
            return std::any_of(lb_bodies.begin(), lb_bodies.end(), [&](const Span& b) { return b.name_pos == pos; });
        };
        for (const std::regex* re : {&lb_call, &neighbour_kind, &position_kind, &walk, &code_walk}) {
            for (std::sregex_iterator it(lb_text.begin(), lb_text.end(), *re), end; it != end; ++it) {
                const size_t pos = static_cast<size_t>(it->position(0));
                if (re == &lb_call && is_definition(pos))
                    continue;
                const std::string inner = lb_inner(pos);
                if (re == &walk || re == &code_walk) {
                    const auto entry = std::find_if(sanctioned.begin(), sanctioned.end(), [&](const Sanctioned& s) {
                        return s.fn == inner && s.text == it->str(0);
                    });
                    if (entry != sanctioned.end() && ++sanctioned_seen[{inner, it->str(0)}] <= entry->count)
                        continue;
                }
                const std::string fn = "formatter_line_breaker.hpp::" + inner;
                ++offenders_by_function[fn];
                offenders.push_back(fn + ": " + it->str(0) + " -- line " + std::to_string(line_of(lb_text, pos)) +
                                    ": " + source_line(lb_original, pos));
            }
        }
        // A sanctioned entry the file no longer has is stale.
        for (const Sanctioned& s : sanctioned) {
            const int seen = sanctioned_seen[{s.fn, s.text}];
            if (seen < s.count)
                missing.push_back("sanctioned breaker walk " + s.fn + ": " + s.text + " (" + std::to_string(seen) +
                                  " of " + std::to_string(s.count) + ")");
        }
    }

    std::cout << "[consumer guard] free functions checked (reached from consumers): " << guarded_functions << "\n";
    std::cout << "[consumer guard] kind/trait reads through a variable (not checked): " << indirect_total
              << ", of a variable a layout walk set: " << indirect_walked << "\n";

    std::string report;
    for (const auto& [fn, n] : offenders_by_function)
        report += "  " + fn + ": " + std::to_string(n) + "\n";
    for (const std::string& o : offenders)
        report += o + "\n";
    INFO("guarded code not found (renamed? update the lists): " << alternation(missing));
    CHECK(missing.empty());
    INFO("shared_with_syntax_pass entries SyntaxPass does not reach or no consumer calls: "
         << alternation(bad_shared));
    CHECK(bad_shared.empty());
    INFO(offenders.size() << " classification call(s) in consumers:\n" << report);
    CHECK(offenders.empty());
}
