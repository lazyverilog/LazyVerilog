// lb: column_limit=100 layout=hanging reference=clang
// With a limit, a fixed break in a list's last item still breaks the list
// one item per line (clang counts the forced break as past the limit,
// so the list cannot stay whole); a list of one item stays whole.
module m;
  initial begin
    x = foo(aaa, bbb, g(x, // c
        y));
    x = foo(aaa, g(x, // c
        y));
    x = foo(g(x, // c
        y));
    x = foo(aaa, bbb, g(x, // c
        y), ccc);
  end
endmodule
