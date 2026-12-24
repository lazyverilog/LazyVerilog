# Re-review of 60fad0b: findings to fix (round 3)

Probe sources and runners: rev1/probes (run.sh, fz = random-statement fuzz, cpp = clang). "nl" = no limit.

C1 critical. A nested block drifts when its own header breaks. limit 60:
  foo(r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { c < 1; d < 2; } });
  gives body at 14, `}` at 12; clang and our own depth-0 layout: body 8, `}` 6. Also `else if`, `foreach (`, `a &&` / `b -> {`;
  nl: a user-broken `if (aaaa &&` / `bbbb) {` inside `if (!r.randomize() with {`: body 16, `}` 14 (nl/g1).
  Place: formatter_passes.hpp ~3880-3888 (break_long_lines: placed/scope shift).
I1. limit 80: `uvm_do_on_with(cfg_write_seq, p_sequencer.register_block_h.axi_lite_sequencer_h, { addr == 1; data == 2; })
  head line is 87 columns; expected one argument per line (clang; main does it).
I2. nl and limits: `uvm_do_with(req, // c / { / a < 1; / b < 2; / })  gives `{` 6, body 6, `}` 4; expected body 8, `}` 6.
  Same with a comment after the block's `}`.
I3. `M(x; `uvm_do_with(req, { a < 1; b < 2; }) y;) with the constraints on their own lines: half expanded; expected inline
  (text of the outer argument), as main. The walk stops at the first kept macro.
I4. A `//` inside a constraint: nl `foo(a, r.randomize() with { a < // c` / `1; }, b);` is half broken in pass 1, full list in pass 2;
  same `if (r.randomize() with { a < // mid` / `b + c; d < 2; }) x = 1;`. Fuzz: 50 of 320 non-idempotent in nl, main 0.
  Limit: `foo(a, r.randomize() with { // c` / `a < 1; }, b);` half broken. Limit 40, non-idempotent:
  `assert (r.randomize() with { /* b */ ccc < 1;` / `});`
I5. nl: `ifdef/`endif in `if (r.randomize() with {` ... land at column 4; expected 0 (the same shift loop moves directives).
M1. `DV_CHECK_FATAL(r.randomize() with { ... }): a user-broken block is joined and at 40 stays at 42 columns.
M2. `if (a) // c` / `b < 1;` in a broken block: body 4 in, expected 2 (depth 0 and clang).
M3. At a limit, a block with `ifdef in an `if` condition falls back to body 6, `}` 4 (nl 10/8).
