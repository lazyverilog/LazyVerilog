module m;
  initial begin
assert (r.randomize() with { /* b */ ccc < 1;
});
  end
endmodule
