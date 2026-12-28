# Items checked and found done

| item | done by | checked with |
|---|---|---|
| main CI macOS red after #287-#302 (cancelled jobs) | runner capacity, not code | CI run 51674970076 on b957237: every job green, darwin-x64 and darwin-arm64 included; the cancelled jobs of 96ed77f/7084dec had "not acquired by Runner" |
| abort at teardown (`terminate called without an active exception`) | #310 | the argument-hints test: 116 of 300 aborts before, 0 of 300 after; ThreadSanitizer clean on it |
| a UVM/statement macro as an argument or a list item takes a line of its own | #317 | 1376 corpus files unchanged; 18,000 generated blocks and 5000 macro arguments; review 7-9 |
| a `with { }` or `cross { }` of macros is laid out as a concatenation | #317 | same |
| a chained `? :` with a macro before a `:` stays on one line past the limit | #318 | 49 operand kinds in 5 places; corpus unchanged; review 7, 9 |
| a list or case item with a comment's line end laid out unlike one too long for its line | #319 | clang-format 23.1.8; corpus unchanged; review 10 |
| a break right after an operator that starts its line | #320 | 7 corpus files at a limit, all read; review 10 |
| a line after a macro that holds the item's `;` stands as a continuation | #321 | slang as judge on 17,800 pairs; corpus unchanged; smallfix review 3 |
| `end while (...)` past the limit is never broken | #322 | clang-format 23.1.8; 2 corpus files at no limit, user's breaks kept; review 11 |
| a hanging list with a body before its last item | #324 | clang's lambda rule; corpus unchanged; review 12 |
| data race on the publish deadline (background_publish_due_time_) | #301 | fixed on main by a copy before the wait; own PR dropped |
| a macro in a `for` header starts an item | #325 | corpus unchanged; smallfix reviews 3 and 4 |
| trailing blanks of a `//` comment count in the width | #323 | corpus unchanged; 13 of 14,000 generated statements unsettled before, 0 after; review 12 |
| the `;` after a property's nested `case` | #326 | corpus unchanged; smallfix review 3 |
| `##` as a timing control; a macro after an assignment ends the statement | #328 | slang as judge on 17,800 pairs; corpus unchanged; smallfix reviews 3 and 4 |
| a macro name after a struct, union or enum body goes to its own line | #329 | corpus unchanged; smallfix review 3 |
| a case item's statement on its own line continues from the label's column | #330 | clang-format 23.1.8 at 40; corpus unchanged; review 13 |
| a `dist` in a block broken for its width | #331 | 2 corpus files at 60; 0 of 4818 random cases differ from the two-statement block; review 13 |
| a struct body in parentheses is not searched | #332 | 4 corpus files at the default, all read; reviews 12 and 13 |
| `nvim-client-smoke` failed at random | #327 (owner) | the command ran before the parse was done; 8 of 40 loaded runs failed without the wait, 0 of 40 with it |
| a `with` block in any bracket of an expression is an operand | #333 | corpus unchanged; 19 of 10,000 random statements changed on a second run before, none now; review 14 |
| an unclosed `[` or `(` inside a closed pair spoiled the lines after it | #335 | corpus unchanged; one bracket removed from 3000 texts: 36 better, 0 worse; review 15 |
| a file the parser gives up on kept every waiting request to its limit (30 s for a rename) | #338 | test asks before and after the failure; Windows failed once on the rename race of main, not this |
| the scaling guards measured wall time and failed on busy machines | #337 | CPU time, files of the same size; each guard run with its fault put back; the highest on linux-x64 is 0.75 of its limit |
| `RtlTree` asked for while files are read missed modules and said nothing; a file still being parsed was shown as one without a hierarchy | #339 | answers at once with a warning, or waits for its own file |
| a check of the scaling helper (from #337) failed on a CI machine whose speed varied | #342 | limit between healthy (1.0 to 2.2) and faulty (about 80); one check with both clocks replaces two |
| a filelist whose last file is missing: nothing found in closed files until the next edit | #344 | test fails on main 20 of 20; one publish for each of six ways a load can end |
| rename refuses with "cannot find the declaration" right after the project loads | #345 | test holds each step; 2400 runs each under load; Windows and macOS CI green; review found no drift of the counts |
| a deeply nested expression or macro argument at a column limit ends the process | #340 | the reproducer is a test; run with small stacks (512 KB, 1 MB); all platforms green |
| references, highlights and rename read freed memory (three places) | #349 | address sanitizer clean over the whole suite except scaling and invariants; all platforms green |
| deeply nested `` `ifdef `` chains make the formatter slow | #346 | scaling guard by depth; Windows green after one record per open chain; same output on 1850 files; macOS checked on main |
| a long comment or name overflows the stack in std::regex | #347 | boost::regex behind one owner; small-stack tests; macOS checked on main |
| a file closed before its first shard is missing from the index | #348 | test by order; macOS arm64 checked on main |
| a file that cannot be read with its macros is read again after every edit | #351 | two tests fail without the fix; macOS checked on main |
| AutoFunc: second `;`, broken expressions and conditions, columns after CJK text (section 5) | #352 | 18000 generated calls, 1500 cut statements; macOS checked on main |
| formatting a statement with many nested blocks or items is quadratic | #341 | same output on 1376 corpus files in four configurations and 42000 random files; Linux, Windows and macOS arm64 green |
| the nightly run does not run the test suite under the sanitizers | #353 | trial run: 2117 test cases pass; its Invariants step is red as on main (ALL-OPEN, parked server items) |
| deeply nested inline constraint blocks overflow the stack with a column limit | #354 | 2000 levels on 512 KB; green on every platform |
| a line end inside `@( )`, or a format-off region in a statement, makes the line breaker refuse the statement | #356 | independent review; one corpus file changes at limit 60; macOS checked on main |
| the declaration after a macro line is indented as a continuation | #358 | independent review; green on every platform |
| a modport name without a direction is padded inside its own text (`.      b(y)`) | #359 | independent review; macOS arm64 checked on main |
| an edit is lost, or a rename waits out its limit, when the buffer is parsed in the background at that moment | #350 | independent review; rename smoke 800 of 800 under load; macOS checked on main |
| an enum's `=` column takes the `=` of a macro's arguments | #360 | independent review; macOS x64 checked on main. The commit's body on main describes #359 by mistake (stacked branch) |
| the names after an escaped port name are one column short of their minimum | #362 | independent review; macOS checked on main |
| a macro line above an enum member widens the name column | #363 | independent review; green on every platform; one corpus file changes (ibex riscv_instr_pkg.sv) |
| a non-ANSI port's default, `{a, b}`, `#(...)` or macro name is cut by the columns | #364 | independent review; darwin-arm64 or x64 had no runner, the other is green |
| header ports measured differently from how they print (comment over several lines, comment before the name, rows at different indents) | #365 | independent review; one macOS green, the other was still running at the merge |
| the guards of nested blocks are too tight for macOS arm64 (4.25 of 4 on main) | #367 | independent review; green on every platform; test only |
| a header port whose type stands right before a directive is cut (`p::   cfg_t`); `[` inside parentheses as a dimension; a format-off region inside a connection pads its `)` | #368 | independent review; darwin-x64 green, darwin-arm64 had no runner |
| the comment after a header's last port stood at another port's column when a port ends at a directive | #369 | independent review; green on every platform |
| enum and instance aligners padded lines after a format-off region (each aligner had its own test for a line start) | #370 | independent review; macOS had no runner, the same code plus #366 was green there |
| part A, step 1: the six column aligners are specs of one alignment engine (formatter_align.hpp) | #366 | three independent reviews; the merged tree was green on every platform; two rare one-blank changes named in the PR |
| the completion guard after a publish failed on macOS arm64 (limit 2, healthy runs up to 2.2, the fault 12 to 37): limit 5 | #371 | independent review measured the same instruction count at 40 to 10,240 files; green on every platform but macOS x64 (no runner) |
| with a column limit, short lines lost their columns beside a too-long one, and groups of thousands of lines lost all of them: the alignment engine settles which lines leave a group, no rounds | #372 | independent review compared the widths with the printed text on 349,000 lines; green on every platform; 7 corpus results keep 1-2 lines less, named in the PR |
| ports broken over lines had columns of their own: the older second writer of ANSI port columns is gone, one engine places all | #374 | independent review; green on every platform but macOS arm64 (no runner) |
| the `,` of ANSI ports did not line up with `section5_min_width = 0` | #375 | independent review; green on every platform |
| assignments in the `begin` of a `for`, `foreach`, `while` or `repeat` were not aligned (A3) | #376 | independent review; green on every platform but macOS (still running at the merge) |
| a table whose `{` opens in an `ifdef branch took columns in one branch only | #377 | independent review; green on every platform but macOS (no runner) |
| a directive between declarations or ports ended an aligned group (owner: only statements end there) | #378 | independent review; green on every platform but macOS (no runner) |
| the names of one port declaration in a body had a column each (point 8) | #380 | independent review; green on every platform but macOS x64 (no runner) |
| an escaped enum name's blank was counted only in enums without values (point 13) | #381 | independent review; green on every platform but macOS |
| header ports with no direction kept a column for it (point 5) | #382 | independent review; CI green, macOS as listed at the merge |
| the alignment engine's scaling guard took wall time and failed under load | #383 | independent review; green on every platform but macOS x64 (no runner) |
| an attribute or comment before a row did four different things (points 1 and 15) | #384 | independent review; green on every platform |
| a modport signal without a direction had no `,` column (point 12) | #385 | independent review; green on every platform but macOS (no runner) |
| adaptive columns past a minimum pushed the ones after them (point 4) | #386 | independent review; green on every platform but macOS arm64 (still running at the merge) |
| the last element's trailing comment followed the column in two lists of four (point 9) | #387 | independent review; green on every platform but macOS arm64 (no runner) |
| names left room for the group's `=` or `[` in one aligner of three (point 2) | #388 | independent review; green on every platform but macOS (no runner) |
| `tab_align` put some columns off the grid (points 3 and 7) | #389 | independent review; green on every platform but macOS (no runner); its code was green there with #392 |
| a macro after a first name was read as the name (point 11) | #390 | independent review; green on every platform but macOS (no runner); its code was green there with #392 |
| a port's default was text of its name (point 14) | #391 | independent review; green on every platform but macOS (no runner); its code was green there with #392 |
| a broken row's later lines and a format-off region ended no group (point 10) | #392 | independent review; green on every platform |
| lines that fit in no group pushed others out of theirs (point 19) | #393 | independent review; see the PR for macOS |
| a port in an `` `else `` far too deep: `bit #(8)` in a header read as the parameter ports (finding 24) | #395 | independent review; green on every platform |
| the element after a macro line was placed too deep or too shallow (findings 4, 16, 18) | #396 | independent review; green on every platform |
| a comment that begins an element's line went up to the line before (31, 23) | #397 | independent review; `implicit-project-smoke` failed once in CI and passed on the re-run |
| operator after a timing control was binary; `interconnect` is a net (7) | #398 | independent review; green on every platform |
| `with {...} && y` split, instance arrays, `/* c */ .W`, `coverpoint ~{...}` | #399 | independent review; one macOS job cancelled |
| several modport names on a line had no `,` column (33) | #400 | independent review; macOS not awaited |
| `if (a) ++i;` became `++ i` | #401 | independent review; macOS not awaited |
| a comment over lines after a label widened the column (32) | #402 | independent review; macOS not awaited |
| an escaped macro name left the whole file unformatted (17) | #404 | independent review; darwin-arm64 failed in the scaling helper's self-check only (#407) |
| `++i` after more controls, `with {...}` in a production, macro set in a constraint | #405 | independent review; green on every platform, Windows after one re-run (#407's test) |
| a declaration's later line got the statement column (27, 28) | #406 | independent review; macOS cancelled |
| the scaling helper's self-check failed in CI with nothing wrong | #407 | independent review; Windows and darwin-arm64 green, darwin-x64 not awaited |
| `++ i` after several attributes or `@pkg::ev` | #409 | independent review; green on every platform |
| a later line of a statement got the statement column | #410 | independent review; green on every platform |
| the server outlived a killed client while a pipe was held open (#413) | #418 | two reviews; macOS arm64 green, x64 got no runner |
| an event list breaks after its `or` and `,` | #419 | three reviews; green on every platform |
| `@$unit::ev`, `@this.ev`, `@C #(3)::ev` read whole (#416) | #420 | independent review; macOS arm64 green, x64 not waited for |
