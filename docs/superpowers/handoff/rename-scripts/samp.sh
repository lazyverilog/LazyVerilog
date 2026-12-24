# samp.sh SEED BIN TAG : the five samples, three at a time
export SEED=$1 N=${N:-11}
printf '%s\n' uvm rvdv tvip axiavip cvv | xargs -P3 -I{} python3 $S/rs/rencorp.py {} $2 $3
