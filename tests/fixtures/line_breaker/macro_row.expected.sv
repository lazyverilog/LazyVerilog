// lb: column_limit=40 hand-edited
// clang-format on the equivalent C++ (`y = X(aaaaaaaa) X(bbbbbbbb) ...;`)
// breaks the row between two calls, the next call at the expression's
// column (at the target + 4 after a broken `=`): a break inside a call's
// arguments costs more.  (Its Verilog mode breaks `` `X( `` / `cccccccc)``
// and after `assign`, reading the backtick calls apart.)
module m;
  assign y = `X(aaaaaaaa) `X(bbbbbbbb)
             `X(cccccccc) `X(dddddddd);
  always_comb begin
    xxxxxxxxxx = `X(aaaaaaaaaa, bbbbbbb)
        `X(ccccccccc, ddddddd);
  end
endmodule
