module m;
  initial begin
void'(r.randomize() with { if (aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2) { c < 1; } });
r.randomize() with { aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa > 1 && bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb < 2 -> { c < 1; d < 2; } };
if (!r.randomize() with {
  if (aaaa &&
      bbbb) {
    c < 1;
  }
}) x = 1;
  end
endmodule
