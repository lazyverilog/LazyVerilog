// lb: column_limit=0 hand-edited
// The lines of every branch of a conditional chain stand where the first
// branch's do: each branch's layout starts from the input, not from the
// columns the first one gave the lines they share.
module m;
  initial begin
    foo(r.randomize() with {
      if (aaaa > 1 &&
          bbb < 2) {
        c < 1;
`ifdef X
        d < 2;
`elsif Y
        if (c)
          e < 2;
`else
        f < 2;
        g < 2;
`endif
      }
    });
    if (r.randomize() with {
`ifdef X
          d < 2;
`else
          e < 2;
`endif
        })
      x = 1;
  end
endmodule
