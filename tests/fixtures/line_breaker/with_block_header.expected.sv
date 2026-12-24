// lb: column_limit=60 hand-edited
// A nested statement block whose own header breaks stands at its
// statement's column, not at the broken header's: an `if`'s, an
// `else if`'s, a `foreach`'s, an `->`'s, as outside parentheses (clang's
// child blocks).  A block of one constraint and a directive takes the
// column it has with no limit: in a condition, from after the `(`.
module m;
  initial begin
    foo(r.randomize() with {
      if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 &&
          bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) {
        c < 1;
        d < 2;
      }
      else if (aaaaaaaaaaaaaaaaaaaaaaaa > 3 &&
               bbbbbbbbbbbbbbbbbbbb < 4) {
        e < 1;
      }
    });
    foo(r.randomize() with {
      foreach (
          a_long_array_name_of_forty_two_characters_[i]) {
        c < 1;
      }
      aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa > 1 &&
          bbbbbbbbbbbbbbbbbbbbbbbbb -> {
        c < 1;
      }
    });
    if (r.randomize() with {
`ifdef X
          b < 2;
`endif
        })
      x = 1;
  end
endmodule
