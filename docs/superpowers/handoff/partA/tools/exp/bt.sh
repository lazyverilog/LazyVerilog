S=/tmp/claude-0/s/766661785213/scratchpad; cd $1; shift
CCACHE_BASEDIR=$S nice cmake --build build -j2 --target lazyverilog-tests lazyverilog-fmt > $S/partA/bt.log 2>&1 || { grep -A5 "error" $S/partA/bt.log | head -40; exit 1; }
grep -A3 "warning:" $S/partA/bt.log | head
[ -n "$1" ] && ./build/lazyverilog-tests "$1" | tail -${2:-40}
