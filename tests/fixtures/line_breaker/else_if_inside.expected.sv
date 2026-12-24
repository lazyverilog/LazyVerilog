// lb: column_limit=60 hand-edited
// clang (reference=clang) gives the same list layout after `end else if (`;
// lazyverilog puts `else` on a line of its own (wrap_end_else_clauses), so
// the elements line up after that line's `{`.
module m;
  initial begin
    if (category == LOAD) begin
      x = 1;
    end
    else if (instr_name inside {FMV_X_W,
                                FMV_X_D,
                                FCVT_W_S,
                                FCVT_WU_S,
                                FCVT_L_S}) begin
      x = 2;
    end
  end
endmodule
