# Unfinished items from chunk4.md (2026-12-23 13:06 to 12-24 18:50)

Line numbers are chunk4.md unless another file is named. "Ledger" = C:/Users/g1004/.claude/forks/archive/cost-line-breaker-ledger.md. "Checked" = verified read-only with git/gh while writing this list.

| # | item | kind | source | last known status |
|---|------|------|--------|-------------------|
| 1 | Owner, latest: add the 5 structure-plan "later" items to the cloud formatter session AND find every unfinished item of the whole session and hand it off | task | 4689 "응 5개도 넣어. 그리고 싹다 찾아 ... 하나도 빠짐없이" | Just asked; this sweep is part of it. The 5 items are not yet sent in this chunk |
| 2 | Structure leftover 1: the lexer keeps its own bracket-pair table, duplicating SyntaxPass | task | 4673 "lexer의 범위 추적" | Approved 4689; not handed off yet |
| 3 | Structure leftover 2: 95 indirect reads that escape the guard "consumers do not classify tokens" (reads through a variable) | task | 4674 | Approved 4689; not handed off; "not small", stricter guard may find more (4687) |
| 4 | Structure leftover 3: remove the one remaining separate `ifdef tracking on the merged stream (item parser makes it unnecessary) | task | 4675 | Approved 4689; not handed off |
| 5 | Structure leftover 4: item parser case_frame() slows on deep nesting, so a [scaling] test fails now and then (limit 3.0, seen 3.27); assistant proposed doing it first | task | 4676, 4683 | Approved 4689; not handed off |
| 6 | Structure leftover 5: in DV macro arguments a comment after `;` shifts 2 columns right | task | 4677 | Approved 4689; not handed off |
| 7 | Line-breaker backlog PR (#304, fix/line-breaker-backlog): finish round 3 re-review, CI, squash merge, delete branch | task | 3958, 4452; handoff STATUS.md | OPEN, mergeable, head 0d0f54b (checked); not merged |
| 8 | #304 round-3 findings to confirm fixed: C1 nested block drifts when its header breaks, I1 long uvm_do_on_with head, I2 comment in macro block columns, I3 half-expanded nested macro, I4 `//` in constraint non-idempotent, I5 `ifdef column, M1 DV_CHECK_FATAL block joined, M2, M3 | risk-to-check | 4452; handoff round3/findings.md | #304 body says 0 non-idempotent; per-finding closure not verified here. No owner decision on M1 (STATUS.md) |
| 9 | #304 round 3: triage fuzz "half-broken" hits and over-limit lines left at 40 | risk-to-check | handoff STATUS.md | "not looked into"; unclear whether done in #304 |
| 10 | #304 known clang difference: a broken block followed by more arguments breaks the whole list one item per line | deferred-minor | 3751; #304 body | Recorded, not fixed |
| 11 | #304 known difference: body of `x = std::randomize(y) with {` on a continued line is indented from the statement, not the opening line | deferred-minor | 3752, 3238 | Recorded, not fixed |
| 12 | #304 known difference: the one-statement block decision takes two steps, may differ from clang in rare cases | deferred-minor | 3755, 4206 | Open |
| 13 | #304 known difference: at a limit a one-constraint block that does not fit breaks the call before `with`, not the block | deferred-minor | #304 body (checked) | Follow-up, not scheduled |
| 14 | #304 follow-up: inline `/* c */` before a label or argument moves to the end of the line above | follow-up | #304 body "Follow-up" (checked) | Not scheduled |
| 15 | #304 not tested: blocks combined with tabs, begin_newline and other layout options | risk-to-check | #304 body (checked) | Not tested |
| 16 | #304: 200 blocks nested in each other's calls take 1.1 s (main 0.06 s) | risk-to-check | #304 body (checked) | Recorded cost, no action planned |
| 17 | #304: nvim-client-smoke fails now and then, also with main's server (3 of 12); cause not looked into | risk-to-check | #304 body (checked) | Not investigated; not in any handoff list seen |
| 18 | PR #303 (macro-role code action): get darwin-arm64 green, squash merge | task | 3938; STATUS.md | OPEN; only darwin-arm64 pending (checked) |
| 19 | #303: VS Code (TypeScript) handler has never been run | risk-to-check | 3573, 3667, 3955; STATUS.md | Neovim handler was run headless later; VS Code still never run |
| 20 | #303: Neovim 0.11 (plugin minimum) handling of a toml ending in a newline never confirmed | risk-to-check | 3667, 3677 | Unclear; later headless run passed but version not stated |
| 21 | Macro role: a zero-argument inner macro followed by `(x)` may be read as its arguments | deferred-minor | 3957 | Left as is |
| 22 | Macro role: "definitions disagree" scan walks every macro of every project shard per request; a cached per-name "bodies agree" fact would be cheaper | deferred-minor | 3627 (R5) | "Acceptable for now" |
| 23 | Macro role: implicit-project check still differs slightly from config_for (cached resolver timing) | deferred-minor | 3438; scratchpad/lsp-prs/rereview2.md | Minor, not blocking |
| 24 | AutoFunc appends a second `;` to a nested call `foo(x, add_number(...););`, also `x = y + f(a) + 1;` gives `...); + 1;` | backlog | 3560, 3784, 4634 | Pre-existing; added to cloud session order after item 5 (4640); not started |
| 25 | AutoFunc: the edit can pull in preceding comment lines and re-indent them | deferred-minor | 3855; lsp-prs/rereview2.md | Not fixed in merged #302 |
| 26 | AutoFunc: statement start found late on unformatted code with leading operators | deferred-minor | 3857, 3783 | Not fixed |
| 27 | AutoFunc: a call inside an `if` condition produces invalid SV (pre-existing) | backlog | 3858 | Not fixed; not in handoff backlog |
| 28 | AutoFunc: every code-action request on a call formats the whole file | deferred-minor | 3859, 3806 | Accepted cost, not revisited |
| 29 | AutoFunc with function_call.break_policy = "never" still writes line breaks under block layout | deferred-minor | 3342; lsp-prs report | Not covered |
| 30 | Structure part B: one break API for comments; delete CommentPass and force_own_line (owner B1) | task | 3046-3090, 3126, 4668 | Spec and plan on refactor/comment-break-api (6378a78); no code; rebase after #304 |
| 31 | Structure part C: block indentation from item facts; C1 parser writes in_outer_unit and IndentPass applies the option; C2 header `import` stays +1 (owner) | task | 3092-3108, 3126 | Not started; draft in handoff |
| 32 | Structure part A: one alignment engine replacing the separate aligners; refactor with zero drift first | task | 3044, 4670 | Not started; draft in handoff |
| 33 | A1 (owner): section5_min_width = 0 must still align ANSI port commas | task | 3048-3056, 3126 "모두추천대로" | Part of A; not started |
| 34 | A2 (owner): every aligner ends a group at a comment line and at a blank line | task | 3058-3072 | Part of A; not started; output change for align users not counted |
| 35 | A3 (owner): drop the loop-`begin` statement alignment exclusion | task | 3074-3085 | Part of A; not started |
| 36 | Remove the second writer of ANSI port columns (formatter_passes.hpp ~5412 vs ~5649) | follow-up | 3120; structure-next/summary.md | In handoff README item 4; not started |
| 37 | Possible bug: modport `),` break not moved past a trailing comment (~3596); not reproduced; add a test | risk-to-check | 3121, 4639 | Asked cloud session to confirm part B covers it; unverified |
| 38 | `case (s) inside`: give `inside` a parser role so the line breaker stops reading it as an operator | task | 523, 2954, 3139 | Approved ("전부다"); not started |
| 39 | Break before an inline `/* */` as clang does (needs a comment-role change in SyntaxPass) | backlog | 3193, 3234, 4638 | Added to cloud order after item 5, or folded into B; not started |
| 40 | `inside {` / `dist {` items after a break sit 4 columns off clang (owner never ruled; controller left it because the spec premise was wrong) | backlog | 2934, 3187-3190, 3230 "④는 그대로" | Left as is under "전부다 진행해"; recorded only |
| 41 | foreach_subscript line-breaker fixture is still marked `pending` (breaking not implemented) | backlog | 644, 1247, 1827 (listed as a PR #295 known limit) | Still pending on fix/line-breaker-backlog (checked); not in any handoff list seen |
| 42 | Several port connections written on one line stay long where main broke them | backlog | 1266, 1315, 1355 | Named as PR #295 known limit; no follow-up scheduled; not in the Backlog spec |
| 43 | Search scope limits: one list item per level; a condition bracket opened before the segment | backlog | 1923, 2933 | #304 goal 6 kept them with a comment; no lifted build was ever tried (3239, 3286) |
| 44 | Calls side by side in a macro row hang like a staircase | deferred-minor | 643, 1922, 2937 | Pinned by test in #304; not reproducible in short example |
| 45 | Case: labels spanning several lines before `:` get no statement break; `begin` after a label stays on the label line past the limit | backlog | 1727, 1753, 1924 | In cleanup-design Backlog; unclear whether #304 label work covers it |
| 46 | Case: an assertion with else action (`A: assert (x)` / `else`) stays on the label line | deferred-minor | 2571, 2604 | Kept deliberately; no clang analog |
| 47 | Case: with no limit `A: if (c)` stays on the label line though clang would move it | deferred-minor | 2572, 2603 | Left (no default-config change) |
| 48 | Macro arguments holding `;` statements are not broken inside (`uvm_do_with(req, {...})`); second exception the spec did not name | deferred-minor | 2081, 2142, 2164 | PR #296 limit; #304 changes blocks in macro args; remainder unclear |
| 49 | A statement macro argument with no `;` of its own breaks like a call argument | deferred-minor | 2145 (M4), 2165 | Open |
| 50 | Empty macro/call arguments pack as `, ,`; no extra indent after a `\|->` break | deferred-minor | 2147 (M6), 2166 | Open; not in the Backlog spec |
| 51 | A #296 unit test records a known-bad layout (`}` and `)` on separate lines) as expected output | deferred-minor | 2143 (M2) | Not fixed in this chunk |
| 52 | `[$clog2(..)-` / `1:0]` under always/arg_count and range columns | deferred-minor | 642, 758, 2587 | Closed: column matches clang (#300), arg_count removed (#299). Listed only so it is not re-opened |
| 53 | Widest line grew in some files vs "never longer" rule (pattern/concatenation hanging, fragment files) | risk-to-check | 640, 798, 828 | Accepted as clang behaviour; owner never ruled |
| 54 | Lists break even when nothing then fits (`foo(an_extremely_long_identifier_name);` at limit 20); some lines step far right (assert property at column 56) | deferred-minor | 641, 1041, 1387 | Existing clang-like behaviour, no action |
| 55 | A closing-bracket user break is now joined everywhere (128 hunks in 46 files the owner had not seen) | risk-to-check | 1461, 1482 | Merged in #295; told to owner, no ruling |
| 56 | Promised to show the owner real examples of default-config list drift (one item per line, 13887 lines) and the cva6 pattern shapes | follow-up | 545, 621, 763 "실제 예시를 뽑아서 보여 드릴게요" | Unclear; no explicit delivery seen (PR body mention only) |
| 57 | Block-layout outer call expands to one item per line when items follow a kept break (`f(g(a,` / `b), c)`) | deferred-minor | 1463 | Judged the plan's block rule; not changed |
| 58 | Nested-`{` join applies only with no limit; with a limit the search might break after a nested `{`, which clang forbids | risk-to-check | 1462, 1778 | Reviewer could not reproduce |
| 59 | The lists_within scaling guard has only about 2x headroom under CI load | risk-to-check | 1464 | Open |
| 60 | Formatter test harness / guard minors: guard walk regex misses variable steps (`p - n`); binary_precedence allocates a TokenStream per call; over-long line formatter_token.hpp:386-390; weak/mislabelled Task 2 assertions; some limit-±1 spec test cases; header_broke() widening without stated reason; "초기 테스트 정리 몇 개" | deferred-minor | 1926; Ledger lines "Task 1/2/2b/4: minor (deferred)" | Left at #295; most not in the cleanup spec or Backlog |
| 61 | Release notes: move #299 (arg_count / "always" removed) text from its PR body into docs/releases/ at the next release; also mention #300 `CSR_X: if (we)` split | follow-up | 2241, 2847-2848, 2877 | Owner excluded release from "전부" (2953 "릴리즈제외"); noted in handoff README |
| 62 | The repo's own .sv files (26 of 284) format differently after arg_count = 3 left lazyverilog.toml; not reformatted | risk-to-check | 2238, 2265 | No action taken |
| 63 | Two dated design docs under docs/superpowers/ still mention arg_count / always | deferred-minor | 2240, 2278, 2470 | Left as history |
| 64 | Flaky timing test `definition: unresolvable identifier stays fast on a large project` (absolute time) may fail CI | risk-to-check | 3541, 3570, 3956 | Noted in handoff as known flaky; no fix scheduled |
| 65 | Rename #301: fix all find-references/rename slowness back near main (owner); measure before/after | task | 4244-4254, 4302, 4358 | In rename session; WIP 837f223 on kjoonha/rename-complete-wip, no tests built/run, second half unmeasured |
| 66 | Rename #301: fix every newly refused rename (fields, values, methods), including the "project is still being read" refusal (wait/retry) | task | 4256-4260, 4303, 4581 | 13 real lost names listed in STATUS.md; none fixed |
| 67 | Rename #301: fresh independent review after fixes, fix Critical/Important, report; merge only with owner OK; squash (wip commits) | task | 4304, 4572 | Not started |
| 68 | Rename #301: merge origin/main (keep cache format above main's), rerun darwin-x64 CI, re-sample with a new seed and elaborate | task | 4216; handoff rename-complete doc | Not done |
| 69 | Rename WIP risk: a generate-local genvar is now treated as local, so a hierarchical use from another file (`top.g[0].i`) is missed without a message | risk-to-check | handoff/rename-complete STATUS.md (session work after 4567) | Open |
| 70 | Rename: one partial case `i` in uvma_cvxif_assert.sv:101 on both builds; may be the checker | open-question | handoff/rename-complete STATUS.md | "Not settled" |
| 71 | Rename known limits still refused (`slices[0].size`, field behind virtual interface, `n.next.next`, `find(x) with (x.id)`, `f().m()`, covergroup arg by name, macro-only receiver); six parts of the change have no test; files outside the filelist can be missed silently | backlog | handoff rename-complete doc "Known limits"; 4256 | Recorded; owner said fix lost renames (those complete on main) |
| 72 | Bugs on main seen by the rename work, not touched: three false syntax errors after opening/closing a >64 KB included file; header_directives_only() keeps only the first line of a multi-line macro call | backlog | handoff rename-complete doc "Known limits" | Not scheduled anywhere |
| 73 | Carrier/temporary remote branches to delete after use, never merge: handoff/cloud-structure, handoff/rename-complete, kjoonha/rename-complete-wip, kjoonha/review-301 (cloud cannot delete branches via gh api) | follow-up | 4114, 4221, 4371 | All still on origin (checked). Deleting needs owner OK for ones not created by the session |
| 74 | Owner asked how to check what the cloud sessions did; assistant offered to read their logs and summarize on request | follow-up | 4545 | Standing offer; progress of the two new sessions never verified beyond send (4651-4652) |
| 75 | Confirm the cloud formatter session received the added items (3 small ones) and both sessions are actually working | risk-to-check | 4591, 4651-4652 | Not confirmed |
| 76 | explain-easy skill: owner said he would upload it to claude.ai himself; assistant advised checking the cloud session sees it | follow-up | 4097, 4093, 4343 | Upload not confirmed (zips in scratchpad/skill-zips) |
| 77 | Weekly usage was at 66% with two Opus sessions; may hit the limit before reset (Tuesday 19:00) | risk-to-check | 4593 | Informational |
| 78 | Owner: clean up the aligner-merge worktree/branch if safe | task | 4621 "정리해도돼? 해도되면 해" | No reply in chunk; `git worktree list` now shows only the main checkout (checked), so it appears done; orca workspace state unclear |
| 79 | Alt key acting as Windows key on haribo/m8 | open-question | 4416, 4437 | Never solved; owner said "키보드 문제는 잊어" (4445), dropped |
| 80 | m8 nvim MCP server disconnected; reconnect if another session needs it | follow-up | 4208 | Not done |
| 81 | Fired one-off routines remain in the claude.ai routines list (optional delete) | follow-up | 4388 | Optional; old sessions archived |
