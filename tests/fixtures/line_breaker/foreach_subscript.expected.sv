// lb: column_limit=40 hand-edited pending
// clang breaks before the `[` (cost 500), which the search does not offer
// yet; clang also moves `begin` to a line of its own, lazyverilog keeps it.
module m;
  initial begin
    foreach (some_long_array_name_here
                 [index_variable_name]) begin
      x = 1;
    end
  end
endmodule
