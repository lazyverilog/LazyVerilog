module m;
  initial begin
`DV_CHECK_RANDOMIZE_WITH_FATAL(lr_instr,
  rs1 == rs1_reg[0];
  if (reserved_rd.size() > 0) {
    !(rd inside {reserved_rd});
  }
  rd != rs1_reg[0];
)
`FOO(x, if (a) {
  b == 1;
} else {
  c == 2;
})
`DV_CHECK_RANDOMIZE_WITH_FATAL(item,
  if (cfg.zero_delays) {
    host_delay == 0;
  } else { foreach (a[i]) { a[i] == 1;
   } }, "msg")
`uvm_do_with(req, {
  a == 1;
  b == 2;
})
`uvm_do_with(req, {a == 1; if (c) { b == 2; } else { b == 3; }
})
`uvm_do_with(req, { a == 1; })
  end
endmodule
