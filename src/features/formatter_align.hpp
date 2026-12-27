#pragma once

#include "formatter_token.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <utility>
#include <vector>

namespace svfmt {

// The one alignment engine (clang-format's WhitespaceManager has one, too).
// An aligner says what its columns are (AlignerSpec) and which lines it owns
// (AlignRow); the engine groups the rows and computes every column.
//
// A row is a run of cells.  A cell is a field of text and the anchor after
// it, the token its column places:
//
//   assign y         = a;      prefix `assign `, field `y`, anchor `=`
//   logic  [3:0] a   = 1;      fields `logic`, `[3:0]`, `a`, `= 1`;
//                              anchors `[`, `a`, `=`, `;`
//
// The engine reads no token: a row brings its widths and names its anchors.
//
// Alignment gives way at `column_limit`.  A row whose columns push a line past
// it leaves its group, which splits there; the widest line leaves first.  All
// it takes is in the rows: where a line ends unpadded (RowLine), and how far
// the row's columns move its last token.

inline int snap_to_grid(int value, int indent_size) {
    if (indent_size <= 0) return value;
    return ((value + indent_size - 1) / indent_size) * indent_size;
}

// One column of an aligned group.  Members are measured with
// rendered_width(); the column is at least `min_width` and, unless adaptive,
// as wide as the widest member, so every row shares it.  It knows no grid:
// what of a column goes on it is GridSnap's.
struct AlignField {
    int min_width;
    bool adaptive;
    int widest;
    int text{0}; // the widest member alone
    AlignField(int min, bool adaptive_) : min_width(min), adaptive(adaptive_), widest(min) {}
    void add(int w) { widest = std::max(widest, w); }
    int width(int own) const { return adaptive ? std::max(min_width, own) : widest; }
};

// Which rows' fields leave room for the blank before the cell's anchor.
enum class GapRoom : uint8_t {
    Own,    // the rows that have the anchor
    Filled, // every row, while the cell after it has any width: with no value
            // in reach, a name's `,` follows it directly
    Group,  // every row, once any row of the group has the anchor
};

// What `tab_align` puts on the grid.
enum class GridSnap : uint8_t {
    Minimum, // the configured minimum only
    Shared,  // the width the group shares, too
    Own,     // and the column one row's own text decides
    End,     // the column after the anchor, a one-column delimiter
};

struct CellSpec {
    // The field's least width, the blank before the anchor counted.  0 is no
    // minimum, as for every option.
    int min_width{0};
    // The least blank the field leaves before the anchor; a delimiter has none.
    int gap{0};
    // Each row takes max(min_width, its own field) instead of the widest.
    bool adaptive{false};
    GapRoom room{GapRoom::Own};
    GridSnap snap{GridSnap::Shared};
    // GridSnap::End: the least room between the field and that grid column.
    int end_room{0};
};

// What can stand between a row and the row before it.
enum RowBreak : uint8_t {
    BreakComment = 1 << 0,   // an own-line comment
    BreakDirective = 1 << 1, // a directive line
    BreakForeign = 1 << 2,   // a line that is no row of this aligner
    BreakIndent = 1 << 3,    // the rows' indents differ (AlignRow::indent)
};

constexpr size_t no_cell = static_cast<size_t>(-1);

// GapRoom, GridSnap and fixed_sections exist because the aligners differ today,
// not because each rule is wanted.
struct AlignerSpec {
    std::vector<CellSpec> cells;
    // The RowBreaks that end a group.  A new scope and a row that gives way
    // always do.
    uint8_t ends_at{0};
    // Fixed sections: an adaptive row's columns stand at the minimums before
    // them, and a field past its minimum moves only the columns it runs into.
    // Otherwise each column follows from the row's own fields before it.
    bool fixed_sections{false};
    // The columns of the grid, 0 for none (`tab_align`).
    int grid{0};
    // The field that takes what a spanning field (RowCell::span) needs more.
    size_t stretch{no_cell};
    // A smaller group is left as it is spaced.
    size_t min_rows{1};
};

struct RowCell {
    static constexpr int no_end = std::numeric_limits<int>::min();

    // Text that belongs to the row but not to the field, a label or `assign `:
    // it is part of the column's width, on top of the minimum.
    int prefix{0};
    // The field's text; 0 when the row has none.
    int width{0};
    // Text after the field and before the next anchor that widens no column:
    // a default value past a port's dimension.
    int rest{0};
    // Where the text ends, past the row's indent, when a comment over lines
    // stands in it: only the last line of that is on the row.
    int ends{no_end};
    // The token the column places, npos when the row has none.
    size_t anchor{npos};
    // The blank SpacingPass put before the anchor: the one it keeps where the
    // row's text reaches past the column.
    int gap{0};
    // The cells the field covers when it is no section of its own: an
    // interface port's type stands for direction, type and dimension.
    size_t span{1};
    // False for a field that asks for no width: it goes on past the line.
    bool counted{true};
};

// A line the row's columns move: one that holds a column, or one that moves
// with a token on such a line.
struct RowLine {
    // The tokens after `first` up to `last` move its end; the first one stands
    // at the indent.  None for a line without a column.
    size_t first{0};
    size_t last{0};
    // Where it ends with no column of the row placed.  A trailing `//` comment
    // does not count.
    int width{0};
    // The token it moves with, one on a line before it: the `(` a hanging
    // list's line stands under, a block comment that ends on this line.
    size_t moves_with{npos};
    // The columns `moves_with` moves before this line does: a comment's line
    // that already stops at column 0.
    int slack{0};
    // Do the columns on it move, too?  A hanging line's do; those after a
    // comment that ends on it stand where they are.
    bool shifts{false};

    bool holds_column() const { return last > first; }
};

struct AlignRow {
    int indent{0};
    // What stands before the row's text and is no part of it, an attribute or a
    // comment, also after a label.  The columns count from the indent, the
    // group's texts from after the shortest of these; a longer one moves the
    // columns it runs into.  Negative when a comment's last line ends left of
    // the indent.
    int lead{0};
    // The list the row is an element of, or npos.
    size_t scope{npos};
    uint8_t before{0}; // RowBreak
    // One for each of the spec's cells, an empty one too.
    std::vector<RowCell> cells;
    // The trailing comment of a list's last element, which has no delimiter:
    // it goes where it would after one.
    size_t trailing{npos};
    // Needed with a limit only: those that hold a column, in order, then the
    // others.
    std::vector<RowLine> lines;
};

struct AlignedColumn {
    size_t token{npos};
    int column{0};
};

// Maxima over any range of rows, a few for each: O(log n) for a range, so a
// group that splits row by row is not measured from the start each time.
class RowMaxima {
public:
    static constexpr int none = std::numeric_limits<int>::min() / 2;

    RowMaxima() = default;
    RowMaxima(size_t rows, size_t fields) : rows_(rows), fields_(fields), max_(2 * rows * fields, none) {}
    int* row(size_t i) { return node(rows_ + i); }
    void build() {
        for (size_t i = rows_; i-- > 1;)
            combine(i);
    }
    // After a change to row(i).
    void update(size_t i) {
        for (i = (rows_ + i) / 2; i >= 1; i /= 2)
            combine(i);
    }
    std::vector<int> over(size_t first, size_t end) const {
        std::vector<int> out(fields_, none);
        each_node(first, end, [&](size_t i) { raise(out.data(), node(i)); });
        return out;
    }
    // A row whose `field` is more than `limit`, or npos.
    size_t find_above(size_t first, size_t end, size_t field, int limit) const {
        size_t found = npos;
        each_node(first, end, [&](size_t i) {
            if (found == npos && node(i)[field] > limit)
                found = i;
        });
        while (found != npos && found < rows_)
            found = node(2 * found)[field] > limit ? 2 * found : 2 * found + 1;
        return found == npos ? npos : found - rows_;
    }

private:
    int* node(size_t i) { return max_.data() + i * fields_; }
    const int* node(size_t i) const { return max_.data() + i * fields_; }
    void raise(int* to, const int* from) const {
        for (size_t f = 0; f < fields_; ++f)
            to[f] = std::max(to[f], from[f]);
    }
    void combine(size_t i) {
        std::fill_n(node(i), fields_, none);
        raise(node(i), node(2 * i));
        raise(node(i), node(2 * i + 1));
    }
    template <class Visit>
    void each_node(size_t first, size_t end, Visit visit) const {
        for (first += rows_, end += rows_; first < end; first /= 2, end /= 2) {
            if (first % 2)
                visit(first++);
            if (end % 2)
                visit(--end);
        }
    }

    size_t rows_{0};
    size_t fields_{0};
    std::vector<int> max_;
};

class AlignEngine {
public:
    explicit AlignEngine(AlignerSpec spec) : spec_(std::move(spec)) {}
    // No line ends past `limit` for its columns.  `stands` has the column of
    // each token with none of them placed.
    AlignEngine(AlignerSpec spec, int limit, const std::vector<int>& stands)
        : spec_(std::move(spec)), limit_(limit), stands_(&stands) {}

    // The columns of `rows`, in line order.
    std::vector<AlignedColumn> run(const std::vector<AlignRow>& rows) {
        assert(std::all_of(rows.begin(), rows.end(),
                           [&](const AlignRow& row) { return row.cells.size() == spec_.cells.size(); }));
        std::vector<AlignedColumn> out;
        above_.clear();
        for (const AlignRow& row : rows)
            for (const RowLine& line : row.lines)
                if (line.moves_with != npos && !line_of(row, line, line.moves_with))
                    above_.emplace(line.moves_with, 0);
        for (size_t i = 0; i < rows.size();) {
            size_t end = i + 1;
            while (end < rows.size() && !ends_group(rows[end - 1], rows[end]))
                ++end;
            if (end - i >= spec_.min_rows)
                align(rows.data() + i, end - i, out);
            i = end;
        }
        return out;
    }

private:
    // The columns a comment after a delimiter stands right of it: the
    // delimiter and a blank.
    static constexpr int past_delimiter = 2;

    bool ends_group(const AlignRow& above, const AlignRow& row) const {
        const int between = row.before | (row.indent != above.indent ? BreakIndent : 0);
        return row.scope != above.scope || (between & spec_.ends_at) != 0;
    }

    int snapped(int width) const { return snap_to_grid(width, spec_.grid); }

    // Where the row starts, past the start of the group's columns.
    int lead(const AlignRow& row) const { return row.indent + row.lead - origin_; }

    // The blank before the row's anchor `k`; its trailing comment stands in
    // for the last one.
    int blank(const AlignRow& row, size_t k) const { return std::max(spec_.cells[k].gap, row.cells[k].gap); }
    static size_t next_anchor(const AlignRow& row, size_t k) {
        while (k < row.cells.size() && row.cells[k].anchor == npos)
            ++k;
        return k;
    }

    // The width the row's field `k` asks for, its blank included.  `closed`:
    // as a row asks for it that has nothing between the field and a later
    // anchor, so with no blank for the cell's own.
    int need(const AlignRow& row, size_t k, bool closed) const {
        const RowCell& cell = row.cells[k];
        if (!cell.counted || cell.width == 0)
            return 0;
        const size_t next = next_anchor(row, k);
        const int own = next < row.cells.size() && !(closed && next == k) ? blank(row, next) : 0;
        return cell.width + (closed ? own : std::max(own, room_[k]));
    }

    int min_width(size_t k, bool closed) const {
        return std::max(0, spec_.cells[k].min_width - (closed ? spec_.cells[k].gap : 0));
    }

    // What a group's widths come from: the most any of its rows asks for in
    // each cell.
    enum Ask : size_t {
        AskPrefix,   // the text before the field that belongs to the row
        AskText,     // and the field
        AskOpen,     // and the blank before the next anchor
        AskClosed,   // the same with no blank for the cell's own
        AskBlank,    // the blank before the cell's anchor
        AskSpan,     // a spanning field
        AskSpanOpen, // and the blank after it
        ask_count,
    };
    // Those after the cells': where the row's own text puts the start of a
    // cell, from column 0, and how far left the row starts.
    size_t ask_start(size_t k) const { return spec_.cells.size() * ask_count + k; }
    size_t ask_left() const { return spec_.cells.size() * (ask_count + 1); }

    void ask(const AlignRow& row, int* out) const {
        int text = row.indent + row.lead;
        out[ask_start(0)] = text;
        out[ask_left()] = -text;
        int* const start = out + ask_start(0);
        for (size_t k = 0; k < spec_.cells.size(); ++k, out += ask_count) {
            const RowCell& cell = row.cells[k];
            text = text_end(cell, text, row.indent);
            if (cell.anchor != npos) {
                text = reach(row, k, text);
                if (k + 1 < spec_.cells.size())
                    start[k + 1] = text;
                out[AskBlank] = blank(row, k);
            }
            const bool counted = cell.counted && cell.width > 0;
            const size_t next = next_anchor(row, k);
            const int own = next < row.cells.size() ? blank(row, next) : 0;
            if (cell.span > 1) {
                if (counted) {
                    out[AskSpan] = cell.width;
                    out[AskSpanOpen] = cell.width + own;
                }
                continue;
            }
            out[AskPrefix] = cell.prefix;
            if (counted) {
                out[AskText] = cell.prefix + cell.width;
                out[AskOpen] = cell.prefix + cell.width + own;
                out[AskClosed] = cell.prefix + cell.width + (next == k ? 0 : own);
            }
        }
    }

    // The widths of a group, from what its rows ask for.
    void set_widths(const std::vector<int>& asked) {
        const size_t cells = spec_.cells.size();
        room_.assign(cells, 0);
        open_.clear();
        closed_.clear();
        for (size_t k = 0; k < cells; ++k) {
            const CellSpec& cell = spec_.cells[k];
            const int* const most = asked.data() + k * ask_count;
            if (cell.room == GapRoom::Filled)
                room_[k] = cell.gap;
            if (cell.room != GapRoom::Own)
                room_[k] = std::max(room_[k], most[AskBlank]);
            const auto field = [&](bool closed, int widest) {
                AlignField out(min_width(k, closed), cell.adaptive);
                out.add(most[AskPrefix] + out.min_width);
                out.add(widest);
                out.text = std::max(0, widest);
                return out;
            };
            open_.push_back(field(false, std::max(most[AskOpen], most[AskText] + room_[k])));
            closed_.push_back(field(true, most[AskClosed]));
        }
        stretch_ = 0;
        spanning_.assign(cells, 0);
        if (spec_.stretch == no_cell || spec_.cells[spec_.stretch].adaptive)
            return;
        for (size_t k = 0; k < cells; ++k) {
            const int* const most = asked.data() + k * ask_count;
            int more = std::max({0, most[AskSpanOpen], most[AskSpan] + room_[k]});
            spanning_[k] = more;
            for (size_t s = k; s < std::min(cells, k + span_[k]); ++s)
                more -= shared(s, false);
            stretch_ = std::max(stretch_, more);
        }
        stretch_ = snapped(stretch_);
    }

    // The width of field `k` for a row that shares it.
    int shared(size_t k, bool closed) const {
        const AlignField& field = (closed ? closed_ : open_)[k];
        const CellSpec& cell = spec_.cells[k];
        const int width = cell.adaptive ? field.min_width : field.widest;
        switch (cell.snap) {
        case GridSnap::Minimum: return std::max(snapped(field.min_width), width);
        case GridSnap::End: return on_end_grid(width, cell);
        default: return snapped(width);
        }
    }
    int shared_text(size_t k, bool closed) const {
        return spec_.cells[k].adaptive ? 0 : (closed ? closed_ : open_)[k].text;
    }
    // The column where a field that all rows share ends.
    int end_on_grid(size_t k, int column) const {
        const CellSpec& cell = spec_.cells[k];
        return cell.snap == GridSnap::Minimum ? column
               : cell.snap == GridSnap::End   ? on_end_grid(column, cell)
                                              : snapped(column);
    }
    int on_end_grid(int width, const CellSpec& cell) const {
        return width > 0 && spec_.grid > 0 ? snapped(width + cell.end_room) - 1 : width;
    }

    int width(const AlignRow& row, size_t k, bool closed) const {
        const CellSpec& cell = spec_.cells[k];
        if (!cell.adaptive || spec_.fixed_sections)
            return shared(k, closed) + (k == spec_.stretch ? stretch_ : 0);
        const AlignField& field = (closed ? closed_ : open_)[k];
        const int own = row.cells[k].prefix + field.width(need(row, k, closed));
        if (cell.snap == GridSnap::End)
            return on_end_grid(own, cell);
        // A delimiter right after the row's own text stays with it.
        return cell.snap == GridSnap::Own && !closed ? snapped(own) : std::max(snapped(field.min_width), own);
    }
    // Does the anchor after field `k` follow it with nothing between: the row
    // has none of the cell's own, and the cell after it is empty?  In
    // `A,` / `BBBB = 1,` that is `A` when each row takes its own widths.
    bool closes_up(const AlignRow& row, size_t k) const {
        return spec_.cells[k].room == GapRoom::Filled && row.cells[k].anchor == npos &&
               k + 1 < spec_.cells.size() && width(row, k + 1, false) == 0;
    }

    // Where the row's anchor `k` stands when `text` columns come before it.
    int reach(const AlignRow& row, size_t k, int text) const {
        text += row.cells[k].gap;
        return spec_.fixed_sections && spec_.cells[k].snap == GridSnap::Own ? snapped(text) : text;
    }

    // A field over several cells takes its own width where one of them is
    // adaptive: it is as wide as their minimums.
    bool spans_adaptive(const RowCell& cell, size_t k) const {
        const auto first = spec_.cells.begin() + static_cast<std::ptrdiff_t>(k);
        return cell.span > 1 && std::any_of(first, first + static_cast<std::ptrdiff_t>(cell.span),
                                            [](const CellSpec& c) { return c.adaptive; });
    }
    int least(size_t k) const { return snapped(open_[k].min_width); }

    // Where the text of the row's cell `k` ends when it starts at `text`; the
    // row's indent is at `indent`.
    static int text_end(const RowCell& cell, int text, int indent) {
        return cell.ends != RowCell::no_end ? indent + cell.ends : text + cell.prefix + cell.width + cell.rest;
    }

    // The end of the cells so far, from the indent.  A column stands where the
    // widths before it put it, minimums included, or further right where the
    // group's texts, which start after the shortest text before its rows, need
    // it.
    struct Reached {
        int widths{0};
        int column{0};
        // Within a spanning field: it takes up no more of that text than the
        // room it leaves.
        size_t span_end{0};
        int span_lead{0};
    };
    Reached start() const { return {.column = start_ - origin_}; }
    // `text`: what the texts of field `k` that share its column need.
    void add_cell(Reached& at, size_t k, int width, int text) const {
        if (spanning_[k] > 0) {
            int room = stretch_ - spanning_[k];
            for (size_t s = k; s < k + span_[k]; ++s)
                room += shared(s, false);
            at.span_end = k + span_[k];
            at.span_lead = at.column - at.widths - room;
        }
        at.widths += width;
        int column = std::max(at.widths, at.column);
        if (text > 0)
            column = std::max(column, end_on_grid(k, at.column + text));
        if (k < at.span_end)
            column = std::max(column, end_on_grid(k, at.widths + at.span_lead));
        at.column = column;
    }

    // Calls `put(k, column)` for the row's anchors, in order.
    template <class Put>
    void place(const AlignRow& row, Put put) const {
        Reached at = start();
        size_t own_until = 0; // the cells of a spanning field that shares no width
        int text = lead(row); // the end of the row's text so far
        for (size_t k = 0; k < spec_.cells.size(); ++k) {
            const RowCell& cell = row.cells[k];
            if (spans_adaptive(cell, k))
                own_until = k + cell.span;
            const bool closed = closes_up(row, k);
            if (k < own_until)
                add_cell(at, k, least(k), 0);
            else
                add_cell(at, k, width(row, k, closed), shared_text(k, closed));
            text = text_end(cell, text, row.indent - origin_);
            const bool last = k + 1 == spec_.cells.size();
            if (cell.anchor == npos && !(last && row.trailing != npos))
                continue;
            text = std::max(at.column, reach(row, k, text));
            put(k, origin_ + text);
        }
    }

    // Aligns one group, and what is left of it when rows leave.
    void align(const AlignRow* rows, size_t n, std::vector<AlignedColumn>& out) {
        rows_ = rows;
        const size_t cells = spec_.cells.size();
        asked_ = RowMaxima(n, cells * (ask_count + 1) + 1);
        span_.assign(cells, 1);
        for (size_t i = 0; i < n; ++i) {
            ask(rows[i], asked_.row(i));
            for (size_t k = 0; k < cells; ++k) {
                assert(rows[i].cells[k].span == 1 || span_[k] == 1 || span_[k] == rows[i].cells[k].span);
                span_[k] = std::max(span_[k], rows[i].cells[k].span);
            }
        }
        asked_.build();
        measured_ = {0, 0};
        const std::set<size_t> left = limit_ == no_limit ? std::set<size_t>{} : rows_that_leave(n);
        size_t first = 0;
        const auto write_group = [&](size_t end) {
            if (end - first >= std::max<size_t>(1, spec_.min_rows)) {
                measure(first, end);
                for (size_t i = first; i < end; ++i) {
                    write(rows[i], out);
                    if (!above_.empty())
                        settle(rows[i]);
                }
            }
            first = end + 1;
        };
        for (size_t i : left)
            write_group(i);
        if (first < n)
            write_group(n);
    }

    // Sets the widths of the group of rows [first, end).
    void measure(size_t first, size_t end) {
        if (measured_ == std::pair(first, end))
            return;
        measured_ = {first, end};
        const std::vector<int> asked = asked_.over(first, end);
        origin_ = rows_[first].indent;
        start_ = text_start(first, asked);
        set_widths(asked);
        // A field counts for a column only from where the column starts: one
        // that starts right of it widens nothing.  From the left, for a column
        // stands once those before it do.
        Reached at = start();
        columns_.assign(1, start_);
        for (size_t k = 0; k < spec_.cells.size(); ++k) {
            bool off = false;
            for (size_t i; (i = asked_.find_above(first, end, ask_start(k), columns_.back())) != npos; off = true) {
                asked_.row(i)[ask_start(k)] = RowMaxima::none;
                std::fill_n(asked_.row(i) + k * ask_count, size_t{ask_count}, RowMaxima::none);
                asked_.update(i);
            }
            if (off) {
                const int stretch = stretch_;
                set_widths(asked_.over(first, end));
                // A spanning field takes from its first cells what a later one
                // no longer has: the columns before this one moved.
                if (stretch_ != stretch || k < at.span_end) {
                    at = start();
                    columns_.assign(1, start_);
                    k = npos;
                    continue;
                }
            }
            add_cell(at, k, shared(k, false) + (k == spec_.stretch ? stretch_ : 0), shared_text(k, false));
            columns_.push_back(origin_ + at.column);
            // Where each row has a width of its own, there is no column to be off.
            if (spec_.cells[k].adaptive && !spec_.fixed_sections)
                break;
        }
    }
    // Where the group's texts start: at its first row's indent, or after the
    // shortest text before a row where every row has some.
    int text_start(size_t first, const std::vector<int>& asked) const {
        return std::max(rows_[first].indent, -asked[ask_left()]);
    }

    // The rows of the group that give way, by the one rule: of the lines the
    // columns push past the limit, the widest unpadded one leaves, and the two
    // groups on either side of its row are aligned anew.  A narrower group
    // moves a line further right only where its texts start later, for
    // want of a row at the indent, or where a spanning field gets less room
    // from the cells after its first.  Then its rows are looked at again.
    // Else a line that fits its group once fits it for good, so one walk from
    // the widest line down finds them all.
    std::set<size_t> rows_that_leave(size_t n) {
        struct Line {
            int width;
            size_t row;
            size_t line;
            // The widest first, of equals the first.
            bool operator<(const Line& o) const {
                return width != o.width ? width < o.width : std::pair(o.row, o.line) < std::pair(row, line);
            }
        };
        std::priority_queue<Line> todo;
        const auto add = [&](size_t i) {
            for (size_t l = 0; l < rows_[i].lines.size(); ++l)
                todo.push({rows_[i].lines[l].width, i, l});
        };
        for (size_t i = 0; i < n; ++i)
            add(i);
        std::set<size_t> left;
        while (!todo.empty()) {
            const Line at = todo.top();
            todo.pop();
            const auto next = left.lower_bound(at.row);
            if (next != left.end() && *next == at.row)
                continue;
            const size_t end = next == left.end() ? n : *next;
            const size_t first = next == left.begin() ? 0 : *std::prev(next) + 1;
            if (end - first < spec_.min_rows)
                continue;
            measure(first, end);
            if (!past_limit(rows_[at.row], rows_[at.row].lines[at.line]))
                continue;
            left.insert(at.row);
            const std::vector<int> before = columns_;
            for (const auto& [from, to] : {std::pair(first, at.row), std::pair(at.row + 1, end)}) {
                if (from >= to)
                    continue;
                // A field that was right of its column can start there now.
                if (text_start(from, asked_.over(from, to)) > before[0])
                    for (size_t i = from; i < to; ++i) {
                        std::fill_n(asked_.row(i), ask_left() + 1, RowMaxima::none);
                        ask(rows_[i], asked_.row(i));
                        asked_.update(i);
                    }
                measure(from, to);
                if (std::equal(before.begin(), before.end(), columns_.begin(), std::greater_equal<>()))
                    continue;
                for (size_t i = from; i < to; ++i)
                    add(i);
            }
        }
        return left;
    }
    bool past_limit(const AlignRow& row, const RowLine& line) {
        placed_.clear();
        write(row, placed_);
        const int moved = moves(row, line, line.last);
        // A line past the limit anyhow holds no column; one that only moves
        // with a column gains nothing from it.
        return line.width + moved > limit_ && (line.holds_column() || moved > 0);
    }
    // The row's line before `line` that `token` is on, or null.
    static const RowLine* line_of(const AlignRow& row, const RowLine& line, size_t token) {
        for (const RowLine* above = row.lines.data(); above != &line && above->holds_column(); ++above)
            if (above->first <= token && token <= above->last)
                return above;
        return nullptr;
    }
    // How far the columns in `placed_` move `token`, on `line`.
    int moves(const AlignRow& row, const RowLine& line, size_t token) const {
        int with = 0;
        if (const RowLine* const above = line_of(row, line, line.moves_with))
            with = moves(row, *above, line.moves_with);
        else if (const auto other = above_.find(line.moves_with); other != above_.end())
            with = other->second;
        with = std::max(0, with - line.slack);
        int by = with;
        for (const AlignedColumn& c : placed_)
            if (line.first < c.token && c.token <= token)
                by = std::max(by, c.column - (*stands_)[c.token] + (line.shifts ? with : 0));
        return by;
    }

    // Notes how far the row moves the lines of rows below it.
    void settle(const AlignRow& row) {
        placed_.clear();
        write(row, placed_);
        for (const RowLine& line : row.lines)
            if (line.holds_column())
                for (auto it = above_.lower_bound(line.first); it != above_.end() && it->first <= line.last; ++it)
                    it->second = moves(row, line, it->first);
    }

    void write(const AlignRow& row, std::vector<AlignedColumn>& out) const {
        place(row, [&](size_t k, int column) {
            if (row.cells[k].anchor != npos)
                out.push_back({row.cells[k].anchor, column});
            else
                out.push_back({row.trailing, column + past_delimiter});
        });
    }

    static constexpr int no_limit = std::numeric_limits<int>::max();

    AlignerSpec spec_;
    int limit_{no_limit};
    const std::vector<int>* stands_{nullptr};
    // Of the group being aligned: what its rows ask for; the cells a spanning
    // field covers; the columns of the row being tested.
    const AlignRow* rows_{nullptr};
    RowMaxima asked_;
    std::vector<size_t> span_;
    std::vector<AlignedColumn> placed_;
    // The tokens on lines of other rows that a row's line moves with, and how
    // far the groups aligned so far moved them.
    std::map<size_t, int> above_;
    // Of the rows measured last: the indent the columns count from, where the
    // texts start and where each column ends,
    // the blank the fields leave room for (GapRoom), and
    // each field's width: `open_` where an anchor or a filled cell follows,
    // `closed_` where closes_up() says so.
    std::pair<size_t, size_t> measured_{0, 0};
    int origin_{0};
    int start_{0};
    std::vector<int> columns_;
    std::vector<int> room_;
    std::vector<AlignField> open_;
    std::vector<AlignField> closed_;
    // The width each cell's spanning field needs, 0 for none.
    std::vector<int> spanning_;
    int stretch_{0};
};

} // namespace svfmt
