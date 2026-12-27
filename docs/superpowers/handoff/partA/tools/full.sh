#!/bin/bash
# full.sh DIR : build, then the whole suite in two halves plus a small-stack formatter run
S=/tmp/claude-0/s/766661785213/scratchpad; cd $1; export CCACHE_BASEDIR=$S; git log --oneline -1 | cat
nice cmake --build build -j3 > build.log 2>&1 || { grep "error" build.log | head; echo BUILD FAILED; exit 1; }
rm -f ct1.log ct2.log
(ctest --test-dir build -j2 -I 1,,2 > ct1.log 2>&1 & ctest --test-dir build -j2 -I 2,,2 > ct2.log 2>&1 & (ulimit -s 1024; ./build/lazyverilog-tests "[formatter]~[scaling]" > small.log 2>&1) & wait)
grep -h "tests passed\|tests failed\|(Failed)\|(Timeout)\|SEGFAULT" ct1.log ct2.log; echo "1 MB stack: $(tail -2 small.log | head -1)"
