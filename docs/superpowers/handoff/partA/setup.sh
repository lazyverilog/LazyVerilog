#!/bin/bash
# setup.sh SCRATCH: rebuild the measuring place of the old session. Run from the checkout of handoff/cloud-structure.
# Makes SCRATCH/{tools,partA,decide,corpus,wt} and prints what to run. Needs about 2 GB.
set -e
[ -n "$1" ] || { echo "usage: setup.sh SCRATCH"; exit 1; }
H=$(cd "$(dirname "$0")" && pwd); R=$(git -C "$H" rev-parse --show-toplevel); mkdir -p "$1"; S=$(cd "$1" && pwd)
mkdir -p $S/tools/drift $S/partA/corner $S/partA/cfg $S/partA/t $S/decide $S/corpus
cp $H/tools/{mg,full,quad}.sh $S/; cp $H/tools/{sweep,chk,check,ctq,final}.sh $S/partA/; cp $H/tools/drift.py $S/tools/
cp $H/tools/examples.py $S/decide/run.py; cp $H/tools/compare_examples.py $S/decide/run7.py
mkdir -p $S/partA/exp; cp $H/tools/exp/{cdiff,cmpc,kinds,red1,rnd0,rnd4}.py $S/partA/exp/; cp $H/tools/exp/gridchk.py $S/partA/t/
cp $H/tools/exp/*.sh $H/tools/exp/{upd,prt,pick}.py $S/partA/
cp $H/tools/random/*.py $S/partA/corner/; for f in $H/cfg/*.toml; do case $(basename $f) in drift-*) ;; *) cp $f $S/partA/cfg/;; esac; done
grep -rl /tmp/claude-0/s/766661785213/scratchpad $S --include=*.py --include=*.sh | xargs sed -i "s#/tmp/claude-0/s/766661785213/scratchpad#$S#g"
# One worktree here: the old scripts named several.
sed -i -E "s#partA/wt-ansi#wt#g; s#/wt-(a|p1)([/ ]|$)#/wt\2#g" $S/*.sh $S/partA/*.sh $S/partA/*.py $S/partA/exp/*.py $S/decide/*.py
get() { [ -d $S/corpus/$1 ] && return; git init -q $S/corpus/$1; git -C $S/corpus/$1 fetch -q --depth 1 https://github.com/$2 $3; git -C $S/corpus/$1 checkout -q FETCH_HEAD; }
get cva6 openhwgroup/cva6 bc70d82da186048a64b95060fb22f388895a2909
get ibex lowRISC/ibex 35c95d7a1324bcb6cd0a89c4276949301e8b4823
get cv32e40p openhwgroup/cv32e40p b353438ff469c030c89f6804f3b24a2852880e8b
for f in $H/cfg/drift-*.toml; do c=$(basename $f .toml); c=${c#drift-}; d=$S/tools/drift/$c; mkdir -p $d; cp $f $d/lazyverilog.toml
  (cd $S/corpus && find . -type f \( -name '*.sv' -o -name '*.svh' -o -name '*.v' \) -not -path '*/.git/*' | while read p; do mkdir -p "$d/src/$(dirname "$p")"; ln -f "$p" "$d/src/$p"; done); done
echo "corpus files: $(find $S/tools/drift/default/src -type f | wc -l) (old session: 1376)"
[ -d $S/wt ] || git -C $R worktree add -q --detach $S/wt origin/main
echo "worktree $S/wt (origin/main). Build:"
echo "  cmake -S $S/wt -B $S/wt/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
echo "  bash $S/full.sh $S/wt     # build, whole suite, 1 MB stack run"
echo "  python3 $S/tools/drift.py OLD_FMT NEW_FMT OUTDIR default all_align limit60"
