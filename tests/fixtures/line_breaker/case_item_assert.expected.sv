// lb: column_limit=80 hand-edited
// An assertion is no statement that owns a body: its action stands at its own
// level (clang-format has no analog), so a case item keeps it on the label
// line -- with an `else` action, and as one line that fits.
module m;
  initial begin
    case (sel)
      N: assert (x)
        else
          $error("m");
      Q: assert (x) $info("p");
      R: assert (x) $info("p");
        else
          $error("m");
    endcase
  end
endmodule
