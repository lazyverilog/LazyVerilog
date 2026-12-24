// lb: column_limit=50 hand-edited
// A case item statement led by an attribute follows the label rule of the
// same statement without one: under its label when the item's line runs
// past the limit or the statement owns a body, on the label's line when it
// fits.  The attribute stays on its statement's line.
module m;
  always_comb begin
    case (sel)
      SEL_A:
        (* full_case *) case (s)
          1: y = 1;
        endcase
      SEL_B:
        case (s)
          1: y = 1;
        endcase
      SEL_E:
        (* x *) if (a)
          y = 1;
      SEL_F:
        if (a)
          y = 1;
      SEL_G: (* x *) y = 1;
      SEL_H: y = 1;
    endcase
  end
endmodule
