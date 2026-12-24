// lb: column_limit=60 hand-edited
// A broken statement block's lines are searched as lines outside
// parentheses are, whatever holds the block (a call kept whole, an `if`
// condition, a list broken around it): clang formats a lambda's lines on
// their own.
module m;
  initial begin
    foo(r.randomize() with {
      aaaaaaaaaaaaaaaaa <
          bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc;
    });
    if (r.randomize() with {
          aaaaaaaaaaaaaaaaa <
              bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc;
        })
      x = 1;
    x = f(r.randomize() with {
      aaaaaaaaaaaaaaaaa <
          bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc;
    });
    foo(
      aaaaaaaaaaaaaaaaaaaaaaaaa,
      bbbbbbbbbbbbbbbbbbbbbbbbbb,
      r.randomize() with {
        a < 1; // one
        b == 22;
      }
    );
  end
endmodule
