// lb: column_limit=40 hand-edited
// layout = "block" (the default) keeps list_indent_rule()'s columns: items
// one level past the callee, `)` under it.  The line after the `)` is
// clang's (AlignAfterOpenBracket: BlockIndent gives the same `) +` /
// `other_value + last_v;`).
module m;
  assign y = compute(
               first_argument,
               second_argument,
               third
             );
  assign w = f(
               g(aaaa, bbbb, cccc),
               dddd,
               eeeeeeeeeeeeee
             );
  assign v = compute(
               first_argument,
               second_arg
             ) +
             other_value + last_v;
endmodule
