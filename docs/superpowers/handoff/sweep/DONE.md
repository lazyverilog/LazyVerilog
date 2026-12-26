# Items checked and found done

| item | done by | checked with |
|---|---|---|
| section 6: #301 rename / references | #301 (f5f7122) | 640 sampled renames (seed 17941): 0 partial; 225 elaborated: 0 new errors; ctest 2175/2175 on the merged tree |
| section 6: >64 KB included header gives false syntax errors | #301 (f5f7122) | its test in the suite |
| server stays after its client goes away without `exit` | #327 (6934bf5) | `lazyverilog-lsp < /dev/null`; `request-reply-cli-smoke` |
| #232 `ask_to_index_past_limit` waits all session on an unreadable answer | #327 (6934bf5) | `implicit-project-smoke` |
| `nvim-client-smoke` race: `:RtlTree` right after didOpen | #327 (6934bf5) | four at once: 5 of 12 failed before, 0 of 24 after |
| scalar `result` / `params` ends the server | #327 (6934bf5) | `request-reply-cli-smoke` |
