// lb: column_limit=0 layout=hanging hand-edited
// clang (ColumnLimit 0, BinPackArguments: false) joins `foo(a, b,` / `c)`:
// once `b` started on `a,`'s line the list may not break (NoLineBreak),
// so a table the user wrapped in rows becomes one line however long.  A
// break at the list's own level breaks it one item per line instead.
module m;
  initial begin
    foo(a,
        b,
        c);
    x = {a,
         b,
         c};
  end
endmodule
