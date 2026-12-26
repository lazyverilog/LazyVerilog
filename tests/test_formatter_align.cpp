// The alignment engine (src/features/formatter_align.hpp) on hand-made rows:
// widths and anchors in, columns out, no token read.

#include <catch2/catch_test_macros.hpp>

#include "features/formatter_align.hpp"

#include <map>
#include <vector>

namespace {

using namespace svfmt;

// Anchors of row `r` are named 10 * r + cell.
size_t at(size_t row, size_t cell) { return 10 * row + cell; }

// A row whose fields are `widths`, each followed by its anchor; `gap` is the
// blank before the first.
AlignRow row(size_t r, const std::vector<int>& widths, int gap = 0) {
    AlignRow out;
    for (size_t k = 0; k < widths.size(); ++k) {
        RowCell cell;
        cell.width = widths[k];
        cell.anchor = at(r, k);
        cell.gap = k == 0 ? gap : 0;
        out.cells.push_back(cell);
    }
    return out;
}

std::map<size_t, int> columns(const AlignerSpec& spec, const std::vector<AlignRow>& rows) {
    std::map<size_t, int> out;
    for (const AlignedColumn& c : AlignEngine(spec).run(rows))
        CHECK(out.emplace(c.token, c.column).second); // one writer a column
    return out;
}
using Columns = std::map<size_t, int>;

CellSpec cell(int min_width, int gap, bool adaptive = false) {
    CellSpec out;
    out.min_width = min_width;
    out.gap = gap;
    out.adaptive = adaptive;
    return out;
}

// `name` | `= value` | `,`, as an enum's members.
AlignerSpec enum_like(bool adaptive) {
    AlignerSpec spec;
    spec.cells = {cell(1, 1, adaptive), cell(0, 0, adaptive)};
    spec.cells[0].room = GapRoom::Filled;
    return spec;
}

// type | dimension | name | `= init` | `;`, as declarations.
AlignerSpec declaration_like(bool adaptive) {
    AlignerSpec spec;
    spec.cells = {cell(0, 1, adaptive), cell(0, 1, adaptive), cell(0, 0, adaptive), cell(0, 0, adaptive)};
    spec.cells[2].room = GapRoom::Group;
    spec.fixed_sections = true;
    return spec;
}

} // namespace

TEST_CASE("align engine: the widest field, and an adaptive row's own", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 1)};
    std::vector<AlignRow> rows = {row(0, {3}), row(1, {7}), row(2, {5})};
    for (AlignRow& r : rows)
        r.indent = 4;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 12}, {at(1, 0), 12}, {at(2, 0), 12}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 8}, {at(1, 0), 12}, {at(2, 0), 10}});
}

TEST_CASE("align engine: the minimum counts the blank, and 0 is none", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(6, 1)};
    const std::vector<AlignRow> rows = {row(0, {3}), row(1, {4})};
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 6}, {at(1, 0), 6}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 6}, {at(1, 0), 6}});
    CHECK(columns(spec, {row(0, {9})}) == Columns{{at(0, 0), 10}});
    spec.cells[0].min_width = 0;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 4}, {at(1, 0), 5}});
}

TEST_CASE("align engine: a delimiter has no blank before it", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 0)};
    CHECK(columns(spec, {row(0, {3}), row(1, {7})}) == Columns{{at(0, 0), 7}, {at(1, 0), 7}});
    // Only the one it cannot do without: `\bus+1 ;`.
    std::vector<AlignRow> rows = {row(0, {3}), row(1, {7})};
    rows[1].cells[0].gap = 1;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 8}, {at(1, 0), 8}});
}

TEST_CASE("align engine: a delimiter and the value before it", "[formatter][align-engine]") {
    // `A`, `BBBB = 1`: the `,` of a row with no value stands after the value
    // column.
    AlignRow bare = row(0, {1, 0});
    bare.cells[0].anchor = npos;
    const AlignRow valued = row(1, {4, 3});
    CHECK(columns(enum_like(false), {bare, valued}) == Columns{{at(0, 1), 8}, {at(1, 0), 5}, {at(1, 1), 8}});
    // Adaptive, and with no value in the group, it follows the name.
    CHECK(columns(enum_like(true), {bare, valued}) == Columns{{at(0, 1), 1}, {at(1, 0), 5}, {at(1, 1), 8}});
    AlignRow other = row(1, {4, 0});
    other.cells[0].anchor = npos;
    CHECK(columns(enum_like(false), {bare, other}) == Columns{{at(0, 1), 4}, {at(1, 1), 4}});
    // A value broken over lines has no width, and no `,` on this line.
    AlignRow broken = row(1, {4, 30});
    broken.cells[1].anchor = npos;
    broken.cells[1].counted = false;
    CHECK(columns(enum_like(false), {bare, broken}) == Columns{{at(0, 1), 4}, {at(1, 0), 5}});
    // Its minimum is the name's then, without the blank; with a value column
    // the blank stays, though no row has an `=`.
    AlignerSpec least = enum_like(false);
    least.cells[0].min_width = 6;
    CHECK(columns(least, {bare, other}) == Columns{{at(0, 1), 5}, {at(1, 1), 5}});
    least = enum_like(false);
    least.cells[1].min_width = 3;
    CHECK(columns(least, {bare, other}) == Columns{{at(0, 1), 8}, {at(1, 1), 8}});
}

TEST_CASE("align engine: which rows leave room for a blank", "[formatter][align-engine]") {
    // `abcd` / `ab [3]`: only the row with a dimension needs the blank.
    AlignerSpec spec;
    spec.cells = {cell(0, 1), cell(0, 0)};
    AlignRow bare = row(0, {4, 0});
    bare.cells[0].anchor = npos;
    const std::vector<AlignRow> rows = {bare, row(1, {2, 3})};
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 7}, {at(1, 0), 4}, {at(1, 1), 7}});
    spec.cells[0].room = GapRoom::Group;
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 8}, {at(1, 0), 5}, {at(1, 1), 8}});
}

TEST_CASE("align engine: fixed sections", "[formatter][align-engine]") {
    // logic       a    ;      a row with no dimension leaves its width.
    // my_t  [3:0] bb   ;
    // bit         c = 1;
    AlignRow a = row(0, {5, 0, 1, 0});
    a.cells[0].anchor = a.cells[2].anchor = npos;
    AlignRow b = row(1, {4, 5, 2, 0});
    b.cells[2].anchor = npos;
    AlignRow c = row(2, {3, 0, 1, 3});
    c.cells[0].anchor = npos;
    c.cells[2].gap = 1;
    CHECK(columns(declaration_like(false), {a, b, c}) ==
          Columns{{at(0, 1), 12}, {at(0, 3), 18}, {at(1, 0), 6}, {at(1, 1), 12}, {at(1, 3), 18},
                  {at(2, 1), 12}, {at(2, 2), 15}, {at(2, 3), 18}});
}

TEST_CASE("align engine: an adaptive row's columns", "[formatter][align-engine]") {
    // Fixed sections stand at the minimums: a field past its own moves only
    // the columns it runs into.
    AlignerSpec spec;
    spec.cells = {cell(6, 1, true), cell(6, 0, true)};
    spec.fixed_sections = true;
    CHECK(columns(spec, {row(0, {8, 2}, 1)}) == Columns{{at(0, 0), 9}, {at(0, 1), 12}});
    // Else each field takes its width from where the one before it ended.
    spec.fixed_sections = false;
    CHECK(columns(spec, {row(0, {8, 2})}) == Columns{{at(0, 0), 9}, {at(0, 1), 15}});
}

TEST_CASE("align engine: the grid", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.grid = 4;
    spec.cells = {cell(0, 1)};
    CHECK(columns(spec, {row(0, {5}), row(1, {2})}) == Columns{{at(0, 0), 8}, {at(1, 0), 8}});
    // Adaptive: only GridSnap::Own puts a row's own column on it.
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, {row(0, {5})}) == Columns{{at(0, 0), 6}});
    spec.cells[0].snap = GridSnap::Own;
    CHECK(columns(spec, {row(0, {5})}) == Columns{{at(0, 0), 8}});
    // Minimum: a shared width stays off it.
    spec.cells = {cell(3, 0)};
    spec.cells[0].snap = GridSnap::Minimum;
    CHECK(columns(spec, {row(0, {5})}) == Columns{{at(0, 0), 5}});
    CHECK(columns(spec, {row(0, {2})}) == Columns{{at(0, 0), 4}});
    // End: the column after the delimiter is on it.
    spec.cells[0].snap = GridSnap::End;
    spec.cells[0].end_room = 2;
    CHECK(columns(spec, {row(0, {5})}) == Columns{{at(0, 0), 7}});
    CHECK(columns(spec, {row(0, {7})}) == Columns{{at(0, 0), 11}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, {row(0, {5}), row(1, {7})}) == Columns{{at(0, 0), 7}, {at(1, 0), 11}});
    // An adaptive row's minimum is on the grid whatever its own column is, and
    // so is a column a fixed section's text pushes.
    spec.cells = {cell(5, 1, true)};
    CHECK(columns(spec, {row(0, {3}), row(1, {8})}) == Columns{{at(0, 0), 8}, {at(1, 0), 9}});
    spec.cells = {cell(4, 1, true)};
    spec.cells[0].snap = GridSnap::Own;
    spec.fixed_sections = true;
    CHECK(columns(spec, {row(0, {6})}) == Columns{{at(0, 0), 8}});
    // A delimiter right after its row's text is not.
    spec = enum_like(true);
    spec.grid = 4;
    spec.cells[0].snap = GridSnap::Own;
    AlignRow bare = row(0, {5, 0});
    bare.cells[0].anchor = npos;
    CHECK(columns(spec, {bare}) == Columns{{at(0, 1), 5}});
}

TEST_CASE("align engine: the text before the first field", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(3, 1)};
    std::vector<AlignRow> rows = {row(0, {4}, 1), row(1, {1}, 1)};
    rows[1].lead = 7;
    // Counts: `assign y` widens the column; the minimum is the field's.
    spec.lead = RowLead::Counts;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 10}, {at(1, 0), 10}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 10}});
    spec.cells[0].adaptive = false;
    // Shifts: it moves its own row.
    spec.lead = RowLead::Shifts;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 12}});
    // Pushes: it moves only what it runs into.
    spec.lead = RowLead::Pushes;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 9}});
    // Past the columns the row's own blank stands, not the columns' gap.
    rows[1].cells[0].gap = 0;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 8}});
    rows[1].lead = 2;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 5}});
    // It is no part of a later field.
    spec.cells = {cell(0, 1), cell(0, 0)};
    spec.lead = RowLead::Counts;
    rows = {row(0, {4, 2}), row(1, {1, 2})};
    rows[1].lead = 3;
    rows[1].indent = 2;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 7}, {at(0, 1), 9}, {at(1, 0), 7}, {at(1, 1), 9}});
    // The columns are the first row's: what a row is indented more leads it.
    spec.lead = RowLead::Shifts;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 10}, {at(1, 1), 12}});
}

TEST_CASE("align engine: a row pushed off the columns widens the first field only", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 1), cell(0, 0)};
    spec.pushed_off = 0;
    std::vector<AlignRow> rows = {row(0, {4, 2}), row(1, {4, 9}, 1)};
    rows[1].lead = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 11}, {at(1, 1), 20}});
    spec.pushed_off = no_cell;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 14}, {at(1, 0), 11}, {at(1, 1), 20}});
    // Nor do the others leave room for its blanks.
    spec.pushed_off = 0;
    spec.cells = {cell(0, 1), cell(0, 0), cell(0, 0)};
    spec.cells[1].room = GapRoom::Group;
    rows = {row(0, {4, 2, 0}), row(1, {4, 9, 3}, 1)};
    rows[0].cells[1].anchor = npos;
    rows[1].cells[1].gap = 1;
    rows[1].lead = 6;
    CHECK(columns(spec, rows) ==
          Columns{{at(0, 0), 5}, {at(0, 2), 7}, {at(1, 0), 11}, {at(1, 1), 21}, {at(1, 2), 24}});
    // Its first field counts.
    spec.cells = {cell(0, 1), cell(0, 0)};
    spec.pushed_off = 0;
    rows = {row(0, {4, 2}), row(1, {9, 9}, 1)};
    rows[1].lead = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 10}, {at(0, 1), 12}, {at(1, 0), 16}, {at(1, 1), 25}});
    // A row pushed past another anchor only is on the columns.
    spec.cells = {cell(0, 1), cell(8, 1), cell(0, 0)};
    spec.fixed_sections = true;
    spec.pushed_off = 1;
    rows = {row(0, {4, 2, 2}), row(1, {4, 2, 9}, 1)};
    rows[1].lead = 3;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 13}, {at(0, 2), 22},
                                         {at(1, 0), 8}, {at(1, 1), 13}, {at(1, 2), 22}});
}

TEST_CASE("align engine: text that widens no column still moves the next one", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 0)};
    std::vector<AlignRow> rows = {row(0, {4}), row(1, {3})};
    rows[1].cells[0].rest = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 4}, {at(1, 0), 9}});
}

TEST_CASE("align engine: a field over several sections", "[formatter][align-engine]") {
    // `input logic a` / `my_bus.master b`: the second section takes the rest.
    AlignerSpec spec;
    spec.cells = {cell(0, 1), cell(0, 1)};
    spec.stretch = 1;
    AlignRow port = row(1, {13, 0});
    port.cells[0].anchor = npos;
    port.cells[0].span = 2;
    CHECK(columns(spec, {row(0, {5, 5}), port}) == Columns{{at(0, 0), 6}, {at(0, 1), 14}, {at(1, 1), 14}});
    port.cells[0].width = 4;
    CHECK(columns(spec, {row(0, {5, 5}), port}) == Columns{{at(0, 0), 6}, {at(0, 1), 12}, {at(1, 1), 12}});
    // On the grid, what it needs more is too.
    port.cells[0].width = 18;
    spec.grid = 4;
    CHECK(columns(spec, {row(0, {5, 5}), port}) == Columns{{at(0, 0), 8}, {at(0, 1), 20}, {at(1, 1), 20}});
    // An adaptive section takes nothing: the field moves its own row.
    spec.grid = 0;
    spec.fixed_sections = true;
    spec.cells = {cell(6, 1, true), cell(6, 1, true)};
    port.cells[0].width = 13;
    port.cells[1].gap = 1;
    CHECK(columns(spec, {row(0, {3, 3}), port}) == Columns{{at(0, 0), 6}, {at(0, 1), 12}, {at(1, 1), 14}});
}

TEST_CASE("align engine: later declarators and a last element's comment", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 0)};
    spec.tail = 0;
    AlignRow names = row(1, {2});
    names.tail = {{100, 101, 3}, {102, 103, 6}};
    // `abcd,` / `ab  , cde , fghijk;`
    CHECK(columns(spec, {row(0, {4}), names}) ==
          Columns{{at(0, 0), 4}, {at(1, 0), 4}, {100, 6}, {101, 10}, {102, 12}, {103, 18}});
    // The last element has no `,`: its comment stands where it would after one.
    AlignRow last = row(1, {2});
    last.cells[0].anchor = npos;
    last.trailing = 200;
    CHECK(columns(spec, {row(0, {4}), last}) == Columns{{at(0, 0), 4}, {200, 6}});
    // A declarator with no name leaves its place empty.
    names.tail = {{npos, 101, 0}, {102, 103, 6}};
    CHECK(columns(spec, {row(0, {4}), names}) == Columns{{at(0, 0), 4}, {at(1, 0), 4}, {102, 12}, {103, 18}});
    // The minimums after the name are on the grid.
    spec.cells = {cell(0, 0), cell(3, 0)};
    spec.grid = 4;
    names = row(0, {2, 0});
    names.cells[0].anchor = npos;
    names.tail = {{100, 101, 1}};
    CHECK(columns(spec, {names}) == Columns{{at(0, 1), 8}, {100, 10}, {101, 18}});
}

TEST_CASE("align engine: groups", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 0)};
    const std::vector<AlignRow> rows = {row(0, {2}), row(1, {6}), row(2, {3})};
    const Columns one = {{at(0, 0), 6}, {at(1, 0), 6}, {at(2, 0), 6}};
    const Columns two = {{at(0, 0), 2}, {at(1, 0), 6}, {at(2, 0), 6}};
    CHECK(columns(spec, rows) == one);
    // What stands between two rows ends a group when the aligner says so.
    std::vector<AlignRow> split = rows;
    split[1].before = BreakComment;
    CHECK(columns(spec, split) == one);
    spec.ends_at = BreakComment;
    CHECK(columns(spec, split) == two);
    split[1].before = BreakDirective;
    CHECK(columns(spec, split) == one);
    // So does an indent of their own; another list always.
    spec.ends_at = BreakIndent;
    split = rows;
    split[0].indent = 1;
    CHECK(columns(spec, split) == Columns{{at(0, 0), 3}, {at(1, 0), 6}, {at(2, 0), 6}});
    // Else the rows still share a column, measured from the first's.
    spec.ends_at = 0;
    CHECK(columns(spec, split) == Columns{{at(0, 0), 7}, {at(1, 0), 7}, {at(2, 0), 7}});
    split = rows;
    split[0].scope = 7;
    CHECK(columns(spec, split) == two);
    // A row that gives way takes no column, and splits its group.
    split = rows;
    split[1].yields = true;
    CHECK(columns(spec, split) == Columns{{at(0, 0), 2}, {at(2, 0), 3}});
    // A group smaller than min_rows is left as it is spaced.
    spec.min_rows = 2;
    CHECK(columns(spec, split).empty());
}
