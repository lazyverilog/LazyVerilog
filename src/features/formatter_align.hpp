#pragma once

#include "formatter_token.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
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
//   assign y         = a;      lead `assign `, field `y`, anchor `=`
//   logic  [3:0] a   = 1;      fields `logic`, `[3:0]`, `a`, `= 1`;
//                              anchors `[`, `a`, `=`, `;`
//
// The engine reads no token: a row brings its widths and names its anchors.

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

// What the text before a row's first cell does.  It is never padded itself.
enum class RowLead : uint8_t {
    Pushes, // the columns stand where they would without it; it moves the
            // ones it runs into
    Shifts, // it moves its own row's columns, and widens nobody's
    Counts, // it is part of the first column's width, its minimum aside
};

// What can stand between a row and the row before it.
enum RowBreak : uint8_t {
    BreakComment = 1 << 0,      // an own-line comment
    BreakDirective = 1 << 1,    // a directive line
    BreakContinuation = 1 << 2, // the later lines of the row before
    BreakForeign = 1 << 3,      // a line that is no row of this aligner
    BreakIndent = 1 << 4,       // the rows' indents differ (AlignRow::indent)
};

constexpr size_t no_cell = static_cast<size_t>(-1);

// GapRoom, GridSnap, RowLead, fixed_sections and pushed_off exist because the
// aligners differ today, not because each rule is wanted.
struct AlignerSpec {
    std::vector<CellSpec> cells;
    // The RowBreaks that end a group.  A new scope and a row that gives way
    // always do.
    uint8_t ends_at{0};
    RowLead lead{RowLead::Pushes};
    // Fixed sections: an adaptive row's columns stand at the minimums before
    // them, and a field past its minimum moves only the columns it runs into.
    // Otherwise each column follows from the row's own fields before it.
    bool fixed_sections{false};
    // The columns of the grid, 0 for none (`tab_align`).
    int grid{0};
    // The cell whose anchor a row may not be pushed past: one that is lands
    // on no shared column, and widens the first field only.
    size_t pushed_off{no_cell};
    // The field that takes what a spanning field (RowCell::span) needs more.
    size_t stretch{no_cell};
    // The field the later declarators of a row (AlignRow::tail) repeat.
    size_t tail{no_cell};
    // A smaller group is left as it is spaced.
    size_t min_rows{1};
};

struct RowCell {
    // The field's text; 0 when the row has none.
    int width{0};
    // Text after the field and before the next anchor that widens no column:
    // a default value past a port's dimension.
    int rest{0};
    // The token the column places, npos when the row has none.
    size_t anchor{npos};
    // The blank SpacingPass put before the anchor: the one it keeps where the
    // row's text reaches past the column.
    int gap{0};
    // The cells the field covers when it is no section of its own: an
    // interface port's type stands for direction, type and dimension.
    size_t span{1};
    // False for a field that goes on past the line: it has no width here.
    bool counted{true};
};

// A later declarator on a row, after its delimiter: `, b [2]` / `;`.  No
// name (npos) leaves its place empty.
struct RowTail {
    size_t name{npos};
    size_t delimiter{npos};
    int width{0};
};

struct AlignRow {
    int indent{0};
    // Where the first field starts, past the indent.  Negative when a
    // comment's last line ends left of it.
    int lead{0};
    // The list the row is an element of, or npos.
    size_t scope{npos};
    uint8_t before{0}; // RowBreak
    bool yields{false};
    // One for each of the spec's cells, an empty one too.
    std::vector<RowCell> cells;
    std::vector<RowTail> tail;
    // The trailing comment of a list's last element, which has no delimiter:
    // it goes where it would after one.
    size_t trailing{npos};
};

struct AlignedColumn {
    size_t token{npos};
    int column{0};
};

class AlignEngine {
public:
    explicit AlignEngine(AlignerSpec spec) : spec_(std::move(spec)) {}

    // The columns of `rows`, in line order.
    std::vector<AlignedColumn> run(const std::vector<AlignRow>& rows) {
        assert(std::all_of(rows.begin(), rows.end(),
                           [&](const AlignRow& row) { return row.cells.size() == spec_.cells.size(); }));
        out_.clear();
        for (size_t i = 0; i < rows.size();) {
            if (rows[i].yields) {
                ++i;
                continue;
            }
            size_t end = i + 1;
            while (end < rows.size() && !ends_group(rows[end - 1], rows[end]))
                ++end;
            if (end - i >= spec_.min_rows)
                align(rows.data() + i, end - i);
            i = end;
        }
        return std::move(out_);
    }

private:
    // The columns a comment after a delimiter, or the next declarator, stands
    // right of it: the delimiter and a blank.
    static constexpr int past_delimiter = 2;

    bool ends_group(const AlignRow& above, const AlignRow& row) const {
        const int between = row.before | (row.indent != above.indent ? BreakIndent : 0);
        return row.yields || row.scope != above.scope || (between & spec_.ends_at) != 0;
    }

    int snapped(int width) const { return snap_to_grid(width, spec_.grid); }

    // Where the row's first field starts, past the group's indent.
    int lead(const AlignRow& row) const { return row.indent - indent_ + row.lead; }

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

    // Does row `i` of the group widen field `k`?
    bool widens(size_t i, size_t k) const { return k == 0 || !pushed_[i]; }

    // Field `k` as the group shares it: the minimum and the widest row's.
    AlignField collect(const AlignRow* rows, size_t n, size_t k, bool closed) const {
        AlignField field(min_width(k, closed), spec_.cells[k].adaptive);
        for (size_t i = 0; i < n; ++i) {
            if (rows[i].cells[k].span > 1 || !widens(i, k))
                continue;
            field.add(with_lead(rows[i], k, std::max(field.min_width, need(rows[i], k, closed))));
        }
        return field;
    }
    int with_lead(const AlignRow& row, size_t k, int width) const {
        return k == 0 && spec_.lead == RowLead::Counts ? lead(row) + width : width;
    }

    void measure(const AlignRow* rows, size_t n) {
        const size_t cells = spec_.cells.size();
        room_.assign(cells, 0);
        for (size_t k = 0; k < cells; ++k) {
            const CellSpec& cell = spec_.cells[k];
            if (cell.room == GapRoom::Own)
                continue;
            if (cell.room == GapRoom::Filled)
                room_[k] = cell.gap;
            for (size_t i = 0; i < n; ++i)
                if (rows[i].cells[k].anchor != npos && widens(i, k))
                    room_[k] = std::max(room_[k], blank(rows[i], k));
        }
        open_.clear();
        closed_.clear();
        for (size_t k = 0; k < cells; ++k) {
            open_.push_back(collect(rows, n, k, false));
            closed_.push_back(collect(rows, n, k, true));
        }
        stretch_ = 0;
        if (spec_.stretch == no_cell || spec_.cells[spec_.stretch].adaptive)
            return;
        for (size_t i = 0; i < n; ++i)
            for (size_t k = 0; k < cells; ++k) {
                const size_t span = rows[i].cells[k].span;
                if (span <= 1)
                    continue;
                int more = need(rows[i], k, false);
                for (size_t s = k; s < std::min(cells, k + span); ++s)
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
    int on_end_grid(int width, const CellSpec& cell) const {
        return width > 0 && spec_.grid > 0 ? snapped(width + cell.end_room) - 1 : width;
    }

    int width(const AlignRow& row, size_t k, bool closed) const {
        const CellSpec& cell = spec_.cells[k];
        if (!cell.adaptive || spec_.fixed_sections)
            return shared(k, closed) + (k == spec_.stretch ? stretch_ : 0);
        const AlignField& field = (closed ? closed_ : open_)[k];
        const int own = with_lead(row, k, field.width(need(row, k, closed)));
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

    // Calls `put(k, column, preferred)` for the row's anchors, in order: the
    // column, and where it would stand did the row's text not reach past it.
    // Returns where the last one stands.
    template <class Put>
    int place(const AlignRow& row, Put put) const {
        const bool shifts = spec_.lead == RowLead::Shifts;
        const int origin = indent_ + (shifts ? lead(row) : 0);
        int column = 0;                     // after the cells so far
        int text = shifts ? 0 : lead(row);  // the end of the row's text so far
        for (size_t k = 0; k < spec_.cells.size(); ++k) {
            const RowCell& cell = row.cells[k];
            column += width(row, k, closes_up(row, k));
            text += cell.width + cell.rest;
            const bool last = k + 1 == spec_.cells.size();
            if (cell.anchor == npos && !(last && row.trailing != npos))
                continue;
            int reach = text + cell.gap;
            if (spec_.fixed_sections && spec_.cells[k].snap == GridSnap::Own)
                reach = snapped(reach);
            text = std::max(column, reach);
            put(k, origin + text, origin + column);
        }
        return origin + text;
    }

    void align(const AlignRow* rows, size_t n) {
        indent_ = rows[0].indent;
        pushed_.assign(n, 0);
        measure(rows, n);
        if (spec_.pushed_off != no_cell) {
            bool any = false;
            for (size_t i = 0; i < n; ++i)
                place(rows[i], [&](size_t k, int column, int preferred) {
                    if (k == spec_.pushed_off && column > preferred)
                        pushed_[i] = any = true;
                });
            if (any)
                measure(rows, n);
        }
        for (size_t i = 0; i < n; ++i)
            write(rows[i]);
    }

    void write(const AlignRow& row) {
        const int end = place(row, [&](size_t k, int column, int) {
            if (row.cells[k].anchor != npos)
                out_.push_back({row.cells[k].anchor, column});
            else
                out_.push_back({row.trailing, column + past_delimiter});
        });
        if (row.tail.empty() || spec_.tail == no_cell)
            return;
        // The later declarators follow the delimiter before them: a name
        // field as wide as the first's, and the minimums after it.
        int step = shared(spec_.tail, false);
        for (size_t k = spec_.tail + 1; k < spec_.cells.size(); ++k)
            step += snapped(spec_.cells[k].min_width);
        int name = end + past_delimiter;
        for (const RowTail& t : row.tail) {
            const int delimiter = name + std::max(step, t.width);
            if (t.name != npos) {
                out_.push_back({t.name, name});
                out_.push_back({t.delimiter, delimiter});
            }
            name = delimiter + past_delimiter;
        }
    }

    AlignerSpec spec_;
    std::vector<AlignedColumn> out_;
    // Of the group being aligned: the first row's indent, which its columns
    // are measured from, the blank its fields leave room for (GapRoom), the
    // rows pushed off the columns, and each field's width: `open_` where an
    // anchor or a filled cell follows, `closed_` where closes_up() says so.
    int indent_{0};
    std::vector<int> room_;
    std::vector<char> pushed_;
    std::vector<AlignField> open_;
    std::vector<AlignField> closed_;
    int stretch_{0};
};

} // namespace svfmt
