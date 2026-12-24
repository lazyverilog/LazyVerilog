# lat.sh TAG BIN names... : serial, idle machine
t=$1; b=$2; shift 2; for n in "$@"; do SEED=9191 N=8 timeout 200 python3 $S/rs/latref.py $n $b $t 2>&1 | tail -1; done
