export LVTOOLS=$PWD/tools; T=bins/tests; L=bins/lsp; chmod +x bins/*; mkdir -p out; X=.review; P=$1; n=${P#*-}
need() { mkdir -p /tmp/c; for r in "$@"; do ( cd /tmp/c; case $r in uvm) u=accellera-official/uvm-core;; rvdv) u=chipsalliance/riscv-dv;; cvv) u=openhwgroup/core-v-verif;; axiavip) u=mbits-mirafra/axi4_avip;; ot|otrtl|otdv) r=ot; u=lowRISC/opentitan;; esac; [ -d $r ] || git clone -q --depth 1 https://github.com/$u.git $r; echo "$r $(git -C $r rev-parse --short HEAD)" ); done; }
slang() { [ -x /tmp/v/bin/python ] || { python3 -m venv /tmp/v; /tmp/v/bin/pip install -q pyslang==12.3.0; }; }
D="main=$L-main pr=$L-pr"
case $P in
hostile) slang; python3 -u $X/hostile.py $D ;;
real-*) n=${n%-*}; need uvm $n; slang; sudo mount -o remount,size=6G /dev/shm; timeout 6600 python3 -u $X/real.py $n ${N:-400} ${P##*-} $D ;;
speed-*) need uvm $n; timeout 5000 python3 -u $X/speed.py $n $D ;;
same-*) need uvm $n; slang; timeout 5000 python3 -u $X/same.py $n $D ;;
cache-*) need uvm $n; timeout 3000 python3 -u $X/cache.py $n $D ;;
unit) $T-pr "~[scaling]" 2>&1 | tail -4; $T-pr "[scaling]" 2>&1 | tail -4; echo "== the new cases on main"; for t in "[rename-complete]" "[rename]" "[references]"; do timeout 900 $T-main "$t" > /tmp/o 2>&1; echo "$t exit $?"; tail -3 /tmp/o; done; $T-main "[rename-complete]" -r compact 2>&1 | tail -2
 for i in $(seq 15); do $T-pr "[rename-complete]" > /tmp/o 2>&1 || { echo "FAILED round $i"; grep -B2 -A12 FAILED /tmp/o | head -40; }; done; for i in 1 2 3; do taskset -c 0 $T-pr "[rename-complete]" > /tmp/o 2>&1 || { echo "FAILED one cpu $i"; grep -B2 -A12 FAILED /tmp/o | head -40; }; done; echo repeated ;;
unitsan-*) export ASAN_OPTIONS=detect_leaks=${LEAK:-0} TSAN_OPTIONS="halt_on_error=0 exitcode=66"; for t in "[rename-complete]" "[rename],[references]" "[index-cache],[sync]" "[definition]"; do timeout 2400 $T-$n "$t" > /tmp/o 2>&1; echo "## $n $t exit $?"; grep -a "SUMMARY\|runtime error" /tmp/o | sort | uniq -c | sort -rn | head; tail -3 /tmp/o; done; cp /tmp/o out/$P.log ;;
stress-*) b=${n%%-*}; r=${n#*-}; q=${r%-*}; need uvm $q; export ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=0"; timeout 5400 python3 -u $X/stress.py $L-$b $q ${SECS:-1500} ${P##*-} ;;
fuzz-*) need uvm rvdv; export ASAN_OPTIONS=detect_leaks=0; for s in 1 2 3; do timeout 1500 python3 tools/lsp_fuzz.py --server "$PWD/$L-asan" --root /tmp/c/rvdv --src /tmp/c/rvdv/src --seconds 600 --seed $((n*10+s)) --reply-timeout 90 --command-timeout 300 --out out/fuzz 2>&1 | tail -8; done ;;
esac; true
