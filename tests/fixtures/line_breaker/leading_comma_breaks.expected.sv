// lb: column_limit=0 hand-edited
// A comma after a `//` leads the item after it: the two start a line,
// wherever the user broke between them, so the user's breaks inside the
// item are kept as in an item that starts its own line (clang keeps them:
// the item starts a line there too).  The statements of a broken block
// are lines of their own, and keep theirs in an item that shares its line.
module m;
  initial begin
    foo(
      a // c
      , b +
            c
    );
    foo(
      a // c
      , b +
            c
    );
    y = f(
          dddd // c
          , r.randomize() with {
            if (a)
              b ==
                  1;
            else
              c < 2;
          }
        );
    foo(a, r.randomize() with {
      a <
          1;
      b < 2;
    });
  end
endmodule
