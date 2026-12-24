module m;
  initial begin
foo(aaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbb, r.randomize() with { a < 1; // one
  b == 22; });
foo(a, r.randomize() with { // open
  a < 1; b == 22; });
foo(a, r.randomize() with { a < 1; b == 22; // last
});
foo(a, r.randomize() with { a < 1; b == 22;
// own last
});
foo(a, r.randomize() with {
// own first
a < 1; b == 22; });
foo(a, r.randomize() with { a < 1; b == 22; } // after
);
foo(a, r.randomize() with { a < 1; b == 22; }, // after comma
c);
foo(a, r.randomize() with /* pre */ { /* in */ a < 1; /* mid */ b == 22; /* end */ } /* post */);
if (r.randomize() with { a < // mid expr
 b + c; d < 2; }) x = 1;
foo(aaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbb, r.randomize() with { a < // mid expr
 b + c; if (x) // cc
 d < 2; else // ee
 e < 3; if (y) { // yy
 g < 1; } // zz
 else { h < 1; } });
if (r.randomize() with { a < 1; } // x
 && b) y = 1;
void'(r.randomize() with { a inside {1, // one
 2, // two
 3}; b dist {1 := 2, // k
 3 := 4}; });
assert (r.randomize() with { /* a
 b */ a < 1; b < 2; });
  end
endmodule
