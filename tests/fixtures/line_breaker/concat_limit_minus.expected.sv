// lb: column_limit=49 hand-edited
// clang breaks after `{` and bin-packs the elements; a concatenation
// breaks one element per line after the `{` (ConcatenationHanging).
module m;
  assign bus = {aaaa_sig,
                bbbb_sig,
                cccc_sig,
                dd};
endmodule
