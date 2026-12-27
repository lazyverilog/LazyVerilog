# chk.sh <worktree> <name> <cfg...>: tests, sweeps, random runs against $BASE
S=/tmp/claude-0/s/766661785213/scratchpad; cd $1; n=$2; shift; shift; cp build/lazyverilog-fmt $S/partA/fmt-$n; T=./build/lazyverilog-tests
{ nice $T "[formatter]~[scaling],[invariants]~[scaling]" | tail -n 3
nice $T "[align-oracle],[cst-oracle]" | tail -n 2
nice $T "[scaling]" | tail -n 3
bash $S/partA/sweep.sh $S/partA/fmt-$n $n-sweep $@; grep "files,\|^## \|^refused" $S/partA/$n-sweep.md; tail -n 1 $S/partA/$n-sweep.log
cd $S/partA/corner; python3 fuzz.py 21 4000 $S/partA/fmt-$n; python3 fuzzc.py 22 3000 $S/partA/fmt-$n; python3 fuzzl.py 23 3000 $S/partA/fmt-$n; echo ALLDONE; } > $S/partA/$n-check.txt 2>&1
