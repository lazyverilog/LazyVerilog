// lb: column_limit=0 hand-edited
// A user's break where no layout has one (`b +` / `c && d` in a block kept
// on its line) is joined, and the statement is searched again in the same
// pass: the blocks beside it stand at their columns and keep the breaks
// their own constraints hold.
module m;
  initial begin
    foo(
      r.randomize() with { a == b + c && d; },
      s.randomize() with {
        x < 1;
      }
    );
    foo(
      g(a, b) // c
      , en
            ? b
            : c,
      s.randomize() with {
        x < 1;
      }
    );
    foo(r.randomize() with { a == b + c && d; }, s.randomize() with {
      x <
          1;
    });
  end
endmodule
