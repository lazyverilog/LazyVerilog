// lb: column_limit=40 break_policy=never hand-edited
// break_policy = "never" has no clang-format equivalent: calls stay whole,
// the line breaks at an operator or `=` (clang columns), and stays long
// when no break shortens it (`=` would put the call at the target + 4).
module m;
  assign w = foo(a, b) +
             compute(first_arg, second);
  assign v = compute(first_argument, second_argument);
endmodule
