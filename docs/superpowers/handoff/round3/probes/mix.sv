module m;
  initial begin
foreach (q[i]) if (!r.randomize() with { foreach (z[j]) z[j] < 1; unique {a, b}; disable soft x; }) $fatal; else if (r.randomize() with { a < 1; b < 2; }) x = 1; else begin x = 2; end
return r.randomize() with { a < 1; b < 2; } && foo(r.randomize() with { a < 1; b < 2; });
assert property (@(posedge clk) f(r.randomize() with { a < 1; b < 2; }));
foo((r.randomize() with { a < 1; b == (r2.randomize() with { cccccccccccccc < 1; ddddddddddddddd < 2; }); }));
case (f(r.randomize() with { a < 1; b < 2; })) 1: x = 1; default: x = foo(a, r.randomize() with { a < 1; b < 2; }); endcase
do x = 1; while (r.randomize() with { a < 1; b < 2; });
repeat (f(r.randomize() with { a < 1; b < 2; })) x = 1;
wait (f(r.randomize() with { a < 1; b < 2; }) == 1);
fork begin foo(a, r.randomize() with { a < 1; b < 2; }); end join
int x = f(aaaaaaaaaaaa, r.randomize() with { a < 1; b < 2; }); // tr
logic [3:0] yyy = 1; // tt
q = arr.find(x) with (x.a == f(r.randomize() with { a < 1; b < 2; }));
f(r.randomize() with { });
f(a, r.randomize() with { ; });
f(a, r.randomize() with { a < 1 });
f(a, r.randomize(x) with { local::a < x; a[0+:3] == {b, c}; (a -> b); a == b ? c : dddddddddddddddddddddddddd == eeeeeeeeeeeeeeeeeeeeeeeeee; });
  end
endmodule
