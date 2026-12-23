// lb: column_limit=50 reference=clang hand-edited
// clang-format puts a case item's statement on a line of its own; lazyverilog
// keeps it after the label.  Columns are clang's for the statement at column 12
// (nested in begin blocks), the label put back in front.
module m;
  always_comb begin
    case (state_q)
      IDLE: next_state = start_request && !stall_q
                             ? RUN
                             : IDLE;
      BUSY: next_state = done_flag_q ||
                         abort_flag_q ||
                         error_flag_q;
      DONE: next_state =
                some_long_function_name_value_q +
                offset_q;
    endcase
  end
endmodule
