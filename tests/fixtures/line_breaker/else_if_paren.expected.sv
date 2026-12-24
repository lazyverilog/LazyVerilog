// lb: column_limit=50 hand-edited
// clang moves `begin` to a line of its own when the `)` line is too long;
// lazyverilog keeps it on the header line (statement.begin_newline = false).
module m;
  initial begin
    if (a) begin
      x = 1;
    end
    else if (
        some_extremely_long_condition_signal_name) begin
      x = 2;
    end
  end
endmodule
