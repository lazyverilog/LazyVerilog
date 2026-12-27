S=/tmp/claude-0/s/766661785213/scratchpad; cd $S/wt-p1
python3 - <<'P'
p='src/features/formatter_align.hpp'; s=open(p).read(); a="        while (!todo.empty()) {\n"
s=s.replace(a,a+"            { volatile size_t sink = 0; for (size_t q = 0; q < n; ++q) sink = sink + q; }\n"); open(p,'w').write(s)
P
cmake --build build -j3 >/dev/null 2>&1; echo "injected: build $?"
./build/lazyverilog-tests "align engine: thousands of rows leave one group one by one" 2>&1 | grep "scaling\|passed\|failed"
cp $S/align.bak src/features/formatter_align.hpp; git diff --stat
git commit -qam "test(scaling): the alignment engine's guard measures CPU time as the others do

It took wall time: 1.6 alone, up to 12 (limit 4) with eight copies running.
With scaling::check() it reads 0.9 to 1.6 either way.

Co-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_01SJpMDZk4v3TCQeZh9fkAYA"
bash $S/full.sh $S/wt-p1 | cut -c1-300
