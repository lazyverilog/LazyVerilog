// lb: column_limit=80
// A case item whose `label: statement` line runs past the limit puts the
// statement on its own line at the item's indent + indent_size (clang-format
// with AllowShortCaseLabelsOnASingleLine: true unmerges the short case); a
// `begin` stays after its labels.  Labels that do not fit on the line take
// one line each (case_labels).
module m;
  always_comb begin
    unique case (csr_addr)
      CSR_MHPMCOUNTER3, CSR_MHPMCOUNTER4, CSR_MHPMCOUNTER5:
        csr_rdata_int = mhpmcounter_q[csr_addr_i[4:0]];
      CSR_A: x = y;
      CSR_MHPMCOUNTER6,
      CSR_MHPMCOUNTER7,
      CSR_MHPMCOUNTER8,
      CSR_MHPMCOUNTER9,
      CSR_MHPMCOUNTER10: csr_rdata_int = '0;
      CSR_B,
      CSR_C,
      CSR_D,
      CSR_E,
      CSR_F,
      CSR_G,
      CSR_H,
      CSR_I,
      CSR_J,
      CSR_K,
      CSR_LL: begin
        y = 1;
      end
      default:
        csr_rdata_int = some_function_name_x(argument_one, argument_two_x);
    endcase
    case (s) inside
      4'he, 4'hf, LONG_LABEL_ONE, LONG_LABEL_TWO, LONG_LABEL_THREE:
        r = long_value_a + b;
    endcase
  end
endmodule
