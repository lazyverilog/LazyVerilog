module m;
  initial begin
`uvm_do_with(req, // c
{
  a < 1;
  b < 2;
})
  end
endmodule
