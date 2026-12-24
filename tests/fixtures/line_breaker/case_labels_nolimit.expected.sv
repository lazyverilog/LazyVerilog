// lb: column_limit=0 hand-edited
// With no limit the user's breaks between labels are kept, as every list's:
// one label broken off breaks them all, one per line.  Labels the user
// kept on one line stay there.
module m;
  always_comb begin
    case (sel)
      SEL_ALPHA_LONG,
      SEL_BETA_LONG,
      SEL_GAMMA_LONG: begin
        y = 1;
      end
      SEL_A, SEL_B: y = 1;
      SEL_A,
      SEL_B: y = 1;
    endcase
  end
endmodule
