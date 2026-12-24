// lb: column_limit=0 hand-edited
// With no limit a user's break right after a list's opener is kept, in a
// statement block kept on its line (`with { ... }` inside parentheses)
// too: the search breaks inside such a block as inside any nested scope.
// The call takes its block layout (lazyverilog's default; clang has no
// such layout); the braces break after the opener, the items at the
// operand + 4 (clang reads `inside`/`dist` as names, not operators).
class c;
  constraint k {
    v inside {
        [0:10], 20};
  }
  function void f();
    if (randomize(x) with { x < g(
                                  a,
                                  b
                                ); })
      y = 1;
    void'(randomize(x) with { x inside {
                                      1, 2}; });
    void'(randomize(v) with { v dist {
                                      0 := 1, 1 := 2}; });
  endfunction
endclass
