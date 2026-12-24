// lb: column_limit=80 hand-edited
// A statement block inside parentheses is decided innermost first: one
// that holds a block or a statement of several lines (a control's body
// starts its own line) breaks, as clang-format does not join a lambda
// body whose lines do not join.  Broken, its statements are laid out as
// outside parentheses: a nested block's `}` ends its line, `else` starts
// one, a brace-less body goes on a line of its own.
module m;
  initial begin
    assert (r.randomize() with {
      if (a) {
        b < 2;
        c < 3;
      }
    });
    assert (r.randomize() with {
      foreach (q[i]) {
        q[i] < 2;
        q[i] > 0;
      }
    });
    assert (r.randomize() with {
      if (a) {
        b < 2;
      }
    });
    assert (r.randomize() with {
      if (a)
        b < 2;
    });
    assert (r.randomize() with {
      if (a) {
        x == 0;
      }
      else {
        y == 1;
      }
      e == f;
    });
    assert (r.randomize() with {
      foreach (q[i]) {
        q[i] < 3;
      }
      g == h;
      if (b)
        x == 2;
      else
        y == 3;
    });
  end
endmodule
