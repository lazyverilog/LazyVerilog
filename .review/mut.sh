# the mutations no test noticed, and one for each fix: every one has to fail a test now
M=src/features/diagram_model.cpp; R=src/features/diagram_render.cpp; F=src/module_facts.cpp
run() { cp $2 /tmp/keep; sed -i "$3" $2; if cmp -s $2 /tmp/keep; then echo "$1: NOT APPLIED"; return; fi
  if cmake --build build --parallel 4 --target lazyverilog-tests >/tmp/b.txt 2>&1; then timeout 300 ./build/lazyverilog-tests "[diagram],[module-facts]" >/tmp/t.txt 2>&1; echo "$1: exit $? $(tail -2 /tmp/t.txt | head -1)"; grep -A1 '^-----' /tmp/t.txt | grep '^\(diagram\|module facts\):' | sort -u | sed 's/^/    /'; else echo "$1: does not compile"; grep error /tmp/b.txt | head -2; fi
  cp /tmp/keep $2; }
run "expression on unknown pin keeps its direction" $M 's/if (value \&\& dir != PinDir::In \&\& !can_be_driven(\*value))/if (false)/'
run "implicit net from one pin" $M 's/whole >= 2/whole >= 1/'
run "chain with a tap" $F 's/other_uses(last, 2) == 0/true/'
run "synchronizer? on a bus" $M 's/ \&\& !out_.nets\[size_t(source)\].bus)/)/'
run "every FIFO is one" $F 's/if (little_else(.*$/if (true)/'
run "a load is a reset" $F 's/edge.loads = edge.loads || loads.found/edge.loads = false/'
run "contradiction not said" $F 's/edge.contradicts = edge.contradicts || .*$/;/'
run "elements share a net" $M 's/return part.selects; })/return false; })/'
run "cut names not told apart" $R 's/m_.ports.size() > 1000/true/'
run "no squeeze" $R 's/give <= 6;/give < 0;/'
run "loops share an element" $M 's/key = "#" + index_scopes(path)/key = ""/'
