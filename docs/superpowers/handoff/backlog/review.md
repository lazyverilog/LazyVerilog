# Review: fix/line-breaker-backlog (728ea11..28a282f)

Probes: `C:/Users/g1004/AppData/Local/Temp/claude/s/214189196818/scratchpad/backlog/review/` (`nl/` = default config, `l40/`, `l80/`, `lx/` = `[format] column_limit = N`). New binary = `build/lazyverilog-fmt.exe`; old = `fmt-main-d63b323.exe`. C++ checks: clang-format 23.1.6, `{BasedOnStyle: LLVM, ColumnLimit: N}`.

## Spec compliance (spec + controller rulings)

| goal | verdict | note |
|---|---|---|
| 1 `with {}` in parentheses | ❌ | Rule is general (syntax facts: `opens_statement_block`, `BlockItemSemicolon`, `ends_source_line`), the clang multi-statement ruling is implemented, and `inside {}` / `dist {}` / concatenations are not treated as blocks. But: nested blocks give half-broken and non-idempotent output (C1, I1), a statement after a nested `}` joins the `}` line (I2, in default-config drift), and the one-statement fit test is not clang's (I3). |
| 2 case label lists | ✅ | One per line on overflow. User breaks are kept with no limit. Works with `default`, `[a:b]`, `tagged` patterns, `begin : blk`, `/* */` and `//` between labels, and the #300 statement rule. Idempotent. |
| 3 attribute before a case statement | ✅ | General: a break before `(*` is now a candidate everywhere, not just in case items. This also fixes over-limit lines like `x = (* m *) y` and `a + (* m *) b` at a limit. No break inside, between or after attributes. |
| 4 `inside {` column | ✅ (ruling) | Left as is, as ruled. |
| 5 raw previous token | ✅ | The unit test does tell the two apart: break after the comment = 1000, break before it = 13. If the penalty skipped comments, both would be 13. |
| 6 scope limits | ✅ with a wording issue | Comments added. The wording claims an experiment that was not run (M1). |
| 7 macro row | ✅ | Pinned at limit 50. |
| 8 stream spacing | ✅ | General: SyntaxPass role `StreamOperand`, walk by TokenKind crossing brackets whole. Checked `{<<8{x}}`, `{>>{x}}`, `{<<byte{x}}`, `{<<(W + 1){x}}`, `{<<$bits(t){x}}`, `{<<int'(W){x}}`, `{<<p::t{x}}`, `{<<W - 1{x}}`, `{<<8{{2{a}}, b}}`, `{<<{x with [0 +: 4]}}`, and a stream on the left-hand side. All idempotent. |
| Non-goals / drift | ❌ (one shape) | Every default drift sample I checked is either a label list or a block the user broke, except one: `} error == enable_error;` (I2), which is a bug, not an intended shape. |

## Quality: NEEDS_FIXES

## Findings

### C1. Critical: non-idempotent with no limit when the user breaks only inside a nested block
`src/features/formatter_passes.hpp:4501-4546` (`mark_broken_blocks()`).

The outer block's `user_broke` counts only breaks after its own `{`, after its own `;`, after a nested `{`, and after the last code token. A break inside a nested block leaves the outer block inline while the nested one breaks. On the next run the nested `{` ends its source line, so the outer block breaks too.

Input (default config, `review/nl/g1c.sv`):
```
assert (r.randomize() with { if (a) { b < 2;
  c < 3; } });
```
Pass 1:
```
    assert (r.randomize() with { if (a) {
        b < 2;
        c < 3;
      } });
```
Pass 2:
```
    assert (r.randomize() with {
      if (a) {
        b < 2;
        c < 3;
      }
    });
```
Fix: decide blocks innermost-first (a reverse pass, or a second pass that walks up `enclosing_open`). A block that holds a broken statement block breaks too. This is clang's rule: a child line that cannot be merged keeps the parent's from merging. It also fixes I1.

### I1. Important: half-broken block at a limit (outer joined, inner broken)
Same place, the `else if (!broken)` branch at `formatter_passes.hpp:4536-4544`.

At a limit the outer block holds one statement (`if`/`foreach`) and "fits", so it is joined. The inner block holds two statements, so it breaks. The result is idempotent but is neither layout. `review/l80/g1b.sv`, limit 80:
```
    assert (r.randomize() with { if (a) {
        b < 2;
        c < 3;
      } });
```
clang (`foo([&] { if (a) { b < 2; c < 3; } });`, limit 80) breaks the outer body too:
```
  foo([&] {
    if (a) {
      b < 2;
      c < 3;
    }
  });
```
The same thing happens with `foreach (q[i]) { q[i] < 2; q[i] > 0; }`. The fixture `with_block` only tests a nested block inside an outer block that already holds 2+ statements, so it misses this case. Fix: the same as C1.

### I2. Important: a statement after a nested block's `}` joins the `}` line inside a broken block (default-config drift)
`formatter_passes.hpp:3181-3184` and `3112-3116`. A `;` and a `}` of a broken block end lines, but the `}` of a block nested in a broken block does not end its line. Outside parentheses it does.

In default-config drift, `ibex/dv/uvm/core_ibex/common/ibex_mem_intf_agent/ibex_mem_intf_response_seq_lib.sv` (source has `}` and `error == enable_error;` on separate lines):
```
+        } error == enable_error;
+      }) begin
```
Probe `review/nl/g1g.sv` (same output at limit 80):
```
    if (!req.randomize() with {
      if (a) {
        x == 0;
      } else {
        y == 1;
      } e == f;
      foreach (q[i]) {
        q[i] < 3;
      } g == h;
    })
```
The same block outside parentheses (`constraint k { ... }`, and `rr = std::randomize(v) with { ... };`) gives `}` / `else {` / ... / `}` / `e == f;`. So the spec's "laid out as one outside parentheses" does not hold, and `} else {` also differs from the outside layout `}` / `else {`. The report's classifier counted this hunk under "blocks" as intended. Fix: in a broken block, the `}` of a statement block directly inside it ends its line, as a `ScopeClose` does at depth 0. `else` should then follow the outside rule.

### I3. Important: the one-statement "fits" test measures the joined line, not clang's
`formatter_passes.hpp:4538-4543`. The test is `line_indent(item) + width(item, close+1) > limit`.

(a) It measures from the item's start on the joined line, before the search. When the search would break the arguments in front of the block, the block breaks anyway, and the search then leaves the head line over the limit. That is a regression. `review/l40/g1e.sv`, limit 40.

New (64 columns):
```
    foo(aaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, r.randomize() with {
      a < 1;
    });
```
Old (all lines fit):
```
    foo(
      aaaaaaaaaaaaaaaa,
      bbbbbbbbbbbbbbbb,
      r.randomize() with { a < 1; }
    );
```
clang: `foo(aaaaaaaaaaaaaaaa,` / `bbbbbbbbbbbbbbbb,` / `r.randomize([&] { a < 1; }));`, with the lambda kept joined. The multi-statement case (`review/l40/g1f.sv`) gives the same 64-column head line. clang there breaks the arguments, then the lambda.

(b) It stops at the `}`, so the closers after it are not counted. `review/lx/g.sv`: at limits 50 and 51, `    assert (fooooooooo() with { aaaaaaaaaaa < 1; });` stays 52 columns. clang (`foooooooooo([&] { aaaaaaaaaaa < 1; });`, limits 38 and 39) breaks before the lambda instead, so no line is over the limit.

The spec's own complaint is a line over the limit, so both are within goal 1. A fix needs the block decision to see the column the search gives the block. Either the search decides it (as clang's child-line merge happens during the parent's layout), or a broken block must not stop the search from breaking the lines before it.

### I4. Important: the body of a broken block in a continuation line sits left of its opening line (concern 4, now reachable in `if` conditions)
IndentPass. The body is indented from the statement, not from the line the `{` is on. Outside parentheses this is pre-existing, but goal 1 now produces it inside control headers at any limit. `review/l40/g1f.sv`:
```
    if (aaaaaaaaaaaaaaaa &&
        bbbbbbbbbbbbbbbbbbbb &&
        r.randomize() with {
      a < 1;
      b < 2;
    })
      x = 1;
```
The constraints sit at the same column as the `if`'s body (`x = 1;`). clang:
```
  if (aaaaaaaaaaaaaaaa &&
      bbbbbbbbbbbbbbbbbbbb &&
      r.randomize([&] {
        a < 1;
        b < 2;
      }))
    x = 1;
```
Even on a single-line condition, clang indents an `if`-condition lambda by the continuation indent: `if (!req.randomize([&] {` / `addr < 10;` at 8 / `}))` at 6. We give 6 / 4 (`review/l80/g1.sv`). The `with_block` fixture also pins the pre-existing shape (`rand_success =` / `        std::randomize(x) with {` / `      x < 10;` / `    };`) as expected output. At minimum, record this in the PR as a known clang difference rather than leaving it as expected output with no note.

### M1. Minor: goal 6 wording claims an experiment that was not run
- Commit 72231f2: "Lifting either changed no output; the comments say so."
- `src/features/formatter_line_breaker.hpp:1300-1301`: "allowing the header changed no output (...)".

No lifted build was made (report, goal 6). Reword both to what was checked, for example "in every probe (...) the limit was not what refused a break". Amend the commit message before the PR.

### M2. Minor: an argument after a broken block stays on the `}` line
`review/l80/g1.sv`: `foo(a, r.randomize() with {` / ... / `}, c);`. clang (`foo(a, r.randomize([&] {...}), c)`, limit 80) gives `}),` / `      c);`. For a bare lambda in the middle of the arguments it breaks every argument. This is not clang's shape. It is rare, but it is a goal-1 shape, so note it or follow clang.

### M3. Minor: test formatting
`tests/test_formatter_line_breaker.cpp:217`: the existing comment ``// `<<`: break before the first `<<` after `)` is 1, later ones 2.`` was joined onto the new `CHECK(... "+") == 13);` line. Put it back on its own line.

### M4. Minor: options.md overstates the no-limit rule
`docs/formatter/options.md` (constraint block paragraph) says "broken if you broke a line inside it". Only a break after `{`, after a statement's `;`, or before `}` counts. `with { a <` / `1; b < 2; }` stays inline (`review/nl/g1c.sv`, 3rd case). Say which breaks count.

## Checked and fine
- `inside {}`, `dist {}`, `{c, d}` inside `with {}` are not statement blocks. `dist` expands inside a broken block, as it does outside.
- Empty `with {}` / `with { }` is skipped (`close <= i + 1`). `constraint` blocks are unchanged.
- No-limit inline blocks stay joined (`if (!randomize(x) with { x < 5; y > 3; })`), matching clang's ColumnLimit 0.
- Using `LexemeFacts::ends_source_line` in WrapPass for user breaks follows the existing `read_input_breaks()` practice. No new `input_trivia` reads or string compares (`StreamOperand` and `separates_case_labels()` are TokenKind and SyntaxFacts).
- Pass ownership: `breaks_block` is WrapMetadata, written by WrapPass. `StreamOperand` is written by SyntaxPass. Label state is internal to the search.
- Drift samples checked: cv32e40p `instr_trace.svh` and `fpnew_rounding.sv` (source has one label per line, which is kept), ibex `prim_lfsr.sv` and cva6 `uvme_cva6_reset_vseq.sv` (source broken after `{`), and `core_ibex_test_lib.sv`, all intended. In limit60, 4 files gained over-limit lines (for example `push_pull_base_seq.sv`, 4→8 lines, excess 347→77). Those lines are long constraint items on their own lines, which is acceptable.
