// lb: column_limit=40 hand-edited
// clang-format on the equivalent C++ (`y = X(aaaaaaaa) X(bbbbbbbb) ...;`)
// breaks the row between two calls: a break inside a call's arguments
// costs more.  The next call goes at the expression's column after
// `assign y =` (clang's C++ puts it at the target + 4).  Its Verilog
// mode breaks `` `X( `` / `cccccccc)`` and after `assign`, reading the
// backtick calls apart.
module m;
  assign y = `X(aaaaaaaa) `X(bbbbbbbb)
             `X(cccccccc) `X(dddddddd);
  always_comb begin
    xxxxxxxxxx = `X(aaaaaaaaaa, bbbbbbb)
        `X(ccccccccc, ddddddd);
  end
endmodule
