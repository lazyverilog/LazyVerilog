# Re-review: fix round 1 (28a282f..953e439, commits b5d9cd8, 4a49c8e, 953e439)

Probes: `C:/Users/g1004/AppData/Local/Temp/claude/s/214189196818/scratchpad/backlog/rereview/`. Each folder holds a `lazyverilog.toml`: `nl` has no limit, and `l40`, `l60`, `l80`, `l80b`, `body40`, `i3_{40,50,60}` and `i4_{40,80}` set `column_limit = N`. `lx` is 45, and `aa` is all_align. `run.sh` formats twice and writes `*.o1.sv` and `*.o2.sv`. The C++ checks are in `cpp/`, run with clang-format 23.1.6 `{BasedOnStyle: LLVM, ColumnLimit: N}`. The binary is `build/lazyverilog-fmt.exe`, which has the same md5 as `backlog/fmt-new.exe`, so the drift run used this build.

## Verdict: NEEDS_FIXES

C1, I1, I2, M1, M3 and M4 are fixed. I4 is fixed inside parentheses. I3(a) and I3(b) are fixed. M2 now matches clang with BinPackArguments:false. Every old probe is idempotent. The fixes do not cover two problems, N1 and N2. N1 leaves over-limit lines that could break, inside broken blocks, and it shows up in the limit60 drift. N2 is a half-expanded shape in the default-config drift.

## Old findings

| finding | status | evidence |
|---|---|---|
| C1 no-limit nested idempotency | fixed | `nl/g1c`, `nl/g1b`, `nl/g1g`, `nl/nb`, `nl/mac` and `nl/ref` are all idempotent. g1c gives the full broken layout in one pass. |
| I1 half-broken at a limit | fixed | `l80/g1b`: the `if`/`foreach` blocks break the outer block. `with_block_nested` pins this. |
| I2 statement after nested `}` | fixed in `with {}` blocks | `l80/g1g`: `}` / `else {` / ... / `}` / `e == f;`. This is the same as `constraint k {}`. ibex `..._response_seq_lib.sv` now ends `}` / `error == enable_error;` / `}) begin`. The same bug class is still present in macro arguments (N2). |
| I3(a) head line over the limit | fixed | `l40/g1e` gives `foo(` / `aaa,` / `bbb,` / `r.randomize() with { a < 1; }` / `);`. This is clang's choice. |
| I3(b) closers not counted | fixed | `lx/g.sv` (45): no line is over the limit. `with_block_fit` holds the 39/41 case. |
| I4 body columns | fixed inside parentheses | See the table below. |
| M1 wording | fixed | `formatter_line_breaker.hpp:1302-1305`. The commit message 72231f2 is left for the squash, as agreed. |
| M2 argument after a block | acceptable | We give `foo(` / `a,` / `r.randomize() with {` / ... / `},` / `c` / `);`. clang with `BinPackArguments: false` (`cpp/i4.cpp`) gives `foo(a,` / `r.randomize([&] {` / ... / `}),` / `c);`. That is the same breaks in our list style (`)` on its own line). It is not a one-off. |
| M3 test comment | fixed | |
| M4 docs | fixed, but see N1 | The text says which breaks count. "its constraints ... laid out as outside parentheses" is not true at a limit (N1). |

I4 against clang C++. `i4_40/i4.sv` and `i4_80/i4.sv` were checked against `cpp/i4.cpp`. The columns given are for `}` and the body.

| shape | 40 | 80 |
|---|---|---|
| `if (aaa && bbb && r.randomize() with {` | 8/10, the same as clang | 8/10, the same as clang |
| `if (!req.randomize() with {` | 8/10, the same | 8/10, the same |
| `if (std::randomize(x, y) with {` | 8/10, the same | 8/10, the same |
| `while (r.randomize() with {` | 4/6, the same (clang does not raise it for `while`) | 4/6, the same |
| `assert (f((r.randomize() with {` | 4/6, the same as `assert_(f((...` | same |
| `foo(` / ... / `r.randomize() with {` | 6/8, at the line's column, as clang does | 6/8 (clang keeps the arguments whole, see N3) |
| a nested `if`/`else` in an `if` condition | 10/12, the same apart from `} else {` (our rule outside parentheses) | same |

The depth-0 case at 40 (`l40/d0.sv`): `rand_success =` / `std::randomize(xxxxxxxx) with {` at 8, with the body at 6 and `};` at 4. clang puts the body at 10 and `});` at 8. This is my old I4 shape, a body left of its opening line, and it remains outside parentheses. It is now noted in the `with_block` fixture header. The fix would be the same general rule (NestedBlockIndent from the opening line) applied at depth 0. Leaving it is a scope limit, not a one-off exception, so it is acceptable for this PR if the PR description lists it as a known difference and a follow-up.

## Architecture: `nested_body`
`formatter_passes.hpp:2755` `mark_nested_bodies()` is fine.
- It is written in SyntaxPass after `finish_bracket_kinds()`, and it reads only SyntaxFacts: roles, `matching_token`, `enclosing_open`, `paren_depth`, and `opens_statement_block()` (a SyntaxFacts predicate in `formatter_token.hpp:748`).
- It resets to npos on every run, so the second SyntaxPass on the merged stream is safe.
- The consumers do not classify tokens: `apply_single_statement_control_wrap()` and the `header` test in `mark_broken_blocks()` read the fact. The new invariant entry (`past_scope_opener` walking `st.stack`) touches no positions.
- `nl/nb.sv` and `l80/nb.sv` are idempotent and laid out as outside parentheses: `if/else` with brace-less bodies, `else if` chains, `foreach` with a brace-less body, `if` -> `foreach {}`, `->` blocks, `soft`/`solve`, and two blocks in one condition.
- The report's caveat is valid: if items inside these blocks are ever wanted, this fact should move to the item parser.

## New findings

### N1. Important: at a limit, a broken block's statements cannot break when the block sits in an `if`/`while` condition or in a call list kept whole
`src/features/formatter_line_breaker.hpp:1316-1336` (`brackets_allow_break()`). When the body is searched on its own (`statements(a, close)`, `formatter_passes.hpp` ~3880), every bracket from the `{` outward is "before the segment". Such a bracket is accepted only if it is a Grouping, a list with a `list_kind`, or a brace body. A ControlHeader `(` (`if`, `while`) is refused, and so is a call `(` whose list is kept whole (`foo(`, `x = f(`). So every body line stays as it is. This is the most likely cause. It matches every probe: `void'(` and `assert (` break, `foo(` and `if (` do not. Commit 4a49c8e added `breaks_block` only to the `o >= seg_.first` arm.

`rereview/l60/body.sv`, limit 60. Our output:
```
    foo(r.randomize() with {
      aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc;     <- 70 columns
    });
    void'(r.randomize() with {
      aaaaaaaaaaaaaaaaa <
          bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc;                     <- breaks
    });
    if (r.randomize() with {
          aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc; <- 74 columns
        })
```
clang (`cpp/body.cpp`, 60) breaks both: `foo(r.randomize([&] {` / `aaa <` / `bbb + ccc;` / `}));`, and the same for the `if`. `body40/b.sv` shows the same at 40 for `if (` and `while (`, while `void'(`, `assert (` and `constraint k {}` break the same line. `l60/d.sv`: a `dist {...}` constraint in an `if` condition stays 107 columns wide at 60.

This is in the limit60 drift. The report calls the new over-limit lines "long constraint items on lines of their own", but they can break. One example, cva6 `uvma_interrupt_seq.sv`: `                  req_item_c.interrupt_channel_mask == 1 << ii;` is 63 columns, at 18 in an `if (!req_item_c.randomize() with {` block. Outside parentheses it would break after `==`. This also contradicts options.md ("its constraints ... laid out as outside parentheses").

Fix: in `brackets_allow_break()`, stop the outward walk at a broken block's `{` that lies before the segment (`t_[o].mutable_.wrap.breaks_block`). clang formats a lambda's child lines on their own, so the brackets outside the body do not limit them. Add a `with_block_fit` case with an `if` condition and a `foo(` call.

### N2. Important (default config): blocks in a macro argument that holds statements are half expanded
`formatter_passes.hpp:4675` (`mark_broken_blocks()`). An `if (...) { }` / `foreach (...) { }` block written directly in a macro argument is a statement block inside parentheses. It breaks if the user broke it (no limit), or if its line overflows (`refused()` at a limit). Everything else in the argument is macro text that stays on its line (`kept_macro_arguments()`, `block_keyword_in_argument`). The result is the I2 shape again: `} if (...) {`, `} rd != x;)`, `} else {` and `}, "msg")`, plus bodies at the column of their `if`.

`rereview/nl/mac.sv` (default config). The source has one constraint per line:
```
    `DV_CHECK_RANDOMIZE_WITH_FATAL(lr_instr, rs1 == rs1_reg[0]; if (reserved_rd.size() > 0) {
      !(rd inside {reserved_rd});
    } rd != rs1_reg[0];)
```
`rereview/nl/pt2.sv` is riscv-dv `riscv_page_table_list.sv` with `//` comments in the argument. Here the body is not indented from its `if`, and the closing braces are misplaced:
```
      if (privileged_mode == USER_MODE) {
      u == 1'b1;
      } else {
      ...
      if (!(cfg.mstatus_sum && cfg.mstatus_mprv)) {
        u == 1'b0;
      }
      }
        // Set a,d bit to 1 avoid page/access fault exceptions
      a == 1'b1; d == 1'b1;
```
These files appear in `drift/diff_default.txt`: `riscv_amo_instr_lib.sv`, `riscv_zbb_instr.sv` and `riscv_loop_instr.sv` (`}, "Cannot randomize ...")`), `cva6_reg_hazard_stream.sv`, `cva6_load_store_instr_lib.sv`, `riscv_page_table_list.sv` and `core_ibex_test_lib.sv`.

At limit 60 (`push_pull_base_seq.sv`), the base build broke the macro list (`` `DV_CHECK_RANDOMIZE_WITH_FATAL( `` / `item,` / ...). The new build joins it, and its head line `` `DV_CHECK_RANDOMIZE_WITH_FATAL(item, if (cfg.zero_delays) { `` is 76 columns. The block's fixed starts inside kept macro arguments make `solve()` return nothing, so the list in front can no longer break. This is the I3 pattern in another place.

I did not check whether 28a282f already did this, because there is no build of it. It is present at HEAD and in the drift, and it is not an intended shape. The previous review missed it, and the report counts these files as "a block the source already broke".

Fix, and one rule is needed: blocks in a macro argument follow the argument.
- If the argument is kept as text (`kept_macro_arguments()`), its blocks stay inline, as its `begin`/`end` and `else` already do.
- If statement arguments are ever laid out, they must be laid out whole.

A bare `{` that is the argument itself (`` `uvm_do_with(req, { a; b; }) ``, as in cva6 `uvme_cva6_reset_vseq.sv`) is not a control's body inside macro text, and it can keep breaking.

### N3. Minor: a block that is the last argument breaks the argument list (a concrete answer to concern 3)
`formatter_line_breaker.hpp:999` (the `whole` rule: with a limit, a multi-item list with a fixed break inside is never whole) and the two-step order in `break_long_lines()`. Once the block breaks, its `}` is a fixed start inside the list, so the list must break. clang does not apply that rule to a block as the last argument, under either bin-packing setting. It does apply it to a comment break (`cpp/last.cpp`).
- `l80b/last.sv`, 80: `foo(aaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, r.randomize() with { a < 1; b < 2; });`. We give `foo(` / `aaa,` / `bbb,` / `r.randomize() with {` / 2 lines / `}` / `);`, which is 7 lines. clang gives `foo(aaa, bbb, r.randomize([&] {` / 2 lines / `}));`, which is 4.
- `i3_60/i3.sv` and `i3_50/i3.sv` show the two-step difference: `y = f(aaaaaaaaaa, r.randomize() with { bbbbbbbbbbbbbbbbbbbbbbbbbbb < 1; });`. Step 1 keeps the block whole and breaks the `f(` list. Its item line is still over the limit, so the block breaks, and the fixed `}` keeps the list broken: `y = f(` / `aaaaaaaaaa,` / `r.randomize() with {` / body / `}` / `);`, 6 lines. clang breaks only the block: `y = f(aaaaaaaaaa, r.randomize([&] {` / body / `}));`, 3 lines.
- No line goes over the limit, and the shape is rare in SV (`with {` mostly follows a lone `randomize()` in `if`, `assert` or `void'(`). The other I3 probes match clang's choice, or differ only through existing header rules (no break after `assert (`) and the list style: `if (aaaaaaaa && r.randomize() with {`, `void'(`, `if (r.randomize() with {` and `if (aaa(bbb) && r.randomize() with { c < 1; })`.
- Fix, or record it as a known difference: let the `whole` rule allow a fixed break inside the last item when that break is a broken statement block's own line.

### N4. Minor: AlignPass adds `wrap.indent_shift` a second time
`formatter_passes.hpp:6472` (`shift_column_anchored_lines()`). `IndentPass::run_lines()` (`:5007`) already folds `indent_shift` into `base_indent`, and a list line's `line_indent` already includes it (`:1300`, `:4540`). Adding it again moves `col` and `natural` together, so `drift` does not change and no output changes today (`aa/al.sv` is idempotent and unaffected). But `col` is compared with `align.target_column`, so an aligned token on a shifted body line would get the wrong gap. Drop the term: after `run_lines()`, AlignPass should read only IndentMetadata.

## Regression probes (old set)
All are idempotent:
- `nl/{g1,g1b,g1c,g1g,g2,g8}`, `l40/{g1,g1d,g1e,g1f,g2,g3}`, `l80/{g1,g1b,g1g}`, `lx/g`.
- `l40/g3` (attributes) matches the previous review's output byte for byte.
- `nl/g2` (labels) and `nl/g8` (streams) are unchanged.
- `l40/g1d` now breaks `assert (r.randomize() with {` / `a < 1;` / `})` (the joined line was 42 columns at 40). clang breaks the lambda too.
- `nl/ref.sv`: when the search refuses the statement (a block comment spanning lines in the head, or a block comment inside the body), the body falls back to the statement indent. This is consistent with other refused statements and is idempotent.

## Default drift (46 files), sampled
- Intended: case-label lists (`riscv_zcb_instr.sv`, `riscv_zcmp_instr.sv`, `riscv_zicond_instr.sv`, `riscv_asm_program_gen.sv`, `riscv_instr.sv`).
- Intended: user-broken `with {}` blocks in `if` conditions at the 8/10 indent (`riscv_instr.sv`, `riscv_instr_stream.sv`, `cva6_load_store_instr_lib.sv`, `ibex_directed_instr_lib.sv`, `uvma_interrupt_seq.sv`, `ibex_mem_intf_response_*`).
- Intended: macro arguments whose whole argument is a block (`uvme_cva6_reset_vseq.sv`, `riscv_instr_sequence.sv`, `riscv_pmp_cfg.sv`, `riscv_callstack_gen.sv`).
- Not intended: the macro-argument statement lists in N2.
