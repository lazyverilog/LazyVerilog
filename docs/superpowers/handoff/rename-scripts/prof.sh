prof () 
{ 
    rm -f $S/prof.$3*;
    CPUPROFILE=$S/prof.$3 CPUPROFILESIGNAL=12 LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libprofiler.so REPS=${REPS:-3} ONLY=$2 SEED=9191 N=8 timeout 100 python3 $S/slow.py $1 ${BIN:-$S/bin/c236};
    ls $S/prof.$3*;
    f=$(ls -S $S/prof.$3* | head -1);
    google-pprof --text --cum ${BIN:-$S/bin/c236} $f 2> /dev/null | c++filt | cut -c1-190 | head -${LINES_:-60}
}
