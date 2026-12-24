module m;
  initial begin
if (r.randomize() with {
`ifdef X
 b == 22;
`endif
 c < 1;
 }) x = 1;
  end
endmodule
