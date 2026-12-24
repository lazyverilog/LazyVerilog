module m;
initial begin
`uvm_do_with(req_aaaaaaaaaaaaaaaaaaaaaa, { a < 1; b < 2; })
`uvm_do_with(req_aaaaaaaaaaaaaaaaaaaaaa, sequencer_bbbbbbbbbbbbbbbbbbbbbb_ccccc_ddddddddddd_eeee, { a < 1; b < 2; })
`uvm_do_on_with(req, seqr, { aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc + dddddddddddddddd; })
`uvm_do_on_with(req, seqr, { if (a) { b < 1; } else { c < 2; } aaaaaaaaaaaaaaaaa < bbbbbbbbbbbbbbbbbbbbbbbbbb + cccccccccccccc + dddddddddddddddd; })
`uvm_do_with(req, {
  // c
  a < 1;
  if (x) { b < 2; } // d
  f == g(a, // e
  b);
})
`uvm_do_with(req, { a < 1; }) // tr
`uvm_do_with(req, { // o
 a < 1; })
`uvm_do_with(req, { a dist { 1 := 2, 3 := 4 }; b inside {1,2}; }) 
x = 1;
end
endmodule
