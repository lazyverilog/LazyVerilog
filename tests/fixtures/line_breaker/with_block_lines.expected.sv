// lb: column_limit=0 hand-edited
// With no limit, blocks in parentheses the user or a comment broke.  A
// nested block whose header the user broke stands at its statement's
// column; a directive stays at column 0; the body of an `if` whose header
// a `//` ends is one indent in, and a brace-less body is a statement of
// its own at any depth of them (its lines continue it, an inner `if`'s body
// is one more indent in); a `//` inside a constraint breaks the whole
// block, and the list around it, in the first pass.
module m;
  initial begin
    if (!r.randomize() with {
          if (aaaa &&
              bbbb) {
            c < 1;
            d < 2;
          }
        })
      x = 1;
    if (r.randomize() with {
          a < 1;
`ifdef X
          b < 2;
`endif
          c < 3;
        })
      x = 1;
    foo(r.randomize() with {
      if (a) // c
        b < 1;
      d < 2;
      if (a)
        if (b)
          c ==
              1;
        else
          d < 1;
      else // t
        if (e)
          f < 1;
      foreach (q[i])
        if (i > 0)
          q[i] > q[i-1];
    });
    foo(
      a,
      r.randomize() with {
        a < // c
            1;
      },
      b
    );
    if (r.randomize() with {
          a < // mid
              b + c;
          d < 2;
        })
      x = 1;
  end
endmodule
