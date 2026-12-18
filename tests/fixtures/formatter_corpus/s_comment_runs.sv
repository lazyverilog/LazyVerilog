// Comments packed next to list openers and separators: each must keep the
// role it was formatted with when the output is read again.
module s_comment_runs #(/* a */ /* b */ parameter int W = 8, /* c */ // d
                        parameter int D = 2) (
  input logic clk, /* t */ // more
  output logic q
);
  sub #(/* a */ /* b */ .A(1), .BB(2)) u_sub (.clk(clk));
  sub u_p (/* a */ /* b */ .clk(clk), .dd(d));
  sub #(.A(1), /* t */ // more
        .C(3)) u_c (.x(x));
  sub #(.A(1), /* t */
        .B(2)) u_h (.x(x));
  initial y = fn(/* a */ /* b */ alpha_argument, beta_argument, gamma_argument, delta_argument_long);
  initial z = fn(aa, /* t */ // more
                 bb);
  initial w = fn(/* only */ aa, bb);
  // Comments between two connections, and after a leading comma.
  sub u_i (.a(a), /* a */ /* b */
           .b(b), /* c */
           /* d */ .c(c), // l
           /* e */ /* f */ .d(d));
  sub #(.P0(0) // l
        , /* a */
        .P1(1)) u_l (.c(c));
  // A directive between the comma and the comments.
  initial z = f(aa,
`ifdef X
      bb,
`endif
      /* u */ cc);
  sub u_d (.a(a),
`ifdef X
           /* t */ /* v */ .b(b),
`endif
           .c(c));
  // A comment of two lines after a leading comma.
  sub #(.P0(0) // l
        , /* a
        bb */ .P1(1), .PPPPPPP2(2)) u_m (.c(c));
endmodule
