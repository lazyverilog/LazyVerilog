#include "features/formatter.hpp"
#include "config.hpp"
#include <cctype>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <iostream>
#include <vector>

namespace {

FormatOptions port_section_stress_options(bool align_adaptive) {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = align_adaptive;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;
    return opts;
}

FormatOptions var_section_stress_options(bool align_adaptive) {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = align_adaptive;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 13;
    opts.var_declaration.section4_min_width = 16;
    return opts;
}

// The port-declaration defaults before alignment became opt-in (align on,
// fixed 10/20/20/30/30 columns).  Tests whose expected output was written
// against those columns pin them here: they test headers, comments and
// directives, not the defaults.  Explicit settings after this call still win.
void pin_legacy_port_columns(FormatOptions& opts) {
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 20;
    opts.port_declaration.section3_min_width = 20;
    opts.port_declaration.section4_min_width = 30;
    opts.port_declaration.section5_min_width = 30;
    // The five sections add up to 110 columns, past the default limit,
    // where alignment gives way.
    opts.column_limit = 200;
}

} // namespace

TEST_CASE("formatter: function calls support block layout", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "block";
    opts.indent_size = 4;

    // The break after `arg1,` breaks the call, one argument per line.
    CHECK(format_source("result = my_func(arg1,\narg2, arg3);\n", opts) == "result = my_func(\n"
                                                                          "             arg1,\n"
                                                                          "             arg2,\n"
                                                                          "             arg3\n"
                                                                          "         );\n");
}


TEST_CASE("formatter: member function calls support hanging layout", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "hanging";

    CHECK(format_source("op.configure(.parent(this),\n.size(2), .lsb_pos(0));\n", opts) ==
          "op.configure(.parent(this),\n"
          "             .size(2),\n"
          "             .lsb_pos(0));\n");
}

TEST_CASE("formatter: hanging function calls use rendered spacing for prefix width", "[formatter]") {
    FormatOptions opts;
    // No limit: the call keeps the breaks it was written with.
    opts.column_limit = 0;
    opts.function_call.layout = "hanging";
    opts.function_call.space_before_paren = false;
    opts.function_call.space_inside_paren = false;

    const std::string src =
        "class c;\n"
        "  function void f();\n"
        "    if (!uvm_config_db #(dma_sys_tl_vif)::get(this,\n"
        "                                             \"\",\n"
        "                                             \"dma_sys_tl_vif\",\n"
        "                                             cfg.dma_sys_tl_vif)) begin\n"
        "      `uvm_fatal(`gfn, \"failed to get dma_sys_tl_vif from uvm_config_db\")\n"
        "    end\n"
        "  endfunction\n"
        "endclass\n";

    const std::string expected =
        "class c;\n"
        "  function void f();\n"
        "    if (!uvm_config_db #(dma_sys_tl_vif)::get(this,\n"
        "                                              \"\",\n"
        "                                              \"dma_sys_tl_vif\",\n"
        "                                              cfg.dma_sys_tl_vif)) begin\n"
        "      `uvm_fatal(`gfn, \"failed to get dma_sys_tl_vif from uvm_config_db\")\n"
        "    end\n"
        "  endfunction\n"
        "endclass\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: function call pass ignores hidden source whitespace", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src =
        "function void f();\n"
        "  if (cfg.is_chip == 0) begin\n"
        "    foreach (cfg.ral_models[i]) begin\n"
        "      if (cfg.ral_models[i].has_shadowed_regs() &&\n"
        "          !uvm_config_db#(rst_shadowed_vif)::get(this, \"\", \"rst_shadowed_vif\",\n"
        "                                                 cfg.rst_shadowed_vif)) begin\n"
        "        `uvm_fatal(get_full_name(), \"failed\")\n"
        "      end\n"
        "    end\n"
        "  end\n"
        "endfunction\n";

    const std::string once = format_source(src, opts);
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: safety accepts unchanged token streams", "[formatter][safety]") {
    FormatOptions opts;
    opts.port_declaration.align = false;
    opts.var_declaration.align = false;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\nlogic a;\nendmodule\n";
    const std::string out = format_source(src, opts);
    CHECK(out == "module top;\n"
                 "logic a;\n"
                 "endmodule\n");
}



TEST_CASE("formatter: safety ignores trailing whitespace in comment token text", "[formatter][safety]") {
    FormatOptions opts;
    opts.port_declaration.align = false;
    opts.var_declaration.align = false;
    opts.default_indent_level_inside_outmost_block = 0;

    // Slang lexes the space before the newline as part of the `//` comment
    // token. The renderer removes trailing spaces at line boundaries, so the
    // safety check must compare token text after trimming trailing whitespace.
    const std::string src = "module top;\n"
                            "// padded comment   \n"
                            "logic a;\n"
                            "endmodule\n";
    const std::string out = format_source(src, opts);
    CHECK(out.find("// padded comment   ") == std::string::npos);
    CHECK(out.find("// padded comment\n") != std::string::npos);
    CHECK(format_source(out, opts) == out);
}



TEST_CASE("formatter: safety ignores trailing whitespace in directive token text", "[formatter][safety]") {
    FormatOptions opts;
    opts.port_declaration.align = false;
    opts.var_declaration.align = false;
    opts.default_indent_level_inside_outmost_block = 0;

    // Slang includes spaces before the newline in single-line preprocessor
    // directive token text. The renderer trims those spaces, so safe mode
    // should normalize trailing token whitespace before comparing text.
    const std::string src = "`ifndef FOO\n"
                            "`define FOO\n"
                            "`endif   \n";
    const std::string out = format_source(src, opts);
    CHECK(out == "`ifndef FOO\n"
                 "`define FOO\n"
                 "`endif\n");
    CHECK(format_source(out, opts) == out);
}

TEST_CASE("formatter: conditional preprocessor directives are own-line column zero", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // Conditional directives describe compile-time source structure.  They
    // should not inherit indentation from the surrounding runtime syntax, even
    // when they appear inside begin/end blocks or list-like constructs.  The
    // statements/data guarded by the directives keep their normal indentation.
    const std::string input =
        "module top;\n"
        "always_comb begin\n"
        "    `ifdef USE_FAST\n"
        "y = fast;\n"
        "    `elsif USE_SLOW\n"
        "y = slow;\n"
        "    `else\n"
        "y = fallback;\n"
        "    `endif // USE_FAST\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "always_comb begin\n"
        "`ifdef USE_FAST\n"
        "    y = fast;\n"
        "`elsif USE_SLOW\n"
        "    y = slow;\n"
        "`else\n"
        "    y = fallback;\n"
        "`endif // USE_FAST\n"
        "end\n"
        "endmodule\n";

    const std::string out = format_source(input, opts);
    CHECK(out == expected);
    CHECK(format_source(out, opts) == out);
}



TEST_CASE("formatter: function call leading line comments keep following argument separate", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "hanging";

    const std::string src =
        "function void f();\n"
        "  string cmd = $sformatf(\n"
        "      // use `--wide` to avoid truncating the output\n"
        "      // `\\s%0s$` ensures an exact match.\n"
        "      \"/usr/bin/readelf -s --wide %0s | grep \\\"\\\\s%0s$\\\" > %0s\",\n"
        "      elf_file, escaped_symbol, out_file);\n"
        "endfunction\n";

    const std::string once = format_source(src, opts);
    CHECK(once.find("exact match.\"/usr/bin/readelf") == std::string::npos);
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: macro before function declaration is split", "[formatter]") {
    FormatOptions opts;

    std::string formatted = format_source(
        "class c;\n"
        "    `uvm_object_utils(jtag_dtm_reg_dmi) function new (string name=\"\");\n"
        "    endfunction\n"
        "endclass\n",
        opts);

    CHECK(formatted.find("`uvm_object_utils(jtag_dtm_reg_dmi) function") == std::string::npos);
    CHECK(formatted.find("`uvm_object_utils(jtag_dtm_reg_dmi)\n") != std::string::npos);
}


TEST_CASE("formatter: predefined uvm block macros affect indentation", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;

    CHECK(format_source("class c;\n"
                        "`uvm_object_utils_begin(c)\n"
                        "`uvm_field_int(a, UVM_DEFAULT)\n"
                        "`uvm_object_utils_end\n"
                        "endclass\n",
                        opts) == "class c;\n"
                                 "    `uvm_object_utils_begin(c)\n"
                                 "        `uvm_field_int(a, UVM_DEFAULT)\n"
                                 "    `uvm_object_utils_end\n"
                                 "endclass\n");
}


TEST_CASE("formatter: pp conditional function call formats all argument segments", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "hanging";

    const std::string src =
        "abits.configure(.parent(this), .size(6), .lsb_pos(4), .access(\"RO\"), .volatile(0),\n"
        "`ifdef USE_DMI_INTERFACE\n"
        ".reset(32'h10),\n"
        "`else\n"
        ".reset(32'h07),\n"
        "`endif\n"
        ".has_reset(1), .is_rand(1));\n";

    CHECK(format_source(src, opts) ==
          "abits.configure(.parent(this),\n"
          "                .size(6),\n"
          "                .lsb_pos(4),\n"
          "                .access(\"RO\"),\n"
          "                .volatile(0),\n"
          "`ifdef USE_DMI_INTERFACE\n"
          "                .reset(32'h10),\n"
          "`else\n"
          "                .reset(32'h07),\n"
          "`endif\n"
          "                .has_reset(1),\n"
          "                .is_rand(1));\n");
}

TEST_CASE("formatter: autoarg comment in multiline module header is safe", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "hanging";
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;

    std::string input =
        "module memory_top #( parameter int WIDTH = 4, parameter int DEPTH = 8 ) ( /*autoarg*/\n"
        "    i_clk, i_rst_n,\n"
        "    i_data, i_data2\n"
        ");\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted == "module memory_top #(parameter int WIDTH = 4,\n"
                       "                    parameter int DEPTH = 8)( /*autoarg*/\n"
                       "    i_clk, i_rst_n, i_data,\n"
                       "    i_data2\n"
                       ");\n"
                       "endmodule\n");
}

TEST_CASE("formatter: module parameter layout block", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "block";
    opts.port_declaration.align = false;

    CHECK(format_source("module register #(parameter type T = logic [7:0], parameter int DEPTH = "
                        "8, parameter int SIZE = 4, parameter logic [7:0] TABLE[SIZE] = "
                        "'{8'h00, 8'h11, 8'h22, 8'h33})(input logic clk);\n"
                        "endmodule\n",
                        opts) ==
          "module register #(\n"
          "    parameter type T = logic [7:0],\n"
          "    parameter int DEPTH = 8,\n"
          "    parameter int SIZE = 4,\n"
          "    parameter logic [7:0] TABLE [SIZE] = '{8'h00, 8'h11, 8'h22, 8'h33}\n"
          ")(\n"
          "    input logic clk\n"
          ");\n"
          "endmodule\n");
}

TEST_CASE("formatter: module parameter layout hanging", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "hanging";
    opts.port_declaration.align = false;

    CHECK(format_source("module register #(parameter type T = logic [7:0], parameter int DEPTH = "
                        "8, parameter int SIZE = 4, parameter logic [7:0] TABLE[SIZE] = "
                        "'{8'h00, 8'h11, 8'h22, 8'h33})(input logic clk);\n"
                        "endmodule\n",
                        opts) ==
          "module register #(parameter type T = logic [7:0],\n"
          "                  parameter int DEPTH = 8,\n"
          "                  parameter int SIZE = 4,\n"
          "                  parameter logic [7:0] TABLE [SIZE] = '{8'h00, 8'h11, 8'h22, 8'h33})(\n"
          "    input logic clk\n"
          ");\n"
          "endmodule\n");
}

TEST_CASE("formatter: module header imports and include parameters are multiline", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "block";
    opts.port_declaration.align = false;

    const std::string src =
        "module tb_top import tb_top_pkg::*; #(parameter int MAX_CYCLES = 2_000_000,\n"
        "`include \"el2_param.vh\"\n"
        ")(input bit core_clk);\n"
        "endmodule\n";

    const std::string expected =
        "module tb_top\n"
        "    import tb_top_pkg::*;\n"
        "#(\n"
        "    parameter int MAX_CYCLES = 2_000_000,\n"
        "    `include \"el2_param.vh\"\n"
        ")(\n"
        "    input bit core_clk\n"
        ");\n"
        "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

// A port's or a parameter's type may take parameters of its own: that `#(` is
// no parameter port list, so it takes no line per parameter, whatever stands
// before it in the header (a `}` used to decide it).
TEST_CASE("formatter: a type's parameters in a header stay on their line", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 2;
    const std::string expected = "module m #(\n"
                                 "  parameter type T = t #(1),\n"
                                 "  int B = 2\n"
                                 ")(\n"
                                 "  output t #(1, 2) a,\n"
                                 "`ifdef X\n"
                                 "  output f = '{0, 1},\n"
                                 "`endif\n"
                                 "  output t #(1) b,\n"
                                 "`ifdef X\n"
                                 "`else\n"
                                 "  output z\n"
                                 "`endif\n"
                                 ");\n"
                                 "endmodule\n"
                                 "class c #(\n"
                                 "  type T = p #(8)\n"
                                 ");\n"
                                 "endclass\n";
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: multiple module header imports stay as separate clauses", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "block";
    opts.port_declaration.align = false;

    const std::string src =
        "module tb_top import tb_top_pkg::*; import common_pkg::*, cfg_pkg::cfg_t; "
        "#(parameter int MAX_CYCLES = 2_000_000)(input bit core_clk);\n"
        "endmodule\n";

    const std::string expected =
        "module tb_top\n"
        "    import tb_top_pkg::*;\n"
        "    import common_pkg::*, cfg_pkg::cfg_t;\n"
        "#(\n"
        "    parameter int MAX_CYCLES = 2_000_000\n"
        ")(\n"
        "    input bit core_clk\n"
        ");\n"
        "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: module parameter comments with commas are not split", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "hanging";

    const std::string src = "module m #(\n"
                            "  // Size of the instruction memory, in bytes\n"
                            "  parameter int ImemSizeByte = 4096,\n"
                            "  // Size of the data memory, in bytes\n"
                            "  parameter int DmemSizeByte = 4096\n"
                            ")();\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("// Size of the instruction memory, in bytes") != std::string::npos);
    CHECK(formatted.find("\nin bytes\n") == std::string::npos);
    CHECK(formatted.find("// Size of the data memory, in bytes") != std::string::npos);
}

TEST_CASE("formatter: block module parameter comments do not emit trailing whitespace",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.parameter_layout = "block";

    const std::string src = "module m #(\n"
                            "  // Size of the instruction memory, in bytes\n"
                            "  parameter int ImemSizeByte = 4096,\n"
                            "  // Size of the data memory, in bytes\n"
                            "  parameter int DmemSizeByte = 4096\n"
                            ")();\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("// Size of the instruction memory, in bytes") != std::string::npos);
    CHECK(formatted.find("\nin bytes\n") == std::string::npos);
    std::istringstream lines(formatted);
    std::string line;
    while (std::getline(lines, line))
        CHECK((line.empty() || (line.back() != ' ' && line.back() != '\t')));
}

TEST_CASE("formatter: multiline ANSI module header preserves line comments", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;

    CHECK(format_source("module adc_ctrl_reg_top(input clk_i, input rst_ni, "
                        "input tlul_pkg::tl_h2d_t tl_i, output tlul_pkg::tl_d2h_t tl_o, // To HW\n"
                        "output adc_ctrl_reg_pkg::adc_ctrl_reg2hw_t reg2hw, // Write\n"
                        "input adc_ctrl_reg_pkg::adc_ctrl_hw2reg_t hw2reg, // Read\n"
                        "\n"
                        "// Integrity check errors\n"
                        "output logic intg_err_o);\n"
                        "endmodule\n",
                        opts) == "module adc_ctrl_reg_top(\n"
                                 "    input                                                             clk_i                                                       ,\n"
                                 "    input                                                             rst_ni                                                      ,\n"
                                 "    input     tlul_pkg::tl_h2d_t                                      tl_i                                                        ,\n"
                                 "    output    tlul_pkg::tl_d2h_t                                      tl_o                                                        , // To HW\n"
                                 "    output    adc_ctrl_reg_pkg::adc_ctrl_reg2hw_t                     reg2hw                                                      , // Write\n"
                                 "    input     adc_ctrl_reg_pkg::adc_ctrl_hw2reg_t                     hw2reg                                                      , // Read\n"
                                 "    // Integrity check errors\n"
                                 "    output    logic                                                   intg_err_o\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: instance parameter comments do not trip safe mode", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;

    const std::string src = "module tb;\n"
                            "prim_lfsr #(\n"
                            "  .LfsrType(LfsrType),\n"
                            "  .DefaultSeed(k'(SEED)),\n"
                            "  // Preserve this comment before StatePermEn.\n"
                            "  .StatePermEn(1'b1),\n"
                            "  .MaxLenSVA(1'b1)\n"
                            ") i_prim_lfsr (\n"
                            "  .clk_i(clk)\n"
                            ");\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    size_t comment_pos = formatted.find("// Preserve this comment before StatePermEn.");
    size_t param_pos = formatted.find(".StatePermEn");
    REQUIRE(comment_pos != std::string::npos);
    REQUIRE(param_pos != std::string::npos);
    CHECK(comment_pos < param_pos);
}

TEST_CASE("formatter: imported parameterized ANSI header is idempotent", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.tab_align = true;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.module.parameter_layout = "hanging";

    const std::string src = "module m import p::*; #(parameter int W = 1) (\n"
                            "  input logic clk_i,\n"
                            "  input logic rst_ni,\n"
                            "\n"
                            "  // Global enable\n"
                            "  input logic enable_i,\n"
                            "\n"
                            "  // Status\n"
                            "  output logic done_o\n"
                            ");\n"
                            "endmodule\n";

    std::string once;
    REQUIRE_NOTHROW(once = format_source(src, opts));
    CHECK(once.find("#(parameter int W = 1)(\n") != std::string::npos);
    CHECK(once.find("\n    // Global enable\n") != std::string::npos);
    CHECK(once.find("clk_i                                                           ,") != std::string::npos);
    CHECK(once.find("done_o") != std::string::npos);
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: ANSI module header after package import is aligned", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;

    CHECK(format_source("module m import p::*;\n"
                        "(input logic clk_i, input logic rst_ni,\n"
                        "\n"
                        "// Input handshake signals\n"
                        "input logic in_valid_i, output logic in_ready_o);\n"
                        "endmodule\n",
                        opts) == "module m\n"
                                 "    import p::*;\n"
                                 "(\n"
                                 "    input     logic                                   clk_i                                                       ,\n"
                                 "    input     logic                                   rst_ni                                                      ,\n"
                                 "    // Input handshake signals\n"
                                 "    input     logic                                   in_valid_i                                                  ,\n"
                                 "    output    logic                                   in_ready_o\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: ANSI module header reserves packed and trailing port sections",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top(\n"
        "    input     packet_t   [1:0] i_clk [1:0],\n"
        "    input     packet_t   [1:0] i_div,\n"
        "    output    logic      [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     packet_t   [1:0]       i_clk        [1:0]         ,\n"
        "    input     packet_t   [1:0]       i_div                      ,\n"
        "    output    logic      [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive ANSI ports align trailing section to longest name",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top(\n"
        "    input     packet_t   [1:0]       i_clk        [1:0]         ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee [1:0]       ,\n"
        "    output    logic      [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     packet_t   [1:0]       i_clk          [1:0]         ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee [1:0]         ,\n"
        "    output    logic      [1:0]       o_mul          [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive ANSI ports align name section to longest packed dimension",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top(\n"
        "    input     packet_t   [LOOOOOOOOOONG:0] i_clk          [1:0]         ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee [1:0]         ,\n"
        "    output    logic      [1:0]       o_mul          [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     packet_t   [LOOOOOOOOOONG:0] i_clk          [1:0]         ,\n"
        "    input     packet_t   [1:0]             i_diveeeeeeeee [1:0]         ,\n"
        "    output    logic      [1:0]             o_mul          [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive non-ANSI ports align all declaration sections",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top(\n"
        "    i_clk, i_diveeeeeeeee, o_mul\n"
        ");\n"
        "input looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0];\n"
        "input packet_t [1:0] i_diveeeeeeeee [1:0];\n"
        "output logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module memory_top(\n"
        "    i_clk,\n"
        "    i_diveeeeeeeee,\n"
        "    o_mul\n"
        ");\n"
        "input     looooooooong_t [LOOOOOOOOOONG:0] i_clk          [1:0]         ;\n"
        "input     packet_t       [1:0]             i_diveeeeeeeee [1:0]         ;\n"
        "output    logic          [1:0]             o_mul          [1:0]         ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: ANSI port declaration sections with align_adaptive true",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(true);

    const std::string input =
        "module memory_top(\n"
        "    input looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0],\n"
        "    input packet_t [1:0] i_diveeeeeeeee [1:0],\n"
        "    output logic [1:0] o_mul [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0]      ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee [1:0]       ,\n"
        "    output    logic      [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: adaptive ANSI ports keep space before trailing unpacked dimensions",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(true);

    const std::string input =
        "module memory_top(\n"
        "    input     looooooooong_t [LOOOOOOOOOONG:0] i_clk        [1:0]         ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee[1:0][3:0][1:0][3:1],\n"
        "    output    logic      [1:0]       o_mul        [1:0][3:0][1:0][3:1]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0]      ,\n"
        "    input     packet_t   [1:0]       i_diveeeeeeeee [1:0][3:0][1:0][3:1],\n"
        "    output    logic      [1:0]       o_mul        [1:0][3:0][1:0][3:1]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: ANSI port declaration sections with align_adaptive false",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(false);

    const std::string input =
        "module memory_top(\n"
        "    input looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0],\n"
        "    input packet_t [1:0] i_diveeeeeeeee [1:0],\n"
        "    output logic [1:0] o_mul [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     looooooooong_t [LOOOOOOOOOONG:0] i_clk          [1:0]         ,\n"
        "    input     packet_t       [1:0]             i_diveeeeeeeee [1:0]         ,\n"
        "    output    logic          [1:0]             o_mul          [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-ANSI port declaration sections with align_adaptive true",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(true);

    const std::string input =
        "module memory_top(\n"
        "    i_clk, i_diveeeeeeeee, o_mul\n"
        ");\n"
        "input looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0];\n"
        "input packet_t [1:0] i_diveeeeeeeee [1:0];\n"
        "output logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module memory_top(\n"
        "    i_clk,\n"
        "    i_diveeeeeeeee,\n"
        "    o_mul\n"
        ");\n"
        "input     looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0]      ;\n"
        "input     packet_t   [1:0]       i_diveeeeeeeee [1:0]       ;\n"
        "output    logic      [1:0]       o_mul        [1:0]         ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-ANSI port declaration sections with align_adaptive false",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(false);

    const std::string input =
        "module memory_top(\n"
        "    i_clk, i_diveeeeeeeee, o_mul\n"
        ");\n"
        "input looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0];\n"
        "input packet_t [1:0] i_diveeeeeeeee [1:0];\n"
        "output logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module memory_top(\n"
        "    i_clk,\n"
        "    i_diveeeeeeeee,\n"
        "    o_mul\n"
        ");\n"
        "input     looooooooong_t [LOOOOOOOOOONG:0] i_clk          [1:0]         ;\n"
        "input     packet_t       [1:0]             i_diveeeeeeeee [1:0]         ;\n"
        "output    logic          [1:0]             o_mul          [1:0]         ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: var declaration sections with align_adaptive true",
          "[formatter][vars][adaptive]") {
    const FormatOptions opts = var_section_stress_options(true);

    const std::string input =
        "module top;\n"
        "looooooooong_t [LOOOOOOOOOONG:0] i_clk [1:0];\n"
        "packet_t [1:0] i_diveeeeeeeee [1:0];\n"
        "logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "looooooooong_t      [LOOOOOOOOOONG:0]   i_clk [1:0]                  ;\n"
        "packet_t            [1:0]               i_diveeeeeeeee [1:0]         ;\n"
        "logic               [1:0]               o_mul [1:0]                  ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: var declaration sections with align_adaptive false",
          "[formatter][vars][adaptive]") {
    const FormatOptions opts = var_section_stress_options(false);

    const std::string input =
        "module top;\n"
        "looooooooooooog_packet_t [LOOOOOOOOOOOOOOOOONG:0] i_clk [1:0];\n"
        "packet_t [1:0] i_diveeeeeeeee [1:0];\n"
        "logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "looooooooooooog_packet_t [LOOOOOOOOOOOOOOOOONG:0] i_clk [1:0]                         ;\n"
        "packet_t                 [1:0]                    i_diveeeeeeeee [1:0]                ;\n"
        "logic                    [1:0]                    o_mul [1:0]                         ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}


TEST_CASE("formatter: var declarations preserve empty packed-dimension section",
          "[formatter][vars][adaptive]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 0;

    const std::string result = format_source("module top;\n"
                                             "logic a, r_a;\n"
                                             "// test\n"
                                             "logic a, r_a;\n"
                                             "logic b, r_b;\n"
                                             "endmodule\n",
                                             opts);
    INFO("formatted output:\n" << result);

    std::istringstream stream(result);
    std::vector<std::string> out_lines;
    for (std::string line; std::getline(stream, line);)
        out_lines.push_back(line);
    REQUIRE(out_lines.size() >= 5);

    // Section2 (packed dimension) is empty on every declaration here, but the
    // section is still part of the declaration record.  The signal name must
    // therefore start after section1 + section2, not immediately after
    // section1.
    CHECK(out_lines[1].find("a") == 40);
    CHECK(out_lines[3].find("a") == 40);
    CHECK(out_lines[4].find("b") == 40);
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: port declarations preserve empty packed-dimension section",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(true);

    const std::string result = format_source("module top(\n"
                                             "input packet_t i_diveeeeeeeee,\n"
                                             "// test\n"
                                             "output logic [1:0] o_mul\n"
                                             ");\n",
                                             opts);
    INFO("formatted output:\n" << result);

    std::istringstream stream(result);
    std::vector<std::string> out_lines;
    for (std::string line; std::getline(stream, line);)
        out_lines.push_back(line);
    REQUIRE(out_lines.size() >= 4);

    // `i_diveeeeeeeee` has no packed-dimension token, but it is still section4
    // (port name), so it must align with `o_mul`, not slide left into section3.
    CHECK(out_lines[1].find("i_diveeeeeeeee") == out_lines[3].find("o_mul"));
    CHECK(out_lines[1].find("i_diveeeeeeeee") == 37);
    CHECK(format_source(result, opts) == result);
}


TEST_CASE("formatter: port declaration reserves section5 without trailing text",
          "[formatter][ports][adaptive]") {
    const FormatOptions opts = port_section_stress_options(true);

    const std::string result = format_source("module top(\n"
                                             "input packet_t i_diveeeeeeeee,\n"
                                             "// test\n"
                                             "input packet_t i_diveeeeeeeee [1:0][1:0],\n"
                                             "output logic [1:0] o_mul\n"
                                             ");\n",
                                             opts);
    INFO("formatted output:\n" << result);

    const std::string expected =
        "module top(\n"
        "    input     packet_t               i_diveeeeeeeee             ,\n"
        "    // test\n"
        "    input     packet_t               i_diveeeeeeeee [1:0][1:0]  ,\n"
        "    output    logic      [1:0]       o_mul\n"
        ");\n";
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: adaptive var declarations keep later boundaries aligned when possible",
          "[formatter][vars][adaptive]") {
    const FormatOptions opts = var_section_stress_options(true);

    const std::string result = format_source("module top;\n"
                                             "logic [LOOOOOOOOOOOOOONG_PARAM-1:0] mem2_to_mem3;\n"
                                             "looooooooooooog_packet_t [`BB-1:0] mem3_to_mem4 [1:0] = 33333333333333;\n"
                                             "logic [`BB-1:0] mem4_to_mem5;\n"
                                             "endmodule\n",
                                             opts);
    INFO("formatted output:\n" << result);

    const std::string expected =
        "module top;\n"
        "logic               [LOOOOOOOOOOOOOONG_PARAM-1:0] mem2_to_mem3       ;\n"
        "looooooooooooog_packet_t [`BB-1:0]      mem3_to_mem4 [1:0] = 33333333333333;\n"
        "logic               [`BB-1:0]           mem4_to_mem5                 ;\n"
        "endmodule\n";
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive var declarations align packed section to longest type",
          "[formatter][vars][adaptive]") {
    FormatOptions opts = var_section_stress_options(false);
    opts.var_declaration.section3_min_width = 20;

    const std::string input =
        "module top;\n"
        "logic [`BB-1:0] mem2_to_mem3;\n"
        "looooooooooooog_packet_t [`BB-1:0] mem3_to_mem4 [1:0] = 3;\n"
        "logic [`BB-1:0] mem4_to_mem5;\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "logic                    [`BB-1:0]           mem2_to_mem3                        ;\n"
        "looooooooooooog_packet_t [`BB-1:0]           mem3_to_mem4 [1:0]  = 3             ;\n"
        "logic                    [`BB-1:0]           mem4_to_mem5                        ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive var declarations align semicolon to longest trailing initializer",
          "[formatter][vars][adaptive]") {
    FormatOptions opts = var_section_stress_options(false);
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    const std::string input =
        "module top;\n"
        "logic [`BB-1:0] mem2_to_mem3;\n"
        "looooooooooooog_packet_t [`BB-1:0] mem3_to_mem4 [1:0] = 33333333333333;\n"
        "logic [`BB-1:0] mem4_to_mem5;\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "logic                    [`BB-1:0]           mem2_to_mem3                        ;\n"
        "looooooooooooog_packet_t [`BB-1:0]           mem3_to_mem4 [1:0]  = 33333333333333;\n"
        "logic                    [`BB-1:0]           mem4_to_mem5                        ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: module header closing line comment is preserved", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;

    CHECK(format_source("module m (\n"
                        "  output logic y\n"
                        "); // instance\n"
                        "endmodule\n",
                        opts) == "module m(\n"
                                 "    output    logic                                   y\n"
                                 "); // instance\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: final ANSI port with line comment does not gain comma", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;

    CHECK(format_source("interface i (\n"
                        "  input logic a, // a\n"
                        "  input logic b  // b\n"
                        ");\n"
                        "endinterface\n",
                        opts) == "interface i(\n"
                                 "    input     logic                                   a                                                           , // a\n"
                                 "    input     logic                                   b                                                             // b\n"
                                 ");\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: function calls inside if conditions use configured layout", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "block";
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "if(add_number(.a(a),\n.b(b), .result(result))) begin\n"
                        "a = 3;\n"
                        "end\n"
                        "if(add_number(.a(a),\n.b(b), .result(result)))\n"
                        "a = 3;\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "if (add_number(\n"
                                 "        .a(a),\n"
                                 "        .b(b),\n"
                                 "        .result(result)\n"
                                 "    )) begin\n"
                                 "    a = 3;\n"
                                 "end\n"
                                 "if (add_number(\n"
                                 "        .a(a),\n"
                                 "        .b(b),\n"
                                 "        .result(result)\n"
                                 "    ))\n"
                                 "    a = 3;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: block function call in indented if condition keeps nested indent",
          "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "block";
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "always_comb begin\n"
                        "if(add_number(.a(a),\n.b(b), .result(result))) begin\n"
                        "a = 3;\n"
                        "end\n"
                        "end\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "always_comb begin\n"
                                 "    if (add_number(\n"
                                 "            .a(a),\n"
                                 "            .b(b),\n"
                                 "            .result(result)\n"
                                 "        )) begin\n"
                                 "        a = 3;\n"
                                 "    end\n"
                                 "end\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: function calls support hanging layout", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "hanging";

    CHECK(format_source("result = my_func(arg1,\narg2, arg3);\n", opts) ==
          "result = my_func(arg1,\n"
          "                 arg2,\n"
          "                 arg3);\n");
}

TEST_CASE("formatter: multiline function calls use hanging indentation", "[formatter]") {
    FormatOptions opts;
    opts.function_call.layout = "hanging";
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "always_comb begin\n"
                        "$display(\"arr[%0d]  = %0d\",\n"
                        "i,\n"
                        "arr[i]);\n"
                        "end\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "always_comb begin\n"
                                 "    $display(\"arr[%0d]  = %0d\",\n"
                                 "             i,\n"
                                 "             arr[i]);\n"
                                 "end\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: var declaration initializers not aligned by statement pass", "[formatter]") {
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = false;

    // Two var decls with different name lengths — should NOT be aligned by align_assign_pass
    CHECK(format_source("logic [7:0] dout = 8'hFF;\n"
                        "logic [8:0] douteeeeeeeeeeeeeeeeeee = 8'hFF;\n",
                        opts) == "logic [7:0] dout = 8'hFF;\n"
                                 "logic [8:0] douteeeeeeeeeeeeeeeeeee = 8'hFF;\n");
}

TEST_CASE("formatter: unpacked var dimensions keep a space before bracket when not aligned",
          "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = false;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "logic bridge_wir[3:0];\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "logic bridge_wir [3:0];\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: user-defined type var decl not aligned by statement pass", "[formatter]") {
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = false;

    // User-defined type var decls should NOT be aligned by align_assign_pass
    CHECK(format_source("packet_t test_init = 8'hFF;\n"
                        "packet_t test_init2 = 8'hFF;\n",
                        opts) == "packet_t test_init = 8'hFF;\n"
                                 "packet_t test_init2 = 8'hFF;\n");
}

TEST_CASE("formatter: parameter declarations are aligned by statement pass", "[formatter]") {
    FormatOptions opts;
    opts.statement.align = true;
    opts.indent_size = 4;
    opts.tab_align = true;

    CHECK(format_source("parameter int DATA_WIDTH = 32;\n", opts) ==
          "parameter int DATA_WIDTH    = 32;\n");
}


TEST_CASE("formatter: define continuation block is preserved through basic formatting", "[formatter]") {
    namespace fs = std::filesystem;
    // A new directory per run: the logger remembers which directories it has
    // created, so one that was removed and reused would get no files.
    static int run = 0;
    const fs::path base = fs::temp_directory_path() /
                          ("lazyverilog_define_basic_formatting_test_" + std::to_string(run++));
    fs::remove_all(base);

    FormatOptions opts;
    const std::string src = "`define FOO                                     \\\n"
                            "  a();                 \\\n"
                            "  b();\n";

    const std::string once = format_source(src, opts);

    opts.log_path = (base / "org").string();
    (void)format_source(src, opts);
    opts.log_path = (base / "once").string();
    (void)format_source(once, opts);

    auto read_file = [](const fs::path& path) {
        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };

    // 99_output.sv is the log's copy of the formatted text.
    const std::string org_out = read_file(base / "org" / "99_output.sv");
    REQUIRE(!org_out.empty());
    CHECK(org_out == once);
    CHECK(org_out == read_file(base / "once" / "99_output.sv"));

    fs::remove_all(base);
}

TEST_CASE("formatter: define macro body not reformatted", "[formatter]") {
    FormatOptions opts;
    // A call outside a define would take these spaces.
    opts.function_call.space_before_paren = true;
    opts.function_call.space_inside_paren = true;
    const std::string src = "`define print_bytes(ARR, STARTBYTE, NUMBYTES) \\\n"
                            "    for (int ii=STARTBYTE; ii<STARTBYTE+NUMBYTES; ii++) begin \\\n"
                            "        $display(\"0x%x \", ARR[ii]); \\\n"
                            "    end\n";
    CHECK(format_source(src, opts) == src);
}

TEST_CASE("formatter: instance formatting skips define macro body", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;

    const std::string src = "`define CONNECT \\\n"
                            "  alert_esc_if alert_if[N](.clk(clk), .rst_n(rst_n)); \\\n"
                            "  logic done;\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));

    auto strip_ws = [](const std::string& s) {
        std::string r;
        for (char c : s) {
            if (!std::isspace((unsigned char)c))
                r += c;
        }
        return r;
    };
    CHECK(strip_ws(formatted).find("alert_if[N](.clk(clk),.rst_n(rst_n));") !=
          std::string::npos);
    CHECK(strip_ws(formatted) == strip_ws(src));
}

TEST_CASE("formatter: macro calls with empty arguments are preserved", "[formatter]") {
    FormatOptions opts;

    const std::string src = "module top;\n"
                            "  `DV_CHECK_FATAL(expr, , msg_id)\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("`DV_CHECK_FATAL(expr, , msg_id)") != std::string::npos);
}

TEST_CASE("formatter: instance after semicolonless macro call keeps instance layout", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 1;
    opts.instance.instance_port_between_paren_width = 0;
    opts.macros.declaration_like.push_back("DV_ALERT_IF_CONNECT");

    // OpenTitan-style module-item helper macros are commonly invoked without a
    // trailing semicolon.  The macro call's closing parenthesis is therefore
    // the previous code token before the following instantiation.  That close
    // parenthesis must still count as an item boundary; otherwise `dut(...)`
    // falls through to function-call wrapping and receives hanging-call
    // indentation under the `(` column.
    const std::string src =
        "module top;\n"
        "`DV_ALERT_IF_CONNECT()\n"
        "dma #(\n"
        "  .EnableDataIntgGen (1)\n"
        ") dut (\n"
        "  .clk_i (clk),\n"
        "  .rst_ni (rst_n)\n"
        ");\n"
        "endmodule\n";

    // The user broke the parameter list: with no column limit it breaks
    // in its layout.
    const std::string expected =
        "module top;\n"
        "`DV_ALERT_IF_CONNECT()\n"
        "dma #(\n"
        "    .EnableDataIntgGen (1)\n"
        ") dut (\n"
        "    .clk_i (clk),\n"
        "    .rst_ni (rst_n)\n"
        ");\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: configured RTL macros provide declaration statement and block boundaries",
          "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 1;
    opts.instance.instance_port_between_paren_width = 0;
    opts.macros.declaration_like.push_back("RTL_ALERT_CONNECT");
    opts.macros.statement_like.push_back("RTL_CHECK_EQ");
    opts.macros.block_begin_like.push_back("RTL_PIPE_STAGE_BEGIN");
    opts.macros.block_end_like.push_back("RTL_PIPE_STAGE_END");

    // This intentionally looks like real integration RTL rather than a tiny
    // macro-only snippet:
    //
    // * `RTL_ALERT_CONNECT() is a semicolonless module-item helper before an
    //   instance.  It must render as its own item and act as an instantiation
    //   boundary.
    // * `RTL_CHECK_EQ(...) is a semicolonless procedural check statement.
    // * `RTL_PIPE_STAGE_BEGIN / END are project macros that create a logical
    //   formatting block around ordinary sequential assignments.
    //
    // The test proves these behaviours come from explicit macro configuration,
    // not from unknown-macro role inference.
    const std::string input =
        "module dma_irq_ctrl(input logic clk_i, input logic rst_ni, input logic irq_i, "
        "output logic irq_o);\n"
        "`RTL_ALERT_CONNECT()\n"
        "irq_status u_irq_status(.clk_i(clk_i),.rst_ni(rst_ni),.irq_i(irq_i),.irq_o(irq_o));\n"
        "always_ff @(posedge clk_i or negedge rst_ni) begin\n"
        "if (!rst_ni) begin\n"
        "irq_o <= 1'b0;\n"
        "end else begin\n"
        "`RTL_CHECK_EQ(irq_i, irq_o, \"irq mismatch\")\n"
        "`RTL_PIPE_STAGE_BEGIN\n"
        "irq_o <= irq_i;\n"
        "`RTL_PIPE_STAGE_END\n"
        "end\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module dma_irq_ctrl(\n"
        "    input     logic                                   clk_i                                                       ,\n"
        "    input     logic                                   rst_ni                                                      ,\n"
        "    input     logic                                   irq_i                                                       ,\n"
        "    output    logic                                   irq_o\n"
        ");\n"
        "`RTL_ALERT_CONNECT()\n"
        "irq_status u_irq_status (\n"
        "    .clk_i (clk_i),\n"
        "    .rst_ni (rst_ni),\n"
        "    .irq_i (irq_i),\n"
        "    .irq_o (irq_o)\n"
        ");\n"
        "always_ff @(posedge clk_i or negedge rst_ni) begin\n"
        "    if (!rst_ni) begin\n"
        "        irq_o <= 1'b0;\n"
        "    end\n"
        "    else begin\n"
        "        `RTL_CHECK_EQ(irq_i, irq_o, \"irq mismatch\")\n"
        "        `RTL_PIPE_STAGE_BEGIN\n"
        "            irq_o <= irq_i;\n"
        "        `RTL_PIPE_STAGE_END\n"
        "    end\n"
        "end\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: function-like macro call without semicolon is formatted", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.function_call.layout = "hanging";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source("module top;\n"
                                              "initial begin\n"
                                              "`print_bytes(1,\n2, 3)\n"
                                              "end\n"
                                              "endmodule\n",
                                              opts));
    // The user's break inside the macro's arguments breaks the call; it
    // hangs, one argument per line.
    CHECK(formatted.find("`print_bytes(1,\n                 2,\n                 3)") !=
          std::string::npos);
}

TEST_CASE("formatter: object-like macro argument is a function call argument", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.function_call.layout = "hanging";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source("module top;\n"
                                              "initial begin\n"
                                              "add_number(a, `WIDTH,\n"
                                              "           c);\n"
                                              "end\n"
                                              "endmodule\n",
                                              opts));
    CHECK(formatted.find("add_number(a,\n"
                         "               `WIDTH,\n"
                         "               c);") != std::string::npos);
}


TEST_CASE("formatter: multiline macro calls with comments are preserved and idempotent",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\n"
                            "initial begin\n"
                            "`DV_CHECK_RANDOMIZE_WITH_FATAL(req,\n"
                            "                               a == 1;\n"
                            "                               b == 0; // inline comment\n"
                            "                               )\n"
                            "`uvm_info(`gfn, $sformatf(\"msg\",\n"
                            "                          a, b), UVM_MEDIUM)\n"
                            "finish_item(req);\n"
                            "end\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("// inline comment\n") != std::string::npos);
    CHECK(formatted.find("// inline comment )`uvm_info") == std::string::npos);
    CHECK(formatted.find("// inline comment ) finish_item") == std::string::npos);
    CHECK(formatted.find("finish_item(req);") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: function-like macro preserves following statement newline", "[formatter]") {
    FormatOptions opts;
    opts.macros.statement_like.push_back("DV_CHECK_STD_RANDOMIZE_WITH_FATAL");

    const std::string src =
        "`DV_CHECK_STD_RANDOMIZE_WITH_FATAL(\n"
        "    kind, kind inside {BkdrRegPathRtl, BkdrRegPathRtlShadow};)\n"
        "origin_val = csr_peek(.ptr(shadowed_csr), .kind(kind));\n"
        "err_val = get_shadow_reg_diff_val(shadowed_csr, origin_val);\n";

    CHECK(format_source(src, opts) ==
          "`DV_CHECK_STD_RANDOMIZE_WITH_FATAL(kind, kind inside {BkdrRegPathRtl, "
          "BkdrRegPathRtlShadow};)\n"
          "origin_val = csr_peek(.ptr(shadowed_csr), .kind(kind));\n"
          "err_val = get_shadow_reg_diff_val(shadowed_csr, origin_val);\n");
}

TEST_CASE("formatter: known statement macro is boundary for following semicolonless macros",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // `uvm_info is built in as statement_like, while PROJECT_BARE and
    // PROJECT_CHECK_EQ are left deliberately unknown here.  The completed
    // `uvm_info(...) invocation must still act as a statement boundary for the
    // following semicolonless macro.  Once an unknown macro is accepted in a
    // procedural statement-start slot, its own completed formatter unit should
    // become the boundary for the next macro, even when the first unknown macro
    // has no parenthesized argument list.  This mirrors OpenTitan's adjacent
    // `DV_CHEESE / `DV_CHECK_EQ(...) style without hardcoding those
    // project-specific check macros into the source.
    const std::string input =
        "module top;\n"
        "initial begin\n"
        "`uvm_info(`gfn, \"msg\", UVM_HIGH)\n"
        "`PROJECT_BARE\n"
        "`PROJECT_CHECK_EQ(a, b, \"first\")\n"
        "`PROJECT_CHECK_EQ(c, d, \"second\")\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "initial begin\n"
        "    `uvm_info(`gfn, \"msg\", UVM_HIGH)\n"
        "    `PROJECT_BARE\n"
        "    `PROJECT_CHECK_EQ(a, b, \"first\")\n"
        "    `PROJECT_CHECK_EQ(c, d, \"second\")\n"
        "end\n"
        "endmodule\n";

    CHECK(format_source(input, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: unclassified macro call keeps its own semicolon on the same line",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // Regression for #128: `LOG_INFO` is left unclassified (no
    // [format.macros] entry), so it falls into the unknown-macro
    // statement-position fallback.  That fallback exists for the
    // semicolonless UVM/OpenTitan pattern (`uvm_info(...) with no `;` in
    // source) and must not fire when the source already terminates the
    // macro call with its own `;`.
    const std::string src =
        "module top;\n"
        "initial begin\n"
        "`LOG_INFO((\"READ test\"));\n"
        "end\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("`LOG_INFO((\"READ test\"));\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: statement-like macro with a source semicolon keeps it on the same line",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.macros.statement_like.push_back("LOG_INFO");

    // Same regression as above, through the macro's configured role: even an
    // explicitly statement_like-classified macro must not have its own
    // source `;` split onto the next line.
    const std::string src =
        "module top;\n"
        "initial begin\n"
        "`LOG_INFO((\"READ test\"));\n"
        "end\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("`LOG_INFO((\"READ test\"));\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: macro arg call after blank line is idempotent", "[formatter]") {
    FormatOptions opts;

    const std::string src =
        "class c;\n"
        "    task t;\n"
        "\n"
        "        if (lockable_field_cov!=null)\n"
        "            lockable_field_cov.post_write(field_val,\n"
        "                `gmv(regwen_fld));\n"
        "    endtask\n"
        "endclass\n";

    std::string formatted = format_source(src, opts);
    CHECK(format_source(formatted, opts) == formatted);
    CHECK(formatted.find("\n if (lockable_field_cov") == std::string::npos);
}

TEST_CASE("formatter: constraint brace blocks are idempotent", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;

    const std::string src =
        "class c;\n"
        "  rand bit parity_err;\n"
        "  rand bit parity;\n"
        "\n"
        "  constraint parity_c {\n"
        "    if (parity_err) {\n"
        "      parity != `GET_PARITY(data, p_sequencer.cfg.odd_parity);\n"
        "    } else {\n"
        "      parity == `GET_PARITY(data, p_sequencer.cfg.odd_parity);\n"
        "    }\n"
        "  }\n"
        "  `uvm_object_new\n"
        "endclass\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(format_source(formatted, opts) == formatted);
    CHECK(formatted.find("}\n    `uvm_object_new") != std::string::npos);
}

TEST_CASE("formatter: begin_newline applies to begin and constraint braces", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.statement.begin_newline = false;
    opts.statement.wrap_end_else_clauses = false;

    const std::string src =
        "class c;\n"
        "  constraint cstr {\n"
        "    if (a) {\n"
        "      x == 1;\n"
        "    } else {\n"
        "      x == 0;\n"
        "    }\n"
        "  }\n"
        "  task t();\n"
        "    if (a) begin\n"
        "      x = 1;\n"
        "    end\n"
        "  endtask\n"
        "endclass\n";

    std::string formatted = format_source(src, opts);
    CHECK(formatted.find("if (a) begin") != std::string::npos);
    CHECK(formatted.find("if (a) {") != std::string::npos);
    CHECK(formatted.find("} else {") != std::string::npos);

    opts.statement.begin_newline = true;
    opts.statement.wrap_end_else_clauses = true;
    formatted = format_source(src, opts);
    CHECK(formatted.find("if (a)\n        begin") != std::string::npos);
    CHECK(formatted.find("if (a)\n        {") != std::string::npos);
    CHECK(formatted.find("}\n        else\n        {") != std::string::npos);
}

TEST_CASE("formatter: adjacent operators keep source token boundaries", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string formatted = format_source("module top;\n"
                                                "always_comb begin\n"
                                                "y0 = ~ &a;\n"
                                                "y1 = ~ |a;\n"
                                                "y2 = ~ ^a;\n"
                                                "y3 = a ^ ~b;\n"
                                                "y4 = a & ~b;\n"
                                                "y5 = a | ~b;\n"
                                                "end\n"
                                                "endmodule\n",
                                                opts);

    CHECK(formatted.find("~ &") != std::string::npos);
    CHECK(formatted.find("~ |") != std::string::npos);
    CHECK(formatted.find("~ ^") != std::string::npos);
    CHECK(formatted.find("~&") == std::string::npos);
    CHECK(formatted.find("~|") == std::string::npos);
    CHECK(formatted.find("~^") == std::string::npos);
    CHECK(formatted.find("a ^ ~b") != std::string::npos);
    CHECK(formatted.find("a & ~b") != std::string::npos);
    CHECK(formatted.find("a | ~b") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: import declarations do not indent on function or task", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;

    CHECK(format_source("import \"DPI-C\" function chandle usbdpi_create(input string name, input int loglevel);\n"
                        "import \"DPI-C\" context task usbdpi_wait(input chandle ctx);\n"
                        "import \"DPI-C\" function void usbdpi_close(input chandle ctx);\n",
                        opts) ==
          "import \"DPI-C\" function chandle usbdpi_create(input string name, input int loglevel);\n"
          "import \"DPI-C\" context task usbdpi_wait(input chandle ctx);\n"
          "import \"DPI-C\" function void usbdpi_close(input chandle ctx);\n");
}

TEST_CASE("formatter: extern class method declarations do not indent following declarations",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents

    const std::string formatted = format_source(
        "class esc_monitor;\n"
        "`uvm_component_utils(esc_monitor)\n"
        "extern function new (string name, uvm_component parent);\n"
        "extern virtual task run_phase(uvm_phase phase);\n"
        "extern virtual function bit get_esc();\n"
        "endclass: esc_monitor\n",
        opts);

    CHECK(formatted == "class esc_monitor;\n"
                       "  `uvm_component_utils(esc_monitor)\n"
                       "  extern function new(string name, uvm_component parent);\n"
                       "  extern virtual task run_phase(uvm_phase phase);\n"
                       "  extern virtual function bit get_esc();\n"
                       "endclass: esc_monitor\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: inside expression keeps required word-operator spaces", "[formatter]") {
    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";

    const std::string formatted =
        format_source("if (!(req.esc_handshake_sta inside {A, B})) begin\nend\n", opts);

    CHECK(formatted.find("req.esc_handshake_sta inside {A, B}") != std::string::npos);
    CHECK(formatted.find("req.esc_handshake_stainside") == std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: typedef class forward declarations do not indent following declarations",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("package p;\n"
                        "typedef class item;\n"
                        "typedef class cfg;\n"
                        "typedef enum {A, B} kind_e;\n"
                        "endpackage\n",
                        opts) == "package p;\n"
                                 "typedef class item;\n"
                                 "typedef class cfg;\n"
                                 "typedef enum {\n"
                                 "  A,\n"
                                 "  B\n"
                                 "} kind_e;\n"
                                 "endpackage\n");
}

TEST_CASE("formatter: labeled endtask stays on one line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents

    CHECK(format_source("class c;\n"
                        "task body();\n"
                        "endtask: body\n"
                        "endclass\n",
                        opts) == "class c;\n"
                                 "  task body();\n"
                                 "  endtask: body\n"
                                 "endclass\n");
}

TEST_CASE("formatter: labeled endtask keeps following task on next line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents

    CHECK(format_source("class c;\n"
                        "task a();\n"
                        "endtask: a\n"
                        "task b();\n"
                        "endtask: b\n"
                        "endclass\n",
                        opts) == "class c;\n"
                                 "  task a();\n"
                                 "  endtask: a\n"
                                 "  task b();\n"
                                 "  endtask: b\n"
                                 "endclass\n");
}

TEST_CASE("formatter: disable statement target stays on one line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents

    CHECK(format_source("class c;\n"
                        "task body();\n"
                        "disable my_block;\n"
                        "disable fork;\n"
                        "endtask\n"
                        "endclass\n",
                        opts) == "class c;\n"
                                 "  task body();\n"
                                 "    disable my_block;\n"
                                 "    disable fork;\n"
                                 "  endtask\n"
                                 "endclass\n");
}

TEST_CASE("formatter: macro call indent follows surrounding block", "[formatter]") {
    FormatOptions opts;

    const std::string src = "module top;\n"
                            "foreach (mems[i]) begin\n"
                            "dv_base_mem dv_mem;\n"
                            "`downcast(dv_mem, mems[i], , , msg_id)\n"
                            "end\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    std::vector<std::string> lines;
    std::istringstream ss(formatted);
    for (std::string line; std::getline(ss, line);)
        lines.push_back(line);
    REQUIRE(lines.size() >= 4);
    CHECK(lines[2].find_first_not_of(' ') == lines[3].find_first_not_of(' '));
}

TEST_CASE("formatter: comments with parentheses are not treated as calls", "[formatter]") {
    FormatOptions opts;
    // A call would take these spaces.
    opts.function_call.space_before_paren = true;
    opts.function_call.space_inside_paren = true;

    const std::string src = "module top;\n"
                            "// If the memory supports write (WO or RW) then keep this comment.\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == "module top;\n"
                       "  // If the memory supports write (WO or RW) then keep this comment.\n"
                       "endmodule\n");
}

TEST_CASE("formatter: verilog_format on marker does not gain blank line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\n"
                            "// verilog_format: off\n"
                            "sum(.i_a(i_a2),\n"
                            "    .i_b(i_b));\n"
                            "\n"
                            "\n"
                            "\n"
                            "// verilog_format: on\n"
                            "sum(.i_a(1),\n"
                            "    .i_b(2));\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("// verilog_format: off\n"
                         "sum(.i_a(i_a2),\n"
                         "    .i_b(i_b));\n"
                         "\n"
                         "\n"
                         "\n"
                         "// verilog_format: on\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: custom format control comment regex", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.format_off_comment_pattern = R"(//\s*lazyverilog\s+off\b)";
    opts.format_on_comment_pattern = R"(//\s*lazyverilog\s+on\b)";

    const std::string src = "module top;\n"
                            "// lazyverilog off\n"
                            "assign   a=b;\n"
                            "// lazyverilog on\n"
                            "assign   c=d;\n"
                            "endmodule\n";

    CHECK(format_source(src, opts) == "module top;\n"
                                     "// lazyverilog off\n"
                                     "assign   a=b;\n"
                                     "// lazyverilog on\n"
                                     "assign c = d;\n"
                                     "endmodule\n");
}

TEST_CASE("formatter: calls with empty positional arguments are preserved", "[formatter]") {
    FormatOptions opts;

    // The break after `req.data,` breaks the call, one argument per line.
    const std::string src = "module top;\n"
                            "  issue_data(req.data,\n"
                            "  rsp.data, , num_bits);\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == "module top;\n"
                       "  issue_data(\n"
                       "    req.data,\n"
                       "    rsp.data,\n"
                       "    ,\n"
                       "    num_bits\n"
                       "  );\n"
                       "endmodule\n");
}

TEST_CASE("formatter: port header comments do not gain semicolons", "[formatter]") {
    FormatOptions opts;
    opts.port_declaration.align = true;

    const std::string src = "module top import pkg::*;\n"
                            "(\n"
                            "  input logic clk_i,\n"
                            "  output logic done_o // done\n"
                            ");\n"
                            "endmodule\n";

    REQUIRE_NOTHROW(format_source(src, opts));
}

TEST_CASE("formatter: inline line comments stay on their original line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "assign a = b; // keep this inline\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "assign a = b; // keep this inline\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: inline block comments stay on their original line", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "assign a = b; /* keep this inline */\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "assign a = b; /* keep this inline */\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: embedded expression block comment remains inline and idempotent",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string once = format_source("module top;\n"
                                           "assign x = a + /* delay */ b;\n"
                                           "endmodule\n",
                                           opts);
    CHECK(once == "module top;\n"
                  "assign x = a + /* delay */ b;\n"
                  "endmodule\n");
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: leading interstitial call comment moves with argument",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.function_call.layout = "block";

    const std::string once = format_source("module top;\n"
                                           "initial foo(a,\n/*test*/ b, c);\n"
                                           "endmodule\n",
                                           opts);
    CHECK(once == "module top;\n"
                  "initial\n"
                  "    foo(\n"
                  "        a,\n"
                  "        /*test*/ b,\n"
                  "        c\n"
                  "    );\n"
                  "endmodule\n");
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: mixed trailing and own-line interstitial call comments stay stable",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.function_call.layout = "block";

    const std::string once = format_source("module top;\n"
                                           "always_comb begin\n"
                                           "    add_number(\n"
                                           "        .a(a), /* hi */\n"
                                           "    // hi\n"
                                           "        .b(b),\n"
                                           "    // hi\n"
                                           "        .result(result)\n"
                                           "    );\n"
                                           "end\n"
                                           "endmodule\n",
                                           opts);
    CHECK(once == "module top;\n"
                  "always_comb begin\n"
                  "    add_number(\n"
                  "        .a(a), /* hi */\n"
                  "        // hi\n"
                  "        .b(b),\n"
                  "        // hi\n"
                  "        .result(result)\n"
                  "    );\n"
                  "end\n"
                  "endmodule\n");
    CHECK(format_source(once, opts) == once);
}

TEST_CASE("formatter: block function call after inline block comment indents from call",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.function_call.layout = "block";

    CHECK(format_source("module top;\n"
                        "always_comb begin\n"
                        "/**/ add_number(.a(a3),\n.b(b), .result(result));\n"
                        "end\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "always_comb begin\n"
                                 "    /**/\n"
                                 "    add_number(\n"
                                 "        .a(a3),\n"
                                 "        .b(b),\n"
                                 "        .result(result)\n"
                                 "    );\n"
                                 "end\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: declaration comment separator is one space", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "logic a; // one space before comment\n"
                        "endmodule\n",
                        opts) ==
          "module top;\n"
          "logic                               a                             ; // one space before comment\n"
          "endmodule\n");
}

TEST_CASE("formatter: adaptive var declaration section4 does not use block max", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 8;
    opts.var_declaration.section2_min_width = 8;
    opts.var_declaration.section3_min_width = 8;
    opts.var_declaration.section4_min_width = 8;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "logic [7:0] a = 1;\n"
                        "logic [7:0] b = very_long_expression;\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "logic   [7:0]   a       = 1     ;\n"
                                 "logic   [7:0]   b       = very_long_expression;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: net declarations are aligned with var declarations", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("module top;\n"
                        "logic [7:0] data;\n"
                        "wire [1:0] addr;\n"
                        "logic address;\n"
                        "endmodule\n",
                        opts) ==
          "module top;\n"
          "logic [7:0]                         data                          ;\n"
          "wire  [1:0]                         addr                          ;\n"
          "logic                               address                       ;\n"
          "endmodule\n");
}

TEST_CASE("formatter: var decls with initializers aligned together", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.statement.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    std::string result = format_source("module top;\n"
                                       "logic [7:0] dout = 8'hFF;\n"
                                       "logic [8:0] douteeeeeee = 8'hFF;\n"
                                       "endmodule\n",
                                       opts);
    INFO("formatted:\n" << result);
    // Both lines must be aligned — compact output on either line is a bug
    CHECK(result.find("logic [7:0] dout") == std::string::npos);
    CHECK(result.find("logic [8:0] douteeeeeee") == std::string::npos);
}

TEST_CASE("formatter: var decls idempotent when already wide-formatted", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.statement.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    // Input mimics demo file: one compact + one already wide (formatter should normalize both)
    std::string input =
        "module top;\n"
        "logic [7:0] dout = 8'hFF;\n"
        "logic               [8:0]               douteeeeeee         = 8'hFF         ;\n"
        "endmodule\n";
    std::string result = format_source(input, opts);
    INFO("formatted:\n" << result);
    // Both lines must use aligned format
    CHECK(result.find("logic [7:0] dout") == std::string::npos);
    CHECK(result.find("logic [8:0] douteeeeeee") == std::string::npos);
    // Formatter must be idempotent
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: var decls after port decls aligned", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 6;
    opts.port_declaration.section2_min_width = 20;
    opts.port_declaration.section3_min_width = 20;
    opts.port_declaration.section4_min_width = 20;
    opts.port_declaration.section5_min_width = 20;
    opts.statement.align = true;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;
    opts.default_indent_level_inside_outmost_block = 0;

    // Mimics memory_top.sv: non-ANSI module with port decls followed by var decls
    std::string input = "module top(a, b);\n"
                        "output logic [0:0] a;\n"
                        "output packet_tttttttttttttt [0:0] b;\n"
                        "\n"
                        "logic [7:0] dout = 8'hFF;\n"
                        "logic [8:0] douteeeeeee = 8'hFF;\n"
                        "endmodule\n";
    std::string result = format_source(input, opts);
    INFO("formatted:\n" << result);
    // Both var decl lines must be aligned wide
    CHECK(result.find("logic [7:0] dout") == std::string::npos);
    CHECK(result.find("logic [8:0] douteeeeeee") == std::string::npos);
}

TEST_CASE("formatter: var decl with backtick macro dim is idempotent", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.statement.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    // `WIDTH is a macro — formatter must not expand it (would change non-whitespace content)
    std::string input = "`define WIDTH 32\n"
                        "module top;\n"
                        "logic [7:0] dout = 8'hFF;\n"
                        "logic [`WIDTH - 1:0] data;\n"
                        "endmodule\n";
    std::string result;
    REQUIRE_NOTHROW(result = format_source(input, opts));
    INFO("formatted:\n" << result);
    // Must not expand the macro
    CHECK(result.find("`WIDTH") != std::string::npos);
    // Idempotent
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: unpacked variable dimensions stay in the name field", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    const std::string input =
        "module top;\n"
        "logic a[3:0];\n"
        "logic [7:0] b;\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "logic                                   a [3:0]                             ;\n"
        "logic               [7:0]               b                                   ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: unpacked memory_top-style vars keep their dimensions in the name field",
          "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    const std::string input =
        "`include \"params.svh\"\n"
        "\n"
        "module memory_top();\n"
        "logic                                   bridge_wir[3:0]                     ;\n"
        "logic               [`BB-1:0]           mem2_to_mem3                        ;\n"
        "endmodule\n";

    const std::string expected =
        "`include \"params.svh\"\n"
        "\n"
        "module memory_top();\n"
        "logic                                   bridge_wir [3:0]                    ;\n"
        "logic               [`BB-1:0]           mem2_to_mem3                        ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: non-adaptive var declarations put the `;` past the longest name field",
          "[formatter][vars]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 13;
    opts.var_declaration.section4_min_width = 16;

    const std::string input =
        "module top;\n"
        "logic [1:0] i_clk [1:0];\n"
        "logic [1:0] i_diveeeeeeeee [1:0];\n"
        "logic [1:0] o_mul [1:0];\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "logic               [1:0]               i_clk [1:0]                         ;\n"
        "logic               [1:0]               i_diveeeeeeeee [1:0]                ;\n"
        "logic               [1:0]               o_mul [1:0]                         ;\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: user-defined output port type stays in type section", "[formatter]") {
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 6;
    opts.port_declaration.section2_min_width = 12;
    opts.port_declaration.section3_min_width = 8;
    opts.port_declaration.section4_min_width = 8;
    opts.default_indent_level_inside_outmost_block = 0;

    std::string formatted =
        format_source("module top(test, VSS);\n"
                      "output logic unsigned [0:0] VDD, VSS;\n"
                      "output                                        packet_t            [0:0] "
                      "test          , VSS                                     ;\n"
                      "endmodule\n",
                      opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("output                    packet_t") == std::string::npos);
    CHECK(formatted.find("output packet_t") != std::string::npos);
    CHECK(formatted.find("output packet_t   [0:0]") != std::string::npos);
}

TEST_CASE("formatter: non-ANSI port declarations keep five-section alignment", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top;\n"
        "input i_clk;\n"
        "input i_rst_n;\n"
        "input logic [1:0] i_data [7:0]; // input\n"
        "input var byte i_data2;\n"
        "input i_data3;\n"
        "input i_dd;\n"
        "input i_dd22222;\n"
        "input dd22222;\n"
        "input i_d33333;\n"
        "input i_d44333, i_dd44321;\n"
        "input i_d44334;\n"
        "output logic unsigned [0:0] VDD, VSS; // output\n"
        "output packet_tttttttttttttt [0:0] test, VSS; /* output */ // test\n"
        "endmodule\n";

    const std::string expected =
        "module memory_top;\n"
        "input                            i_clk                      ;\n"
        "input                            i_rst_n                    ;\n"
        "input     logic      [1:0]       i_data       [7:0]         ; // input\n"
        "input     var byte               i_data2                    ;\n"
        "input                            i_data3                    ;\n"
        "input                            i_dd                       ;\n"
        "input                            i_dd22222                  ;\n"
        "input                            dd22222                    ;\n"
        "input                            i_d33333                   ;\n"
        "input                            i_d44333, i_dd44321        ;\n"
        "input                            i_d44334                   ;\n"
        "output    logic unsigned [0:0]   VDD, VSS                   ; // output\n"
        "output    packet_tttttttttttttt [0:0] test, VSS             ; /* output */ // test\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: variable declarations support user types automatic and comma declarators", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    CHECK(format_source("module m;\n"
                        "packet_t [1:0] test_init = 8'hFF;\n"
                        "packet_t test_init2 = 8'hFF;\n"
                        "logic [2:0] a, b;\n"
                        "automatic int [3:0] c;\n"
                        "endmodule\n",
                        opts) ==
          "module m;\n"
          "packet_t            [1:0]               test_init           = 8'hFF         ;\n"
          "packet_t                                test_init2          = 8'hFF         ;\n"
          "logic               [2:0]               a, b                                ;\n"
          "automatic int       [3:0]               c                                   ;\n"
          "endmodule\n");
}

TEST_CASE("formatter: instance port name width is dot-to-paren field width", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;

    CHECK(format_source("module m;\n"
                        "mem u_mem(.address(addr), .read_write(rw));\n"
                        "endmodule\n",
                        opts) ==
          "module m;\n"
          "mem u_mem (\n"
          "    .address  (addr      ),\n"
          "    .read_write (rw      )\n"
          ");\n"
          "endmodule\n");
}

TEST_CASE("formatter: zero-port instance is not variable declaration aligned", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.instance.align = true;

    CHECK(format_source("module m;\n"
                        "packet_t value;\n"
                        "memory u_mem4();\n"
                        "endmodule\n",
                        opts) ==
          "module m;\n"
          "packet_t                                value                               ;\n"
          // `instance.align` spaces every instance's port list, empty or not (S-11).
          "memory u_mem4 ();\n"
          "endmodule\n");
}

TEST_CASE("formatter: do while condition stays attached to loop end", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.spacing.control_keyword_space = true;
    opts.spacing.binary_operator_spacing = "none";

    CHECK(format_source("module m;\n"
                        "initial begin\n"
                        "do begin\n"
                        "i++;\n"
                        "end while(i<5);\n"
                        "end\n"
                        "endmodule\n",
                        opts) ==
          "module m;\n"
          "initial begin\n"
          "    do begin\n"
          "        i++;\n"
          "    end while (i<5);\n"
          "end\n"
          "endmodule\n");
}

TEST_CASE("formatter: format off marker keeps original column and body verbatim", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module m;\n"
                        "initial begin\n"
                        "// verilog_format: off\n"
                        "        sum(.i_a(i_a2),\n"
                        "        .i_b(i_b));\n"
                        "    // verilog_format: on\n"
                        "end\n"
                        "endmodule\n",
                        opts) ==
          "module m;\n"
          "initial begin\n"
          "// verilog_format: off\n"
          "        sum(.i_a(i_a2),\n"
          "        .i_b(i_b));\n"
          "    // verilog_format: on\n"
          "end\n"
          "endmodule\n");
}

TEST_CASE("formatter: constraint dist list stays item-per-line with attached semicolon", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents
    opts.indent_size = 4;

    CHECK(format_source("class c;\n"
                        "constraint burst_dist_c { burst_len dist { 1 := 10, [2:4] := 20, [5:8] := 5 }; }\n"
                        "endclass\n",
                        opts) ==
          "class c;\n"
          "    constraint burst_dist_c {\n"
          "        burst_len dist {\n"
          "            1 := 10,\n"
          "            [2:4] := 20,\n"
          "            [5:8] := 5\n"
          "        };\n"
          "    }\n"
          "endclass\n");
}

TEST_CASE("formatter: covergroup event control follows procedural at spacing", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents
    opts.indent_size = 4;
    opts.spacing.procedural_event_control_at_spacing = "both";
    opts.spacing.space_inside_event_control_parens = true;

    CHECK(format_source("class c;\n"
                        "covergroup cg @(posedge sample_clk);\n"
                        "endgroup\n"
                        "endclass\n",
                        opts) ==
          "class c;\n"
          "    covergroup cg @(posedge sample_clk);\n"
          "    endgroup\n"
          "endclass\n");
}

TEST_CASE("formatter: var declarations inside typedef struct are aligned", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    std::string formatted = format_source("typedef struct {\n"
                                          "logic [7:0] addr;\n"
                                          "logic valid;\n"
                                          "} packet_t;\n",
                                          opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("logic [7:0] addr") == std::string::npos);
    CHECK(formatted.find("logic               [7:0]") != std::string::npos);
    CHECK(formatted.find("logic                                   valid") != std::string::npos);
}

TEST_CASE("formatter: typedef struct packed body breaks after opening brace", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;

    const std::string formatted =
        format_source("typedef struct packed {logic valid;\n"
                      "    logic [3:0] id;\n"
                      "    logic [31:0] data;\n"
                      "} fifo_entry_t;\n",
                      opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("packed {logic") == std::string::npos);
    CHECK(formatted.find("typedef struct packed {\n") != std::string::npos);
    CHECK(formatted.find("logic                                   valid") != std::string::npos);
}

TEST_CASE("formatter: outmost indent option applies to module interface and package",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("interface bus;\nlogic valid;\nendinterface\n", opts) == "interface bus;\n"
                                                                                 "logic valid;\n"
                                                                                 "endinterface\n");

    CHECK(format_source("package pkg;\nparameter int W = 8;\nendpackage\n", opts) ==
          "package pkg;\n"
          "parameter int W = 8;\n"
          "endpackage\n");
}

TEST_CASE("formatter: var declarations after expanded module header are aligned", "[formatter]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 1;
    opts.default_indent_level_inside_outmost_block = 0;

    std::string formatted = format_source("module top(a, b, c);\n"
                                          "logic [7:0] testxrp;\n"
                                          "logic d;\n"
                                          "endmodule\n",
                                          opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("logic [7:0] testxrp") == std::string::npos);
    CHECK(formatted.find("logic               [7:0]") != std::string::npos);
    CHECK(formatted.find("logic                                   d") != std::string::npos);
}

TEST_CASE("formatter: instance port name width is measured from dot to paren", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "memory u_mem(.address(addr), .data_in(data), .chip_en(en));\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "memory u_mem (\n"
                                 "    .address  (addr      ),\n"
                                 "    .data_in  (data      ),\n"
                                 "    .chip_en  (en        )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: instance expansion skips procedural named-argument calls", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    std::string formatted = format_source(
        "package p;\n"
        "function automatic uvm_reg_map clone_reg_map();\n"
        "  while (regs.size()) begin\n"
        "    uvm_reg rg;\n"
        "    rg = regs.pop_front();\n"
        "    clone.add_reg(.rg(rg), .offset(rg.get_offset(map)), .rights(rg.get_rights(map)), "
        ".unmapped(0),\n"
        "                  .frontdoor(null));\n"
        "  end\n"
        "endfunction\n"
        "endpackage\n",
        opts);

    CHECK(formatted.find("regs.pop_front (") == std::string::npos);
    CHECK(formatted.find("clone.add_reg") != std::string::npos);
}

TEST_CASE("formatter: instance array dimensions are preserved", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "push_pull_if #(.DeviceDataWidth(WIDTH)) adc_if[CHANNELS](.clk(clk), "
                        ".rst_n(rst_n));\n"
                        "endmodule\n",
                                 opts) == "module top;\n"
                                 "push_pull_if #(.DeviceDataWidth(WIDTH)) adc_if[CHANNELS] (\n"
                                 "    .clk      (clk       ),\n"
                                 "    .rst_n    (rst_n     )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: autoinst comment does not block instance port expansion", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "memory #(.MEM_SIZE(3)) u_memory( /*autoinst*/\n"
                        ".address(addr), .data_in(intercontest), .chip_en(tt));\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "memory #(.MEM_SIZE(3)) u_memory ( /*autoinst*/\n"
                                 "    .address  (addr        ),\n"
                                 "    .data_in  (intercontest),\n"
                                 "    .chip_en  (tt          )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: instance parameter line comments are preserved", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\n"
                            "aes_ghash #(\n"
                            "  .SecMasking(1),\n"
                            "  .GFMultCycles(4) // comment A\n"
                            "                   // comment B\n"
                            ") u_aes_ghash (\n"
                            "  .clk_i(clk_i)\n"
                            ");\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("comment A") != std::string::npos);
    CHECK(formatted.find("comment B") != std::string::npos);

    auto strip_ws = [](const std::string& text) {
        std::string out;
        for (char c : text) {
            if (!std::isspace((unsigned char)c))
                out += c;
        }
        return out;
    };
    CHECK(strip_ws(formatted) == strip_ws(src));
}

TEST_CASE("formatter: line comments do not block instance port expansion", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "memory u_mem( // test\n"
                        ".i_clk(testxrp), .address(addressss), .data_in(threeshit));\n"
                        "memory u_mem1(.address(), .data_in(zzzry), // test\n"
                        ".dataut(), .read_te());\n"
                                 "endmodule\n",
                        opts) == "module top;\n"
                                 "memory u_mem ( // test\n"
                                 "    .i_clk    (testxrp   ),\n"
                                 "    .address  (addressss ),\n"
                                 "    .data_in  (threeshit )\n"
                                 ");\n"
                                 "memory u_mem1 (\n"
                                 "    .address  (          ),\n"
                                 "    .data_in  (zzzry     ), // test\n"
                                 "    .dataut   (          ),\n"
                                 "    .read_te  (          )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: standalone line comments inside instance ports are preserved",
          "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source("module top;\n"
                                              "memory u_mem(\n"
                                              ".address(addr),\n"
                                              "// standalone comment\n"
                                              ".data_in(data),\n"
                                              ".chip_en(en));\n"
                                              "endmodule\n",
                                              opts));
    CHECK(formatted.find("// standalone comment") != std::string::npos);
}

TEST_CASE("formatter: block comments do not block instance port expansion", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module top;\n"
                        "memory u_mem(.address(addr), .data_in(zzzry), /* test */ .dataut());\n"
                                 "endmodule\n",
                        opts) == "module top;\n"
                                 "memory u_mem (\n"
                                 "    .address  (addr      ),\n"
                                 "    .data_in  (zzzry     ), /* test */\n"
                                 "    .dataut   (          )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: block comment between instance port and paren is safe", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\n"
                            "i2c dut (\n"
                            "    .clk_i(clk),\n"
                            "    .racl_error_o /*har*/ ()\n"
                            ");\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));

    auto strip_ws = [](const std::string& text) {
        std::string out;
        for (char c : text) {
            if (!std::isspace((unsigned char)c))
                out += c;
        }
        return out;
    };
    CHECK(strip_ws(formatted) == strip_ws(src));
}

TEST_CASE("formatter: expands consecutive single-line instances after multiline instance",
          "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    std::string formatted =
        format_source("module top;\n"
                      "memory #(.MEM_SIZE(3)) u_memory(\n"
                      "                           .address(addr),\n"
                      "                           .data_in(intercontest)\n"
                      "                       );\n"
                      "memory u_mem(.i_clk(testxrp), .address(addressss), .data_in(threeshit));\n"
                      "memory u_mem1(.address(), .data_in(zzzry), .dataut());\n"
                      "endmodule\n",
                      opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("memory u_mem(.i_clk") == std::string::npos);
    CHECK(formatted.find("memory u_mem1(.address") == std::string::npos);
    CHECK(formatted.find("memory u_mem (\n") != std::string::npos);
    CHECK(formatted.find("memory u_mem1 (\n") != std::string::npos);
}

TEST_CASE("formatter: expands instances after declarations like memory_top", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    std::string formatted =
        format_source("module memory_top #(parameter int WIDTH = 4, parameter int DEPTH = 8) (\n"
                      "    i_clk, i_rst_n, i_data,\n"
                      "    VDD, VSS, test\n"
                      ");\n"
                      "input i_clk;\n"
                      "logic [7:0] testxrp;\n"
                      "logic [7:0] intercontest;\n"
                      "assign d = a + 1;\n"
                      "memory #(.MEM_SIZE(3)) u_memory(\n"
                      "                           .address(addr),\n"
                      "                           .data_in(intercontest),\n"
                      "                           .read_write(read_wsssrite),\n"
                      "                           .chip_en(tt)\n"
                      "                       );\n"
                      "memory u_mem(.i_clk(testxrp), .address(addressss), .data_in(threeshit), "
                      ".chip_en(chip_en), .www333(www333), .zzfuk(zzfuk));\n"
                      "endmodule\n",
                      opts);

    INFO("formatted output:\n" << formatted);
    CHECK(formatted.find("memory u_mem(.i_clk") == std::string::npos);
    CHECK(formatted.find("memory u_mem (\n") != std::string::npos);
}

TEST_CASE("formatter: expands instances immediately after task and function declarations",
          "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;

    const std::string formatted =
        format_source("module top;\n"
                      "task add_number(input int a, input int b, output int result);\n"
                      "result = a + b;\n"
                      "endtask\n"
                      "memory u_after_task(\n"
                      "           .i_clk(clk),\n"
                      "           .o_data(data)\n"
                      "       );\n"
                      "function int calc(input int a, input int b);\n"
                      "calc = a + b;\n"
                      "endfunction\n"
                      "memory u_after_function(.i_clk(clk), .o_data(data));\n"
                      "endmodule\n",
                      opts);

    const std::string expected =
        "module top;\n"
        "task add_number(input int a, input int b, output int result);\n"
        "    result = a + b;\n"
        "endtask\n"
        "memory u_after_task (\n"
        "    .i_clk    (clk       ),\n"
        "    .o_data   (data      )\n"
        ");\n"
        "function int calc(input int a, input int b);\n"
        "    calc = a + b;\n"
        "endfunction\n"
        "memory u_after_function (\n"
        "    .i_clk    (clk       ),\n"
        "    .o_data   (data      )\n"
        ");\n"
        "endmodule\n";

    INFO("formatted output:\n" << formatted);
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == expected);
}

TEST_CASE("formatter: typedef enum bodies are expanded", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;

    CHECK(format_source("package p;\n"
                        "typedef enum logic[1:0]{IDLE,BUSY=2'd1,DONE} state_t;\n"
                        "endpackage\n",
                        opts) == "package p;\n"
                                 "typedef enum logic [1:0] {\n"
                                 "    IDLE,\n"
                                 "    BUSY = 2'd1,\n"
                                 "    DONE\n"
                                 "} state_t;\n"
                                 "endpackage\n");
}

TEST_CASE("formatter: interface modports are expanded and aligned", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.modport.align = true;
    opts.modport.direction_min_width = 7;

    CHECK(format_source("interface bus_if;\n"
                        "modport master(input clk,output data), slave(output clk,input data);\n"
                        "endinterface\n",
                        opts) == "interface bus_if;\n"
                                 "modport master (\n"
                                 "    input  clk ,\n"
                                 "    output data\n"
                                 "),\n"
                                 "slave (\n"
                                 "    output clk ,\n"
                                 "    input  data\n"
                                 ");\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: enum declaration alignment supports strict and adaptive modes",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 8;
    opts.enum_declaration.enum_value_min_width = 6;

    CHECK(format_source("typedef enum {A=1,LONG_NAME=22,C=333333} e_t;\n", opts) ==
          "typedef enum {\n"
          "    A         = 1     ,\n"
          "    LONG_NAME = 22    ,\n"
          "    C         = 333333\n"
          "} e_t;\n");

    opts.enum_declaration.align_adaptive = true;
    CHECK(format_source("typedef enum {A=1,LONG_NAME=22,C=333333} e_t;\n", opts) ==
          "typedef enum {\n"
          "    A        = 1     ,\n"
          "    LONG_NAME = 22   ,\n"
          "    C        = 333333\n"
          "} e_t;\n");
}

TEST_CASE("formatter: modport alignment supports strict and adaptive modes", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.modport.align = true;
    opts.modport.direction_min_width = 7;
    opts.modport.signal_min_width = 6;

    CHECK(format_source("interface i;\n"
                        "modport m(input a,output long_signal,inout c);\n"
                        "endinterface\n",
                        opts) == "interface i;\n"
                                 "modport m (\n"
                                 "    input  a          ,\n"
                                 "    output long_signal,\n"
                                 "    inout  c\n"
                                 ");\n"
                                 "endinterface\n");

    opts.modport.align_adaptive = true;
    CHECK(format_source("interface i;\n"
                        "modport m(input a,output long_signal,inout c);\n"
                        "endinterface\n",
                        opts) == "interface i;\n"
                                 "modport m (\n"
                                 "    input  a     ,\n"
                                 "    output long_signal,\n"
                                 "    inout  c\n"
                                 ");\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: adaptive modport alignment keeps direction column aligned", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.modport.align = true;
    opts.modport.align_adaptive = true;
    opts.modport.direction_min_width = 6;
    opts.modport.signal_min_width = 10;

    CHECK(format_source("interface i;\n"
                        "modport dut(input clk,input validdddddddd,input addr,input wdata,"
                        "input write,output ready,output rdata);\n"
                        "endinterface\n",
                        opts) == "interface i;\n"
                                 "modport dut (\n"
                                 "    input  clk       ,\n"
                                 "    input  validdddddddd,\n"
                                 "    input  addr      ,\n"
                                 "    input  wdata     ,\n"
                                 "    input  write     ,\n"
                                 "    output ready     ,\n"
                                 "    output rdata\n"
                                 ");\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: enum strict alignment does not leave trailing spaces on final item",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.enum_declaration.align = true;
    opts.enum_declaration.align_adaptive = false;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;

    CHECK(format_source("typedef enum logic [1:0] {IDLE,FETCH,EXECUTE,ERROR} state_t;\n", opts) ==
          "typedef enum logic [1:0] {\n"
          "    IDLE   ,\n"
          "    FETCH  ,\n"
          "    EXECUTE,\n"
          "    ERROR\n"
          "} state_t;\n");
}

TEST_CASE("formatter: enum adaptive alignment with min widths and mixed value/no-value members",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.enum_declaration.align = true;
    opts.enum_declaration.align_adaptive = true;
    opts.enum_declaration.enum_name_min_width = 10;
    opts.enum_declaration.enum_value_min_width = 12;

    CHECK(format_source(
              "typedef enum logic [1:0] {IDLE=2'd0,FETCH,EXECUTE=2'd2,ERROR} state_t;\n", opts) ==
          "typedef enum logic [1:0] {\n"
          "    IDLE       = 2'd0        ,\n"
          "    FETCH                    ,\n"
          "    EXECUTE    = 2'd2        ,\n"
          "    ERROR\n"
          "} state_t;\n");
}

TEST_CASE("formatter: tab_align snaps statement assignment columns", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.statement.align = true;
    opts.tab_align = true;

    CHECK(format_source("module top;\n"
                        "always_comb begin\n"
                        "abcde = 1;\n"
                        "x = 2;\n"
                        "end\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "always_comb begin\n"
                                 "    abcde   = 1;\n"
                                 "    x       = 2;\n"
                                 "end\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: tab_align snaps declaration columns", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.tab_align = true;
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 1;
    opts.port_declaration.section2_min_width = 1;
    opts.port_declaration.section3_min_width = 1;
    opts.port_declaration.section4_min_width = 1;
    opts.port_declaration.section5_min_width = 1;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 1;
    opts.var_declaration.section2_min_width = 1;
    opts.var_declaration.section3_min_width = 1;
    opts.var_declaration.section4_min_width = 1;

    CHECK(format_source("module top(a, bb);\n"
                        "input logic a;\n"
                        "output wire bb;\n"
                        "logic a;\n"
                        "wire bb;\n"
                        "endmodule\n",
                        opts) == "module top(\n"
                                 "    a,\n"
                                 "    bb\n"
                                 ");\n"
                                 "input   logic       a       ;\n"
                                 "output  wire        bb      ;\n"
                                 "logic       a       ;\n"
                                 "wire        bb      ;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: tab_align snaps enum and modport columns", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.tab_align = true;
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    opts.modport.align = true;
    opts.modport.direction_min_width = 0;
    opts.modport.signal_min_width = 0;

    CHECK(format_source("interface i;\n"
                        "typedef enum {A=1,LONG=22} e_t;\n"
                        "modport m(input clk,output ready);\n"
                        "endinterface\n",
                        opts) == "interface i;\n"
                                 "typedef enum {\n"
                                 "    A       = 1 ,\n"
                                 "    LONG    = 22\n"
                                 "} e_t;\n"
                                 "modport m (\n"
                                 "    input   clk     ,\n"
                                 "    output  ready\n"
                                 ");\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: tab_align puts every column of every aligner on the grid", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.tab_align = true;
    opts.statement.align = opts.port_declaration.align = opts.var_declaration.align = true;
    opts.instance.align = opts.enum_declaration.align = opts.modport.align = true;
    opts.statement.lhs_min_width = 0;
    auto& port = opts.port_declaration;
    port.section1_min_width = port.section2_min_width = port.section3_min_width = port.section4_min_width =
        port.section5_min_width = 0;
    auto& var = opts.var_declaration;
    var.section1_min_width = var.section2_min_width = var.section3_min_width = var.section4_min_width = 0;
    opts.instance.instance_port_name_width = opts.instance.instance_port_between_paren_width = 0;
    opts.enum_declaration.enum_name_min_width = opts.enum_declaration.enum_value_min_width = 0;
    opts.modport.direction_min_width = opts.modport.signal_min_width = 0;
    const auto adaptive = [&](bool on) {
        opts.statement.align_adaptive = port.align_adaptive = var.align_adaptive = on;
        opts.instance.align_adaptive = opts.enum_declaration.align_adaptive = opts.modport.align_adaptive = on;
    };
    const std::string source = "module m(input logic clk, input logic [7:0] data, output logic q [2]);\n"
                               "int x = 1; my_type_t [3:0] yy;\n"
                               "assign x = 1;\n"
                               "initial begin a = 1; long_name <= 2; end\n"
                               "sub u(.clk(clk), .data(data), .long_name(sig_a));\n"
                               "typedef enum {A=1, LONG=22, C} e_t;\n"
                               "endmodule\n"
                               "module n(a, b); input a; output logic [3:0] bcd; endmodule\n"
                               "interface i; modport p(input clk, output data, input q); endinterface\n";
    // Each row's own text sets its columns.  The `,` after `data` and `22`
    // stands right after them: they end on the grid.
    adaptive(true);
    CHECK(format_source(source, opts) ==
          "module m(\n"
          "    input   logic   clk ,\n"
          "    input   logic   [7:0]   data,\n"
          "    output  logic   q   [2]\n"
          ");\n"
          "int x   = 1 ;\n"
          "my_type_t   [3:0]   yy  ;\n"
          "assign x    = 1;\n"
          "initial begin\n"
          "    a   = 1;\n"
          "    long_name   <= 2;\n"
          "end\n"
          "sub u (\n"
          "    .clk    (clk),\n"
          "    .data   (data   ),\n"
          "    .long_name  (sig_a  )\n"
          ");\n"
          "typedef enum {\n"
          "    A   = 1 ,\n"
          "    LONG    = 22,\n"
          "    C\n"
          "} e_t;\n"
          "endmodule\n"
          "module n(\n"
          "    a,\n"
          "    b\n"
          ");\n"
          "input   a   ;\n"
          "output  logic   [3:0]   bcd ;\n"
          "endmodule\n"
          "interface i;\n"
          "modport p (\n"
          "    input   clk ,\n"
          "    output  data,\n"
          "    input   q\n"
          ");\n"
          "endinterface\n");
    // The group shares them; a statement alone in its group has one, too.
    adaptive(false);
    CHECK(format_source(source, opts) ==
          "module m(\n"
          "    input   logic           clk         ,\n"
          "    input   logic   [7:0]   data        ,\n"
          "    output  logic           q       [2]\n"
          ");\n"
          "int                 x   = 1 ;\n"
          "my_type_t   [3:0]   yy      ;\n"
          "assign x    = 1;\n"
          "initial begin\n"
          "    a           = 1;\n"
          "    long_name   <= 2;\n"
          "end\n"
          "sub u (\n"
          "    .clk        (clk    ),\n"
          "    .data       (data   ),\n"
          "    .long_name  (sig_a  )\n"
          ");\n"
          "typedef enum {\n"
          "    A       = 1 ,\n"
          "    LONG    = 22,\n"
          "    C\n"
          "} e_t;\n"
          "endmodule\n"
          "module n(\n"
          "    a,\n"
          "    b\n"
          ");\n"
          "input                   a   ;\n"
          "output  logic   [3:0]   bcd ;\n"
          "endmodule\n"
          "interface i;\n"
          "modport p (\n"
          "    input   clk ,\n"
          "    output  data,\n"
          "    input   q\n"
          ");\n"
          "endinterface\n");
    // A minimum sets them: rounded up as a column, not as a width.
    port.section3_min_width = 6;
    opts.statement.lhs_min_width = 6;
    CHECK(format_source("module n(a); input a; assign x = 1; endmodule\n", opts) ==
          "module n(\n"
          "    a\n"
          ");\n"
          "input           a   ;\n"
          "assign x        = 1;\n"
          "endmodule\n");
    // The limit wins: a line that does not fit leaves the group
    // and has no column.
    opts.column_limit = 26;
    CHECK(format_source("module n;\nassign x = 1234;\nassign abcdefghi = 1;\nendmodule\n", opts) ==
          "module n;\n"
          "assign x = 1234;\n"
          "assign abcdefghi    = 1;\n"
          "endmodule\n");
}

TEST_CASE("formatter: tab_align's grid counts from the left margin", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.tab_align = true;
    opts.statement.align = opts.instance.align = true;
    opts.instance.parameter_layout = "hanging";
    opts.instance.instance_port_name_width = opts.instance.instance_port_between_paren_width = 0;
    opts.statement.lhs_min_width = 0;
    // The lines under the first stand at 10 and at 11, no tab columns.
    const std::string expected = "module m;\n"
                                 "    sub #(.A            (1  ),\n"
                                 "          .LONG_NAME    (22 ),\n"
                                 "          .BB           (333)) u ();\n"
                                 "    assign a    = 1, // x\n"
                                 "           bbbb = 2;\n"
                                 "endmodule\n";
    for (bool adaptive : {true, false}) {
        opts.statement.align_adaptive = adaptive;
        CHECK(format_source(expected, opts) == expected);
    }
}

TEST_CASE("formatter: tab_align snaps fixed instance connection columns", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.tab_align = true;
    opts.instance.align = true;
    opts.instance.align_adaptive = false;
    opts.instance.port_indent_level = 1;
    opts.instance.instance_port_name_width = 9;
    opts.instance.instance_port_between_paren_width = 3;

    CHECK(format_source("module top;\n"
                        "child u_child(.abcde(sig), .x(s));\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "child u_child (\n"
                                 "    .abcde      (sig),\n"
                                 "    .x          (s  )\n"
                                 ");\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: tab_align does not align equals inside headers or for controls",
          "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.statement.align = true;
    opts.tab_align = true;

    CHECK(format_source("interface bus_intf #(parameter W_IDTH = 8) (input logic i_clk);\n"
                        "for(int i = 0; i < 32; i++) begin\n"
                        "foo_bar = 1;\n"
                        "x = 2;\n"
                        "end\n"
                        "endinterface\n",
                        opts) == "interface bus_intf #(\n"
                                 "    parameter W_IDTH = 8\n"
                                 ")(\n"
                                 "    input       logic                                   i_clk\n"
                                 ");\n"
                                 "for (int i = 0; i < 32; i++) begin\n"
                                 "    foo_bar = 1;\n"
                                 "    x       = 2;\n"
                                 "end\n"
                                 "endinterface\n");
}

TEST_CASE("formatter: spacing options control control parens and brackets", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.control_keyword_space = false;
    opts.spacing.space_inside_parens = true;
    opts.spacing.space_inside_dimension_brackets = true;
    opts.spacing.binary_operator_spacing = "none";
    opts.spacing.dimension_binary_operator_spacing = "both";
    opts.spacing.range_colon_spacing = "both";
    opts.spacing.indexed_part_select_spacing = "none";

    CHECK(format_source("module top;\nif(a <= b) x = (c + d);\nwait(done);\nlogic [WIDTH-1:0] data;\nassign y = "
                        "arr[i+1] + arr[base +: width];\nendmodule\n",
                        opts) == "module top;\n"
                                 "if( a<=b )\n"
                                 "  x = ( c+d );\n"
                                 "wait( done );\n"
                                 "logic [ WIDTH - 1 : 0 ] data;\n"
                                 "assign y = arr[ i + 1 ]+arr[ base+:width ];\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: var alignment preserves dimension binary spacing for macro ranges",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    opts.spacing.dimension_binary_operator_spacing = "none";

    std::string formatted = format_source("module top;\n"
                                          "logic [`WIDTH - 1123:0] addr;\n"
                                          "logic [`WIDTH - 1:0] data;\n"
                                          "endmodule\n",
                                          opts);

    CHECK(formatted.find("[`WIDTH-1123:0]") != std::string::npos);
    CHECK(formatted.find("[`WIDTH-1:0]") != std::string::npos);
    CHECK(formatted.find("`WIDTH - ") == std::string::npos);
}

TEST_CASE("formatter: wait has no space before paren", "[formatter]") {
    FormatOptions opts;
    opts.spacing.control_keyword_space = true;
    opts.spacing.space_inside_parens = true;

    CHECK(format_source("module top;\nwait(done);\nendmodule\n", opts) == "module top;\n"
                                                                            "  wait( done );\n"
                                                                            "endmodule\n");
}

TEST_CASE("formatter: wait fork does not open a fork block", "[formatter]") {
    FormatOptions opts;

    const std::string input = "class c;\n"
                              "  task a();\n"
                              "    fork begin : isolation_fork\n"
                              "      wait fork;\n"
                              "    end join\n"
                              "  endtask\n"
                              "\n"
                              "  task b();\n"
                              "    x();\n"
                              "  endtask\n"
                              "endclass\n";

    const std::string formatted = format_source(input, opts);
    CHECK(formatted == format_source(formatted, opts));
    CHECK(formatted.find("wait fork;\n") != std::string::npos);
    CHECK(formatted.find("wait fork\n") == std::string::npos);
    CHECK(formatted.find("\n  task b();\n") != std::string::npos);
}

TEST_CASE("formatter: fork join variants open and close indentation scopes", "[formatter]") {
    FormatOptions opts;

    const std::string input = "module top;\n"
                              "initial begin\n"
                              "fork\n"
                              "foo();\n"
                              "bar();\n"
                              "join_any\n"
                              "disable fork;\n"
                              "fork\n"
                              "baz();\n"
                              "join_none\n"
                              "end\n"
                              "endmodule\n";

    const std::string expected = "module top;\n"
                                 "  initial begin\n"
                                 "    fork\n"
                                 "      foo();\n"
                                 "      bar();\n"
                                 "    join_any\n"
                                 "    disable fork;\n"
                                 "    fork\n"
                                 "      baz();\n"
                                 "    join_none\n"
                                 "  end\n"
                                 "endmodule\n";

    const std::string formatted = format_source(input, opts);
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: expression macros in nested call arguments are idempotent", "[formatter]") {
    Config cfg = load_config(".");

    const std::string input =
        "class c;\n"
        "  task body();\n"
        "    repeat (20) begin\n"
        "      csr_rd_check(.ptr(a), .compare_value(0),\n"
        "                   .err_msg(called_from(`__FILE__, `__LINE__)));\n"
        "      ral.adc_en_ctl.adc_enable.set(1);\n"
        "      ral.adc_en_ctl.oneshot_mode.set(1);\n"
        "      csr_wr(ral.adc_en_ctl, ral.adc_en_ctl.get());\n"
        "    end\n"
        "  endtask\n"
        "endclass\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(format_source(formatted, cfg.format) == formatted);
    CHECK(formatted.find("ral.adc_en_ctl.oneshot_mode.set(1);") != std::string::npos);
    CHECK(formatted.find("\nral.adc_en_ctl.oneshot_mode.set(1);") == std::string::npos);
}

TEST_CASE("formatter: event control and for semicolon spacing options", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.procedural_event_control_at_spacing = "both";
    opts.spacing.space_inside_event_control_parens = true;
    opts.spacing.semicolon_spacing = "both";

    // A statement `@(e);` after a `;` is the same event control as
    // `always @(e)` and follows the same options (L-11).
    CHECK(format_source("module top;\nalways@(posedge clk) q <= d;\n@(posedge clk);\nfor(i = 0;i < "
                        "N;i++) a = b;\nendmodule\n",
                        opts) == "module top;\n"
                                 "always @ ( posedge clk )\n"
                                 "  q <= d;\n"
                                 "@ ( posedge clk );\n"
                                 "for (i = 0 ; i < N ; i++)\n"
                                 "  a = b;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: spacing options survive demo-style alignment passes", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.port_declaration.align = true;
    opts.spacing.control_keyword_space = true;
    opts.spacing.space_inside_parens = true;
    opts.spacing.space_inside_dimension_brackets = true;
    opts.spacing.range_colon_spacing = "both";
    opts.spacing.indexed_part_select_spacing = "both";

    std::string formatted = format_source("module top;\n"
                                          "input logic [1:0] i_data [7:0];\n"
                                          "logic [7:0] data;\n"
                                          "logic [7+:1] part;\n"
                                          "always_comb begin\n"
                                          "if(a) begin\n"
                                          "end\n"
                                          "case(a)\n"
                                          "1: begin\n"
                                          "end\n"
                                          "endcase\n"
                                          "end\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << formatted);
    CHECK(formatted.find("[ 1 : 0 ]") != std::string::npos);
    CHECK(formatted.find("[ 7 : 0 ]") != std::string::npos);
    CHECK(formatted.find("[ 7 +: 1 ]") != std::string::npos);
    CHECK(formatted.find("if ( a ) begin") != std::string::npos);
    CHECK(formatted.find("case ( a )") != std::string::npos);
}

TEST_CASE("formatter: duplicate instance port comments are preserved", "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;

    std::string input = "module top;\n"
                        "child u_child(\n"
                        ".a(sig_a), // first a comment\n"
                        ".a(sig_b), // second a comment\n"
                        ".b(sig_c) // b comment\n"
                        ");\n"
                        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted.find("// first a comment") != std::string::npos);
    CHECK(formatted.find("// second a comment") != std::string::npos);
    CHECK(formatted.find("// b comment") != std::string::npos);
}

TEST_CASE("formatter: conditional instance headers do not corrupt following instances",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;

    std::string input = "module tb;\n"
                        "`ifdef FOO\n"
                        "  chip #(\n"
                        "    .P(1)\n"
                        "  ) dut (\n"
                        "`else\n"
                        "  chip dut (\n"
                        "`endif\n"
                        "    .a(a)\n"
                        "  );\n"
                        "\n"
                        "`ifdef BAR\n"
                        "  prim_buf #(\n"
                        "    .Width(W0)\n"
                        "  ) u_req (\n"
                        "    .in_i(x),\n"
                        "    .out_o(y)\n"
                        "  );\n"
                        "  prim_buf #(\n"
                        "    .Width(W1)\n"
                        "  ) u_rsp (\n"
                        "    .in_i(p),\n"
                        "    .out_o(q)\n"
                        "  );\n"
                        "`endif\n"
                        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));

    auto strip_ws = [](const std::string& text) {
        std::string out;
        for (char c : text)
            if (!std::isspace((unsigned char)c))
                out += c;
        return out;
    };
    CHECK(strip_ws(formatted) == strip_ws(input));
    CHECK(formatted.find("u_req") != std::string::npos);
    CHECK(strip_ws(formatted).find(".in_i(x)") != std::string::npos);
    CHECK(formatted.find("u_rsp") != std::string::npos);
    CHECK(strip_ws(formatted).find(".in_i(p)") != std::string::npos);
    CHECK(formatted.find("u_req (\n    .in_i(p)") == std::string::npos);
}

TEST_CASE("formatter: instance port list continues wrapping after preprocessor conditionals",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string input =
        "module top;\n"
        "memory u_mem5( //test\n"
        "// input\n"
        ".i_clk(i_clk), // input\n"
        ".address(addr), // output\n"
        "`ifdef A\n"
        ".data_out(kj), // test\n"
        "`elsif B\n"
        ".read_write(read_write),\n"
        "`endif\n"
        ".chip_en(chip_en), .www333(www333), .www333(www333), .zzfuk(zzfuk), .zzfuk(zzfuk));\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "memory u_mem5( //test\n"
        "    // input\n"
        "    .i_clk(i_clk), // input\n"
        "    .address(addr), // output\n"
        "`ifdef A\n"
        "    .data_out(kj), // test\n"
        "`elsif B\n"
        "    .read_write(read_write),\n"
        "`endif\n"
        "    .chip_en(chip_en),\n"
        "    .www333(www333),\n"
        "    .www333(www333),\n"
        "    .zzfuk(zzfuk),\n"
        "    .zzfuk(zzfuk)\n"
        ");\n"
        "endmodule\n";

    const std::string formatted = format_source(input, opts);
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: instance port alignment crosses preprocessor conditionals",
          "[formatter]") {
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string input =
        "module top;\n"
        "memory u_mem5( //test\n"
        "// input\n"
        ".i_clk(i_clk), // input\n"
        ".address(addr), // output() .data_in  (data_in   ),\n"
        "`ifdef A\n"
        ".data_out(kj), // test\n"
        "`elsif B\n"
        ".read_write(read_write),\n"
        "`endif\n"
        ".chip_en(chip_en), .www333(www333), .www333(www333), .zzfuk(zzfuk), .zzfuk(zzfuk));\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "memory u_mem5 ( //test\n"
        "    // input\n"
        "    .i_clk    (i_clk     ), // input\n"
        "    .address  (addr      ), // output() .data_in  (data_in   ),\n"
        "`ifdef A\n"
        "    .data_out (kj        ), // test\n"
        "`elsif B\n"
        "    .read_write (read_write),\n"
        "`endif\n"
        "    .chip_en  (chip_en   ),\n"
        "    .www333   (www333    ),\n"
        "    .www333   (www333    ),\n"
        "    .zzfuk    (zzfuk     ),\n"
        "    .zzfuk    (zzfuk     )\n"
        ");\n"
        "endmodule\n";

    const std::string formatted = format_source(input, opts);
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: ANSI port directives do not receive commas", "[formatter]") {
    FormatOptions opts;
    pin_legacy_port_columns(opts);
    opts.default_indent_level_inside_outmost_block = 0;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;

    std::string input = "module top (\n"
                        "  input clk_i,\n"
                        "  `INOUT_AO(IOA2), // macro port\n"
                        "`ifdef USE_EXTRA\n"
                        "  input extra_i,\n"
                        "`endif // USE_EXTRA\n"
                        "  output done_o\n"
                        ");\n"
                        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted.find("`ifdef USE_EXTRA,") == std::string::npos);
    CHECK(formatted.find("`endif,") == std::string::npos);
    CHECK(formatted.find("`INOUT_AO(IOA2),") != std::string::npos);
    CHECK(formatted.find("extra_i                                                     ,") != std::string::npos);
}

TEST_CASE("formatter: case item label keeps simple statement", "[formatter]") {
    Config cfg = load_config(".");
    std::string input = "class c;\n"
                        "function void f(int w);\n"
                        "case (w)\n"
                        "4: a = f();\n"
                        "8/* comment */: b = g();\n"
                        "default: `uvm_fatal(`gfn, \"bad\")\n"
                        "endcase\n"
                        "endfunction\n"
                        "endclass\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(formatted.find("4: a") != std::string::npos);
    CHECK(formatted.find("= f();") != std::string::npos);
    CHECK(formatted.find("8 /* comment */: b") != std::string::npos);
}

// Issue #137: a macro label after `end` or `;` read as a semicolonless
// statement macro and broke before its `:`, and the space before the colon
// depended on whether the label's last token was a literal.
TEST_CASE("formatter: case item labels format the same whatever the label is", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    std::string input = "`define NOP 2'b00\n"
                        "`define MOV 2'b11\n"
                        "module m;\n"
                        "always_ff @(posedge clk) begin\n"
                        "case (bus_a)\n"
                        "`NOP : begin\n"
                        "$display(\"1\");\n"
                        "end\n"
                        "`MOV: begin\n"
                        "$display(\"2\");\n"
                        "end\n"
                        "8'b0111: begin\n"
                        "$display(\"4\");\n"
                        "end\n"
                        "default : begin\n"
                        "$display(\"default\");\n"
                        "end\n"
                        "endcase\n"
                        "case (sel)\n"
                        "`A: y = 1;\n"
                        "`B : y = 2;\n"
                        "`C, `D: y = 3;\n"
                        "4'hc4 : y = 4;\n"
                        "4'h12: y = 5;\n"
                        "ST_IDLE : y = 6;\n"
                        "`F(1) : y = 7;\n"
                        "(a ? b : c) : y = 8;\n"
                        "default: y = 0;\n"
                        "endcase\n"
                        "end\n"
                        "endmodule\n";

    std::string formatted = format_source(input, opts);
    INFO("formatted:\n" << formatted);
    for (const char* label : {"`NOP: begin", "`MOV: begin", "8'b0111: begin", "default: begin",
                              "`A: y", "`B: y", "`C, `D: y", "4'hc4: y", "4'h12: y",
                              "ST_IDLE: y", "`F(1): y", "(a ? b : c): y", "default: y"}) {
        INFO("label: " << label);
        CHECK(formatted.find(label) != std::string::npos);
    }
    CHECK(formatted.find("\n            : ") == std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: case item colon is found only at the item's own position", "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    std::string input = "module m;\n"
                        "generate\n"
                        "case (P)\n"
                        "0 : begin : g0\n"
                        "assign a = 1;\n"
                        "end : g0\n"
                        "ONE : assign a = 2;\n"
                        "endcase\n"
                        "endgenerate\n"
                        "always_comb begin\n"
                        "case (s)\n"
                        "A : case (t)\n"
                        "B : y = 1;\n"
                        "endcase\n"
                        "C : y = a ? b : c;\n"
                        "D : lbl : y = 6;\n"
                        "E : y = '{default : 0};\n"
                        "default y = 9;\n"
                        "endcase\n"
                        "end\n"
                        "endmodule\n";

    std::string formatted = format_source(input, opts);
    INFO("formatted:\n" << formatted);
    // Item labels, including a nested case's and ones after a named `end`.
    for (const char* label : {"0: begin", "ONE: assign", "A: case", "B: y", "C: y", "D: lbl"}) {
        INFO("label: " << label);
        CHECK(formatted.find(label) != std::string::npos);
    }
    // Colons inside the item's statement are not case labels.  `lbl` is the
    // statement's own label, which spaces like any statement label.
    CHECK(formatted.find("a ? b : c;") != std::string::npos);
    CHECK(formatted.find("D: lbl: y = 6;") != std::string::npos);
    CHECK(formatted.find("'{default: 0}") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: a pattern key keeps its colon, a conditional's is spaced", "[formatter][spacing]") {
    const FormatOptions opts;
    const std::string expected = "module m;\n"
                                 "  localparam p_t A = '{default: 0};\n"
                                 "  localparam p_t B = '{x: 1, y: '{z: 2, default: '0}, default: c ? 1 : 2};\n"
                                 "  localparam p_t C = '{int: 1, 0: 2, `K: 3, (a ? b : c): 4, pkg::X: 5};\n"
                                 "  localparam p_t D = pkt_t'{a: b[7:0], c: f(x ? y : z)};\n"
                                 "  localparam p_t E = '{a ? 1 : 2, b};\n"
                                 "  localparam p_t F = '{K: '{2{c ? 1 : 0}}, L: {a, b ? c : d}};\n"
                                 "  localparam p_t G = m[p_t'{x: 1, y: 2}];\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
    std::string spaced = expected;
    for (size_t at = 0; (at = spaced.find(": ", at)) != std::string::npos; at += 3)
        if (spaced[at - 1] != ' ') spaced.insert(at, " ");
    CHECK(format_source(spaced, opts) == expected);

    // A structure pattern binds a variable after its key.
    const std::string matches = format_source("module m;\ninitial if (v matches '{a : .x, b : tagged V .y}) z = 1;\nendmodule\n", opts);
    INFO("matches:\n" << matches);
    CHECK(matches.find("'{a: .x, b: tagged V .y}") != std::string::npos);

    // Each `ifdef branch answers the same `?`, or closes the same `(`.  The
    // `?` broke (the directive's line), so each branch's `:` starts a line
    // under it, as clang-format breaks a conditional's `:` once its `?`
    // broke; the key's colon stays glued.
    const std::string branches = format_source("module m;\n"
                                               "initial p = '{a: c ?\n`ifdef X\n1 :\n`else\n2 :\n`endif\n3, b : 4};\n"
                                               "initial q = '{a:\n`ifdef X\nf(x,\n`else\ng(y,\n`endif\nz), b : 2};\n"
                                               "endmodule\n", opts);
    INFO("branches:\n" << branches);
    CHECK(branches.find("          1\n               :\n") != std::string::npos);
    CHECK(branches.find("          2\n               :\n") != std::string::npos);
    CHECK(branches.find("b: 4") != std::string::npos);
    CHECK(branches.find("b: 2") != std::string::npos);
    CHECK(format_source(branches, opts) == branches);

    // An unclosed pattern does not reach the statements after its `;`.
    const std::string open = format_source("module m;\ninitial x = '{a;\nbind top : u1 chk c();\nendmodule\n", opts);
    INFO("unclosed:\n" << open);
    CHECK(open.find("top : u1") != std::string::npos);
}

TEST_CASE("formatter: macro that starts an expression statement stays on its line",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    std::string input = "module m;\n"
                        "always_comb begin\n"
                        "x = 1;\n"
                        "`REG = 2;\n"
                        "`ARR[0] <= 3;\n"
                        "`FIELD(1).f = 4;\n"
                        "`CHECK_BARE\n"
                        "y = 5;\n"
                        "end\n"
                        "endmodule\n";

    std::string formatted = format_source(input, opts);
    INFO("formatted:\n" << formatted);
    CHECK(formatted.find("`REG = 2;") != std::string::npos);
    CHECK(formatted.find("`ARR[0] <= 3;") != std::string::npos);
    CHECK(formatted.find("`FIELD(1).f = 4;") != std::string::npos);
    // A bare macro followed by another statement is still a statement of its own.
    CHECK(formatted.find("`CHECK_BARE\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: coverpoint macro body stays multiline", "[formatter]") {
    Config cfg = load_config(".");
    std::string input = "covergroup cg;\n"
                        "cp: coverpoint a {`MACRO}\n"
                        "endgroup\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(formatted.find("cp: coverpoint a {\n") != std::string::npos);
    CHECK(formatted.find("`MACRO\n") != std::string::npos);
    CHECK(format_source(formatted, cfg.format) == formatted);
}

TEST_CASE("formatter: covergroup sample function header does not add stale indent",
          "[formatter]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string input =
        "covergroup dma_config_cg with function sample(bit initial_transfer);\n"
        "option.per_instance = 1;\n"
        "option.name = \"dma_config_cg\";\n"
        "endgroup\n";

    const std::string expected =
        "covergroup dma_config_cg with function sample(bit initial_transfer);\n"
        "    option.per_instance = 1;\n"
        "    option.name = \"dma_config_cg\";\n"
        "endgroup\n";

    CHECK(format_source(input, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: coverpoint blocks follow statement begin_newline option",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    std::string input = "covergroup cg @(posedge clk);\n"
                        "op_cp: coverpoint op { bins read_write[] = {[0:1]}; bins idle = {2}; }\n"
                        "burst_cp: coverpoint burst_len { bins short = {[1:4]}; }\n"
                        "endgroup\n";

    opts.statement.begin_newline = true;
    CHECK(format_source(input, opts) == "covergroup cg @(posedge clk);\n"
                                       "    op_cp: coverpoint op\n"
                                       "    {\n"
                                       "        bins read_write[] = {[0:1]};\n"
                                       "        bins idle = {2};\n"
                                       "    }\n"
                                       "    burst_cp: coverpoint burst_len\n"
                                       "    {\n"
                                       "        bins short = {[1:4]};\n"
                                       "    }\n"
                                       "endgroup\n");

    opts.statement.begin_newline = false;
    CHECK(format_source(input, opts) == "covergroup cg @(posedge clk);\n"
                                        "    op_cp: coverpoint op {\n"
                                        "        bins read_write[] = {[0:1]};\n"
                                        "        bins idle = {2};\n"
                                        "    }\n"
                                        "    burst_cp: coverpoint burst_len {\n"
                                        "        bins short = {[1:4]};\n"
                                        "    }\n"
                                        "endgroup\n");
}

TEST_CASE("formatter: constraint dist list stays multiline", "[formatter]") {
    Config cfg = load_config(".");
    std::string input =
        "class c;\n"
        "constraint num_endpoints_c { num_endpoints dist {MIN_NUM_ENDPOINTS :/ 40, "
        "`NUM_END_POINTS := 40, [MIN_NUM_ENDPOINTS:`NUM_END_POINTS] :/ 20}; }\n"
        "endclass\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(formatted.find("num_endpoints dist {\n") != std::string::npos);
    CHECK(formatted.find("MIN_NUM_ENDPOINTS :/ 40,") != std::string::npos);
    CHECK(formatted.find("`NUM_END_POINTS := 40,") != std::string::npos);
    CHECK(format_source(formatted, cfg.format) == formatted);
}

TEST_CASE("formatter: class extends parameter layout uses parameter layout", "[formatter]") {
    Config cfg = load_config(".");
    // The list breaks for length: ctest runs this from build/, where no
    // lazyverilog.toml sets a limit.
    cfg.format.column_limit = 100;
    std::string input =
        "class dma_scoreboard extends cip_base_scoreboard #(.CFG_T(dma_env_cfg), "
        ".RAL_T(dma_reg_block), .COV_T(dma_env_cov));\n"
        "endclass\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(formatted.find(".CFG_T(dma_env_cfg),\n") != std::string::npos);
    CHECK(formatted.find(".RAL_T(dma_reg_block),\n") != std::string::npos);
    CHECK(format_source(formatted, cfg.format) == formatted);
}

TEST_CASE("formatter: own-line block pragmas in ANSI port list stay idempotent", "[formatter]") {
    Config cfg = load_config(".");
    std::string input = "module top (\n"
                        "/*pragma coverage off*/\n"
                        "input logic scan_mode\n"
                        "/*pragma coverage on*/\n"
                        ");\n"
                        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(format_source(formatted, cfg.format) == formatted);
    CHECK(formatted.find("/*pragma coverage off*/ input") == std::string::npos);
    CHECK(formatted.find("scan_mode /*pragma coverage on*/") == std::string::npos);
    CHECK(formatted.find("/*pragma coverage on*/\n);") != std::string::npos);
}

TEST_CASE("formatter: ANSI port-list comments before leading commas stay idempotent",
          "[formatter]") {
    Config cfg = load_config(".");
    std::string input = "module top (\n"
                        "    input clk_i\n"
                        "    // request channel\n"
                        "    , input req_i\n"
                        "    , input [3:0] len_i // Must remain constant\n"
                        "    , output ready_o\n"
                        ");\n"
                        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, cfg.format));
    CHECK(format_source(formatted, cfg.format) == formatted);
    CHECK(formatted.find("// request channel,") == std::string::npos);
    CHECK(formatted.find("// Must remain constant,") == std::string::npos);
    CHECK(formatted.find("// request channel\n") != std::string::npos);
}

TEST_CASE("formatter: blank line preservation limit is configurable", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.blank_lines_between_items = 0;

    CHECK(format_source("module top;\n"
                        "assign a = b;\n"
                        "\n"
                        "\n"
                        "assign c = d;\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "assign a = b;\n"
                                 "assign c = d;\n"
                                 "endmodule\n");

    opts.blank_lines_between_items = 2;
    CHECK(format_source("module top;\n"
                        "assign a = b;\n"
                        "\n"
                        "\n"
                        "\n"
                        "assign c = d;\n"
                        "endmodule\n",
                        opts) == "module top;\n"
                                 "assign a = b;\n"
                                 "\n"
                                 "\n"
                                 "assign c = d;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: a macro item ends before an attributed item", "[formatter][macro]") {
    // The `(` of `(* keep *)` starts the next item; it does not carry on the
    // macro's operand.
    const FormatOptions opts;
    for (const std::string item : {"logic k;", "assign a = b;", "wire [3:0] w;"}) {
        for (const std::string macro : {"`M(x)", "`M(x[1])"}) {
            const std::string input = "module m;\n  " + macro + "\n  (* keep *) " + item + "\nendmodule\n";
            CAPTURE(input);
            CHECK(format_source(input, opts) == input);
        }
    }
}

TEST_CASE("formatter: an attribute after a macro leaves the other macro rules alone", "[formatter][macro]") {
    const FormatOptions opts;
    for (const std::string line : {
             // Two attributes, with and without a comment between them.
             "`M(x)\n  (* a *) (* b *) logic k;",
             "`M(x)\n  (* a *) /* c */ (* b *) logic k;",
             // The macro is the declaration's type.
             "`T(8) (* keep *) sig;",
             // A bare macro of unknown role is joined to what follows, and an
             // attribute is not its argument list.
             "`M (* a *) /* c */ (* b *) logic k;",
             "`T (* a *) /* c */ (* b *) my_t d0;",
             // The attribute carries on the macro's operand.
             "initial\n    `LV(x) (* a *)++;",
             "assign y = `F(x) (* a *) (z);",
             // A case label takes no attribute, so the macro is a prefix of the
             // item's one statement.
             "always_comb\n    case (s)\n      0: `M(x) (* a *) b = 1;\n    endcase",
             "always_comb\n    case (s)\n      0: `M(x) (* a *) (* c *) b = 1;\n    endcase",
             "always_comb\n    case (s)\n      0: if (q)\n          b = 0;\n        else\n"
             "          `M(x) (* a *) b = 1;\n      default: b = 0;\n    endcase",
         }) {
        const std::string input = "module m;\n  " + line + "\nendmodule\n";
        CAPTURE(input);
        CHECK(format_source(input, opts) == input);
    }
}

TEST_CASE("formatter: removing a blank line keeps the line break it stood for", "[formatter][options]") {
    // A bare macro ends its item where it ends its source line; the blank
    // line going away does not change that.
    const std::string input = "class c;\n"
                              "  `uvm_component_new\n"
                              "\n"
                              "  int a = 0;\n"
                              "endclass\n";
    FormatOptions opts;
    opts.blank_lines_between_items = 0;
    CHECK(format_source(input, opts) == "class c;\n"
                                        "  `uvm_component_new\n"
                                        "  int a = 0;\n"
                                        "endclass\n");
    opts.blank_lines_between_items = 1;
    CHECK(format_source(input, opts) == input);
}

TEST_CASE("formatter: an unknown macro that ends its source line keeps its line", "[formatter][macro]") {
    for (const int blank : {0, 1, 2}) {
        for (const int limit : {0, 60}) {
            FormatOptions opts;
            opts.blank_lines_between_items = blank;
            opts.column_limit = limit;
            for (const std::string body : {
                     "`M\n  int a = 0;",
                     "`M\n  rand my_t a;",
                     "`M\n  my_t a;",
                     "`M(x)\n  my_t a;",
                     "`M // note\n  int a;",
                     "`M\n  (* keep *) int a;",
                     "`A\n  `B\n  int a;",
                     "`A\n  `B(x)\n  my_t a;",
                     // Written on one line it is a type or a prefix.
                     "`M int a = 0;",
                     "`T a;",
                     "`T(8) a;",
                     "`M (* keep *) int a;",
                 }) {
                const std::string input = "class c;\n  " + body + "\nendclass\n";
                CAPTURE(blank, limit, input);
                CHECK(format_source(input, opts) == input);
            }
        }
    }
}

TEST_CASE("formatter: a macro after a label or an attribute keeps its line", "[formatter][macro]") {
    // The macro still starts its item: a statement label or an attribute in
    // front of it does not make it part of the line after it.
    for (const int blank : {0, 1}) {
        FormatOptions opts;
        opts.blank_lines_between_items = blank;
        for (const std::string input : {
                 "class c;\n  (* keep *) `M\n  int a = 0;\nendclass\n",
                 "class c;\n  (* keep *) (* dont_touch *) `M\n  int a = 0;\nendclass\n",
                 "module m;\n  initial begin\n    lbl: `CHECK(a)\n    b = 1;\n  end\nendmodule\n",
                 "module m;\n  initial begin\n    lbl: `WAIT\n    b = 1;\n  end\nendmodule\n",
                 "module m;\n  a2: `ASSERT(x, y)\n  a3: assert property (p);\nendmodule\n",
                 "module m;\n  initial begin\n    lbl: (* a *) `M\n    b = 1;\n  end\nendmodule\n",
                 "module m;\n  initial begin\n    case (s)\n      A: (* par *) `M\n      default: x = 0;\n"
                 "    endcase\n  end\nendmodule\n",
                 "module m;\n  initial begin\n    if (a)\n      lbl: `M\n    else\n      y = 1;\n  end\nendmodule\n",
                 // Written on one line it is a type or a prefix.
                 "class c;\n  (* keep *) `T a;\nendclass\n",
                 "class c;\n  (* keep *) `M int a = 0;\nendclass\n",
                 "module m;\n  initial begin\n    lbl: `T z;\n  end\nendmodule\n",
                 // A case item's colon and a conditional's are no labels.
                 "module m;\n  initial begin\n    case (s)\n      A: `M\n      default: x = 0;\n"
                 "    endcase\n  end\nendmodule\n",
                 "module m;\n  assign x = c ? `A : `B;\nendmodule\n",
             }) {
            CAPTURE(blank, input);
            CHECK(format_source(input, opts) == input);
        }
    }
}

TEST_CASE("formatter: an unknown macro ends its item before any statement on the next line", "[formatter][macro]") {
    for (const int blank : {0, 1}) {
        FormatOptions opts;
        opts.blank_lines_between_items = blank;
        for (const std::string input : {
                 "module m;\n  initial begin\n    `CHECK(a)\n    @(posedge clk);\n  end\nendmodule\n",
                 "module m;\n  initial begin\n    `CHECK(a)\n    #10 a = 1;\n  end\nendmodule\n",
                 "module m;\n  initial begin\n    `WAIT\n    ++i;\n  end\nendmodule\n",
                 // The first item of a brace body, like the ones after it.
                 "class c;\n  constraint k {\n    `A\n    x > 1;\n    `A\n    y > 1;\n  }\nendclass\n",
                 // After a brace body that holds only a macro.
                 "class c;\n  `CG(a)\n  cp: coverpoint x {\n    `DV\n  }\n  `CG_END\n  `CG(d)\n  `CG_END\nendclass\n",
                 "class c;\n  constraint k {\n    `A(x)\n  }\n  `M\n  int a;\nendclass\n",
                 // The macro above is not the instance's module.
                 "module m;\n  if (P)\n    `MOD\n  u_x(\n    .a(b)\n  );\nendmodule\n",
             }) {
            CAPTURE(blank, input);
            CHECK(format_source(input, opts) == input);
        }
    }
}

TEST_CASE("formatter: an unknown macro in an expression does not end an item", "[formatter][macro]") {
    const FormatOptions opts;
    auto joined = [&](const std::string& in, const std::string& line) {
        const std::string out = format_source(in, opts);
        CAPTURE(in, out);
        CHECK(out.find(line) != std::string::npos);
        CHECK(format_source(out, opts) == out);
    };
    // The user's line break after the macro stays; the line after it starts
    // with an operator, so it continues the expression, the item + 4 (the
    // expression starts the item: clang-format's ContinuationIndent).
    auto continued = [&](const std::string& in, const std::string& macro, const std::string& next) {
        const std::string out = format_source(in, opts);
        CAPTURE(in, out);
        const size_t at = out.find(macro + "\n");
        REQUIRE(at != std::string::npos);
        const size_t line = out.rfind('\n', at) + 1;
        const size_t indent = out.find_first_not_of(' ', line) - line;
        const size_t next_line = at + macro.size() + 1;
        CHECK(out.compare(next_line + indent + 4, next.size(), next) == 0);
        CHECK(format_source(out, opts) == out);
    };
    continued("module m;\nproperty p;\n@(posedge clk) `REQ(a)\n|-> b;\nendproperty\nendmodule\n", "`REQ(a)", "|-> b;");
    continued("module m;\nsequence s;\n@(posedge clk) `REQ(a)\n##1 b;\nendsequence\nendmodule\n", "`REQ(a)", "##1 b;");
    continued("class c;\nconstraint k {\nx > 1;\n`A\n-> y == 1;\n}\nendclass\n", "`A", "-> y == 1;");
    continued("module m;\n`MOD\n#(.W(3)) u_x (.a(b));\nendmodule\n", "`MOD", "#(");
    // A coverpoint's expression, not its body.
    joined("covergroup g;\na: coverpoint {`A} { bins x = {1}; }\nendgroup\n", "coverpoint {`A} {");
    joined("covergroup g;\na: coverpoint b + {`A} { bins x = {1}; }\nendgroup\n", "coverpoint b + {`A} {");
    joined("covergroup g;\na: coverpoint b inside {`S} { bins x = {1}; }\nendgroup\n", "inside {`S} {");
    // On one line, first in a brace body.
    joined("class c;\nconstraint k { `C(x) a < 3; }\nendclass\n", "`C(x) a < 3;");
    joined("module m;\ntypedef struct packed { `F(8) logic d; } s;\nendmodule\n", "`F(8) logic d;");
}

TEST_CASE("formatter: an unknown macro's line break stays before what continues it", "[formatter][macro]") {
    const FormatOptions opts;
    // The next line starts with an operator: it continues the expression,
    // under its first operand (`` `W ``), or the item + 4 when that operand
    // starts the item (clang-format's columns).
    for (const std::string input : {
             "module m;\n  initial begin\n    `REG\n        = 2;\n  end\nendmodule\n",
             "module m;\n  assign a = `W\n             + 1;\nendmodule\n",
         }) {
        CAPTURE(input);
        CHECK(format_source(input, opts) == input);
    }
    // Written on one line, it stays on one line.
    CHECK(format_source("module m;\n  assign a = `W + 1;\nendmodule\n", opts) ==
          "module m;\n  assign a = `W + 1;\nendmodule\n");
}

TEST_CASE("formatter: a kept macro line break follows where the macro sits in its item", "[formatter][macro]") {
    // In the middle of an item (after a type or keyword) the next line
    // continues the item; a `,` stays at the end of the line it follows; a
    // statement label or an attribute does not keep a macro from starting
    // an item, on one line as on two.
    const FormatOptions opts;
    const std::string input = "module m(\n  input logic `T\n  a,\n  input a2,\n  `P\n  , input b\n);\n"
                              "  wire `T\n  w1, w2;\n  initial begin\n    lbl3: `CHECK(x) if (a) b = 1;\n"
                              "    (* full_case *) `CHECK(x) case (a) default: ; endcase\n  end\n"
                              "  x0: `CHECK(x) assign a = b;\n  sub `INST_PARAMS\n  u (.a(a));\nendmodule\n";
    const std::string expected = "module m(\n  input logic `T\n      a,\n  input a2,\n  `P,\n  input b\n);\n"
                                 "  wire `T\n      w1, w2;\n  initial begin\n    lbl3: `CHECK(x)\n    if (a)\n"
                                 "      b = 1;\n    (* full_case *) `CHECK(x)\n    case (a)\n      default:;\n"
                                 "    endcase\n  end\n  x0: `CHECK(x)\n  assign a = b;\n  sub `INST_PARAMS\n"
                                 "      u(.a(a));\nendmodule\n";
    const std::string out = format_source(input, opts);
    CHECK(out == expected);
    CHECK(format_source(out, opts) == out);
}

TEST_CASE("formatter: a macro that holds its item's ; ends it at its line's end",
          "[formatter][macro]") {
    // The next line can only start an item.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const auto stays = [&](const std::string& text) {
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    stays("typedef logic `T\nwire w;\nmodule m;\n  foo `I(a)\n  wire q;\n  foo `I(a)\n  bar u();\n"
          "  foo #(3) `I(a)\n  bar #(3) u();\n  foo #(3) `I(a)\n  p::t [3:0] x;\n  foo #(3) "
          "`I(a)\n  `CHECK(a)\n  foo #(3) `I\n  foo #(3) `I\n  foo `I\n  p::t `N\n  logic `T\n  "
          "typedef int i;\n"
          "  assign `W\n  assign a = b;\n  initial begin\n    x = en `SEMI\n    return;\n  "
          "end\nendmodule\n");
    stays("module m(\n  input logic `P\n  input logic b\n);\nendmodule\n");
    // It cannot: a lone name, an operator; or something waits for it: an
    // expression, a modifier; a property is one expression.
    stays("module m;\n  sub `P\n      u(.a(a));\n  wire `T\n      w1, w2;\n  logic `T\n      x = "
          "1;\n  static `M\n      int x;\n"
          "  assign x = `A\n             + b;\n  always_comb begin\n    x = `FOO\n        logic "
          "y;\n    x = `T\n        int'(b);\n"
          "  end\nendmodule\n");
}

TEST_CASE("formatter: a macro in a for header stays in its clause", "[formatter][macro]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    for (const std::string text : {"module m;\n  initial\n    for (int i = 0; `COND(i)\n         "
                                   "b;\n         i++)\n      x = 1;\nendmodule\n",
                                   "module m;\n  for (genvar i = 0; `COND(i) b; i++) begin\n    "
                                   "sub u();\n  end\nendmodule\n",
                                   // A macro that holds the header's `,` or `;` ends a clause, not an item.
                                   "module m;\n  initial\n    for (i = 0; i < 3; i += 1 `ALSO\n"
                                   "                           j += 1)\n      x = 1;\nendmodule\n",
                                   "module m;\n  initial\n    for (i = 0; i <= N `SEMI\n"
                                   "                    i += 1)\n      x = 1;\nendmodule\n"}) {
        INFO(text);
        CHECK(format_source(text, opts) == text);
    }
    // Elsewhere a `;` ends an item: in a macro's arguments, a constraint, a
    // production.
    for (const std::string text :
         {"class k;\n  constraint c {\n    a < 1;\n    `C(a)\n    b < 1;\n  }\nendclass\n",
          "module m;\n  initial begin\n    randsequence (m)\n      m: {\n        x = 1;\n        "
          "`M(a)\n"
          "        y = 1;\n      };\n    endsequence\n  end\nendmodule\n"}) {
        INFO(text);
        CHECK(format_source(text, opts) == text);
    }
}

TEST_CASE("formatter: the line after a macro starts an item only if nothing else fits",
          "[formatter][macro]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const auto stays = [&](const std::string& body) {
        const std::string text = "module m;\n" + body + "endmodule\n";
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    // A cast and a word that stands inside a type start nothing.
    stays("  assign x = a `PLUS\n             int'(b);\n");
    stays("  assign x = (a `PLUS\n              int'(b));\n");
    stays("  logic `KEEP\n      signed [3:0] y;\n");
    // The word before the macro takes the next line, or cannot.
    stays("  function `LIFETIME\n      void f();\n  endfunction\n");
    stays("  typedef `ATTR\n      struct packed {\n    int a;\n  } s_t;\n");
    stays("  localparam `UNUSED\n      int X = 1;\n  localparam `P\n  localparam `P\n  wire w;\n");
    stays("  bind `TOP\n      sub u();\n  static `M `N\n      int x;\n");
    // A macro alone on the next line is an operand or a name when the line
    // after it goes on.
    stays("  assign x = a `PLUS\n             `B\n             + c;\n");
    stays("  foo `P\n      `U(1)\n      (.a(a));\n");
    // Gates, attributes and qualifiers start items.
    stays(
        "  foo #(3) `I(a)\n  not n(a, b);\n  foo #(3) `I(a)\n  (* k *) wire v;\n  foo #(3) `I(a)\n"
        "  extern function void g();\n");
}

TEST_CASE("formatter: a macro ends its assignment before a line no assignment goes on with",
          "[formatter][macro]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const auto stays = [&](const std::string& body) {
        const std::string text = "module m;\n  initial begin\n" + body + "  end\nendmodule\n";
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    // A second assignment.
    stays("    q <= #1 `V\n    r <= #1 `V\n    s.x[1] <= @(posedge c) `V\n    s = a `V\n    {a, b} "
          "= `V\n"
          "    this.x += `V\n    y = 1;\n");
    // A timing control that is not the assignment's own.
    stays("    q <= #1 `V\n    #3;\n    q = a `V\n    @(posedge c);\n    q <= #1 `V\n    ->> e;\n");
    stays("    q = a `OF\n        #(3)::get();\n");
    stays("    int x = a `V\n    #5;\n    q = a `V\n    #(3) r = 1;\n");
    stays("    q = c ? a `V\n    #3 r = 1;\n");
    stays("    type(int) y = my_c `KEEP\n        #(3);\n");
    CHECK(format_source("module m;\nlocalparam type T = my_c `KEEP\n#(3);\nendmodule\n", opts) ==
          "module m;\n  localparam type T = my_c `KEEP\n      #(3);\nendmodule\n");
    // A label, but not the `:` of a `?`.
    stays("    q <= #1 `V\n    l: r = 1;\n");
    stays("    case (s)\n      1: x <= #1 `V\n      2'b01: x = a `V\n      A, B: x = a `V\n      "
          "p::C: x = `V\n"
          "      default: x = `V\n    endcase\n");
    CHECK(format_source("module m;\ninitial x = c ? a `V\nb : d;\nendmodule\n", opts) ==
          "module m;\n  initial\n    x = c ? a `V\n            b\n          : d;\nendmodule\n");
    // A property is one expression.
    const std::string text =
        "module m;\n  property p;\n    @(posedge clk) `REQ `IMPL b;\n  endproperty\n"
        "  property q;\n    @clk `REQ `IMPL b;\n  endproperty\nendmodule\n";
    CHECK(format_source(text, opts) == text);
}

TEST_CASE("formatter: a `name <= x` line after a macro is an assignment where one can stand",
          "[formatter][macro]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const auto stays = [&](const std::string& body) {
        const std::string text = "module m;\n" + body + "endmodule\n";
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    // A statement follows: with a delay or without, any target, any block.
    stays(
        "  always_ff @(posedge clk) begin\n    irq_q <= irq_i & IRQ_MASK `SEMI\n"
        "    irq_sec_q <= irq_sec_i;\n    q <= #1 `V\n    r <= d;\n    if (c)\n      q <= a & "
        "`MASK\n"
        "    s.x[1] <= d;\n    lbl: @(e) {a, b[1]} <= a `V\n    {c, d} <= e;\n    `REG(q) <= a `V\n"
        "    p::r <= d;\n    q <= a <= b `V\n    r <= d;\n    q <= c ? a : b `V\n    r <= d;\n  "
        "end\n");
    stays("  task t();\n    q <= a `V\n    r <= d;\n    fork\n      q <= a `V\n      r <= d;\n    "
          "join\n"
          "  endtask\n");
    // The accepted cost: this may be one comparison.
    stays("  initial begin\n    q <= a `AND\n    b <= c;\n  end\n");
    // No statement follows, so it compares: a continuous assignment, a
    // process of one statement, a generate block, a case item.
    stays("  assign x = a `AND\n             b <= c;\n  wire y = a `AND\n           b <= c;\n");
    stays("  always_comb\n    x = a `AND\n        b <= c;\n"
          "  always_ff @(posedge clk)\n    if (e)\n      x <= a `AND\n           b <= c;\n");
    stays("  if (G) begin\n    assign x = a `AND\n               b <= c;\n"
          "    always_comb\n      x = a `AND\n          b <= c;\n  end\n");
    stays("  initial\n    case (s)\n      1: x = a `AND\n             b <= c;\n"
          "      a <= b `AND\n           c <= d: x = 1;\n    endcase\n");
    // The item is no assignment, or not over.
    stays("  initial\n    for (int i = 0; i <= N `AND\n                    i <= M;\n         i++)\n"
          "      x = 1;\n");
    stays("  function f();\n    return a <= b `AND\n                c <= d;\n  endfunction\n");
    stays(
        "  initial begin\n    int x = a `AND\n            b <= c;\n    static `M\n        b <= c;\n"
        "    if (a <= b `AND\n        c <= d)\n      x = 1;\n    x = (a `AND\n         b <= c);\n  "
        "end\n");
    stays("  property p;\n    a <= b `AND\n         c <= d;\n  endproperty\n");
    stays("  class k;\n    constraint c {\n      e > 1;\n      a <= b `AND\n          c <= d;\n    "
          "}\n  endclass\n");
    CHECK(format_source("module m;\ninitial begin\nx = c ? a `AND\nb <= d : e;\nend\nendmodule\n",
                        opts)
              .find("`AND\n    b") == std::string::npos);
}

TEST_CASE("formatter: the formatter places a closer or a timing control's statement after a macro", "[formatter][macro]") {
    // Whatever the macro is, `)` `]` `}` close their bracket and the statement
    // after `@`EV` is the one it controls: those places are the formatter's,
    // as `,` and `;` are, so the user's line break before them goes.
    const FormatOptions opts;
    const std::string input = "module m;\n  assign r = {`B\n  };\n  initial begin\n    repeat (`N\n    ) x = 1;\n"
                              "  end\n  always @`EV\n    x = 1;\n  initial begin\n    @`EV\n    x = 1;\n  end\n"
                              "endmodule\n";
    const std::string expected = "module m;\n  assign r = {`B};\n  initial begin\n    repeat (`N)\n      x = 1;\n"
                                 "  end\n  always @`EV\n    x = 1;\n  initial begin\n    @`EV x = 1;\n  end\n"
                                 "endmodule\n";
    const std::string out = format_source(input, opts);
    CHECK(out == expected);
    CHECK(format_source(out, opts) == out);
}

TEST_CASE("formatter: a port after a macro's own row keeps its alignment", "[formatter][macro][align]") {
    // `` `PORTS `` ends an item of its own, so `output logic bb` is a port
    // row like the others and aligns with them.
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    const std::string input = "module m(\n  input logic [7:0] aa,\n  `PORTS\n  output logic bb,\n  input logic c\n);\n"
                              "endmodule\n";
    const std::string out = format_source(input, opts);
    CAPTURE(out);
    const auto col = [&](const std::string& name) {
        const size_t at = out.find(name);
        REQUIRE(at != std::string::npos);
        return at - out.rfind('\n', at);
    };
    CHECK(col("aa") == col("bb"));
    CHECK(col("bb") == col(" c\n") + 1);
    CHECK(col("output") == col("input"));
    CHECK(format_source(out, opts) == out);

    // A trailing comment on the macro's row changes nothing.
    std::string commented = input;
    commented.replace(commented.find("`PORTS"), 6, "`PORTS // more");
    const std::string out2 = format_source(commented, opts);
    CAPTURE(out2);
    const auto col2 = [&](const std::string& name) {
        const size_t at = out2.find(name);
        REQUIRE(at != std::string::npos);
        return at - out2.rfind('\n', at);
    };
    CHECK(col2("aa") == col2("bb"));
    CHECK(format_source(out2, opts) == out2);
}

TEST_CASE("formatter: a macro after a timing control starts its statement", "[formatter][macro]") {
    // `@ev`, `@ev.triggered`, `##1`, `` #`DLY `` stand where a statement
    // starts, so the macro after them is that statement and the next line a
    // new one; `end` and `join` keep their columns.
    const FormatOptions opts;
    for (const std::string input : {
             "module m;\n  initial begin\n    @ev `CHK(a)\n    x = 1;\n    ##1 `CHK(a)\n    x = 1;\n"
             "    @ev.triggered `CHK(a)\n    x = 1;\n    #`DLY `CHK(a)\n    x = 1;\n  end\nendmodule\n",
             "module m;\n  initial begin\n    @ev `CHK(a)\n  end\nendmodule\n",
             "module m;\n  initial begin\n    fork\n      @ev `CHK(a)\n    join\n  end\nendmodule\n",
             "module m;\n  initial begin\n    fork\n      forever\n        @src_q `CHK(a, b)\n    join_none\n"
             "  end\nendmodule\n",
         }) {
        CAPTURE(input);
        CHECK(format_source(input, opts) == input);
    }
}

TEST_CASE("formatter: a line break after an unknown macro stays wherever it is", "[formatter][macro]") {
    // One rule, wherever the macro is: the formatter does not know what the
    // macro expands to, so where the user ended its line stands.  The next
    // line continues the expression when it starts with an operator (under
    // its first operand), and starts a new item in the macro's column
    // otherwise.
    for (const int blank : {0, 1}) {
        FormatOptions opts;
        opts.blank_lines_between_items = blank;
        for (const std::string input : {
                 "module m(\n  input a,\n  (* y *) `CONN\n  .b(b)\n);\nendmodule\n",
                 "module m;\n  sub u(\n    .a(a),\n    `PORTS\n    .c(c)\n  );\nendmodule\n",
                 "module m;\n  assign y = `A\n             + b;\nendmodule\n",
                 "class c;\n  constraint k {\n    `A(f)\n    foreach (x[i]) {\n      `A(x[i])\n    }\n  }\nendclass\n",
                 "module m;\n  initial begin\n    `LOG(\"hi\")\n    if (a)\n      b = 1;\n  end\nendmodule\n",
             }) {
            CAPTURE(blank, input);
            CHECK(format_source(input, opts) == input);
        }
    }
}

TEST_CASE("formatter: a [format.macros] role overrides an unknown macro's line break", "[formatter][macro]") {
    FormatOptions opts;
    opts.macros.object_like_expr.push_back("T");
    opts.macros.function_like_expr.push_back("TF");
    opts.macros.statement_like.push_back("S");
    CHECK(format_source("class c;\n  `T\n  a;\n  `TF(8)\n  b;\n  `S int d;\nendclass\n", opts) ==
          "class c;\n  `T a;\n  `TF(8) b;\n  `S\n  int d;\nendclass\n");
    // An attribute after it is no argument list.
    CHECK(format_source("class c;\n  `S (* keep *) int d;\nendclass\n", opts) ==
          "class c;\n  `S\n  (* keep *) int d;\nendclass\n");
}

TEST_CASE("formatter: assignment operator spacing supports every mode", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    opts.spacing.assignment_operator_spacing = "none";
    CHECK(format_source("module top;\nassign a = b;\nalways_ff q <= d;\nendmodule\n", opts) ==
          "module top;\nassign a=b;\nalways_ff\n  q<=d;\nendmodule\n");

    opts.spacing.assignment_operator_spacing = "before";
    CHECK(format_source("module top;\nassign a = b;\nalways_ff q <= d;\nendmodule\n", opts) ==
          "module top;\nassign a =b;\nalways_ff\n  q <=d;\nendmodule\n");

    opts.spacing.assignment_operator_spacing = "after";
    CHECK(format_source("module top;\nassign a = b;\nalways_ff q <= d;\nendmodule\n", opts) ==
          "module top;\nassign a= b;\nalways_ff\n  q<= d;\nendmodule\n");

    opts.spacing.assignment_operator_spacing = "both";
    CHECK(format_source("module top;\nassign a=b;\nalways_ff q<=d;\nendmodule\n", opts) ==
          "module top;\nassign a = b;\nalways_ff\n  q <= d;\nendmodule\n");
}

TEST_CASE("formatter: binary operator spacing supports every mode", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    opts.spacing.binary_operator_spacing = "none";
    CHECK(format_source("module top;\nassign y = a + b * c == d;\nendmodule\n", opts) ==
          "module top;\nassign y = a+b*c==d;\nendmodule\n");

    opts.spacing.binary_operator_spacing = "before";
    CHECK(format_source("module top;\nassign y = a + b * c == d;\nendmodule\n", opts) ==
          "module top;\nassign y = a +b *c ==d;\nendmodule\n");

    opts.spacing.binary_operator_spacing = "after";
    CHECK(format_source("module top;\nassign y = a + b * c == d;\nendmodule\n", opts) ==
          "module top;\nassign y = a+ b* c== d;\nendmodule\n");

    opts.spacing.binary_operator_spacing = "both";
    CHECK(format_source("module top;\nassign y=a+b*c==d;\nendmodule\n", opts) ==
          "module top;\nassign y = a + b * c == d;\nendmodule\n");
}

TEST_CASE("formatter: dimension operator and range spacing modes combine independently", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.dimension_binary_operator_spacing = "both";
    opts.spacing.range_colon_spacing = "after";
    opts.spacing.indexed_part_select_spacing = "before";

    CHECK(format_source("module top;\nlogic [WIDTH-1:0] data;\nassign y = data[base+:WIDTH];\nendmodule\n", opts) ==
          "module top;\nlogic [WIDTH - 1: 0] data;\nassign y = data[base +:WIDTH];\nendmodule\n");

    opts.spacing.dimension_binary_operator_spacing = "after";
    opts.spacing.range_colon_spacing = "before";
    opts.spacing.indexed_part_select_spacing = "after";
    CHECK(format_source("module top;\nlogic [WIDTH-1:0] data;\nassign y = data[base+:WIDTH];\nendmodule\n", opts) ==
          "module top;\nlogic [WIDTH- 1 :0] data;\nassign y = data[base+: WIDTH];\nendmodule\n");
}

TEST_CASE("formatter: for semicolon spacing supports all documented modes", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    opts.spacing.semicolon_spacing = "none";
    CHECK(format_source("module top;\nfor (i = 0; i < N; i++) a = b;\nendmodule\n", opts) ==
          "module top;\nfor (i = 0;i < N;i++)\n  a = b;\nendmodule\n");

    opts.spacing.semicolon_spacing = "before";
    CHECK(format_source("module top;\nfor (i = 0; i < N; i++) a = b;\nendmodule\n", opts) ==
          "module top;\nfor (i = 0 ;i < N ;i++)\n  a = b;\nendmodule\n");

    opts.spacing.semicolon_spacing = "after";
    CHECK(format_source("module top;\nfor (i = 0;i < N;i++) a = b;\nendmodule\n", opts) ==
          "module top;\nfor (i = 0; i < N; i++)\n  a = b;\nendmodule\n");

    opts.spacing.semicolon_spacing = "both";
    CHECK(format_source("module top;\nfor (i = 0;i < N;i++) a = b;\nendmodule\n", opts) ==
          "module top;\nfor (i = 0 ; i < N ; i++)\n  a = b;\nendmodule\n");
}

TEST_CASE("formatter: procedural event control at spacing supports all modes", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    opts.spacing.procedural_event_control_at_spacing = "none";
    CHECK(format_source("module top;\nalways @ (posedge clk) q <= d;\nendmodule\n", opts) ==
          "module top;\nalways@(posedge clk)\n  q <= d;\nendmodule\n");

    opts.spacing.procedural_event_control_at_spacing = "after";
    CHECK(format_source("module top;\nalways@(posedge clk) q <= d;\nendmodule\n", opts) ==
          "module top;\nalways@ (posedge clk)\n  q <= d;\nendmodule\n");

    opts.spacing.procedural_event_control_at_spacing = "before";
    CHECK(format_source("module top;\nalways@(posedge clk) q <= d;\nendmodule\n", opts) ==
          "module top;\nalways @(posedge clk)\n  q <= d;\nendmodule\n");

    opts.spacing.procedural_event_control_at_spacing = "both";
    CHECK(format_source("module top;\nalways@(posedge clk) q <= d;\nendmodule\n", opts) ==
          "module top;\nalways @ (posedge clk)\n  q <= d;\nendmodule\n");
}

TEST_CASE("formatter: function call spacing options work without forced line breaks", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.function_call.break_policy = "never";
    opts.function_call.space_before_paren = true;
    opts.function_call.space_inside_paren = true;

    CHECK(format_source("module top;\ninitial begin\nresult = foo(a,b,c);\nobj.bar(x);\nend\nendmodule\n", opts) ==
          "module top;\ninitial begin\n  result = foo ( a, b, c );\n  obj.bar ( x );\nend\nendmodule\n");
}

TEST_CASE("formatter: constructor calls follow function_call.space_before_paren",
          "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents
    opts.indent_size = 4;
    opts.function_call.break_policy = "never";

    // `new` is its own token kind, not an identifier, so it needs explicit
    // handling to obey the same spacing option as any other call.
    const std::string source = "class c;\n"
                               "function new(string name);\n"
                               "super.new(name);\n"
                               "handle = new(\"h\", this);\n"
                               "endfunction\n"
                               "endclass\n";

    opts.function_call.space_before_paren = false;
    CHECK(format_source(source, opts) == "class c;\n"
                                         "    function new(string name);\n"
                                         "        super.new(name);\n"
                                         "        handle = new(\"h\", this);\n"
                                         "    endfunction\n"
                                         "endclass\n");

    // The constructor *declaration* keeps following the declaration option,
    // which is independent and still false here.
    opts.function_call.space_before_paren = true;
    CHECK(format_source(source, opts) == "class c;\n"
                                         "    function new(string name);\n"
                                         "        super.new (name);\n"
                                         "        handle = new (\"h\", this);\n"
                                         "    endfunction\n"
                                         "endclass\n");
}

TEST_CASE("formatter: function call auto policy breaks by line length only", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.function_call.break_policy = "auto";
    opts.function_call.layout = "block";
    opts.column_limit = 24;

    // Past the limit even after `(`: the search breaks at `=` too, which
    // takes the fewest columns past it (clang-format's cost).
    CHECK(format_source("module top;\ninitial result = very_long_function_name(alpha, beta);\nendmodule\n", opts) ==
          "module top;\ninitial\n    result =\n        very_long_function_name(\n            alpha,\n            beta\n        );\nendmodule\n");

    // A call that fits stays whole, however many arguments it has.
    opts.column_limit = 200;
    CHECK(format_source("module top;\ninitial result = short_name(a, b, c);\nendmodule\n", opts) ==
          "module top;\ninitial\n    result = short_name(a, b, c);\nendmodule\n");
}

TEST_CASE("formatter: function declaration block and hanging layouts", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1; // class body indents
    opts.indent_size = 4;
    opts.column_limit = 40;

    opts.function_declaration.layout = "block";
    CHECK(format_source("class c;\nfunction automatic int add(input int a, input int b, input int c);\nendfunction\nendclass\n", opts) ==
          "class c;\n    function automatic int add(\n        input int a,\n        input int b,\n        input int c\n    );\n    endfunction\nendclass\n");

    // Hanging runs past 40 (`input int c);` at 31): broken after the `(`,
    // the formals one per line at the ContinuationIndent (clang's Align).
    opts.function_declaration.layout = "hanging";
    CHECK(format_source("class c;\nfunction automatic int add(input int a, input int b, input int c);\nendfunction\nendclass\n", opts) ==
          "class c;\n    function automatic int add(\n        input int a,\n        input int b,\n        input int c);\n    endfunction\nendclass\n");
}

TEST_CASE("formatter: function declaration space_before_paren is independent from calls",
          "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.function_call.break_policy = "never";
    opts.function_call.space_before_paren = true;
    opts.column_limit = 24;

    const std::string source =
        "module top;\n"
        "task add_number(input int a, input int b, output int result);\n"
        "result=calc(a,b);\n"
        "endtask\n"
        "endmodule\n";

    opts.function_declaration.space_before_paren = false;
    CHECK(format_source(source, opts) ==
          "module top;\n"
          "task add_number(\n"
          "    input int a,\n"
          "    input int b,\n"
          "    output int result\n"
          ");\n"
          "    result =\n"
          "        calc (a, b);\n"
          "endtask\n"
          "endmodule\n");

    opts.function_declaration.space_before_paren = true;
    CHECK(format_source(source, opts) ==
          "module top;\n"
          "task add_number (\n"
          "    input int a,\n"
          "    input int b,\n"
          "    output int result\n"
          ");\n"
          "    result =\n"
          "        calc (a, b);\n"
          "endtask\n"
          "endmodule\n");
}

TEST_CASE("formatter: non-ANSI module ports can wrap by max line length", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.non_ansi_port_max_line_length_enabled = true;
    opts.module.non_ansi_port_max_line_length = 24;

    CHECK(format_source("module top(clk, rst_n, request_valid, request_ready, response_valid);\nendmodule\n", opts) ==
          "module top(\n"
          "    clk, rst_n,\n"
          "    request_valid,\n"
          "    request_ready,\n"
          "    response_valid\n"
          ");\n"
          "endmodule\n");
}


TEST_CASE("formatter: non-ANSI module port wrapping applies count and max length", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 2;
    opts.module.non_ansi_port_max_line_length_enabled = true;
    opts.module.non_ansi_port_max_line_length = 24;

    const std::string input =
        "module top(a, b, /* cfg */ cdefghij, `MACRO_PORT(foo), // macro port\n"
        "long_port_name, d, e); /* header done */\n"
        "endmodule\n";

    const std::string expected =
        "module top(\n"
        "    a, b,\n"
        "    /* cfg */ cdefghij,\n"
        "    `MACRO_PORT(foo), // macro port\n"
        "    long_port_name, d,\n"
        "    e\n"
        "); /* header done */\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(input, opts));
    CHECK(formatted == expected);
    CHECK(format_source(formatted, opts) == formatted);

    const std::string pp_input =
        "module top(a, b,\n"
        "`ifdef USE_EXTRA\n"
        "extra_long_port_name, // conditional port\n"
        "`else\n"
        "fallback,\n"
        "`endif\n"
        "d, e);\n"
        "endmodule\n";

    std::string pp_formatted;
    REQUIRE_NOTHROW(pp_formatted = format_source(pp_input, opts));
    CHECK(pp_formatted.find("`ifdef USE_EXTRA\n") != std::string::npos);
    CHECK(pp_formatted.find("extra_long_port_name, // conditional port\n") != std::string::npos);
    CHECK(pp_formatted.find("`else\n") != std::string::npos);
    CHECK(pp_formatted.find("fallback,\n") != std::string::npos);
    CHECK(pp_formatted.find("`endif\n") != std::string::npos);
    CHECK(format_source(pp_formatted, opts) == pp_formatted);
}

TEST_CASE("formatter: statement alignment strict versus adaptive", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.statement.align = true;
    opts.statement.lhs_min_width = 8;

    opts.statement.align_adaptive = false;
    CHECK(format_source("module top;\na = 1;\nlong_name = 2;\nendmodule\n", opts) ==
          "module top;\na         = 1;\nlong_name = 2;\nendmodule\n");

    opts.statement.align_adaptive = true;
    CHECK(format_source("module top;\na = 1;\nlong_name = 2;\nendmodule\n", opts) ==
          "module top;\na        = 1;\nlong_name = 2;\nendmodule\n");
}

TEST_CASE("formatter: declaration alignment disabled keeps compact declarations", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.port_declaration.align = false;
    opts.var_declaration.align = false;

    CHECK(format_source("module top(input logic [7:0] data, output logic valid);\nlogic [3:0] count;\nwire done;\nendmodule\n", opts) ==
          "module top(\n"
          "  input logic [7:0] data,\n"
          "  output logic valid\n"
          ");\n"
          "logic [3:0] count;\n"
          "wire done;\n"
          "endmodule\n");
}

TEST_CASE("formatter: instance alignment strict versus adaptive", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 8;
    opts.instance.instance_port_between_paren_width = 8;

    opts.instance.align_adaptive = false;
    CHECK(format_source("module top;\nchild u(.a(a), .long_port(long_signal), .z(z));\nendmodule\n", opts) ==
          "module top;\n"
          "child u (\n"
          "    .a         (a          ),\n"
          "    .long_port (long_signal),\n"
          "    .z         (z          )\n"
          ");\n"
          "endmodule\n");

    opts.instance.align_adaptive = true;
    CHECK(format_source("module top;\nchild u(.a(a), .long_port(long_signal), .z(z));\nendmodule\n", opts) ==
          "module top;\n"
          "child u (\n"
          "    .a      (a       ),\n"
          "    .long_port (long_signal),\n"
          "    .z      (z       )\n"
          ");\n"
          "endmodule\n");
}

TEST_CASE("formatter: memory_top regression statement assignment columns", "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.statement.align = true;
    opts.statement.align_adaptive = true;
    opts.statement.lhs_min_width = 10;
    opts.spacing.assignment_operator_spacing = "both";

    CHECK(format_source("module top;\nd = a+2;\ndaaa = a+2;\nvery_long_text = a+2;\nendmodule\n", opts) ==
          "module top;\n"
          "d          = a + 2;\n"
          "daaa       = a + 2;\n"
          "very_long_text = a + 2;\n"
          "endmodule\n");
    CHECK(format_source("module top;\nalways_comb begin\na <= 3;\nvery_long <= 3;\nend\nendmodule\n", opts).find(
              "  a          <= 3;\n  very_long  <= 3;\n") != std::string::npos);
    CHECK(format_source("module top;\nalways_comb begin\na2 <= 3; /* ttt*/\nend\nendmodule\n", opts).find(
              "  a2         <= 3; /* ttt*/\n") != std::string::npos);
    CHECK(format_source("module top;\nalways_comb begin\nif (add_number(.a(a), .b(b), .result(r)))\na = 3;\nend\nendmodule\n", opts).find(
              "    a          = 3;\n") != std::string::npos);
}

TEST_CASE("formatter: memory_top regression function-call wrapping boundaries", "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.function_call.layout = "block";

    const std::string macro_src =
        "`define print_bytes(ARR, STARTBYTE, NUMBYTES) \\\n"
        "  $write(ARR, STARTBYTE, NUMBYTES)\n"
        "module top;\n"
        "initial begin\n"
        "`print_bytes(data_out, 0, add_number(1, 2, 3))\n"
        "end\nendmodule\n";
    std::string macro_fmt = format_source(macro_src, opts);
    CHECK(macro_fmt.find("add_number(1, 2, 3)") != std::string::npos);

    // With no limit a call nested in another call stays whole.
    std::string nested_fmt = format_source(
        "module top;\ninitial begin\nadd_number(a, add_number(a, b, c), c);\nend\nendmodule\n", opts);
    CHECK(nested_fmt.find("add_number(a, add_number(a, b, c), c);") != std::string::npos);
    CHECK(format_source(nested_fmt, opts) == nested_fmt);

    std::string pp_fmt = format_source(
        "module top;\ninitial begin\nadd_number(\n`ifdef HI\n.a(a3),\n`endif\n.b(b), .result(result));\nend\nendmodule\n", opts);
    CHECK(pp_fmt.find("`ifdef HI") != std::string::npos);
    CHECK(pp_fmt.find("`endif") != std::string::npos);
    CHECK(pp_fmt.find(".a(a3),") != std::string::npos);

    std::string present_fmt = format_source(
        "module top;\ninitial begin\nadd_numbe(a, b, c);\nend\nendmodule\n", opts);
    CHECK(present_fmt.find("add_numbe(") != std::string::npos);
}

TEST_CASE("formatter: memory_top regression blank line before format off", "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.blank_lines_between_items = 1;
    const std::string src = "module top;\nforever begin\n#10;\nend\n\n// verilog_format: off\n  raw();\n// verilog_format: on\nendmodule\n";
    CHECK(format_source(src, opts).find("end\n\n// verilog_format: off\n") != std::string::npos);
}

TEST_CASE("formatter: memory_top regression covergroup spacing and bins", "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.procedural_event_control_at_spacing = "both";
    opts.spacing.space_inside_event_control_parens = true;
    opts.statement.align = true;
    opts.statement.align_adaptive = true;
    opts.statement.lhs_min_width = 10;
    const std::string src =
        "class c;\ncovergroup cg@(posedge sample_clk);\n"
        "op_cp: coverpoint op { bins idle = {2}; }\n"
        "burst_cp: coverpoint burst_len { bins long = {[5:8]}; }\n"
        "endgroup\nendclass\n";
    std::string fmt = format_source(src, opts);
    CHECK(fmt.find("covergroup cg @(posedge sample_clk);") != std::string::npos);
    CHECK(fmt.find("bins idle  = {2};") != std::string::npos);
    CHECK(fmt.find("bins long  = {[5:8]};") != std::string::npos);
}

TEST_CASE("formatter: memory_top regression inv ports and assigns", "[formatter][memory_top]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;
    opts.statement.align = true;
    opts.statement.align_adaptive = true;
    opts.statement.lhs_min_width = 10;
    const std::string src =
        "module inv;\ninput fifo_entry_t [3:0] i_a;\noutput fifo_entry_t [3:0] o_d;\nassign i_d = ~i_a;\nassign i_e = i_a;\nendmodule\n";
    std::string fmt = format_source(src, opts);
    CHECK(fmt.find("input     fifo_entry_t [3:0]     i_a") != std::string::npos);
    CHECK(fmt.find("assign i_d        = ~i_a;") != std::string::npos);
    CHECK(fmt.find("assign i_e        = i_a;") != std::string::npos);
}

TEST_CASE("formatter: packed port declarations reserve section 5 like scalar ones",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string src =
        "module top;\n"
        "input     logic                  i_clk                      ;\n"
        "input     wire       [5:0]       address                    ;\n"
        "input     wire       [WIDTH-1:0] i_data       [1:0]         ;\n"
        "output    wire       [WIDTH-1:0] o_data       [2:0]         ;\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "input     logic                  i_clk                      ;\n"
        "input     wire       [5:0]       address                    ;\n"
        "input     wire       [WIDTH-1:0] i_data       [1:0]         ;\n"
        "output    wire       [WIDTH-1:0] o_data       [2:0]         ;\n"
        "endmodule\n";

    const std::string result = format_source(src, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: ANSI port declarations reserve trailing dimensions for section 5",
          "[formatter][ports]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 10;
    opts.port_declaration.section2_min_width = 11;
    opts.port_declaration.section3_min_width = 12;
    opts.port_declaration.section4_min_width = 13;
    opts.port_declaration.section5_min_width = 14;

    const std::string input =
        "module memory_top(\n"
        "    input     packet_t [1:0]    i_clk        [1:0],\n"
        "    output    logic [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string expected =
        "module memory_top(\n"
        "    input     packet_t   [1:0]       i_clk        [1:0]         ,\n"
        "    output    logic      [1:0]       o_mul        [1:0]\n"
        ");\n";

    const std::string result = format_source(input, opts);
    INFO("formatted output:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == expected);
}

TEST_CASE("formatter: forever statement bodies wrap and align like other controls", "[formatter][options]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.statement.align = true;
    opts.statement.align_adaptive = true;
    opts.statement.lhs_min_width = 10;
    opts.spacing.assignment_operator_spacing = "both";

    // `forever begin ... end` is a normal procedural block: assignments in it
    // get the configured lhs_min_width.
    CHECK(format_source("module top;\nalways_comb begin\nforever begin\n#5 clk = ~clk;\na = b;\nend\nend\nendmodule\n", opts) ==
          "module top;\n"
          "always_comb begin\n"
          "    forever begin\n"
          "        #5 clk     = ~clk;\n"
          "        a          = b;\n"
          "    end\n"
          "end\n"
          "endmodule\n");

    // `if` / `for` / `while` / `repeat` / `forever` all use the
    // SystemVerilog `statement_or_null` body form.  Without begin/end, the
    // controlled statement is rendered on the next indentation level.  This
    // also applies when such a control statement is the body of `else`.
    CHECK(format_source("module top;\nalways_comb\nif (a == 3)\nb = 3;\nelse forever\n#5 clk = ~clk;\nendmodule\n", opts) ==
          "module top;\n"
          "always_comb\n"
          "    if (a == 3)\n"
          "        b          = 3;\n"
          "    else\n"
          "        forever\n"
          "            #5 clk     = ~clk;\n"
          "endmodule\n");
}

TEST_CASE("formatter: preserves EOF trailing endmodule comments", "[formatter][safe_mode]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src = "module top;\nendmodule  // top\n";
    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == "module top;\nendmodule // top\n");
}

TEST_CASE("formatter: preserves slang-split based literal chunks", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;

    const std::string src =
        "module top;\n"
        "assign a = 12'h7c4;\n"
        "assign b = 8'hff;\n"
        "assign c = 32'hdead_beef;\n"
        "assign d = 4'b10xz;\n"
        "assign e = 16'd1234;\n"
        "assign f = 'h7c4;\n"
        "assign g = 12'h7_c4;\n"
        "endmodule\n";

    CHECK(format_source(src, opts) ==
          "module top;\n"
          "assign a = 12'h7c4;\n"
          "assign b = 8'hff;\n"
          "assign c = 32'hdead_beef;\n"
          "assign d = 4'b10xz;\n"
          "assign e = 16'd1234;\n"
          "assign f = 'h7c4;\n"
          "assign g = 12'h7_c4;\n"
          "endmodule\n");
}

TEST_CASE("formatter: named generate block instantiation keeps pp conditionals", "[formatter]" ) {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.instance.align = true;
    opts.instance.align_adaptive = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 10;

    const std::string src =
        "module top;\n"
        "for (genvar i = 0; i < N; i++) begin : gen_pwm_if_conn\n"
        "pwm_if pwm_if(\n"
        "`ifdef GATE_LEVEL\n"
        ".clk(0),\n"
        ".rst_n(1),\n"
        "`else\n"
        ".clk(clk_aon),\n"
        ".rst_n(rst_n),\n"
        "`endif\n"
        ".start_cntr(clr_phase_cntr),\n"
        ".pwm(pwm)\n"
        ");\n"
        "end\n"
        "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted.find("pwm_if pwm_if (") != std::string::npos);
    CHECK(formatted.find("`ifdef GATE_LEVEL") != std::string::npos);
    CHECK(formatted.find("`else") != std::string::npos);
    CHECK(formatted.find("`endif") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: trailing line comments are hard line barriers", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.module.non_ansi_port_per_line_enabled = false;
    opts.module.non_ansi_port_max_line_length_enabled = true;
    opts.module.non_ansi_port_max_line_length = 120;

    const std::string src =
        "module top(\n"
        "input logic a, // a comment\n"
        "input logic b,\n"
        "input logic c\n"
        ");\n"
        "endmodule\n";

    std::string formatted = format_source(src, opts);
    CHECK(formatted.find("// a comment input") == std::string::npos);
    CHECK(formatted.find("// a comment\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: multiline define preserves following blank and line boundaries", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.blank_lines_between_items = 1;

    const std::string src =
        "`define FOO \\\n"
        "  foo();\n"
        "\n"
        "// describe BAR\n"
        "`define BAR \\\n"
        "  bar();\n"
        "`ifndef BAZ\n"
        "`define BAZ \\\n"
        "  baz();\n"
        "`endif\n";

    std::string formatted = format_source(src, opts);
    INFO("formatted once:\n" << formatted);
    CHECK(formatted.find("foo();\n\n// describe BAR\n`define BAR") != std::string::npos);
    CHECK(formatted.find("// describe BAR`define") == std::string::npos);
    CHECK(formatted.find("`ifndef BAZ\n`define BAZ") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: binary operator followed by unary operand keeps token separator", "[formatter][spacing]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.binary_operator_spacing = "none";

    const std::string src =
        "module top;\n"
        "assign dv = txn_active && &dp_rready[C_LAT:0];\n"
        "assign plus_test = a + +b;\n"
        "assign minus_test = a - -b;\n"
        "assign and_test = a & &b;\n"
        "assign or_test = a | |b;\n"
        "assign xnor_test = a ^ ~b;\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "assign dv = txn_active&& &dp_rready[C_LAT:0];\n"
        "assign plus_test = a+ +b;\n"
        "assign minus_test = a- -b;\n"
        "assign and_test = a& &b;\n"
        "assign or_test = a| |b;\n"
        "assign xnor_test = a^ ~b;\n"
        "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: array subscript with hierarchical ref not misidentified as var decl", "[formatter][align]") {
    FormatOptions opts = var_section_stress_options(true);

    const std::string src =
        "module top;\n"
        "always_comb begin\n"
        "arr[p.value] = 3;\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "always_comb begin\n"
        "    arr[p.value] = 3;\n"
        "end\n"
        "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: a member select after a subscript is a statement, not a declaration", "[formatter][align]") {
    // #237: `axil_in_ifs` read as the type, `[i]` as its packed dimension
    // and `awready` past the `.` as the declarator.
    FormatOptions opts;
    opts.var_declaration.align = true;
    const std::string stmts = "    axil_in_ifs[i].awready = s_axil_awready;\n"
                              "    a[i][j].b = c;\n"
                              "    a[i].b[j] = c;\n"
                              "    a[i].b.c = c;\n"
                              "    foo[3].bar = 1;\n";
    const std::string src = "module m;\n  always_comb begin\n" + stmts + "  end\n  assign x[i].y = z;\nendmodule\n";
    CHECK(format_source(src, opts) == src);

    // A modport type keeps aligning: its `.` comes right after the first
    // name.  So does a `.` in an initializer, past the `=`.
    opts.var_declaration.section1_min_width = 0;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;
    const std::string decls = "module m;\n  my_if.mp ifp;\n  logic [3:0] a;\n  int b = c.d;\nendmodule\n";
    const std::string aligned = "module m;\n"
                                "  my_if.mp       ifp      ;\n"
                                "  logic    [3:0] a        ;\n"
                                "  int            b   = c.d;\n"
                                "endmodule\n";
    CHECK(format_source(decls, opts) == aligned);
    CHECK(format_source(aligned, opts) == aligned);

    // A `.` before any subscript is no member select: a virtual interface's
    // modport, a parameterized one, a net delay named hierarchically.
    const std::string virt = "class c;\n"
                             "  virtual my_if.mp            vif ;\n"
                             "  int                         x   ;\n"
                             "  virtual my_if #(8).mp       vif2;\n"
                             "  logic                 [7:0] yy  ;\n"
                             "endclass\n";
    CHECK(format_source("class c;\n  virtual my_if.mp vif;\n  int x;\n  virtual my_if #(8).mp vif2;\n"
                        "  logic [7:0] yy;\nendclass\n",
                        opts) == virt);
    const std::string net = "module m;\n"
                            "  wire #top.d       w  ;\n"
                            "  logic       [3:0] abc;\n"
                            "endmodule\n";
    CHECK(format_source("module m;\n  wire #top.d w;\n  logic [3:0] abc;\nendmodule\n", opts) == net);
}

TEST_CASE("formatter: else if stays on same line", "[formatter][wrap]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.statement.wrap_end_else_clauses = true;

    const std::string src =
        "module top;\n"
        "always_comb begin\n"
        "if (0) begin\n"
        "a = 1;\n"
        "end else if (1) begin\n"
        "a = 2;\n"
        "end\n"
        "end\n"
        "endmodule\n";

    std::string result = format_source(src, opts);
    INFO("formatted:\n" << result);
    CHECK(result.find("else if") != std::string::npos);
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: else-if block body does not inherit stale else-body indent", "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.statement.wrap_end_else_clauses = true;

    // Regression for stale indentation in `else if (...) begin ... end`.
    //
    // Token-wise, SystemVerilog parses `else if` as an `else` whose body is a
    // nested `if` statement.  The formatter also has special handling for
    // non-block `else` bodies so that shapes like `else a = 1;` receive one
    // extra indent.  The bug was that this generic `else`-body indent also
    // wrapped the nested `if` in an `else if` chain.  When that nested `if`
    // opened its own `begin` block, the body received two active indentation
    // owners: the stale outer `else` body and the real nested `if` block.
    //
    // The intentionally over-indented input below used to keep `a = 3;` one
    // level too deep after formatting.  The expected output proves that the
    // nested `if` owns its own block indentation, while the outer `else` does
    // not add a second level for the entire chain.
    const std::string input =
        "module top;\n"
        "always_comb begin\n"
        "if (1) begin\n"
        "end\n"
        "else if (1) begin\n"
        "        a          = 3;\n"
        "    end\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "always_comb begin\n"
        "    if (1) begin\n"
        "    end\n"
        "    else if (1) begin\n"
        "        a = 3;\n"
        "    end\n"
        "end\n"
        "endmodule\n";

    const std::string result = format_source(input, opts);
    INFO("formatted:\n" << result);
    CHECK(result == expected);
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: named begin block keeps label on same line as begin", "[formatter][wrap]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string src =
        "module top;\n"
        "always begin : my_label\n"
        "foo = 3;\n"
        "end\n"
        "endmodule\n";

    std::string result = format_source(src, opts);
    INFO("formatted:\n" << result);
    CHECK(result.find("begin: my_label") != std::string::npos);
    CHECK(format_source(result, opts) == result);
}

TEST_CASE("formatter: array subscript with identifier index aligned with group", "[formatter][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;

    const std::string src =
        "module top;\n"
        "always_comb begin\n"
        "a = 3;\n"
        "b = 3;\n"
        "arr[3] = 3;\n"
        "arr[b] = 3;\n"
        "end\n"
        "endmodule\n";

    const std::string expected =
        "module top;\n"
        "always_comb begin\n"
        "    a          = 3;\n"
        "    b          = 3;\n"
        "    arr[3]     = 3;\n"
        "    arr[b]     = 3;\n"
        "end\n"
        "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: index bracket inside a for body keeps no space before the bracket",
          "[formatter]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    CHECK(format_source("module m;\n"
                        "always_comb begin\n"
                        "    for (int i = 0; i < 10; i++) begin\n"
                        "        o_data[i] = 1;\n"
                        "    end\n"
                        "end\n"
                        "endmodule\n",
                        opts) == "module m;\n"
                                 "always_comb begin\n"
                                 "    for (int i = 0; i < 10; i++) begin\n"
                                 "        o_data[i] = 1;\n"
                                 "    end\n"
                                 "end\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: escaped identifiers keep their terminating whitespace",
          "[formatter][escaped_identifier]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // An escaped identifier runs to the next whitespace character, so the space
    // that ends it is part of the name, not padding the formatter may drop.
    // Removing it glues the following token onto the identifier and changes the
    // token stream, which the safety net catches and reports as a whole-file
    // abort -- one escaped name anywhere left the entire file unformatted.
    const std::string src = "module m;\n"
                            "    logic \\data[0] ;\n"
                            "    assign o_q = \\data[0] ;\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == "module m;\n"
                       "logic \\data[0] ;\n"
                       "assign o_q = \\data[0] ;\n"
                       "endmodule\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: an escaped identifier does not block formatting the rest of the file",
          "[formatter][escaped_identifier]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // The surrounding file must still be formatted; the blast radius of one
    // escaped name was previously the whole buffer.
    const std::string src = "module m;\n"
                            "logic \\esc ;\n"
                            "always_comb begin\n"
                            "x=1;\n"
                            "end\n"
                            "endmodule\n";

    std::string formatted;
    REQUIRE_NOTHROW(formatted = format_source(src, opts));
    CHECK(formatted == "module m;\n"
                       "logic \\esc ;\n"
                       "always_comb begin\n"
                       "    x = 1;\n"
                       "end\n"
                       "endmodule\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: attribute instances are not reflowed as argument lists",
          "[formatter][attribute]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // slang has no `(*` / `*)` token, so the formatter sees a plain
    // OpenParenthesis and used to reflow it like a port or argument list.  The
    // result did not parse, and the token-stream safety net cannot catch it
    // because only the trivia moved.
    const std::string src = "module m;\n"
                            "(* async_reg = \"true\" *) logic r_meta;\n"
                            "endmodule\n";

    const std::string expected = "module m;\n"
                                 "(* async_reg = \"true\" *) logic r_meta;\n"
                                 "endmodule\n";

    CHECK(format_source(src, opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: every attribute instance form survives formatting",
          "[formatter][attribute]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string src =
        "module m;\n"
        "(* dont_touch = \"true\" *) logic r_meta;\n"
        "(* async_reg = \"true\", shreg_extract = \"no\" *) logic r_sync;\n"
        "(* ram_style = \"block\" *) logic [7:0] r_mem [0:255];\n"
        "(* keep *) logic r_q;\n"
        "endmodule\n";

    const std::string formatted = format_source(src, opts);

    // Each attribute keeps its delimiters adjacent and stays on one line with
    // the declaration it annotates.
    CHECK(formatted.find("(\n") == std::string::npos);
    CHECK(formatted.find("(* dont_touch = \"true\" *) logic r_meta;") != std::string::npos);
    CHECK(formatted.find("(* async_reg = \"true\", shreg_extract = \"no\" *) logic r_sync;") !=
          std::string::npos);
    // Only the attribute is asserted here; how the unpacked dimension spaces is
    // a separate, unrelated declaration-spacing option.
    CHECK(formatted.find("(* ram_style = \"block\" *) logic [7:0] r_mem") != std::string::npos);
    CHECK(formatted.find("(* keep *) logic r_q;") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: a parenthesis that only looks like an attribute is left alone",
          "[formatter][attribute]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // `(*` is one token in the LRM, so a space between the two characters is
    // not an attribute.  Multiplication inside parentheses must keep formatting
    // as an ordinary expression.
    const std::string src = "module m;\n"
                            "assign y = (a * b) * (c * d);\n"
                            "endmodule\n";

    CHECK(format_source(src, opts) == "module m;\n"
                                      "assign y = (a * b) * (c * d);\n"
                                      "endmodule\n");
}

TEST_CASE("formatter: a set-membership brace is an expression, not a block",
          "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // `{` is overloaded: it opens a constraint body, but it also opens a
    // concatenation, a set-membership list, an assignment pattern and a
    // streaming expression.  Only the first is a block, so only the first may
    // push its closing brace onto its own line.
    const std::string src = "class my_txn;\n"
                            "rand bit [7:0] data;\n"
                            "rand bit [3:0] len;\n"
                            "constraint c_len { len inside {[1:8]}; data != 8'hFF; }\n"
                            "endclass\n";

    const std::string formatted = format_source(src, opts);

    CHECK(formatted.find("len inside {[1:8]};") != std::string::npos);
    // The constraint body itself is still a block and still breaks.
    CHECK(formatted.find("constraint c_len {\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: an assignment pattern stays on one line", "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string src = "module m_pat;\n"
                            "s_t s = '{a: 1'b1, b: 4'hA};\n"
                            "logic [3:0] arr [4] = '{default: '0};\n"
                            "endmodule\n";

    const std::string formatted = format_source(src, opts);

    CHECK(formatted.find("\n};") == std::string::npos);
    CHECK(formatted.find("4'hA};") != std::string::npos);
    CHECK(formatted.find("'0};") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: a streaming operator stays on one line", "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    const std::string src = "module m_stream;\n"
                            "assign o_b = {<<8{i_a}};\n"
                            "endmodule\n";

    const std::string formatted = format_source(src, opts);

    CHECK(formatted.find("\n}") == std::string::npos);
    CHECK(formatted.find("i_a}};") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: a nested concatenation closes without a stray space",
          "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // The "space after }" rule belongs to a brace that closes a block, not to
    // an expression brace.
    CHECK(format_source("module m;\n"
                        "assign e = {f, {g, h}};\n"
                        "assign a = {{b, c}, d};\n"
                        "endmodule\n",
                        opts) == "module m;\n"
                                 "assign e = {f, {g, h}};\n"
                                 "assign a = {{b, c}, d};\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: a shift operator is not mistaken for a stream operator",
          "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.indent_size = 4;

    // `<<` only streams directly after `{`; everywhere else it is the binary
    // shift and keeps its spaces.
    CHECK(format_source("module m;\n"
                        "assign y = n << 2;\n"
                        "assign z = {a, b << 1};\n"
                        "endmodule\n",
                        opts) == "module m;\n"
                                 "assign y = n << 2;\n"
                                 "assign z = {a, b << 1};\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: an expression brace does not shift the lines after it",
          "[formatter][brace]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.indent_size = 2;

    // An expression brace opens no indent scope, so its closing brace must not
    // drop one either -- otherwise every following line of the file is dedented.
    CHECK(format_source("module m;\n"
                        "s_t s = '{a: 1'b1};\n"
                        "logic x;\n"
                        "logic y;\n"
                        "endmodule\n",
                        opts) == "module m;\n"
                                 "  s_t s = '{a: 1'b1};\n"
                                 "  logic x;\n"
                                 "  logic y;\n"
                                 "endmodule\n");
}

TEST_CASE("formatter: a port with no type leaves no blank for one", "[formatter][options]") {
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module a(input clk, input [15:0] data_i, input [5:0] syn_o, output [1:0] err_o);\n"
                              "endmodule\n";
    opts.port_declaration.align_adaptive = false;
    const std::string fixed = format_source(input, opts);
    INFO("fixed:\n" << fixed);
    CHECK(fixed.find("  input         clk") != std::string::npos);
    CHECK(fixed.find("  input  [15:0] data_i") != std::string::npos);
    CHECK(fixed.find("  input  [5:0]  syn_o") != std::string::npos);
    CHECK(fixed.find("  output [1:0]  err_o") != std::string::npos);
    CHECK(format_source(fixed, opts) == fixed);

    opts.port_declaration.align_adaptive = true;
    const std::string adaptive = format_source(input, opts);
    INFO("adaptive:\n" << adaptive);
    CHECK(adaptive.find("  input [15:0] data_i") != std::string::npos);
    CHECK(adaptive.find("  output [1:0] err_o") != std::string::npos);
    CHECK(format_source(adaptive, opts) == adaptive);
}

TEST_CASE("formatter: an ANSI port default value stands in the trailing section", "[formatter][options]") {
    FormatOptions opts;
    opts.port_declaration.align = true;
    const std::string input = "module m (\n"
                              "  input int a = DEF,\n"
                              "  input logic b = 1'bz,\n"
                              "  output logic y\n"
                              ");\n"
                              "endmodule\n";
    const std::string expected = "module m(\n"
                                 "  input       int                     a           = DEF       ,\n"
                                 "  input       logic                   b           = 1'bz      ,\n"
                                 "  output      logic                   y\n"
                                 ");\n"
                                 "endmodule\n";
    for (bool adaptive : {true, false}) {
        opts.port_declaration.align_adaptive = adaptive;
        const std::string formatted = format_source(input, opts);
        CHECK(formatted == expected);
        CHECK(format_source(formatted, opts) == formatted);
    }
}

TEST_CASE("formatter: a concatenation in an enum member value is not an enum body", "[formatter]") {
    FormatOptions opts;
    const std::string input = "typedef enum logic [3:0] {A = {2'b0, 2'b1}, B = {2{2'b10}}} e_t;\n";
    std::string formatted = format_source(input, opts);
    CHECK(formatted == "typedef enum logic [3:0] {\n"
                       "  A = {2'b0, 2'b1},\n"
                       "  B = {2{2'b10}}\n"
                       "} e_t;\n");
    CHECK(format_source(formatted, opts) == formatted);

    opts.enum_declaration.align = true;
    formatted = format_source(input, opts);
    CHECK(formatted == "typedef enum logic [3:0] {\n"
                       "  A = {2'b0, 2'b1},\n"
                       "  B = {2{2'b10}}\n"
                       "} e_t;\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: non-ANSI port rows obey both the count and the length", "[formatter][options]") {
    FormatOptions opts;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;
    opts.module.non_ansi_port_max_line_length_enabled = true;
    opts.module.non_ansi_port_max_line_length = 14;
    const std::string input = "module m (aaaa, bbbb, cccc, dddd);\nendmodule\n";
    CHECK(format_source(input, opts) == "module m(\n  aaaa, bbbb,\n  cccc, dddd\n);\nendmodule\n");

    // `  aaaa, bbbb, cccc,` is 19 columns: it fits a limit of 19, not 18.
    opts.module.non_ansi_port_per_line_enabled = false;
    opts.module.non_ansi_port_max_line_length = 19;
    CHECK(format_source(input, opts) == "module m(\n  aaaa, bbbb, cccc,\n  dddd\n);\nendmodule\n");
    opts.module.non_ansi_port_max_line_length = 18;
    CHECK(format_source(input, opts) == "module m(\n  aaaa, bbbb,\n  cccc, dddd\n);\nendmodule\n");
}

TEST_CASE("formatter: call wrapping counts the statement alignment padding", "[formatter][options]") {
    FormatOptions opts;
    opts.statement.align = true;
    opts.statement.lhs_min_width = 20;
    const std::string input = "module m;\n"
                              "  initial begin\n"
                              "    x = foo(aaaaaaaa, bbbbbbbbb);\n"
                              "  end\n"
                              "endmodule\n";
    // The aligned line is 52 columns wide, its `;` included.
    const std::string one_line = "    x                    = foo(aaaaaaaa, bbbbbbbbb);\n";
    opts.column_limit = 52;
    CHECK(format_source(input, opts).find(one_line) != std::string::npos);
    opts.column_limit = 51;
    const std::string formatted = format_source(input, opts);
    CHECK(formatted.find(one_line) == std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: a pattern initializer keeps the declaration delimiter column", "[formatter][options]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 1;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 1;
    opts.var_declaration.section4_min_width = 1;
    const std::string input = "module m;\nlogic a = 1;\nint arr [2] = '{1, 2};\nendmodule\n";
    for (const char* spacing : {"both", "none", "before", "after"}) {
        opts.spacing.assignment_operator_spacing = spacing;
        const std::string formatted = format_source(input, opts);
        std::istringstream lines(formatted);
        std::string line;
        std::vector<size_t> semis;
        while (std::getline(lines, line))
            if (line.find("logic") != std::string::npos || line.find("int") != std::string::npos)
                semis.push_back(line.find(';'));
        INFO(spacing << "\n" << formatted);
        REQUIRE(semis.size() == 2);
        CHECK(semis[0] == semis[1]);
        CHECK(format_source(formatted, opts) == formatted);
    }
    opts.spacing.assignment_operator_spacing = "none";
    CHECK(format_source(input, opts).find("arr [2]='{1, 2};") != std::string::npos);
}

TEST_CASE("formatter: several packed dimensions are one packed field", "[formatter][options]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.port_declaration.align = true;
    for (int* s : {&opts.var_declaration.section1_min_width, &opts.var_declaration.section2_min_width,
                   &opts.var_declaration.section3_min_width, &opts.var_declaration.section4_min_width,
                   &opts.port_declaration.section1_min_width, &opts.port_declaration.section2_min_width,
                   &opts.port_declaration.section3_min_width, &opts.port_declaration.section4_min_width})
        *s = 1;
    opts.var_declaration.align_adaptive = false;
    opts.port_declaration.align_adaptive = false;
    const std::string formatted = format_source("module m;\n"
                                                "logic [7:0] d;\n"
                                                "logic [3:0][7:0] q;\n"
                                                "endmodule\n"
                                                "module n (input logic [7:0] d, output logic [3:0][7:0] q);\n"
                                                "endmodule\n",
                                                opts);
    CHECK(formatted == "module m;\n"
                       "  logic [7:0]      d ;\n"
                       "  logic [3:0][7:0] q ;\n"
                       "endmodule\n"
                       "module n(\n"
                       "  input  logic [7:0]      d            ,\n"
                       "  output logic [3:0][7:0] q\n"
                       ");\n"
                       "endmodule\n");
    CHECK(format_source(formatted, opts) == formatted);

    // The field is measured as rendered, spaces inside the brackets included.
    opts.spacing.space_inside_dimension_brackets = true;
    const std::string spaced =
        format_source("module n (input logic clk, input logic [W-1:0] d);\nendmodule\n", opts);
    std::istringstream lines(spaced);
    std::string line;
    std::vector<size_t> names;
    while (std::getline(lines, line)) {
        if (line.find("clk") != std::string::npos) names.push_back(line.find("clk"));
        if (line.find(" d") != std::string::npos) names.push_back(line.find(" d") + 1);
    }
    INFO(spaced);
    REQUIRE(names.size() == 2);
    CHECK(names[0] == names[1]);
    CHECK(format_source(spaced, opts) == spaced);
}

TEST_CASE("formatter: instance connection columns follow tab_align", "[formatter][options]") {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.tab_align = true;
    opts.instance.align = true;
    const std::string formatted = format_source("module m;\nsub u (.clk(clk), .data_in(din));\nendmodule\n", opts);
    CHECK(formatted == "module m;\n"
                       "    sub u (\n"
                       "        .clk        (clk),\n"
                       "        .data_in    (din)\n"
                       "    );\n"
                       "endmodule\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: var section4_min_width 0 puts `;` after the widest value", "[formatter][options]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section4_min_width = 0;
    const std::string formatted =
        format_source("module m;\nlogic a;\nlogic [7:0] bbbbbb = 8;\nendmodule\n", opts);
    std::istringstream lines(formatted);
    std::string line, a_line, b_line;
    while (std::getline(lines, line)) {
        if (line.find(" a ") != std::string::npos) a_line = line;
        if (line.find("bbbbbb") != std::string::npos) b_line = line;
    }
    INFO(formatted);
    CHECK(a_line.find(';') == b_line.find(';'));
    CHECK(b_line.find("= 8;") != std::string::npos);
}

TEST_CASE("formatter: every outermost design unit follows default_indent_level_inside_outmost_block",
          "[formatter][options]") {
    const std::string input = "class c;\nint a;\nendclass\n"
                              "checker ck(input logic clk);\nlogic x;\nendchecker\n"
                              "primitive p(output o, input a);\ntable\n0 : 0;\nendtable\nendprimitive\n"
                              "config cfg;\ndesign work.top;\nendconfig\n"
                              "program pr;\nint z;\nendprogram\n"
                              "package pk;\nclass d;\nint b;\nendclass\ntypedef class e;\nendpackage\n";
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 0;
    std::string formatted = format_source(input, opts);
    CHECK(formatted == "class c;\nint a;\nendclass\n"
                       "checker ck(input logic clk);\nlogic x;\nendchecker\n"
                       "primitive p(output o, input a);\ntable\n  0 : 0;\nendtable\nendprimitive\n"
                       "config cfg;\ndesign work.top;\nendconfig\n"
                       "program pr;\nint z;\nendprogram\n"
                       "package pk;\nclass d;\n  int b;\nendclass\ntypedef class e;\nendpackage\n");
    CHECK(format_source(formatted, opts) == formatted);

    opts.default_indent_level_inside_outmost_block = 1;
    formatted = format_source(input, opts);
    CHECK(formatted == "class c;\n  int a;\nendclass\n"
                       "checker ck(input logic clk);\n  logic x;\nendchecker\n"
                       "primitive p(output o, input a);\n  table\n    0 : 0;\n  endtable\nendprimitive\n"
                       "config cfg;\n  design work.top;\nendconfig\n"
                       "program pr;\n  int z;\nendprogram\n"
                       "package pk;\n  class d;\n    int b;\n  endclass\n  typedef class e;\nendpackage\n");
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: instance.align decides the space before the instance paren", "[formatter][options]") {
    FormatOptions opts;
    const std::string input = "module t;\nm_fifo u_fifo (.clk(clk));\nendmodule\n";
    std::string formatted = format_source(input, opts);
    CHECK(formatted.find("m_fifo u_fifo(\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
    opts.instance.align = true;
    formatted = format_source(input, opts);
    CHECK(formatted.find("m_fifo u_fifo (\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: empty parens are not padded", "[formatter][options]") {
    const std::string input = "module t;\n"
                              "initial begin\nx = f(); obj = new(); t(); y = f(a);\nend\n"
                              "sub u();\n"
                              "endmodule\n"
                              "function int f();\nendfunction\n";
    FormatOptions opts;
    opts.spacing.space_inside_parens = true;
    std::string formatted = format_source(input, opts);
    INFO(formatted);
    CHECK(formatted.find("( )") == std::string::npos);
    CHECK(formatted.find("f( a )") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);

    opts.spacing.space_inside_parens = false;
    opts.function_call.space_inside_paren = true;
    formatted = format_source(input, opts);
    CHECK(formatted.find("( )") == std::string::npos);
    CHECK(formatted.find("f( a )") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: call wrapping counts the declaration alignment padding", "[formatter][options]") {
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 12;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 8;
    const std::string input = "module m;\nlogic x = foo(aaaaaaaa, bbbbbbbbb);\nendmodule\n";
    // The aligned line is 49 columns wide, its `;` included.
    const std::string one_line = "  logic       x       = foo(aaaaaaaa, bbbbbbbbb);\n";
    opts.column_limit = 49;
    CHECK(format_source(input, opts).find(one_line) != std::string::npos);
    opts.column_limit = 48;
    const std::string formatted = format_source(input, opts);
    CHECK(formatted.find(one_line) == std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: unpacked dimensions are measured as rendered", "[formatter][options]") {
    FormatOptions opts;
    opts.spacing.space_inside_dimension_brackets = true;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section5_min_width = 1;
    std::string formatted = format_source("module m (\n"
                                          "input logic a [3:0],\n"
                                          "input logic bb [15:0],\n"
                                          "output logic c\n"
                                          ");\nendmodule\n",
                                          opts);
    INFO(formatted);
    CHECK(formatted.find("a           [ 3:0 ] ,\n") != std::string::npos);
    CHECK(formatted.find("bb          [ 15:0 ],\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);

    formatted = format_source("module m (a, bb, c);\n"
                              "input logic a [3:0];\n"
                              "input logic bb [15:0];\n"
                              "output logic c;\n"
                              "endmodule\n",
                              opts);
    INFO(formatted);
    CHECK(formatted.find("a           [ 3:0 ] ;\n") != std::string::npos);
    CHECK(formatted.find("bb          [ 15:0 ];\n") != std::string::npos);
    CHECK(formatted.find("c                   ;\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

TEST_CASE("formatter: enum alignment measures values as rendered", "[formatter][options]") {
    FormatOptions opts;
    opts.enum_declaration.align = true;
    const std::string input = "typedef enum logic [3:0] {\nA = 4'd1,\nBB = 4'hf,\nC = 1\n} e_t;\n";
    const std::vector<std::pair<const char*, const char*>> cases = {
        {"both", "  A  = 4'd1,\n  BB = 4'hf,\n  C  = 1\n"},
        {"after", "  A = 4'd1,\n  BB= 4'hf,\n  C = 1\n"},
        {"before", "  A  =4'd1,\n  BB =4'hf,\n  C  =1\n"},
        {"none", "  A =4'd1,\n  BB=4'hf,\n  C =1\n"},
    };
    for (const auto& [spacing, body] : cases) {
        opts.spacing.assignment_operator_spacing = spacing;
        const std::string formatted = format_source(input, opts);
        INFO(spacing);
        CHECK(formatted == std::string("typedef enum logic [3:0] {\n") + body + "} e_t;\n");
        CHECK(format_source(formatted, opts) == formatted);
    }
}

TEST_CASE("formatter: modport alignment counts padded parens", "[formatter][options]") {
    FormatOptions opts;
    opts.spacing.space_inside_parens = true;
    opts.modport.align = true;
    const std::string formatted = format_source(
        "interface i;\nlogic a, bb;\nmodport mp (input a, output bb, import task f(input int x));\nendinterface\n", opts);
    INFO(formatted);
    // The comma column is the end of the widest signal, `task f( input int x )`.
    CHECK(formatted.find("    input  a                    ,\n") != std::string::npos);
    CHECK(formatted.find("    import task f( input int x )\n") != std::string::npos);
    CHECK(format_source(formatted, opts) == formatted);
}

// ── delimiter gap ──────────────────────────────────────────────────────────
// A `,` or `;` column starts right after the widest item: no extra blank.
// Minimum widths still pad, and a value column keeps its delimiters aligned.

static FormatOptions delim_opts() {
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    return opts;
}

TEST_CASE("formatter: enum comma column starts right after the widest name", "[formatter]") {
    auto opts = delim_opts();
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    const std::string src = "typedef enum {STATE_UDP_RX_HEADER,STATE_UDP_RX_DISCARD,"
                            "STATE_UDP_RX_PAYLOAD_HEADER,LAST} state_t;\n";

    opts.enum_declaration.align_adaptive = false;
    const std::string strict = "typedef enum {\n"
                               "    STATE_UDP_RX_HEADER        ,\n"
                               "    STATE_UDP_RX_DISCARD       ,\n"
                               "    STATE_UDP_RX_PAYLOAD_HEADER,\n"
                               "    LAST\n"
                               "} state_t;\n";
    CHECK(format_source(src, opts) == strict);
    CHECK(format_source(strict, opts) == strict);

    opts.enum_declaration.align_adaptive = true;
    CHECK(format_source(src, opts) == "typedef enum {\n"
                                      "    STATE_UDP_RX_HEADER,\n"
                                      "    STATE_UDP_RX_DISCARD,\n"
                                      "    STATE_UDP_RX_PAYLOAD_HEADER,\n"
                                      "    LAST\n"
                                      "} state_t;\n");

    opts.enum_declaration.enum_name_min_width = 8;
    CHECK(format_source("typedef enum {A,LONG_NAME,C} e_t;\n", opts) == "typedef enum {\n"
                                                                      "    A       ,\n"
                                                                      "    LONG_NAME,\n"
                                                                      "    C\n"
                                                                      "} e_t;\n");
}

TEST_CASE("formatter: enum commas stay aligned after a value column", "[formatter]") {
    auto opts = delim_opts();
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;

    CHECK(format_source("typedef enum {A,BBBB=1,C} e_t;\n", opts) == "typedef enum {\n"
                                                                   "    A       ,\n"
                                                                   "    BBBB = 1,\n"
                                                                   "    C\n"
                                                                   "} e_t;\n");
}

TEST_CASE("formatter: enum trailing comments follow the comma column", "[formatter]") {
    auto opts = delim_opts();
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;

    const std::string expected = "typedef enum {\n"
                                 "    A        , // first\n"
                                 "    LONG_NAME, // second\n"
                                 "    C          // third\n"
                                 "} e_t;\n";
    CHECK(format_source("typedef enum {\nA, // first\nLONG_NAME, // second\nC // third\n} e_t;\n",
                        opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: modport comma column starts right after the widest signal", "[formatter]") {
    auto opts = delim_opts();
    opts.modport.align = true;
    opts.modport.direction_min_width = 7;
    const std::string src = "interface i;\nmodport m(input a,output bbbb,input c);\nendinterface\n";

    CHECK(format_source(src, opts) == "interface i;\n"
                                      "modport m (\n"
                                      "    input  a   ,\n"
                                      "    output bbbb,\n"
                                      "    input  c\n"
                                      ");\n"
                                      "endinterface\n");
    opts.modport.align_adaptive = true;
    CHECK(format_source(src, opts) == "interface i;\n"
                                      "modport m (\n"
                                      "    input  a,\n"
                                      "    output bbbb,\n"
                                      "    input  c\n"
                                      ");\n"
                                      "endinterface\n");
}

TEST_CASE("formatter: ANSI port comma column has no gap beyond section5", "[formatter]") {
    auto opts = delim_opts();
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 1;
    opts.port_declaration.section2_min_width = 1;
    opts.port_declaration.section3_min_width = 1;
    opts.port_declaration.section4_min_width = 1;
    opts.port_declaration.section5_min_width = 1;

    const std::string expected = "module m(\n"
                                 "    input  logic  data_long_name ,\n"
                                 "    output logic  q              ,\n"
                                 "    input  logic  rst\n"
                                 ");\n"
                                 "endmodule\n";
    CHECK(format_source("module m(input logic data_long_name,output logic q,input logic rst);\nendmodule\n",
                        opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: ANSI port comma column starts right after the widest name", "[formatter]") {
    // section5_min_width = 0 is no minimum; it does not take the column away.
    auto opts = delim_opts();
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string src = "module m(input a, output bbb, input c [2], input dd // last\n);\nendmodule\n";
    opts.port_declaration.align_adaptive = false;
    const std::string fixed = format_source(src, opts);
    INFO(fixed);
    CHECK(fixed.find("input  a      ,\n") != std::string::npos);
    CHECK(fixed.find("output bbb    ,\n") != std::string::npos);
    CHECK(fixed.find("input  c   [2],\n") != std::string::npos);
    CHECK(fixed.find("input  dd       // last\n") != std::string::npos);
    CHECK(format_source(fixed, opts) == fixed);
    // A row that keeps its own widths has its comma attached.
    opts.port_declaration.align_adaptive = true;
    const std::string adaptive = format_source(src, opts);
    INFO(adaptive);
    CHECK(adaptive.find("input a,\n") != std::string::npos);
    CHECK(adaptive.find("output bbb,\n") != std::string::npos);
    CHECK(adaptive.find("input c [2],\n") != std::string::npos);
    CHECK(format_source(adaptive, opts) == adaptive);
}

TEST_CASE("formatter: non-ANSI port semicolon column starts right after the widest name",
          "[formatter]") {
    auto opts = delim_opts();
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string src = "module m(a,bb);\ninput [3:0] a;\ninput [3:0] bb;\nendmodule\n";

    const std::string out = format_source(src, opts);
    CHECK(out.find("a ;") != std::string::npos);
    CHECK(out.find("bb;") != std::string::npos);
    CHECK(format_source(out, opts) == out);

    opts.port_declaration.section5_min_width = 1;
    CHECK(format_source(src, opts).find("bb ;") != std::string::npos);
}

TEST_CASE("formatter: var semicolon column starts right after the widest name", "[formatter]") {
    auto opts = delim_opts();
    opts.var_declaration.align = true;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;

    for (int section1 : {0, 1}) {
        opts.var_declaration.section1_min_width = section1;
        opts.var_declaration.align_adaptive = false;
        CHECK(format_source("int a;\nint bbb;\nint c;\n", opts) == "int a  ;\nint bbb;\nint c  ;\n");
        opts.var_declaration.align_adaptive = true;
        CHECK(format_source("int a;\nint bbb;\nint c;\n", opts) == "int a;\nint bbb;\nint c;\n");
    }
}

TEST_CASE("formatter: var semicolons stay aligned after a value column", "[formatter]") {
    auto opts = delim_opts();
    opts.var_declaration.align = true;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;

    const std::string expected = "int a        ;\nint bbbb = 10;\n";
    CHECK(format_source("int a;\nint bbbb = 10;\n", opts) == expected);
    CHECK(format_source(expected, opts) == expected);
}

TEST_CASE("formatter: var declarator names stay together after their commas", "[formatter]") {
    auto opts = delim_opts();
    opts.var_declaration.align = true;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;

    for (bool adaptive : {false, true}) {
        for (int section1 : {0, 1}) {
            opts.var_declaration.align_adaptive = adaptive;
            opts.var_declaration.section1_min_width = section1;
            const std::string out = format_source("module m;\n"
                                                  "logic valid, ready;\n"
                                                  "logic [7:0] data;\n"
                                                  "endmodule\n",
                                                  opts);
            CHECK(out.find("valid, ready") != std::string::npos);
            CHECK(out.find(" ,") == std::string::npos);
            CHECK(format_source(out, opts) == out);
        }
    }
}

TEST_CASE("formatter: var section1_min_width = 0 means only no minimum width", "[formatter]") {
    auto opts = delim_opts();
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section2_min_width = 8;
    opts.var_declaration.section3_min_width = 8;
    opts.var_declaration.section4_min_width = 0;
    const std::string src = "logic [7:0] data = 1;\n"
                            "logic valid;\n"
                            "int [15:0] a_very_long_name_x = 0;\n"
                            "packet_t p;\n";
    opts.var_declaration.section1_min_width = 0;
    const std::string zero = format_source(src, opts);
    opts.var_declaration.section1_min_width = 1;
    CHECK(zero == format_source(src, opts));
}

TEST_CASE("formatter: the star of `@(*)` opens no attribute", "[formatter]") {
    const FormatOptions opts;
    const std::string body = "case (s)\n      1: x = 1;\n    endcase\n";
    for (const std::string list : {"always @(*)", "always_comb"}) {
        const auto out = format_source("module m;\n" + list +
                                           " (* full_case, parallel_case *) case (s)\n1: x = 1;\nendcase\n"
                                           "endmodule\n",
                                       opts);
        INFO(out);
        CHECK(out.find("    (* full_case, parallel_case *) " + body) != std::string::npos);
        CHECK(out.find("@ (") == std::string::npos);
        CHECK(format_source(out, opts) == out);
    }
    CHECK(format_source("module m;\nalways @(*) @(*) x = 1;\nendmodule\n", opts) ==
          "module m;\n  always @(*)\n    @(*) x = 1;\nendmodule\n");
}
