# bf.sh NAME: build the formatter only, copy to fmt-NAME
S=/tmp/claude-0/s/766661785213/scratchpad; cd $S/partA/wt-ansi
CCACHE_BASEDIR=$S nice cmake --build build -j2 --target lazyverilog-fmt > $S/partA/bt.log 2>&1 || { grep -A5 "error" $S/partA/bt.log | head -40; exit 1; }
cp build/lazyverilog-fmt $S/partA/fmt-$1
