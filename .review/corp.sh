# one design: checker against slang, every mark, sample pictures
n=$1; chk=$PWD/../bins/lazyverilog-diagram-check; o=$PWD/../out; mkdir -p c $o/$n; cd c
get() { git clone -q --depth 1 https://github.com/$1 $n 2>&1 | tail -1; git -C $n log -1 --format="$1 %H"; }
case $n in
picorv32) get YosysHQ/picorv32; L="$n/picorv32.v $(ls $n/picosoc/*.v | grep -v _tb)";;
serv) get olofk/serv; L=$(ls $n/rtl/*.v $n/servile/*.v $n/servant/*.v);;
vaxi) get alexforencich/verilog-axi; L=$(ls $n/rtl/*.v);;
veth) get alexforencich/verilog-ethernet; L=$(ls $n/rtl/*.v $n/lib/axis/rtl/*.v);;
darkriscv) get darklife/darkriscv; L=$(ls $n/rtl/*.v); I="$n/rtl";;
zipcpu) get ZipCPU/zipcpu; L=$(find $n/rtl -name '*.v');;
wb2axip) get ZipCPU/wb2axip; L=$(ls $n/rtl/*.v);;
scr1) get syntacore/scr1; L=$(find $n/src -name '*.sv' | grep -v /tb/); I="$n/src/includes";;
wally) get openhwgroup/cvw; L="$n/src/cvw.sv $(find $n/src -name '*.sv' | grep -v 'src/cvw.sv')"; I="$n/config/shared $n/config/rv64gc";;
hazard3) get Wren6991/Hazard3; L=$(find $n/hdl -name '*.v'); I="$n/hdl";;
veer) get chipsalliance/Cores-VeeR-EH1; L="$(ls $n/design/include/*.sv) $(find $n/design -name '*.sv' | grep -v include)"; I="$n/design/include";;
afifo) get dpretet/async_fifo; L=$(ls $n/rtl/*.v);;
bjump) get bespoke-silicon-group/basejump_stl; L=$(ls $n/bsg_misc/*.sv $n/bsg_dataflow/*.sv $n/bsg_async/*.sv $n/bsg_mem/*.sv $n/bsg_noc/*.sv $n/bsg_cache/*.sv | sort -t/ -k3); L="$(echo "$L" | grep _pkg) $(echo "$L" | grep -v _pkg)"; I="$n/bsg_misc $n/bsg_noc $n/bsg_cache";;
esac
{ for i in $I; do echo "+incdir+$PWD/$i"; done; for f in $L; do echo "$PWD/$f"; done; } > $n.f
wc -l < $n.f
/usr/bin/time -f "checker %es %MKB" timeout 1200 $chk -f $n.f $PWD/$n > $o/$n/check.txt; echo "exit $?"; tail -1 $o/$n/check.txt
sed 's/.*: \(cannot\|alias\|output\|instance\|logic\|drawn\|registers\|combin\|one rail\|several\)/\1/' $o/$n/check.txt | cut -d' ' -f1-4 | sort | uniq -c | sort -rn | head
head -40 $o/$n/check.txt | cut -c1-260
python3 ../marks.py ../../bins/lazyverilog-lsp $n $n.f $o/$n
