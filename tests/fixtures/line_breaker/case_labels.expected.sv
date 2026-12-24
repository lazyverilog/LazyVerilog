// lb: column_limit=40 hand-edited
// A case item's labels are a list: kept on the item's line when they fit,
// one label per line at the item's column when they do not, the `:` after
// the last (clang-format puts each `case X:` on its own line).  A `begin`
// stays after the last label; a statement follows the label rule on the
// last label's line.
module m;
  always_comb begin
    case (sel)
      SEL_ALPHA_LONG,
      SEL_BETA_LONG,
      SEL_GAMMA_LONG: begin
        y = 1;
      end
      SEL_ALPHA_LONG,
      SEL_BETA_LONG: begin
        y = 1;
      end
      SEL_A, SEL_B: begin
        y = 1;
      end
      SEL_ALPHA_LONG,
      SEL_BETA_LONG,
      SEL_GAMMA_LONG: y = 1;
      SEL_ALPHA_LONG,
      SEL_BETA_LONG,
      SEL_GAMMA:
        y = alpha_value + beta_v;
      SEL_A, SEL_B, SEL_C: y = 1;
    endcase
  end
endmodule
