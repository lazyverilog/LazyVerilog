module m;
  initial begin
foo(r.randomize() with { aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc; });
if (r.randomize() with { aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc; }) x = 1;
while (r.randomize() with { aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc; }) x = 1;
void'(r.randomize() with { aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc; });
if (r.randomize() with { aaa dist { [0:10] := 1111111, [11:20] := 2222222, [21:30] := 333333, 5 := 6 }; soft bbb inside {1111,2222,3333,4444,5555,6666,7777,8888,9999,1234}; }) x = 1;
if (!req_item_c.randomize() with { foreach (interrupt_channel_mask[ii]) { if (ii == 3) { req_item_c.interrupt_channel_mask == 1 << ii + 3333333333; } else if (ii == 4) { b == 2; } else { c == 1; } } }) begin x = 1; end
assert (r.randomize() with { solve aaaaaaaaaaaaaaaaaaaaaaa before bbbbbbbbbbbbbbbbbbbbbbbbbbbb; mode -> { a < 1; b < 2; } mode2 -> cccccccccccccccccccccccccccccc == ddddddddddddddddddddd; }) else $error("x");
  end
endmodule
