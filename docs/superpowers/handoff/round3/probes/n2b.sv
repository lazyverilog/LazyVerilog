module m;
  initial begin
`DV_CHECK_FATAL(r.randomize() with {
  a < 1;
  b < 2;
})
`DV_CHECK_FATAL(r.randomize() with { a < 1; b < 2; }, "msg message message message mmmmmmmm")
`DV_CHECK_FATAL(r.randomize() with { 
  a < 1; 
  if (b) {
     c < 2; } 
  }, "msg")
void'(`M(r.randomize() with {
  a < 1;
  b < 2;
}));
if (`M(r.randomize() with {
  a < 1;
  b < 2;
})) x = 1;
`uvm_do_with(req, // c
{
  a < 1;
  b < 2;
})
`uvm_do_with(req, /* c */ {
  a < 1;
  b < 2;
} /* d */)
`uvm_do_with(req, {
  a < 1;
  b < 2;
} // d
)
`M(x; `uvm_do_with(req, {
  a < 1;
  b < 2;
}) y;)
`M(begin `uvm_do_with(req, {
  a < 1;
  b < 2;
}) end)
`uvm_do_with(req, {
  a < 1;
  b < 2;
}, c; d;)
`uvm_do_with({
  a < 1;
  b < 2;
}, {
  c < 1;
  d < 2;
})
  end
endmodule
