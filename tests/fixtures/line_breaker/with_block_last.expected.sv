// lb: column_limit=60 hand-edited
// A broken statement block that ends the last argument leaves the
// arguments before it on their line, as clang does with a lambda there:
// its lines are no item of the list.
module m;
  initial begin
    foo(aaaaaaaaaaaa, bbbbbbbbbbbb, r.randomize() with {
      a < 1;
      b < 2;
    });
    y = f(aaaaaaaaaa, r.randomize() with {
      bbbbbbbbbbbbbbbbbbbbbbbbbbb < 1;
    });
    foo(
      aaaaaaaaaaaa,
      r.randomize() with {
        a < 1;
        b < 2;
      },
      bbbbbbbbbbbb
    );
  end
endmodule
