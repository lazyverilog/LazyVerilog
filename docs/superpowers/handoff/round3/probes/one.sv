module m;
  initial begin
foo(a, r.randomize() with { a < 1; // c
});
foo(a, r.randomize() with { a < 1; });
foo(a, r.randomize() with { // c
 a < 1; }, b);
foo(a, r.randomize() with { a < // c
 1; }, b);
if (r.randomize() with { a < 1; // c
}) x = 1;
if (r.randomize() with { a < 1;
// own
}) x = 1;
foo(a, r.randomize() with { if (a) b < 1; });
foo(a, r.randomize() with { if (a) // c
 b < 1; else c < 1; });
foo(a, r.randomize() with { if (a) { b < 1; } });
foo(a, r.randomize() with { a -> { b < 1; // c
} });
foo(a, r.randomize() with { aaaaaaaaaaaaaa -> { bbbbbbbbbbbbbbbbbbbb < 1; cccccccccccccc inside {1,2,3,4,5,6,7,8,9,1234,1234,1234,1234,1234}; } });
  end
endmodule
