// lb: column_limit=40 hand-edited
// A multi-line `define makes its macro whitespace-sensitive: no break
// goes inside its arguments.
`define WS(a) \
  a
module m;
  assign y = `WS(
               aaaaaaaa + bbbbbbbb + cccccccc + dddddddd
             );
  assign z = `FOO(
               aaaaaaaa + bbbbbbbb +
               cccccccc + dddddddd
             );
endmodule
