// lb: column_limit=40 hand-edited
// A `//` right after a call's `(` breaks the call (MustBreak), in its
// layout (block, the lazyverilog default; clang has no such option); a
// block comment there leads the first argument and breaks nothing.
module m;
  assign y = foo( // why
               a,
               b
             );
  assign z = foo( /* why */ a, b);
endmodule
