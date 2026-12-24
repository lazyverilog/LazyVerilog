// lb: column_limit=0 hand-edited
// With no limit a statement block inside parentheses keeps the user's
// lines, as clang-format with ColumnLimit: 0 keeps a lambda body's: broken
// when a line ends after its `{`, after one of its statements or before
// its `}` -- then one statement per line -- else kept on its line.
module m;
  initial begin
    assert (req.randomize() with {
      addr < 10;
      size == 4;
    });
    assert (req.randomize() with {
      addr < 10;
      size == 4;
    });
    assert (req.randomize() with { addr < 10; size == 4; });
    if (!randomize(x) with { x < 5; y > 3; })
      $fatal(1, "no");
  end
endmodule
