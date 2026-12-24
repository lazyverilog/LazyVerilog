// lb: column_limit=0 hand-edited
// clang keeps a break after `|->` at ColumnLimit 0, its line after the `(`;
// clang lexes `|=>` as `|` `=>`, so its `|=>` line is taken from `|->`.
module m;
  assert property (aaaa |=>
                   bbbb);
  assert property (cccc |->
                   dddd);
endmodule
