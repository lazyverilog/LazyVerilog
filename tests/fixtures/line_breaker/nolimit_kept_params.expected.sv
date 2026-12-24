// lb: column_limit=0 hand-edited
// A kept break inside a named override (`.W(A +` / `B)`) keeps the lists
// that hold it whole unless an item follows it (clang-format's
// BreakBeforeParameter): `u`'s `#(` and `.W(` stay on their line, `B` at
// the column after `.W(` as clang's AlignAfterOpenBracket: Align puts it;
// `v`'s `#(` breaks before `.D`, one item per line in its block layout.
module m;
  sub #(.W(A +
           B)) u(
    .a(a)
  );
  sub #(
    .W(A +
       B),
    .D(2)
  ) v(
    .a(a)
  );
endmodule
