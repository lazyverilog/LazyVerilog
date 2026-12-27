// The alignment engine (src/features/formatter_align.hpp) on hand-made rows:
// widths and anchors in, columns out, no token read.

#include <catch2/catch_test_macros.hpp>

#include "features/formatter_align.hpp"
#include "scaling.hpp"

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
    spec.cells = {cell(1, 0, adaptive), cell(0, 0, adaptive)};
    return spec;
}

// type | dimension | name | `= init` | `;`, as declarations.
AlignerSpec declaration_like(bool adaptive) {
    AlignerSpec spec;
    spec.cells = {cell(0, 1, adaptive), cell(0, 1, adaptive), cell(0, 0, adaptive), cell(0, 0, adaptive)};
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
    for (AlignRow& r : rows)
        r.cells[0].gap = 1;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 8}, {at(1, 0), 12}, {at(2, 0), 10}});
}

TEST_CASE("align engine: the minimum counts the blank, and 0 is none", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(6, 1)};
    const std::vector<AlignRow> rows = {row(0, {3}, 1), row(1, {4}, 1)};
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 6}, {at(1, 0), 6}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 6}, {at(1, 0), 6}});
    CHECK(columns(spec, {row(0, {9}, 1)}) == Columns{{at(0, 0), 10}});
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
    const AlignRow valued = row(1, {4, 3}, 1);
    CHECK(columns(enum_like(false), {bare, valued}) == Columns{{at(0, 1), 8}, {at(1, 0), 5}, {at(1, 1), 8}});
    // Adaptive, and with no value in the group, it follows the name.
    CHECK(columns(enum_like(true), {bare, valued}) == Columns{{at(0, 1), 1}, {at(1, 0), 5}, {at(1, 1), 8}});
    AlignRow other = row(1, {4, 0});
    other.cells[0].anchor = npos;
    CHECK(columns(enum_like(false), {bare, other}) == Columns{{at(0, 1), 4}, {at(1, 1), 4}});
    // A value broken over lines has no width, and no `,` on this line.
    AlignRow broken = row(1, {4, 30}, 1);
    broken.cells[1].anchor = npos;
    broken.cells[1].counted = false;
    CHECK(columns(enum_like(false), {bare, broken}) == Columns{{at(0, 1), 5}, {at(1, 0), 5}});
}

TEST_CASE("align engine: every row leaves room for the group's blank", "[formatter][align-engine]") {
    // `abcd` / `ab [3]`: the row without a dimension does, too.
    AlignerSpec spec;
    spec.cells = {cell(0, 0), cell(0, 0)};
    AlignRow bare = row(0, {4, 0});
    bare.cells[0].anchor = npos;
    const std::vector<AlignRow> rows = {bare, row(1, {2, 3}, 1)};
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 8}, {at(1, 0), 5}, {at(1, 1), 8}});
    // It comes on top of a minimum for the text, on an adaptive row where that
    // has the anchor; with a blank of the spec's on every row.
    spec.cells[0].min_text = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 10}, {at(1, 0), 7}, {at(1, 1), 10}});
    CHECK(columns(spec, {bare}) == Columns{{at(0, 1), 6}});
    spec.cells[0].adaptive = spec.cells[1].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 6}, {at(1, 0), 7}, {at(1, 1), 10}});
    spec.cells[0].gap = 1;
    CHECK(columns(spec, rows) == Columns{{at(0, 1), 7}, {at(1, 0), 7}, {at(1, 1), 10}});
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
    // They stand at the minimums: a field past its own moves only the columns
    // it runs into, in every aligner.
    AlignerSpec spec;
    spec.cells = {cell(6, 1, true), cell(6, 0, true)};
    CHECK(columns(spec, {row(0, {8, 2}, 1)}) == Columns{{at(0, 0), 9}, {at(0, 1), 12}});
}

TEST_CASE("align engine: the grid", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.grid = 4;
    spec.cells = {cell(0, 1)};
    CHECK(columns(spec, {row(0, {5}), row(1, {2})}) == Columns{{at(0, 0), 8}, {at(1, 0), 8}});
    // So is one a minimum or the row's own text sets, and a row's alone.
    spec.cells = {cell(5, 1, true)};
    CHECK(columns(spec, {row(0, {3}, 1), row(1, {8}, 1)}) == Columns{{at(0, 0), 8}, {at(1, 0), 12}});
    CHECK(columns(spec, {row(0, {8}, 1)}) == Columns{{at(0, 0), 12}});
    // Text that ends on it has its delimiter there.
    spec.cells = {cell(0, 0, true)};
    CHECK(columns(spec, {row(0, {4}), row(1, {5})}) == Columns{{at(0, 0), 4}, {at(1, 0), 8}});
    // Past a column the next one is on it again.
    spec.cells = {cell(0, 1, true), cell(0, 0, true)};
    CHECK(columns(spec, {row(0, {5, 2}, 1)}) == Columns{{at(0, 0), 8}, {at(0, 1), 12}});
    // It counts from the left margin, also under an indent off it.  The
    // minimum counts from the indent, and the texts from where they stand.
    spec.cells = {cell(5, 1), cell(0, 0)};
    std::vector<AlignRow> hanging = {row(0, {1, 3}, 1), row(1, {2, 1}, 1)};
    for (AlignRow& r : hanging)
        r.indent = 6;
    CHECK(columns(spec, hanging) == Columns{{at(0, 0), 12}, {at(0, 1), 16}, {at(1, 0), 12}, {at(1, 1), 16}});
    spec.cells[0].min_width = 7;
    CHECK(columns(spec, hanging) == Columns{{at(0, 0), 16}, {at(0, 1), 20}, {at(1, 0), 16}, {at(1, 1), 20}});
    spec.cells = {cell(0, 1, true), cell(0, 0, true)};
    // Whatever stands before the row, too.
    AlignRow led = row(0, {2, 1}, 1);
    led.lead = 3;
    CHECK(columns(spec, {led}) == Columns{{at(0, 0), 8}, {at(0, 1), 12}});
}

TEST_CASE("align engine: the text before the first field", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(3, 1)};
    // `assign y` widens the column; the minimum is the field's.
    std::vector<AlignRow> rows = {row(0, {4}, 1), row(1, {1}, 1)};
    rows[1].cells[0].prefix = 7;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 10}, {at(1, 0), 10}});
    spec.cells[0].adaptive = true;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 10}});
    spec.cells[0].adaptive = false;
    // What is no part of the row moves only what it runs into.
    rows[1].cells[0].prefix = 0;
    rows[1].lead = 7;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 9}});
    // The columns start after the shortest one of the group.
    rows[0].lead = 5;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 10}, {at(1, 0), 10}});
    // The minimum counts from the indent, and so does the grid.
    spec.cells[0].min_width = 12;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 12}, {at(1, 0), 12}});
    spec.cells[0].min_width = 3;
    spec.grid = 4;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 12}, {at(1, 0), 12}});
    spec.grid = 0;
    rows[0].lead = 0;
    // Past the columns the row's own blank stands, not the columns' gap.
    rows[1].cells[0].gap = 0;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 8}});
    rows[1].lead = 2;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(1, 0), 5}});
    // The columns are the first row's: what a row is indented more leads it.
    spec.cells = {cell(0, 1), cell(0, 0)};
    rows = {row(0, {4, 2}), row(1, {1, 2})};
    rows[1].lead = 1;
    rows[1].indent = 2;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 5}, {at(1, 1), 7}});
}

TEST_CASE("align engine: a field that starts right of its column widens nothing", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 1), cell(0, 0)};
    std::vector<AlignRow> rows = {row(0, {4, 2}), row(1, {4, 9}, 1)};
    rows[1].lead = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 11}, {at(1, 1), 20}});
    // Nor do the others leave room for its blanks.
    spec.cells = {cell(0, 1), cell(0, 0), cell(0, 0)};
    rows = {row(0, {4, 2, 0}), row(1, {4, 9, 3}, 1)};
    rows[0].cells[1].anchor = npos;
    rows[1].cells[1].gap = 1;
    rows[1].lead = 6;
    CHECK(columns(spec, rows) ==
          Columns{{at(0, 0), 5}, {at(0, 2), 7}, {at(1, 0), 11}, {at(1, 1), 21}, {at(1, 2), 24}});
    // Nor does its first field.
    spec.cells = {cell(0, 1), cell(0, 0)};
    rows = {row(0, {4, 2}), row(1, {9, 9}, 1)};
    rows[1].lead = 6;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 16}, {at(1, 1), 25}});
    // A field after a column the row is back on counts.
    spec.cells = {cell(0, 1), cell(8, 1), cell(0, 0)};
    rows = {row(0, {4, 2, 2}), row(1, {4, 2, 9}, 1)};
    rows[1].lead = 3;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 13}, {at(0, 2), 22},
                                         {at(1, 0), 8}, {at(1, 1), 13}, {at(1, 2), 22}});
    // The second row's wide field would hold the third on the next column, but
    // it widens nothing itself.
    spec.cells = {cell(0, 1), cell(0, 1), cell(0, 0)};
    rows = {row(0, {4, 1, 1}), row(1, {4, 20, 1}, 1), row(2, {4, 0, 9})};
    rows[1].lead = 2;
    rows[2].lead = 6;
    rows[2].cells[0].anchor = npos;
    CHECK(columns(spec, rows)[at(0, 2)] == 8);
    // Where only the last line of a comment stands on the row, the field is as
    // wide as without it.
    spec.cells = {cell(0, 1), cell(0, 0)};
    rows = {row(0, {4, 2}), row(1, {3, 9}, 1)};
    rows[1].cells[0].ends = 20;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 7}, {at(1, 0), 21}, {at(1, 1), 30}});
    rows[1].cells[0].ends = 1;
    CHECK(columns(spec, rows) == Columns{{at(0, 0), 5}, {at(0, 1), 14}, {at(1, 0), 5}, {at(1, 1), 14}});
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
    spec.cells = {cell(6, 1, true), cell(6, 1, true)};
    port.cells[0].width = 13;
    port.cells[1].gap = 1;
    CHECK(columns(spec, {row(0, {3, 3}), port}) == Columns{{at(0, 0), 6}, {at(0, 1), 12}, {at(1, 1), 14}});
    // Nor is it as wide as a section the rows share, only as its minimum.
    spec.cells = {cell(2, 1), cell(0, 0, true)};
    port.cells[0].width = 1;
    port.cells[1].gap = 0;
    CHECK(columns(spec, {row(0, {5, 3}), port}) == Columns{{at(0, 0), 6}, {at(0, 1), 9}, {at(1, 1), 2}});
}

TEST_CASE("align engine: a last element's comment", "[formatter][align-engine]") {
    AlignerSpec spec;
    spec.cells = {cell(0, 0)};
    // The last element has no `,`: its comment stands where it would after one.
    AlignRow last = row(1, {2});
    last.cells[0].anchor = npos;
    last.trailing = 200;
    CHECK(columns(spec, {row(0, {4}), last}) == Columns{{at(0, 0), 4}, {200, 6}});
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
}

namespace {

// The anchor of row `r` below; the token before it starts the line.
size_t anchor(size_t r) { return at(r, 1); }

// Rows of one field, its anchor, and text after it: `aa =1234`.
struct Limited {
    std::vector<AlignRow> rows;
    std::vector<int> stands;
    void add(int field, int rest, int indent = 0) {
        const size_t r = rows.size();
        rows.push_back(row(r, {field}));
        rows[r].cells[0].anchor = anchor(r);
        rows[r].indent = indent;
        stands.resize(at(r + 1, 0), 0);
        stands[anchor(r)] = indent + field;
        rows[r].lines = {{.first = at(r, 0), .last = anchor(r), .width = indent + field + rest}};
    }
    Columns run(int limit) const {
        AlignerSpec spec;
        spec.cells = {cell(0, 0)};
        Columns out;
        for (const AlignedColumn& c : AlignEngine(spec, limit, stands).run(rows))
            CHECK(out.emplace(c.token, c.column).second);
        return out;
    }
};

} // namespace

TEST_CASE("align engine: a row past the limit leaves its group", "[formatter][align-engine]") {
    Limited t;
    for (const auto& [field, rest] : std::vector<std::pair<int, int>>{{2, 5}, {6, 1}, {3, 9}, {4, 2}})
        t.add(field, rest);
    // The third ends at 15 and splits the group.
    CHECK(t.run(15) == Columns{{anchor(0), 6}, {anchor(1), 6}, {anchor(2), 6}, {anchor(3), 6}});
    CHECK(t.run(14) == Columns{{anchor(0), 6}, {anchor(1), 6}, {anchor(3), 4}});
    // The first ends at 11: with it gone the second is alone.
    CHECK(t.run(10) == Columns{{anchor(1), 6}, {anchor(3), 4}});
    // A line past the limit unpadded holds no column, whatever its group does.
    CHECK(t.run(6) == Columns{{anchor(3), 4}});
    CHECK(t.run(5).empty());

    // Of the lines past it the widest unpadded one leaves, the first of
    // equals; the others may fit without it.
    Limited equal;
    equal.add(8, 3);
    equal.add(2, 9);
    equal.add(2, 9);
    CHECK(equal.run(11) == Columns{{anchor(0), 8}, {anchor(2), 2}});

    // The columns count from the first row's indent.  With it gone they move
    // right, and a line that fitted does no longer.
    Limited deeper;
    deeper.add(2, 12);
    deeper.add(6, 1, 4);
    deeper.add(2, 5);
    CHECK(deeper.run(13) == Columns{{anchor(1), 10}});
}

TEST_CASE("align engine: a row that fits in no group leaves first", "[formatter][align-engine]") {
    // `aa  bbbbbb;` / `aaaaa b;` -- the field before `b` is 4 wide at least,
    // and the first row does not fit behind that.  The second is the widest
    // of those past the limit, but only for the first one's `bbbbbb`.
    AlignerSpec spec;
    spec.cells = {cell(4, 0), cell(0, 0)};
    std::vector<AlignRow> rows = {row(1, {2, 6}, 1), row(2, {8, 1}, 1)};
    std::vector<int> stands(at(3, 0), 0);
    const int widths[] = {10, 11};
    for (size_t r : {0, 1}) {
        const size_t name = at(r + 1, 0), end = at(r + 1, 1);
        stands[name] = rows[r].cells[0].width + 1;
        stands[end] = widths[r] - 1;
        rows[r].lines = {{.first = name - 1, .last = end, .width = widths[r]}};
    }
    const auto run = [&](int limit) {
        Columns out;
        for (const AlignedColumn& c : AlignEngine(spec, limit, stands).run(rows))
            CHECK(out.emplace(c.token, c.column).second);
        return out;
    };
    CHECK(run(16) == Columns{{at(1, 0), 9}, {at(1, 1), 15}, {at(2, 0), 9}, {at(2, 1), 15}});
    // The widest leaves where the other fits alone.
    CHECK(run(11) == Columns{{at(1, 0), 4}, {at(1, 1), 10}});
    // Where it does not, it leaves, and the widest stays.
    spec.cells[0].min_width = 6;
    CHECK(run(11) == Columns{{at(2, 0), 9}, {at(2, 1), 10}});
}

TEST_CASE("align engine: the columns start later once the row at the indent has left", "[formatter][align-engine]") {
    // The others all have text before them.  Beside the first they widen
    // nothing; without it they have columns of their own.
    Limited t;
    t.add(4, 12);
    t.add(2, 1, 5);
    t.add(6, 1, 5);
    for (size_t r : {1, 2}) {
        t.rows[r].indent = 0;
        t.rows[r].lead = 5;
    }
    CHECK(t.run(20) == Columns{{anchor(0), 4}, {anchor(1), 7}, {anchor(2), 11}});
    CHECK(t.run(15) == Columns{{anchor(1), 11}, {anchor(2), 11}});
    // Where they start later, a line that fitted may not any more.
    CHECK(t.run(11) == Columns{{anchor(1), 7}});
}

TEST_CASE("align engine: a line that moves with a row counts for it", "[formatter][align-engine]") {
    // `a =f(b,` / `     c)` -- the second line stands under the `(`.
    Limited t;
    t.add(6, 1);
    t.add(2, 5);
    const size_t open = anchor(1) + 1;
    t.rows[1].lines[0].last = open;
    t.rows[1].lines.push_back({.width = 10, .moves_with = open});
    CHECK(t.run(14) == Columns{{anchor(0), 6}, {anchor(1), 6}});
    CHECK(t.run(13) == Columns{{anchor(0), 6}});
    // A comment's last line stops at column 0 for the first three columns.
    t.rows[1].lines[1].slack = 3;
    CHECK(t.run(11) == Columns{{anchor(0), 6}, {anchor(1), 6}});
    CHECK(t.run(10) == Columns{{anchor(0), 6}});
    // One that is past the limit anyhow, and does not move, asks for nothing.
    t.rows[0].cells[0].width = 2;
    t.stands[anchor(0)] = 2;
    CHECK(t.run(9) == Columns{{anchor(0), 2}, {anchor(1), 2}});

    // The line under it can hold a row of its own, in a later group.
    Limited two;
    two.add(6, 1);
    two.add(2, 5);
    two.add(2, 3, 8);
    two.rows[2].scope = 1;
    two.rows[1].lines[0].last = open;
    two.rows[2].lines[0].moves_with = open;
    two.rows[2].lines[0].shifts = true;
    const Columns above = {{anchor(0), 6}, {anchor(1), 6}};
    CHECK(two.run(17) == Columns{{anchor(0), 6}, {anchor(1), 6}, {anchor(2), 10}});
    CHECK(two.run(16) == above);
}

TEST_CASE("align engine: thousands of rows leave one group one by one", "[formatter][align-engine][scaling]") {
    // Each row sets the column and pushes the next ones past the limit.
    const auto running = [](int n) {
        return [n] {
            Limited t;
            for (int i = 0; i < n; ++i)
                t.add(1 + i * 40 / n, 45 - i * 40 / n);
            return scaling::cost([&] { CHECK(t.run(50).size() < static_cast<size_t>(n)); });
        };
    };
    scaling::check("align engine, rows leaving one by one", 4.0, 8, running(2000), running(16000));
}
