// lb: column_limit=40 reference=clang
module m;
  assign x = (aaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbbbbbb) // c
             | (cccc & dddd) | eeee;
  assign y = (aaaaaaaaaaaaaaa | bbbbbbbbbbbbbbbbbbbb) & cc | ddd;
  always_comb begin
    if (a && (bbbbbbbbbbbbbbbbbbbbb || cccccccccc) && dd)
      x = 1;
  end
endmodule
