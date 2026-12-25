// lb: column_limit=40 hand-edited
// Whether a statement block of one statement inside parentheses stays on
// its line is the search's: kept whole (nothing breaks inside it) it may
// make the lists before it break (clang joins a lambda body that fits at
// the column the layout gives it); only if its line still runs past the
// limit -- the closers after its `}` counted -- does it break.  A broken
// block does not stop the lines before it from breaking: its body is
// laid out on its own, its `}` at the column of the line it opens on,
// the body one indent in (clang's NestedBlockIndent); in a control's
// condition at least the column after the `(`.
module m;
  initial begin
    foo(
      aaaaaaaaaaaaaaaa,
      bbbbbbbbbbbbbbbb,
      r.randomize() with { a < 1; }
    );
    foo(
      aaaaaaaaaaaaaaaa,
      bbbbbbbbbbbbbbbb,
      r.randomize() with {
        a < 1;
        b < 2;
      }
    );
    if (aaaaaaaaaaaaaaaa &&
        bbbbbbbbbbbbbbbbbbbb &&
        r.randomize() with {
          a < 1;
          b < 2;
        })
      x = 1;
    if (!r.randomize() with {
          a < 1;
          b < 2;
        })
      x = 1;
    assert (foo() with {
      aaaaaaa < 1;
    });
  end
endmodule
