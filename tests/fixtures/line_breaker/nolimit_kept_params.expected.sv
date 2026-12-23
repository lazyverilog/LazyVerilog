// lb: column_limit=0 hand-edited
// A kept break inside a named override (`.W(A +` / `B)`) breaks the lists
// that hold it, one item per line in their (block) layouts: the `#(` and
// the `.W(`.  clang-format has no block `#(`; with AlignAfterOpenBracket:
// Align it keeps `W(A +` / `B)` hanging, which is the hanging layout.
module m;
  sub #(
    .W(
      A +
      B
    )
  ) u(
    .a(a)
  );
  sub #(
    .W(
      A +
      B
    ),
    .D(2)
  ) v(
    .a(a)
  );
endmodule
