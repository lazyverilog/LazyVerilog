// lb: column_limit=50 reference=clang hand-edited
// hand-edited: clang-format puts `default:`'s statement on a line of its own.
module m;
  initial begin
    while (count_q < limit_value && !done_flag && enable_q)
      count = count + 1;
    while (count_q < limit_value && !done_flag && en) begin
      count = count + 1;
    end
    repeat (number_of_cycles + extra_cycles * multiplier_q)
      count = count + 1;
    while (fifo_count_q != 0 && (fifo_head_q.valid || fifo_tail_q.valid))
      count = count + 1;
    case (selector_signal_a_q ^ selector_signal_b_q ^ select_c_q)
      default: count = 1;
    endcase
    wait(ready_signal_q && valid_signal_q && grant_signal);
  end
endmodule
