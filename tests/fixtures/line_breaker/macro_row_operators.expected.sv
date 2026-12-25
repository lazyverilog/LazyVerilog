// lb: column_limit=50 hand-edited
// Macro calls side by side with operators between them break after each
// operator, every call at the column after `assign y =` (clang C++
// `y = X(a, b) + X(c, d) + X(e, f);`: each operand under the first, no
// staircase).
module m;
  assign y = `X(aaaaaaaa, bbbbbbbb) +
             `X(cccccccc, dddddddd) +
             `X(eeeeeeee, ffffffff);
endmodule
