// lb: column_limit=0 hand-edited
// clang (BinPackArguments: false) breaks every clause once the header
// breaks; it bin-packs `i < 4; i++)` only with BinPackArguments: true,
// which lazyverilog never does.  `0;` takes clang C++'s column (`int` + 4);
// Verilog mode reads `int i` as two names and gives +8.
module m;
  initial begin
    for (int i =
             0;
         i < 4;
         i++)
      x = i;
  end
endmodule
