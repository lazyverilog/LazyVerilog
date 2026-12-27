S=/tmp/claude-0/s/766661785213/scratchpad; CF="default all adaptive adaptive60 fixed60 zero zeroad tab tabad tabmin tabminad min minad80 spnone"
BASE=$S/partA/fmt-rc bash $S/partA/sweep.sh $S/partA/fmt-lc2 lc-sweep $CF; grep "^refused" $S/partA/lc-sweep.md | sort | uniq -c
export BASE=$S/partA/fmt-lc2; bash $S/partA/chk.sh $S/wt-a r10 $CF &
cd $S/partA/corner; j=920; for k in v s i e m p; do j=$((j+1)); nice python3 validb2.py $j 2000 $S/partA/fmt-r10 $BASE $k rg ml; done; nice python3 validh2.py 931 3000 $S/partA/fmt-r10 $BASE ml rg; nice python3 validh2.py 932 1000 $S/partA/fmt-r10 $BASE ml
wait; for j in 931 932; do for f in $S/partA/t/vp$j/bad*.sv; do cp ${f%sv}toml $S/partA/t/vp$j/lazyverilog.toml; diff <($BASE $f) <($S/partA/fmt-r10 $f) | grep '^[<>]'; done; done | grep -v 'esc+z .*,\|esc+z  *,'
nice ctest --test-dir $S/wt-a/build -j2 2>&1 | tail -4; grep "^runs\|0, not idem\|passed" $S/partA/r10-check.txt | sort | uniq -c; echo FINISHED
