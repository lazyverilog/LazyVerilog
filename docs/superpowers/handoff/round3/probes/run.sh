#!/bin/bash
# run.sh  : formats every src into every config, new+base, twice
P=$(dirname $(readlink -f $0)); N=/tmp/claude-0/-home-user-LazyVerilog/32888042-2469-5db1-92b8-a0c298e05f18/scratchpad/rev1/bin/new; B=/tmp/claude-0/-home-user-LazyVerilog/32888042-2469-5db1-92b8-a0c298e05f18/scratchpad/rev1/bin/base
for d in nl l40 l60 l80 aa; do lim=${d#l}; [ $d = aa ] && lim=80; [ $d = nl ] && lim=99999
for f in ${@:-$(cd $P/src; ls *.sv)}; do f=${f%.sv}; cd $P/$d; cp ../src/$f.sv $f.sv
timeout 20 $N $f.sv > $f.n1.sv 2>$f.err; r=$?; timeout 20 $N $f.n1.sv > $f.n2.sv 2>/dev/null
[ $r = 0 ] || echo "EXIT $r $d/$f $(head -c200 $f.err)"
cmp -s $f.n1.sv $f.n2.sv || echo "NONIDEMP $d/$f"
timeout 20 $B $f.sv > $f.b1.sv 2>/dev/null; rb=$?; timeout 20 $B $f.b1.sv > $f.b2.sv 2>/dev/null; cmp -s $f.b1.sv $f.b2.sv || echo "  (base nonidemp $d/$f)"; [ $rb = 0 ] || echo "  (base exit $rb $d/$f)"
awk -v l=$lim -v n=$d/$f '{sub(/\r$/,"")} length>l{print n": over "length": "$0}' $f.n1.sv
done; done
