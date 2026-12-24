// lb: column_limit=60 layout=hanging parameter_layout=hanging reference=clang
module m;
  always_comb begin
    x = `FOO(aaaaaaaaaa, bbbbbbbbbbbb, cccccccccccc, dddddddddd, eeeeeeeee);
    x = `FOO(aaaaaaaaaa + bbbbbbbbbbbb + cccccccccccc + dddddddddd + eeeeeeeee);
    y = `BAR(my_agent#(CFG_T, DRIVER_T, HOST_DRIVER_T, SEQUENCER_T, MONITOR_T), aaaa);
    z = `BAZ(f(aaaaaaaaaa, bbbbbbbbbb), g(cccccccccc, dddddddddd, eeeeeeee));
  end
endmodule
