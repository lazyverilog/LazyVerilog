# ctq.sh <commit>...: build and ctest commits in a worktree of their own, one after the other
S=/tmp/claude-0/s/766661785213/scratchpad; W=$S/partA/wt-ct
exec 9>$S/partA/ctq.lock; flock 9
for c in $@; do cd $W && git checkout -q --detach $c || exit 1
CCACHE_BASEDIR=$S nice cmake --build build -j1 > $S/partA/ctq.log 2>&1 || { echo "$c BUILD FAILED"; grep -A5 "error" $S/partA/ctq.log | head; continue; }
echo "$c $(git log -1 --format=%s | cut -c1-70): $(nice ctest --test-dir build -j1 2>&1 | grep 'tests passed\|(Failed)\|Not Run' | tr '\n' ' ')"; done >> $S/partA/ctq.txt
