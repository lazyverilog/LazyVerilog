module m;
  initial begin
foo(aaaaaaaaaaaa, bbbbbbbbbbbb, r.randomize() with { a < 1; b < 2; });
foo(aaaaaaaaaaaa, r.randomize() with { a < 1; b < 2; }, bbbbbbbbbbbb);
foo(r.randomize() with { a < 1; b < 2; }, bbbbbbbbbbbb);
y = f(aaaaaaaaaa, r.randomize() with { bbbbbbbbbbbbbbbbbbbbbbbbbbb < 1; });
y = f(aaaaaaaaaa, r.randomize() with { a < 1; b < 2; } && cccccccccccccccccccccc && dddddddddddddddddddddddd);
y = f(aaaaaaaaaa, r.randomize() with { a < 1; b < 2; } && g(ccccccccccccccccccccccccccccccc, ddddddddddddddddddddddddddd));
foo(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb, r.randomize() with { a < 1; b < 2; });
foo(a, r.randomize() with { a < 1; b < 2; }, r.randomize() with { a < 1; b < 2; });
foo(a, g(b, r.randomize() with { a < 1; b < 2; }));
foo(a, g(b, r.randomize() with { a < 1; b < 2; }), c);
foo(.a(aaaaaaaaaa), .b(r.randomize() with { a < 1; b < 2; }));
if (foo(a, r.randomize() with { a < 1; b < 2; }) && ccccccccccccccccc) x = 1;
x = {a, r.randomize() with { a < 1; b < 2; }};
foo(a, // c
 r.randomize() with { a < 1; b < 2; });
  end
endmodule
