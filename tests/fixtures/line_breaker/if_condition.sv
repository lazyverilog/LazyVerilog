// lb: column_limit=50 reference=clang pending
module m;
  always_comb begin
    if (req_valid && !stall && grant[idx] && ready_q && en)
      x = 1;
    nxt = (state == IDLE) ? (start ? RUN : IDLE) : (done ? IDLE : state);
  end
endmodule
