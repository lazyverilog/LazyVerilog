// lb: column_limit=40 hand-edited
// A nested block stands at its statement's column, whatever line of the
// header its `{` is on.  The comment after a block's `{` counts toward the
// width of the line, as outside parentheses.
module m;
  initial begin
    foo(r.randomize() with {
      foreach (
          ffffffffffffffffffffffff[i] // c
        ) {
        c < 1;
        d < 2;
      }
      e < 1;
    });
    foo(r.randomize() with {
      if (aaaaaaaaaa &&
          bbbbbbbb) { // cccc
        c < 1;
        d < 2;
      }
    });
    foo(
      aaaaaa,
      r.randomize() with { // c
        c < 1;
      }
    );
  end
endmodule
