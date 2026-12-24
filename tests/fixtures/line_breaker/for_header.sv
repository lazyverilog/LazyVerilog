// lb: column_limit=50 reference=clang
module m;
  initial begin
    for (int i = 0; i < n; i = i + some_long_function_value_x + yy)
      x = i;
    for (int idx = 0; idx < number_of_entries_in_table; idx++)
      x = i;
    for (i = 0; i < number_of_entries_in_table && !found_q; i++)
      x = i;
    for (int index_variable = start_value; index_variable < n; i++) begin
      x = 1;
    end
    for (int i = aaaaaaaaaa + bbbbbbbbbbbbbbbbb + cccccccc; i < n; i++)
      x = i;
  end
endmodule
