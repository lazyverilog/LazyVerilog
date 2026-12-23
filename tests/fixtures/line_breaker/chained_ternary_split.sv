// lb: column_limit=40 reference=clang
module m;
  initial begin
    data = cond1 ? aaaaaaaaaaaaaaaaaaaa : cond2 ? bbbbbbbbbbbb : cccccccccccccccccccccc;
    data = cond1 ? func_a(p1, p2, p3) : cond2 ? func_b(p4, p5) : func_c(p6, p7, p8, p9);
  end
endmodule
