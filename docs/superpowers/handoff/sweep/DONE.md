# Items checked and found done

| item | done by | checked with |
|---|---|---|
| section 6: #301 rename / references | #301 (f5f7122) | 640 sampled renames (seed 17941): 0 partial; 225 elaborated: 0 new errors; ctest 2175/2175 on the merged tree |
| section 6: >64 KB included header gives false syntax errors | #301 (f5f7122) | its test in the suite |
| server stays after its client goes away without `exit` | #327 (6934bf5) | `lazyverilog-lsp < /dev/null`; `request-reply-cli-smoke` |
| #232 `ask_to_index_past_limit` waits all session on an unreadable answer | #327 (6934bf5) | `implicit-project-smoke` |
| `nvim-client-smoke` race: `:RtlTree` right after didOpen | #327 (6934bf5) | four at once: 5 of 12 failed before, 0 of 24 after |
| scalar `result` / `params` ends the server | #327 (6934bf5) | `request-reply-cli-smoke` |
| #293 warm start or open/close without an edit loses references; uvm_report_object 5->720; rename does nothing there | #301 (f5f7122) | references of 60 names each in riscv-dv, core-v-verif and UVM: cold, warm and after open/close give the same places; OpenTitan not checked |
| #293 warm start slower | #301 (f5f7122) | core-v-verif 33 -> 22 ms, riscv-dv 27 -> 21 ms (measured for #301) |
| GitHub issue #18 | closed on GitHub | covered by `column_limit` |
| indexing one file with many modules takes quadratic time | #334 (f0f9a8a) | 10,000 modules: 2.2 -> 0.09 s; its scaling test |
| #289 diagram: `case` generate gives a false "may be one element" | not reproduced on main f0f9a8a | small example |
| #290 diagram: stack overflow on a deep expression | not reproduced on main f0f9a8a | 100,000 terms |
