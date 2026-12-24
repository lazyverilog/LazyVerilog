// lb: column_limit=40 hand-edited
// A statement block inside parentheses is laid out as clang-format lays
// out a lambda's body in a call argument (`f([&] { a; b; })`): with a limit
// a body of more than one statement always breaks, one statement per
// line, the `}` on its own line; a body of one statement stays on its line
// when the line the search gives it ends within the limit (with_block_fit).
// Broken, it is laid out as a block outside parentheses is.  Known clang
// difference: `rand_success = ... with {` is no block inside parentheses
// but a constraint block of the statement; its body follows the
// statement's indent, where clang indents it from the continuation line
// the block opens on (`std::randomize(` / `x, [&] {` / body one in).
module m;
  initial begin
    assert (req.randomize() with {
      addr < 10;
      size == 4;
      kind == READ;
    });
    assert (r.rand() with { a < 1; });
    assert (req.randomize() with {
      addr < 10 && size == 4;
    });
    void'(randomize(v) with {
      v > 0;
      if (a) {
        v < 3;
        b < 2;
      }
    });
    rand_success =
        std::randomize(x) with {
      x < 10;
      x > 2;
    };
  end
endmodule
