// lb: column_limit=50 layout=hanging reference=clang
module m;
  assign z = some_value_long + other_value_long + func(argument_aaaa, argument_bbbb, argument_cccc);
  assign y = func(first_argument_value + second_argument_value + third_value, b);
endmodule
