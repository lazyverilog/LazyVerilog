// lb: column_limit=50 hand-edited
// A case item's statement goes under its labels when the labels and the
// whole statement do not fit on one line (clang-format's short case merge,
// checked as C++): a statement that owns a body (`if`, `for`) never fits,
// and `default` with no `:` is a label like `default:`.
module m;
  always_comb begin
    case (sel)
      SEL_A:
        if (alpha_valid_q && beta_ready_q)
          result_q = alpha_input;
      SEL_B:
        for (int i = 0; i < 2; i++)
          x = 1;
      SEL_C:
        if (c)
          x = 1;
        else
          x = 2;
      SEL_D: x = 1;
      SEL_E: begin
        x = 1;
      end
      default
        result_q =
            alpha_input + beta_input + gamma_in;
    endcase
    case (s)
      default x = 1;
    endcase
  end
endmodule
