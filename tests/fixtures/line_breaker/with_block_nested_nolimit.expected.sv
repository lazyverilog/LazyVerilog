// lb: column_limit=0 hand-edited
// With no limit a statement block inside parentheses that holds a broken
// one breaks too (decided innermost first), so the layout is the same
// when formatted again; a block directly inside a broken one is broken.
// In an `if`'s condition the body stands one indent in from the column
// after the `(` (clang's NestedBlockIndent there).
module m;
  initial begin
    assert (r.randomize() with {
      if (a) {
        b < 2;
        c < 3;
      }
    });
    if (!req.randomize() with {
          if (a) {
            x == 0;
          }
          else {
            y == 1;
          }
          e == f;
          foreach (q[i]) {
            q[i] < 3;
          }
          g == h;
          if (b)
            x == 2;
          else
            y == 3;
        })
      $fatal(1, "x");
    assert (r.randomize() with { if (a) { b < 2; } });
  end
endmodule
