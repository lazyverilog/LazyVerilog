// lb: column_limit=40 hand-edited
// clang breaks inside a macro's parentheses (`` `X( `` / `cccccccc)`); the
// parser does not split macro arguments into items, so the row breaks
// between two calls, the next call at the target + 4 (as after `=`).
module m;
  assign y = `X(aaaaaaaa) `X(bbbbbbbb)
             `X(cccccccc) `X(dddddddd);
  always_comb begin
    xxxxxxxxxx = `X(aaaaaaaaaa, bbbbbbb)
        `X(ccccccccc, ddddddd);
  end
endmodule
