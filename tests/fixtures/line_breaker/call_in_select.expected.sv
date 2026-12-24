// lb: column_limit=40 layout=hanging hand-edited
// clang bin-packs a call inside `[` (`mem[compute(` / `aaaa, bbbb, cccc)] +`);
// lazyverilog never bin-packs: one argument per line after the `(`.
module m;
  assign y = mem[compute(aaaa,
                         bbbb,
                         cccc)] +
             ddd;
endmodule
