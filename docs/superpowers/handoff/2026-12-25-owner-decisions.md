# Owner decisions on the open questions (2026-12-25)

Read with `2026-12-25-rename-complete.md`. These answer its "Open questions for the owner".

1. **Size:** not a concern. Leave the PR as one PR; no split needed.
2. **Slower find-references and rename: fix it all.** Not acceptable as is (uvm-core median
   13 -> 123 ms, slowest 52 ms -> 4.1 s; a 9 s rename). Profile, find where the time goes,
   and bring the request paths back near main. CLAUDE.md "Performance" rules bind: no AST
   walks or whole-project merges on request paths; consume published snapshots. Report
   before/after with the scripts in `rename-scripts/`.
3. **Lost renames: fix them all.** Renames complete on main must stay complete (the task
   already says so: signals, ports, parameters, modules, instances, locals, fields). Fix every
   newly refused case in the samples, fields and values (`id`, `imm_is_signed`) and methods
   alike; a "project is still being read" refusal on a loaded machine must not refuse a rename
   main completes either (wait or retry instead of refusing).
4. **The independent review of #301 run on the PC:** its findings are lost. Run a fresh
   independent review of the branch after the fixes (a separate reviewer subagent, most
   capable model), fix its Critical/Important findings, then report to the owner. Do not
   merge without the owner's OK (unchanged).

Reply to the owner in Korean, tersely, plain 해요체, with short RTL examples and no jargon;
end each reply with what was not checked and any risk.
