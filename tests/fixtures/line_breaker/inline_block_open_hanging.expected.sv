// lb: column_limit=0 layout=hanging hand-edited
// As inline_block_open, with hanging calls: `g(` / `a, b); })` keeps the
// break after `(`, the arguments at clang-format's column (Align,
// ColumnLimit 0: 36); the braces as there.
class c;
  constraint k {
    v inside {
        [0:10], 20};
  }
  function void f();
    if (randomize(x) with { x < g(
                                    a, b); })
      y = 1;
    void'(randomize(x) with { x inside {
                                      1, 2}; });
    void'(randomize(v) with { v dist {
                                      0 := 1, 1 := 2}; });
  endfunction
endclass
