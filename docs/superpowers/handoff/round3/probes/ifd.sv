module m;
  initial begin
foo(aaaa, r.randomize() with { a < 1;
`ifdef X
 b == 22; c < 3;
`else
 d < 1;
`endif
 e < 3; });
if (r.randomize() with {
`ifdef X
 b == 22; 
`endif
 }) x = 1;
foo(aaaa, bbbb, r.randomize() with { if (a) {
`ifdef X
 b == 22; 
`else
 c == 1; }
 else {
 d == 3;
`endif
 } });
`uvm_do_with(req, { a < 1;
`ifdef X
 b == 22; 
`endif
 c < 3; })
`M(req, if (a) { a < 1;
`ifdef X
 b == 22; 
`endif
 c < 3; })
  end
endmodule
