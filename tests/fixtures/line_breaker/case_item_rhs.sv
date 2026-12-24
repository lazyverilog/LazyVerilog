// lb: column_limit=50 reference=clang
// A case item past the limit: the statement
// goes under its label, as clang-format puts it.
module m;
  always_comb begin
    case (state_q)
      IDLE: next_state = start_request && !stall_q ? RUN : IDLE;
      BUSY: next_state = done_flag_q || abort_flag_q || error_flag_q;
      DONE: next_state = some_long_function_name_value_q + offset_q;
    endcase
  end
endmodule
