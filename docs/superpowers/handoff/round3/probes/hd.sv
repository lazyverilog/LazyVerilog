module m;
  initial begin
foo(r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { c < 1; d < 2; } else if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { e < 1; } else { x < 1; } foreach (aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.bbbbbbbbbbbbbbbbbbbbbbbbb[i]) { c < 1; } });
if (r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { c < 1; d < 2; } }) x = 1;
if (r.randomize() with { aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2 -> { c < 1; d < 2; } }) x = 1;
if (r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) c < 1; else d < 1; }) x = 1;
r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { c < 1; d < 2; } };
  end
endmodule
