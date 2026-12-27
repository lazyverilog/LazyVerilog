S=/tmp/claude-0/s/766661785213/scratchpad; cd $S/wt-a; cp build/lazyverilog-fmt $S/partA/fmt-$1
nice ./build/lazyverilog-tests "[formatter]~[scaling],[invariants]~[scaling]" > $S/partA/$1-tests.log 2>&1; tail -n 3 $S/partA/$1-tests.log
nice ./build/lazyverilog-tests "[align-oracle],[cst-oracle]" | tail -n 2
nice ./build/lazyverilog-tests "[scaling]" > $S/partA/$1-scaling.log 2>&1; tail -n 3 $S/partA/$1-scaling.log
bash $S/partA/sweep.sh $S/partA/fmt-$1 $1-sweep default all adaptive adaptive60; grep "files,\|^## \|^refused" $S/partA/$1-sweep.md; tail -n 1 $S/partA/$1-sweep.log
