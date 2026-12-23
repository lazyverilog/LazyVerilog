// lb: column_limit=50 hand-edited
// clang-format in Verilog mode lexes `return` as an identifier (it prints
// `return(`) and indents the operand lines 4 more; these are its C++ columns,
// where `return` is the keyword (ContinuationIndenter: no extra indent for the
// first fake parenthesis after `return`): under the first operand.
module m;
  function automatic int f(int a);
    return first_operand_value +
           second_operand_value + a;
  endfunction
  function automatic int g(int a);
    return (first_operand_value + second_op) +
           aaa;
  endfunction
endmodule
