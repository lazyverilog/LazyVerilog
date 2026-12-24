// lb: column_limit=50 reference=clang
module m;
  initial begin
    if (a && (bbbbbbbbbbbbbbbbbbbbb || ccccccccccccccccccc) && ddddddddd)
      x = 1;
    if (aaaaaaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbbbb == cccccccccccc && dd)
      x = 1;
    if (aaaaaaaaaaaaaaaaaaaaaaaa == bbbbbbbbbbbbbbbbbbbbbbbbb && ccccc)
      x = 1;
    if (!(request_valid_q && grant_ready_q) || abort_pending_q)
      x = 1;
    if (state_q == IDLE_STATE_VALUE ? start_request_q : done_flag)
      x = 1;
  end
endmodule
