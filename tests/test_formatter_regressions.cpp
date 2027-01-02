// Regressions found by stress-formatting macro-heavy, UVM, Verilog-95,
// OpenTitan and CIRCT-style RTL.  Every case asserts the exact output and
// that formatting it again changes nothing; cases that once produced code
// slang rejects also parse the output.
#include "config.hpp"
#include "features/formatter.hpp"
#include "features/formatter_branches.hpp"
#include "features/formatter_lexer.hpp"
#include "scaling.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <regex>
#include <slang/diagnostics/DiagnosticEngine.h>
#include <slang/syntax/SyntaxTree.h>
#include <sstream>
#include <string>
#include <tuple>

namespace {

std::string format_stable(const std::string& input, const FormatOptions& opts = FormatOptions{}) {
    const std::string once = format_source(input, opts);
    const std::string twice = format_source(once, opts);
    INFO("first pass:\n" << once);
    CHECK(twice == once);
    return once;
}

bool parses_cleanly(const std::string& text) {
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    for (const auto& diag : tree->diagnostics()) {
        if (diag.isError())
            return false;
    }
    return true;
}

/// scaling::check() of format_source() over two files of the same size:
/// @p large holds one long statement (or list, or group) where @p small holds
/// several short ones.  A short file formatted several times is no match for a
/// long one: it stays in the cache, and the ratio was 1.3 on one CPU and 2.5
/// on another with nothing slower in the code.
void check_format_scales(const std::string& name, double limit, const std::string& small,
                         const std::string& large,
                         const FormatOptions& opts = FormatOptions{}) {
    const auto formatting = [&opts](const std::string& src) {
        return [&] { return scaling::cost([&] { REQUIRE(!format_source(src, opts).empty()); }); };
    };
    scaling::check(name, limit, 1, formatting(small), formatting(large));
}

FormatOptions indent4() {
    FormatOptions opts;
    opts.indent_size = 4;
    return opts;
}

} // namespace

TEST_CASE("formatter regression: wildcard digits stay inside their literal", "[formatter][regression]") {
    const std::string input = "module t(input logic [3:0] d, input logic c, output logic [3:0] y);\n"
                              "always_comb begin\n"
                              "casez (d)\n"
                              "4'b1???: y = 4'b1?0?;\n"
                              "4'b01?? : y = c ? a : b;\n"
                              "4'bz?x?: y = 8'h?F;\n"
                              "default: y = (d ==? 4'b1??0) ? 'b? : '0;\n"
                              "endcase\n"
                              "end\n"
                              "endmodule\n";
    const std::string out = format_stable(input, indent4());
    INFO("formatted:\n" << out);
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(out));
    CHECK(out.find("4'b1???: y = 4'b1?0?;") != std::string::npos);
    CHECK(out.find("4'b01??: y = c ? a : b;") != std::string::npos);
    CHECK(out.find("4'bz?x?: y = 8'h?F;") != std::string::npos);
    CHECK(out.find("(d ==? 4'b1??0) ? 'b? : '0;") != std::string::npos);
}

TEST_CASE("formatter regression: a conditional's colon after a number keeps its space", "[formatter][regression]") {
    const std::string input = "module t;\n"
                              "always_comb begin\n"
                              "case (s)\n"
                              "2'd0: y = c ? 4'd1 : 4'd2;\n"
                              "1 : y = c ? 1.5 : 2;\n"
                              "endcase\n"
                              "end\n"
                              "assign z = c ? 8'hff : 0;\n"
                              "endmodule\n";
    const std::string out = format_stable(input, indent4());
    CHECK(out == "module t;\n"
                 "    always_comb begin\n"
                 "        case (s)\n"
                 "            2'd0: y = c ? 4'd1 : 4'd2;\n"
                 "            1: y = c ? 1.5 : 2;\n"
                 "        endcase\n"
                 "    end\n"
                 "    assign z = c ? 8'hff : 0;\n"
                 "endmodule\n");
}

TEST_CASE("formatter regression: code after a multi-line block comment gets no phantom blank line", "[formatter][regression]") {
    const std::string input = "module t;\n"
                              "wire w = a; // trailing\n"
                              "/* block\n"
                              "   comment */ reg k;\n"
                              "/* another\n"
                              "   one */\n"
                              "reg j;\n"
                              "endmodule\n";
    const std::string out = format_stable(input, indent4());
    CHECK(out == "module t;\n"
                 "    wire w = a; // trailing\n"
                 // The comment's second line keeps its place under the
                 // first, which moved four columns (R-8).
                 "    /* block\n"
                 "       comment */\n"
                 "    reg k;\n"
                 "    /* another\n"
                 "       one */\n"
                 "    reg j;\n"
                 "endmodule\n");
}

TEST_CASE("formatter regression: semicolonless macro items each start a line", "[formatter][regression]") {
    // OpenTitan style, no [format.macros] entries.  These used to render as
    // one line ending in `always_comb begin`.
    const std::string input = "module m;\n"
                              "logic q;\n"
                              "`PRIM_FLOP_A(d, q, 0) `ASSERT_INIT(P_A, N > 0)\n"
                              "`ASSERT(C_A, q |=> d)\n"
                              "prim_x u_x (.a(q));\n"
                              "`ASSERT_KNOWN(K_A, q) logic z;\n"
                              "always_comb begin\n"
                              "z = 0;\n"
                              "end\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  logic q;\n"
                                  "  `PRIM_FLOP_A(d, q, 0)\n"
                                  "  `ASSERT_INIT(P_A, N > 0)\n"
                                  "  `ASSERT(C_A, q |=> d)\n"
                                  "  prim_x u_x(\n"
                                  "    .a(q)\n"
                                  "  );\n"
                                  "  `ASSERT_KNOWN(K_A, q)\n"
                                  "  logic z;\n"
                                  "  always_comb begin\n"
                                  "    z = 0;\n"
                                  "  end\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: a semicolonless macro statement ends its statement", "[formatter][regression]") {
    // The `else`, the statement after the `foreach` body and the case labels
    // after a macro item all used to be claimed by the macro's statement,
    // which then ran on to the next `;`.
    const std::string input = "module m;\n"
                              "initial begin\n"
                              "if (c) `NOP\n"
                              "else x = 0;\n"
                              "foreach (m[k]) `CHECK_EQ(a, 0)\n"
                              "y = 1;\n"
                              "`uvm_info(\"a\", \"b\", UVM_LOW)\n"
                              "foo = 1;\n"
                              "case (w)\n"
                              "2'd0: `NOP\n"
                              "2'd1: `CHECK(o == 0)\n"
                              "`MAX(1, 2) : o = 3;\n"
                              "ST_A: `CHECK(1)\n"
                              "default: ;\n"
                              "endcase\n"
                              "end\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  initial begin\n"
                                  "    if (c)\n"
                                  "      `NOP\n"
                                  "    else\n"
                                  "      x = 0;\n"
                                  "    foreach (m[k])\n"
                                  "      `CHECK_EQ(a, 0)\n"
                                  "    y = 1;\n"
                                  "    `uvm_info(\"a\", \"b\", UVM_LOW)\n"
                                  "    foo = 1;\n"
                                  "    case (w)\n"
                                  "      2'd0: `NOP\n"
                                  "      2'd1: `CHECK(o == 0)\n"
                                  "      `MAX(1, 2): o = 3;\n"
                                  "      ST_A: `CHECK(1)\n"
                                  "      default:;\n"
                                  "    endcase\n"
                                  "  end\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: macros that are part of a statement stay on its line", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "`T_DATA d0, d1;\n"
                              "`MY_ATTR logic a;\n"
                              "`MY_T(8) sig;\n"
                              "assign x = `A_ARGS(1, 2);\n"
                              "initial begin\n"
                              "`REG = 2;\n"
                              "`ARR[0] <= 3;\n"
                              "`FIELD(1).f = 4;\n"
                              "`LOG_INFO((\"x\"));\n"
                              "end\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  `T_DATA d0, d1;\n"
                                  "  `MY_ATTR logic a;\n"
                                  "  `MY_T(8) sig;\n"
                                  "  assign x = `A_ARGS(1, 2);\n"
                                  "  initial begin\n"
                                  "    `REG = 2;\n"
                                  "    `ARR[0] <= 3;\n"
                                  "    `FIELD(1).f = 4;\n"
                                  "    `LOG_INFO((\"x\"));\n"
                                  "  end\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: a macro configured as an expression never ends a statement", "[formatter][regression]") {
    FormatOptions opts;
    opts.macros.object_like_expr.push_back("PREFIX");
    opts.macros.function_like_expr.push_back("WRAP");
    const std::string input = "module m;\n"
                              "`WRAP(a) always_comb x = 0;\n"
                              "initial begin\n"
                              "`PREFIX x = 1;\n"
                              "end\n"
                              "endmodule\n";
    const std::string out = format_stable(input, opts);
    CHECK(out.find("`WRAP(a) always_comb") != std::string::npos);
    CHECK(out.find("`PREFIX x = 1;") != std::string::npos);
}

TEST_CASE("formatter regression: a multi-line define keeps its configured role", "[formatter][regression]") {
    // A macro whose `define spans lines is whitespace sensitive; that used to
    // skip role classification, so `declaration_like` had no effect.
    // A bare macro on `logic`'s line is a prefix unless configured otherwise, and
    // only a role can say a macro opens a block -- so both lines below are
    // decided by [format.macros] alone.
    FormatOptions opts;
    opts.macros.declaration_like.push_back("TAG");
    opts.macros.block_begin_like.push_back("BLK_BEGIN");
    opts.macros.block_end_like.push_back("BLK_END");
    const std::string input = "`define TAG \\\n"
                              "  logic tag_q;\n"
                              "`define BLK_BEGIN(n) \\\n"
                              "  begin : n\n"
                              "`define BLK_END \\\n"
                              "  end\n"
                              "module m;\n"
                              "`TAG logic z;\n"
                              "always_comb `BLK_BEGIN(b)\n"
                              "x = 0;\n"
                              "`BLK_END\n"
                              "endmodule\n";
    const std::string out = format_stable(input, opts);
    CHECK(out.find("module m;\n"
                   "  `TAG\n"
                   "  logic z;\n"
                   "  always_comb\n"
                   "    `BLK_BEGIN(b)\n"
                   "      x = 0;\n"
                   "    `BLK_END\n") != std::string::npos);
}

TEST_CASE("formatter regression: nested single-statement controls release every level", "[formatter][regression]") {
    const std::string input = "package k;\n"
                              "function automatic int f(input int x);\n"
                              "for (int i = 0; i < 4; i++) if (x[i]) return i;\n"
                              "for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) if (x[j]) y = 1; else y = 2;\n"
                              "return 0;\n"
                              "endfunction\n"
                              "endpackage\n"
                              "module after_pkg;\n"
                              "always if (a) if (b) x = 1;\n"
                              "initial forever #5 clk = ~clk;\n"
                              "logic z;\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "package k;\n"
                                  "  function automatic int f(input int x);\n"
                                  "    for (int i = 0; i < 4; i++)\n"
                                  "      if (x[i])\n"
                                  "        return i;\n"
                                  "    for (int i = 0; i < 4; i++)\n"
                                  "      for (int j = 0; j < 4; j++)\n"
                                  "        if (x[j])\n"
                                  "          y = 1;\n"
                                  "        else\n"
                                  "          y = 2;\n"
                                  "    return 0;\n"
                                  "  endfunction\n"
                                  "endpackage\n"
                                  "module after_pkg;\n"
                                  "  always\n"
                                  "    if (a)\n"
                                  "      if (b)\n"
                                  "        x = 1;\n"
                                  "  initial\n"
                                  "    forever\n"
                                  "      #5 clk = ~clk;\n"
                                  "  logic z;\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: a design unit cannot inherit a leaked level", "[formatter][regression]") {
    // Whatever goes wrong inside one unit, the next starts at column 0.
    const std::string input = "module a;\n"
                              "initial if (x) `NOP\n"
                              "endmodule\n"
                              "module b;\n"
                              "logic z;\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    CHECK(out.find("endmodule\nmodule b;\n  logic z;\nendmodule\n") != std::string::npos);
}

TEST_CASE("formatter regression: property, sequence and clocking references open no scope", "[formatter][regression]") {
    const std::string input = "interface i(input clk);\n"
                              "logic v, a, b;\n"
                              "clocking cb @(posedge clk); input v; output a, b; endclocking\n"
                              "default clocking cb;\n"
                              "modport m (input v, clocking cb);\n"
                              "a_x: assert property (@(posedge clk) a |-> b) else $error(\"x\");\n"
                              "c_y: cover sequence (@(posedge clk) a ##1 b);\n"
                              "property p; @(posedge clk) a |=> b; endproperty\n"
                              "sequence s; a ##1 b; endsequence\n"
                              "logic z;\n"
                              "endinterface\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(out.find("  clocking cb @(posedge clk);\n"
                   "    input v;\n"
                   "    output a, b;\n"
                   "  endclocking\n"
                   "  default clocking cb;\n"
                   "  modport m (") != std::string::npos);
    CHECK(out.find("\n  property p;\n    @(posedge clk) a |=> b;\n  endproperty\n") != std::string::npos);
    CHECK(out.find("\n  sequence s;\n") != std::string::npos);
    CHECK(out.find("\n  logic z;\nendinterface\n") != std::string::npos);
}

TEST_CASE("formatter regression: randcase and randsequence open their own scope", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "initial begin\n"
                              "randcase 1: a = 0;\n"
                              "3: a = 1;\n"
                              "endcase\n"
                              "randsequence (main)\n"
                              "main : first second;\n"
                              "first : { a = 1; };\n"
                              "second : { a = 2; };\n"
                              "endsequence\n"
                              "b = 1;\n"
                              "end\n"
                              "final begin b = 2; end\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(out.find("  initial begin\n"
                   "    randcase\n"
                   "      1: a = 0;\n"
                   "      3: a = 1;\n"
                   "    endcase\n"
                   "    randsequence (main)\n") != std::string::npos);
    CHECK(out.find("      main: first second;\n"
                   "      first: {\n"
                   "        a = 1;\n"
                   "      };\n") != std::string::npos);
    CHECK(out.find("\n    endsequence\n"
                   "    b = 1;\n"
                   "  end\n"
                   "  final begin\n") != std::string::npos);
}

TEST_CASE("formatter regression: a conditional directive inside a dimension ends with its operand", "[formatter][regression]") {
    const std::string input = "module m(\n"
                              "input clk,\n"
                              "`ifdef HAS_RESET\n"
                              "input rst_n,\n"
                              "`endif // HAS_RESET\n"
                              "output q\n"
                              ");\n"
                              "reg [`ifdef WIDE 63 `else 31 `endif :0] r;\n"
                              "always @* begin\n"
                              "case (r)\n"
                              "2'd1: q = r+1;\n"
                              "endcase\n"
                              "end\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(parses_cleanly(out));
    // A conditional directive has a line of its own at column 0, inside a
    // dimension too.
    CHECK(out.find("  reg [\n`ifdef WIDE\n") != std::string::npos);
    CHECK(out.find("\n`else\n") != std::string::npos);
    CHECK(out.find("\n`endif\n") != std::string::npos);
    CHECK(out.find(":0] r;\n"
                   "  always @* begin\n"
                   "    case (r)\n"
                   "      2'd1: q = r + 1;\n") != std::string::npos);
    CHECK(out.find("\n`ifdef HAS_RESET\n") != std::string::npos);
    CHECK(out.find("\n`endif // HAS_RESET\n") != std::string::npos);
}

TEST_CASE("formatter regression: what follows `endif continues the expression the `ifdef interrupted",
          "[formatter][regression]") {
    // `] = 0;` after a dimension's `` `endif `` is the rest of the
    // declaration, not a statement the statement aligner may pad.
    FormatOptions opts;
    opts.statement.align = true;
    const std::string decl = format_stable("module m;\n"
                                           "  logic [1:0] e [`ifdef A 2 `else 3 `endif] = 0;\n"
                                           "  assign q = 1;\n"
                                           "endmodule\n",
                                           opts);
    INFO("formatted:\n" << decl);
    CHECK(decl.find("`endif\n      ] = 0;\n  assign q = 1;\n") != std::string::npos);
    const std::string lhs = format_stable("module m;\n"
                                          "  always_comb begin\n"
                                          "    q[`ifdef A 3 `else 4 `endif] = 1;\n"
                                          "    rrrr = 2;\n"
                                          "  end\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << lhs);
    CHECK(lhs.find("`endif\n        ] = 1;\n    rrrr = 2;\n") != std::string::npos);
}

TEST_CASE("formatter regression: what follows `endif after a branch that closed its bracket starts fresh",
          "[formatter][regression]") {
    // `if (a ||` / `` `ifdef A `` / `b) begin` -- the branch closed the
    // header, so the block's first statement is no continuation of `||`.
    FormatOptions opts;
    opts.statement.align = true;
    const std::string block = format_stable("module m;\n"
                                            "  always_comb begin\n"
                                            "    if (a ||\n"
                                            "`ifdef A\n"
                                            "        b) begin\n"
                                            "`else\n"
                                            "        c) begin\n"
                                            "`endif\n"
                                            "      x = 1;\n"
                                            "      yy = 2;\n"
                                            "    end\n"
                                            "  end\n"
                                            "endmodule\n",
                                            opts);
    INFO("formatted:\n" << block);
    CHECK(block.find("`endif\n      x  = 1;\n      yy = 2;\n") != std::string::npos);
    const std::string event = format_stable("module m;\n"
                                            "  always_ff @(posedge clk or\n"
                                            "`ifdef ASYNC_HIGH\n"
                                            "              posedge rst)\n"
                                            "`else\n"
                                            "              negedge rst_n)\n"
                                            "`endif\n"
                                            "  begin\n"
                                            "    q <= d;\n"
                                            "  end\n"
                                            "endmodule\n");
    INFO("formatted:\n" << event);
    CHECK(event.find("`endif\n  begin\n    q <= d;\n  end\n") != std::string::npos);
    // `logic [7:0]` / `` `ifdef A `` / `a_q,` / `` `endif `` / `b_q;` -- the
    // `,` the branch ended on still continues the declaration.
    FormatOptions vopts;
    vopts.var_declaration.align = true;
    const std::string decl = format_stable("module m;\n"
                                           "  logic [7:0]\n"
                                           "`ifdef A\n"
                                           "    a_q,\n"
                                           "`endif\n"
                                           "    b_q;\n"
                                           "endmodule\n",
                                           vopts);
    INFO("formatted:\n" << decl);
    CHECK(decl.find("`endif\n      b_q;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a list holding only directives closes at its opener's indent",
          "[formatter][regression]") {
    // `f(` / `` `ifdef WIDE `` / `` `endif `` / `);` -- no item to indent, so
    // the `)` is no continuation of the `(`: it closes where the line that
    // opened the list starts.
    const std::string out = format_stable("function automatic int f(\n"
                                          "`ifdef WIDE\n"
                                          "`endif\n"
                                          ");\n"
                                          "  return 1;\n"
                                          "endfunction\n"
                                          "module t;\n"
                                          "  sub u (\n"
                                          "`ifdef X\n"
                                          "`endif\n"
                                          "  );\n"
                                          "  sub #(\n"
                                          "`ifdef X\n"
                                          "`endif\n"
                                          "  ) v ();\n"
                                          "endmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out.find("function automatic int f(\n`ifdef WIDE\n`endif\n);\n") != std::string::npos);
    CHECK(out.find("  sub u(\n`ifdef X\n`endif\n  );\n") != std::string::npos);
    CHECK(out.find("  sub #(\n`ifdef X\n`endif\n  ) v();\n") != std::string::npos);
    // Only a comment inside: the `)` still continues the expression.
    const std::string cmt = format_stable("module top;\n"
                                          "assign y = a + // c\n"
                                          "f( // e\n"
                                          ");\n"
                                          "endmodule\n");
    INFO("formatted:\n" << cmt);
    CHECK(cmt.find("  assign y = a + // c\n    f( // e\n    );\n") != std::string::npos);
}

TEST_CASE("formatter regression: an event list split by `ifdef keeps its branches and its block in step",
          "[formatter][regression]") {
    // Both branches stand after the `(` as the list's first edge, and the
    // `begin` after the `)` starts the block the `end` closes.
    const std::string out = format_stable("module m;\n"
                                          "always_ff @(posedge clk or\n"
                                          "`ifdef ASYNC_HIGH\n"
                                          "posedge rst)\n"
                                          "`else\n"
                                          "negedge rst_n)\n"
                                          "`endif\n"
                                          "begin\n"
                                          "q <= d;\n"
                                          "end\n"
                                          "endmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out == "module m;\n"
                 "  always_ff @(posedge clk or\n"
                 "`ifdef ASYNC_HIGH\n"
                 "              posedge rst)\n"
                 "`else\n"
                 "              negedge rst_n)\n"
                 "`endif\n"
                 "  begin\n"
                 "    q <= d;\n"
                 "  end\n"
                 "endmodule\n");
    const std::string comma = format_stable("module m;\n"
                                            "always @(posedge clk,\n"
                                            "`ifdef A\n"
                                            "posedge rst)\n"
                                            "`else\n"
                                            "negedge rst_n)\n"
                                            "`endif\n"
                                            "q2 <= d;\n"
                                            "endmodule\n");
    INFO("formatted:\n" << comma);
    CHECK(comma == "module m;\n"
                   "  always @(posedge clk,\n"
                   "`ifdef A\n"
                   "           posedge rst)\n"
                   "`else\n"
                   "           negedge rst_n)\n"
                   "`endif\n"
                   "    q2 <= d;\n"
                   "endmodule\n");
}

TEST_CASE("formatter regression: a port that spans lines is aligned on its first line only",
          "[formatter][regression]") {
    // Its first line's sections stand in the columns.  Padding its last line to
    // the name column measured the directives too, and ran past column_limit.
    FormatOptions opts;
    opts.port_declaration.align = true;
    const std::string out = format_stable("module m (\n"
                                          "  input logic [f(`ifdef A 1 `else 2 `endif, 3):0] a,\n"
                                          "  input logic [7:0] d,\n"
                                          "  output logic bb\n"
                                          ");\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << out);
    // `[f(` -- a directive among the call's arguments breaks it (block, from
    // `f`); the lines after the bracket's break take clang's +4.
    CHECK(out.find("  input       logic       [f(\n") != std::string::npos);
    CHECK(out.find("`endif\n                             , 3\n                           ):0] a,\n") != std::string::npos);
    // The other ports still align among themselves.
    CHECK(out.find("  input       logic       [7:0]       d                       ,\n"
                   "  output      logic                   bb\n") != std::string::npos);

    opts.column_limit = 40;
    const std::string limited = format_stable("module m (\n"
                                              "  input logic [`ifdef W 63 `else 31 `endif :0] a,\n"
                                              "  output logic b\n"
                                              ");\n"
                                              "endmodule\n",
                                              opts);
    INFO("formatted:\n" << limited);
    CHECK(limited.find("`endif\n      :0] a,\n") != std::string::npos);
}

TEST_CASE("formatter regression: the lines of a directive inside a list item take the item's indent",
          "[formatter][regression]") {
    // `.a(x[` / `` `ifdef A `` / `3` -- the branches and the `]` stay
    // inside `.a`, as they do when a comment breaks the bracket; `.a(`
    // stays whole, the lines inside its only item (clang-format breaks a
    // list for a break inside an item only before a later item).  They stand
    // 4 after the line's start, as clang-format has them for `aa(x[`.
    const std::string bracket = format_stable("module m;\n"
                                              "  sub u (.a(x[`ifdef A 3 `else 4 `endif]), .b(y));\n"
                                              "endmodule\n");
    INFO("formatted:\n" << bracket);
    CHECK(bracket.find("    .a(x[\n`ifdef A\n        3\n`else\n        4\n`endif\n        ]),\n"
                       "    .b(y)\n") != std::string::npos);
    const std::string paren = format_stable("module m;\n"
                                            "  sub u (.a(`ifdef A x `else y `endif), .b(y));\n"
                                            "endmodule\n");
    INFO("formatted:\n" << paren);
    CHECK(paren.find("    .a(\n`ifdef A\n      x\n`else\n      y\n`endif\n    ),\n    .b(y)\n") !=
          std::string::npos);
}

TEST_CASE("formatter regression: a case label starting with a brace is a label, not a block name", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "always_comb begin : blk\n"
                              "case (x)\n"
                              "{a, b}: y = 0;\n"
                              "{2'b0, 2'b11} : y <= c ? {a} : {b};\n"
                              "{a, b}, c: y = 1;\n"
                              "endcase\n"
                              "end : blk\n"
                              "endmodule : m\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  always_comb begin: blk\n"
                                  "    case (x)\n"
                                  "      {a, b}: y = 0;\n"
                                  "      {2'b0, 2'b11}: y <= c ? {a} : {b};\n"
                                  "      {a, b}, c: y = 1;\n"
                                  "    endcase\n"
                                  "  end: blk\n"
                                  "endmodule: m\n");
}

TEST_CASE("formatter regression: a fork keeps its label", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "initial begin\n"
                              "fork : watchdog\n"
                              "begin #100; $fatal(1, \"timeout\"); end\n"
                              "join_none : watchdog\n"
                              "fork a(); b(); join\n"
                              "disable fork;\n"
                              "end\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  initial begin\n"
                                  "    fork: watchdog\n"
                                  "      begin\n"
                                  "        #100;\n"
                                  "        $fatal(1, \"timeout\");\n"
                                  "      end\n"
                                  "    join_none: watchdog\n"
                                  "    fork\n"
                                  "      a();\n"
                                  "      b();\n"
                                  "    join\n"
                                  "    disable fork;\n"
                                  "  end\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: statement alignment leaves qualified declarations alone", "[formatter][regression]") {
    // `const int c = 1;` is a declaration like `int d = 1;`: its columns
    // belong to var_declaration.align.  statement.align padded it, and the
    // assignments after it were pushed out to its `=`.
    FormatOptions opts;
    opts.statement.align = true;
    const std::string out = format_stable("module m;\n"
                                          "const int c = 1;\n"
                                          "const int cc = 2;\n"
                                          "initial begin\n"
                                          "automatic int e = 1;\n"
                                          "automatic int ee = 2;\n"
                                          "static int s = 1;\n"
                                          "var logic v = 1;\n"
                                          "x = 1;\n"
                                          "yy = 2;\n"
                                          "end\n"
                                          "endmodule\n"
                                          "class k;\n"
                                          "rand int r = 1;\n"
                                          "local int lo = 2;\n"
                                          "function void f();\n"
                                          "local::x = 1;\n"
                                          "yy = 2;\n"
                                          "endfunction\n"
                                          "endclass\n",
                                          opts);
    INFO("formatted:\n" << out);
    CHECK(out.find("  rand int r = 1;\n  local int lo = 2;\n") != std::string::npos);
    CHECK(out.find("    local::x = 1;\n    yy       = 2;\n") != std::string::npos);
    CHECK(out.find("  const int c = 1;\n  const int cc = 2;\n") != std::string::npos);
    CHECK(out.find("    automatic int e = 1;\n    automatic int ee = 2;\n") != std::string::npos);
    CHECK(out.find("    static int s = 1;\n    var logic v = 1;\n") != std::string::npos);
    CHECK(out.find("    x  = 1;\n    yy = 2;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a comparing <= is no statement alignment column", "[formatter][regression]") {
    // A constraint's `size <= 8` compares.  SpacingPass spaced it as a
    // binary operator while statement.align measured it as an assignment,
    // so with different spacings for the two its `<=` overran its column.
    FormatOptions opts;
    opts.statement.align = true;
    opts.spacing.binary_operator_spacing = "before";
    opts.spacing.assignment_operator_spacing = "none";
    const std::string out = format_stable("class c;\n"
                                          "constraint k {\n"
                                          "if (op == 2) {\n"
                                          "size <= 8;\n"
                                          "}\n"
                                          "}\n"
                                          "endclass\n",
                                          opts);
    INFO("formatted:\n" << out);
    svfmt::TokenStream tokens =
        svfmt::TokenCollector("class c;\nconstraint k {\nif (op == 2) {\nsize <= 8;\n}\n}\nendclass\n", opts)
            .collect();
    svfmt::format_tokens(tokens, opts);
    for (const auto& t : tokens)
        if (t.lex.kind == slang::parsing::TokenKind::LessThanEquals)
            CHECK(t.mutable_.align.target_column < 0);
    CHECK(out.find("      size <=8;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a struct body inside a parameter list is laid out as a block",
          "[formatter][regression]") {
    // cva6 cva6.sv, common_cells ecc_decode.sv: `parameter type t = struct
    // packed {...}`.  The members' `;` sit inside the parameter list's
    // parentheses; they still end their lines, as in a typedef.
    const std::string out = format_stable("module m #(\n"
                                          "  parameter type pair_t = struct packed {\n"
                                          "    logic a;\n"
                                          "    logic [1:0] b;\n"
                                          "  }\n"
                                          ") ();\n"
                                          "endmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out.find("struct packed {\n    logic a;\n    logic [1:0] b;\n  }\n)") != std::string::npos);

    // cva6.sv: members with comments keep the body's indent, not the
    // parameter list's.
    const std::string commented = format_stable("module m #(\n"
                                                "  parameter type exc_t = struct packed {\n"
                                                "    logic [7:0] cause; // why\n"
                                                "    logic [7:0] tval; // what\n"
                                                "    // own line\n"
                                                "    logic valid;\n"
                                                "  },\n"
                                                "  parameter int W = 1\n"
                                                ") ();\n"
                                                "endmodule\n");
    INFO("formatted:\n" << commented);
    CHECK(commented.find("struct packed {\n"
                         "    logic [7:0] cause; // why\n"
                         "    logic [7:0] tval; // what\n"
                         "    // own line\n"
                         "    logic valid;\n"
                         "  },\n"
                         "  parameter int W = 1\n") != std::string::npos);

    // Hanging: a body before the last parameter breaks the list after its
    // `(`, as clang-format does with a lambda in a call.
    FormatOptions hanging;
    hanging.module.parameter_layout = "hanging";
    const std::string hung = format_stable("module m #(parameter type exc_t = struct packed {\n"
                                           "    logic [7:0] cause; // why\n"
                                           "    // own line\n"
                                           "    logic valid;\n"
                                           "  },\n"
                                           "  parameter int W = 1\n"
                                           ") ();\n"
                                           "endmodule\n",
                                           hanging);
    INFO("formatted:\n" << hung);
    CHECK(hung.find("module m #(\n"
                    "    parameter type exc_t = struct packed {\n"
                    "      logic [7:0] cause; // why\n"
                    "      // own line\n"
                    "      logic valid;\n"
                    "    },\n"
                    "    parameter int W = 1)") != std::string::npos);

    // A single parameter stays on the opener's line, its body one level in
    // from that line (clang-format's `foo([&] {`).
    const std::string single = format_stable("module m #(parameter type t = struct packed {\n"
                                             "    logic a; // c\n"
                                             "    logic b;\n"
                                             "  }\n"
                                             ") ();\n"
                                             "endmodule\n",
                                             hanging);
    INFO("formatted:\n" << single);
    CHECK(single.find("module m #(parameter type t = struct packed {\n"
                      "  logic a; // c\n"
                      "  logic b;\n"
                      "})();\n") != std::string::npos);

    // With no column limit the user's break after the `(` stays, as in a
    // list without a body.
    const std::string opened = format_stable("module m #(\n"
                                             "  parameter type t = struct packed {\n"
                                             "    logic a;\n"
                                             "  }\n"
                                             ") ();\n"
                                             "endmodule\n",
                                             hanging);
    INFO("formatted:\n" << opened);
    CHECK(opened.find("module m #(\n"
                      "    parameter type t = struct packed {\n"
                      "      logic a;\n"
                      "    })();\n") != std::string::npos);

    // Its members are declarations: var_declaration.align takes them, as in
    // a typedef.
    FormatOptions aligned;
    aligned.var_declaration.align = true;
    aligned.var_declaration.align_adaptive = false;
    aligned.var_declaration.section1_min_width = aligned.var_declaration.section2_min_width =
        aligned.var_declaration.section3_min_width = aligned.var_declaration.section4_min_width = 0;
    const std::string members = format_stable("module m #(\n"
                                              "  parameter type t = struct packed {\n"
                                              "    logic a;\n"
                                              "    logic [3:0] bb;\n"
                                              "  },\n"
                                              "  parameter int W = 1\n"
                                              ") ();\n"
                                              "  typedef struct packed {\n"
                                              "    logic a;\n"
                                              "    logic [3:0] bb;\n"
                                              "  } s_t;\n"
                                              "endmodule\n",
                                              aligned);
    INFO("formatted:\n" << members);
    const std::string body = "    logic       a ;\n    logic [3:0] bb;\n";
    CHECK(members.find("struct packed {\n" + body + "  },") != std::string::npos);
    CHECK(members.find("struct packed {\n" + body + "  } s_t;") != std::string::npos);

    // A function's formal holding a body is laid out the same way: the list
    // breaks, and the body goes one level in from its formal.
    const std::string formal = "function automatic void f(input struct packed { logic a; logic b; } x, int y);\n"
                               "endfunction\n";
    const std::string fblock = format_stable(formal);
    INFO("formatted:\n" << fblock);
    CHECK(fblock.find("function automatic void f(\n"
                      "  input struct packed {\n"
                      "    logic a;\n"
                      "    logic b;\n"
                      "  } x,\n"
                      "  int y\n"
                      ");\n") != std::string::npos);
    FormatOptions fhanging;
    fhanging.function_declaration.layout = "hanging";
    const std::string fhung = format_stable(formal, fhanging);
    INFO("formatted:\n" << fhung);
    CHECK(fhung.find("function automatic void f(\n"
                     "    input struct packed {\n"
                     "      logic a;\n"
                     "      logic b;\n"
                     "    } x,\n"
                     "    int y);\n") != std::string::npos);

    // A macro last in the body (no `;` of its own) still leaves the `}` its
    // own line, as in a typedef.
    const std::string macro_last = format_stable("function void f(input struct packed { logic a; `FIELD(b) } x);\n"
                                                 "endfunction\n"
                                                 "module m #(parameter type t = struct packed { logic a; `FIELD(b) }) ();\n"
                                                 "endmodule\n");
    INFO("formatted:\n" << macro_last);
    CHECK(macro_last.find("    logic a;\n    `FIELD(b)\n  } x\n);\n") != std::string::npos);
    CHECK(macro_last.find("    logic a;\n    `FIELD(b)\n  }\n)();\n") != std::string::npos);

    // A `struct` in a macro's arguments opens no body after the call: the
    // concatenation stays whole.  (The call ending its line is the macro
    // statement heuristic, [format.macros].)
    CHECK(format_stable("module m;\n  `FOO(struct) z = {a, b};\nendmodule\n") ==
          "module m;\n  `FOO(struct)\n  z = {a, b};\nendmodule\n");

    // A call in a member's initializer breaks at the limit as it does in a
    // typedef: the parameter list around the body is not its argument list.
    FormatOptions limited;
    limited.column_limit = 50;
    const std::string init = format_stable("module m #(\n"
                                           "  parameter type t = struct {\n"
                                           "    int a = f(FIRST_LONG_CONSTANT, SECOND_LONG_CONSTANT, THIRD);\n"
                                           "  }\n"
                                           ") ();\n"
                                           "endmodule\n",
                                           limited);
    INFO("formatted:\n" << init);
    CHECK(init.find("    int a = f(\n"
                    "              FIRST_LONG_CONSTANT,\n"
                    "              SECOND_LONG_CONSTANT,\n"
                    "              THIRD\n"
                    "            );\n"
                    "  }\n") != std::string::npos);
}

TEST_CASE("formatter regression: port alignment leaves a struct-typed port's body alone",
          "[formatter][regression]") {
    // `input struct packed {...} p,` -- the body's members are declarations,
    // not ports: port alignment padded them into its sections.  The port that
    // holds the body is left as written; the ports around it still align.
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width =
        opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width =
            opts.port_declaration.section5_min_width = 0;
    const std::string out = format_stable("module m (\n"
                                          "  input struct packed {\n"
                                          "    logic [3:0] a;\n"
                                          "    logic b;\n"
                                          "  } p,\n"
                                          "  input logic [7:0] data_i,\n"
                                          "  output logic valid_o\n"
                                          ");\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << out);
    CHECK(out.find("  input struct packed {\n"
                   "    logic [3:0] a;\n"
                   "    logic b;\n"
                   "  } p,\n") != std::string::npos);
    CHECK(out.find("  input  logic [7:0] data_i ,\n"
                   "  output logic       valid_o\n") != std::string::npos);
}

TEST_CASE("formatter regression: a stream's operand braces follow its slice size", "[formatter][regression]") {
    // `{<<8{x}}` prints no space before the operand's `{`; neither does a
    // slice size of any other shape: parenthesized, a type, a scoped name.
    const std::string out = format_stable("module m;\n"
                                          "assign a = {<<8 {x}};\n"
                                          "assign b = {<<(W+1) {x}};\n"
                                          "assign c = {>>byte {x, y}};\n"
                                          "assign d = {<<p::N {x}};\n"
                                          "assign e = {<<{x}};\n"
                                          "assign f = {<<W[1] {x}};\n"
                                          "endmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out.find("assign a = {<<8{x}};") != std::string::npos);
    CHECK(out.find("assign b = {<<(W + 1){x}};") != std::string::npos);
    CHECK(out.find("assign c = {>>byte{x, y}};") != std::string::npos);
    CHECK(out.find("assign d = {<<p::N{x}};") != std::string::npos);
    CHECK(out.find("assign e = {<<{x}};") != std::string::npos);
    CHECK(out.find("assign f = {<<W[1]{x}};") != std::string::npos);
}

TEST_CASE("formatter regression: a replication count may be any expression", "[formatter][regression]") {
    // cva6: `{{CVA6Cfg.XLEN - 32 {r[31]}}, r}`.  The multiplier binds to its
    // braces whatever it is -- an operator, a member select, a call, a
    // concatenation -- as it does for `{4{a}}`; a `:` value in an assignment pattern is not one.
    const std::string out = format_stable("module m;\n"
                                          "assign a = {{W-1{1'b0}}, b};\n"
                                          "assign c = {{CFG.XLEN - 32 {r[31]}}, r};\n"
                                          "assign d = {N + 1 {x}};\n"
                                          "assign e = {{W - $clog2(W) {1'b0}}, z};\n"
                                          "assign f = {p::N[1] {x}};\n"
                                          "assign g = '{a: {x}, default: {y}};\n"
                                          "assign h = {{CFG.W} {1'b0}};\n"
                                          "assign i = {<<8 {x}};\n"
                                          "assign j = {c ? {x} : {y}};\n"
                                          "assign k = {p == {q, r}, s};\n"
                                          "assign l = {e & {f, g}};\n"
                                          "assign n = {~{i, j}};\n"
                                          "assign o = '{w + {z}, 1};\n"
                                          "endmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out.find("assign a = {{W - 1{1'b0}}, b};") != std::string::npos);
    CHECK(out.find("assign c = {{CFG.XLEN - 32{r[31]}}, r};") != std::string::npos);
    CHECK(out.find("assign d = {N + 1{x}};") != std::string::npos);
    CHECK(out.find("assign e = {{W - $clog2(W){1'b0}}, z};") != std::string::npos);
    CHECK(out.find("assign f = {p::N[1]{x}};") != std::string::npos);
    CHECK(out.find("assign g = '{a: {x}, default: {y}};") != std::string::npos);
    CHECK(out.find("assign h = {{CFG.W}{1'b0}};") != std::string::npos);
    CHECK(out.find("assign i = {<<8{x}};") != std::string::npos);
    // A multiplier ends in an operand: a brace after an operator is an operand.
    CHECK(out.find("assign j = {c ? {x} : {y}};") != std::string::npos);
    CHECK(out.find("assign k = {p == {q, r}, s};") != std::string::npos);
    CHECK(out.find("assign l = {e & {f, g}};") != std::string::npos);
    CHECK(out.find("assign n = {~{i, j}};") != std::string::npos);
    CHECK(out.find("assign o = '{w + {z}, 1};") != std::string::npos);
}

TEST_CASE("formatter regression: indexes inside concatenations and calls stay closed up", "[formatter][regression]") {
    const std::string input = "module m(input logic a [4], input logic [1:0] b);\n"
                              "localparam int N = 2;\n"
                              "wire [7:0] w = {4{a[0], b[0]}};\n"
                              "wire [7:0] x = {(N){b}, {2'd2{a[1]}}};\n"
                              "logic [7:0] mem [4];\n"
                              "my_t arr [2];\n"
                              "assign req = '{id: 0, addr: {mem[1], 24'h0}};\n"
                              "initial `CHECK_EQ(mem[1], 0)\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(out.find("wire [7:0] w = {4{a[0], b[0]}};") != std::string::npos);
    CHECK(out.find("wire [7:0] x = {(N){b}, {2'd2{a[1]}}};") != std::string::npos);
    CHECK(out.find("logic [7:0] mem [4];") != std::string::npos);
    CHECK(out.find("my_t arr [2];") != std::string::npos);
    CHECK(out.find("{mem[1], 24'h0}") != std::string::npos);
    CHECK(out.find("`CHECK_EQ(mem[1], 0)") != std::string::npos);
    // An ANSI port's unpacked dimension is still a declaration dimension.
    CHECK(std::regex_search(out, std::regex("input +logic +a +\\[4\\] *,")));
}

TEST_CASE("formatter regression: only an identifier names an instance", "[formatter][regression]") {
    FormatOptions opts;
    opts.macros.object_like_expr.push_back("PREFIX");
    const std::string input = "module m;\n"
                              "`T_DATA `CAT(d, 2);\n"
                              "`MOD_NAME u_c (.a(b));\n"
                              "initial begin\n"
                              "`PREFIX $display(\"x\");\n"
                              "end\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == "module m;\n"
                                        "  `T_DATA `CAT(d, 2);\n"
                                        "  `MOD_NAME u_c(\n"
                                        "    .a(b)\n"
                                        "  );\n"
                                        "  initial begin\n"
                                        "    `PREFIX $display(\"x\");\n"
                                        "  end\n"
                                        "endmodule\n");
}

TEST_CASE("formatter regression: statement alignment measures case labels as rendered", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "always_comb begin\n"
                              "case (s)\n"
                              "4'h1: y = 5;\n"
                              "4'h12: yy = 6;\n"
                              "default: y_long = 7;\n"
                              "endcase\n"
                              "end\n"
                              "endmodule\n";
    FormatOptions opts;
    opts.statement.align = true;
    opts.statement.lhs_min_width = 0;

    SECTION("shared column") {
        opts.statement.align_adaptive = false;
        CHECK(format_stable(input, opts).find("      4'h1: y         = 5;\n"
                                              "      4'h12: yy       = 6;\n"
                                              "      default: y_long = 7;\n") != std::string::npos);
    }
    SECTION("adaptive") {
        opts.statement.align_adaptive = true;
        CHECK(format_stable(input, opts).find("      4'h1: y = 5;\n"
                                              "      4'h12: yy = 6;\n"
                                              "      default: y_long = 7;\n") != std::string::npos);
    }

    SECTION("a label that compares") {
        opts.statement.align_adaptive = false;
        CHECK(format_stable("module m;\nalways_comb case (1)\na <= b: y = 1;\nc: yy = 2;\nendcase\nendmodule\n", opts)
                  .find("      a <= b: y = 1;\n"
                        "      c: yy     = 2;\n") != std::string::npos);
    }
}

TEST_CASE("formatter regression: every declarator's dimension is spaced alike", "[formatter][regression]") {
    // pulp axi tb_axi_xbar.sv: whatever its type, and over how many lines.
    const std::string body = "  logic a [4];\n"
                             "  virtual my_if #(1) b [4];\n"
                             "  virtual my_if #(1).mp c [4];\n"
                             "  virtual my_if #(\n"
                             "    .W(1)\n"
                             "  ) d [4];\n"
                             "endmodule\n";
    const std::string out = format_stable("module m;\n" + body);
    INFO("formatted:\n" << out);
    for (const char* declarator : {"a [4];", "b [4];", "c [4];", "d [4];"})
        CHECK(out.find(declarator) != std::string::npos);
}

TEST_CASE("formatter regression: a delay after a semicolon starts its own line", "[formatter][regression]") {
    const std::string input = "module d;\n"
                              "initial begin\n"
                              "@(posedge clk); #1 a = 1;\n"
                              "b = 2; #2;\n"
                              "`DISPLAY(\"s\"); #1 `DISPLAY(\"t\");\n"
                              "end\n"
                              "endmodule\n"
                              "module e import p::*; #(parameter int W = 1) (input logic c);\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module d;\n"
                                  "  initial begin\n"
                                  "    @(posedge clk);\n"
                                  "    #1 a = 1;\n"
                                  "    b = 2;\n"
                                  "    #2;\n"
                                  "    `DISPLAY(\"s\");\n"
                                  "    #1 `DISPLAY(\"t\");\n"
                                  "  end\n"
                                  "endmodule\n"
                                  "module e\n"
                                  "  import p::*;\n"
                                  "#(\n"
                                  "  parameter int W = 1\n"
                                  ")(\n"
                                  "  input logic c\n"
                                  ");\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: a name after a port declaration stays on its line", "[formatter][regression]") {
    FormatOptions opts;
    opts.port_declaration.align = false;
    const std::string input = "module m (input wire clk, input wire [7:0] a, b, // two\n"
                              " input c, d = 1'b0, output logic y);\n"
                              "endmodule\n"
                              "interface i;\n"
                              "logic valid, data, ready;\n"
                              "modport mst (output valid, data, input ready);\n"
                              "endinterface\n"
                              "module n (a, b, c);\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == "module m(\n"
                                        "  input wire clk,\n"
                                        "  input wire [7:0] a, b, // two\n"
                                        "  input c, d = 1'b0,\n"
                                        "  output logic y\n"
                                        ");\n"
                                        "endmodule\n"
                                        "interface i;\n"
                                        "  logic valid, data, ready;\n"
                                        "  modport mst (\n"
                                        "    output valid, data,\n"
                                        "    input ready\n"
                                        "  );\n"
                                        "endinterface\n"
                                        "module n(\n"
                                        "  a,\n"
                                        "  b,\n"
                                        "  c\n"
                                        ");\n"
                                        "endmodule\n");
}

TEST_CASE("formatter regression: each ifdef branch of a port list is its own item", "[formatter][regression]") {
    const std::string input = "module b (\n"
                              "`ifdef WIDE\n"
                              "output [63:0] q\n"
                              "`else\n"
                              "output [31:0] q\n"
                              "`endif\n"
                              ");\n"
                              "endmodule\n";
    FormatOptions opts;
    opts.port_declaration.align = false;
    CHECK(format_stable(input, opts) == "module b(\n"
                                        "`ifdef WIDE\n"
                                        "  output [63:0] q\n"
                                        "`else\n"
                                        "  output [31:0] q\n"
                                        "`endif\n"
                                        ");\n"
                                        "endmodule\n");

    // Aligned, both branches put `q` in the same column.
    FormatOptions align_on;
    align_on.port_declaration.align = true;
    const std::string aligned = format_stable(input, align_on);
    const size_t first = aligned.find("[63:0]");
    const size_t second = aligned.find("[31:0]");
    REQUIRE(first != std::string::npos);
    REQUIRE(second != std::string::npos);
    const size_t first_line = aligned.rfind('\n', first);
    const size_t second_line = aligned.rfind('\n', second);
    CHECK(aligned.find('q', first) - first_line == aligned.find('q', second) - second_line);
    CHECK(aligned.find("\n`else\n") != std::string::npos);
}

TEST_CASE("formatter regression: generate and case-inside headers end where they end", "[formatter][regression]") {
    const std::string input = "module g #(parameter P = 1);\n"
                              "generate case (P)\n"
                              "0: begin : a\n"
                              "logic x;\n"
                              "end\n"
                              "default: begin : b\n"
                              "logic y;\n"
                              "end\n"
                              "endcase endgenerate\n"
                              "always_comb begin\n"
                              "priority case (s) inside\n"
                              "[0:1]: y = 0;\n"
                              "default: y = 1;\n"
                              "endcase\n"
                              "end\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(out.find("  generate\n"
                   "    case (P)\n"
                   "      0: begin: a\n"
                   "        logic x;\n"
                   "      end\n") != std::string::npos);
    CHECK(out.find("    endcase\n"
                   "  endgenerate\n") != std::string::npos);
    CHECK(out.find("    priority case (s) inside\n"
                   "      [0:1]: y = 0;\n"
                   "      default: y = 1;\n") != std::string::npos);
}

TEST_CASE("formatter regression: cycle delays, property events and labels space tightly", "[formatter][regression]") {
    const std::string input = "module p(input clk, a, b);\n"
                              "a_x : assert property (@(posedge clk) a |-> b) else $error(\"x\");\n"
                              "c_y : cover property (@(posedge clk) a ##1 b ##[1:3] a);\n"
                              "covergroup cg @(posedge clk);\n"
                              "cp_a : coverpoint a;\n"
                              "cp_b: coverpoint b;\n"
                              "x : cross cp_a, cp_b;\n"
                              "endgroup\n"
                              "endmodule\n";
    const std::string out = format_stable(input);
    INFO("formatted:\n" << out);
    CHECK(out.find("  a_x: assert property (@(posedge clk) a |-> b)\n") != std::string::npos);
    CHECK(out.find("  c_y: cover property (@(posedge clk) a ##1 b ##[1:3] a);\n") != std::string::npos);
    CHECK(out.find("    cp_a: coverpoint a;\n"
                   "    cp_b: coverpoint b;\n"
                   "    x: cross cp_a, cp_b;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a format-off marker keeps its indent", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "  // verilog_format: off\n"
                              "  localparam logic [3:0] LUT [4] = '{4'h1, 4'h2,\n"
                              "                                     4'h4, 4'h8};\n"
                              "  // verilog_format: on\n"
                              "logic z;\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m;\n"
                                  "  // verilog_format: off\n"
                                  "  localparam logic [3:0] LUT [4] = '{4'h1, 4'h2,\n"
                                  "                                     4'h4, 4'h8};\n"
                                  "  // verilog_format: on\n"
                                  "  logic z;\n"
                                  "endmodule\n");
}

TEST_CASE("formatter regression: port alignment is opt-in with modest adaptive columns", "[formatter][regression]") {
    const std::string input = "module m (input logic clk, input logic [7:0] data, output logic valid);\n"
                              "endmodule\n";
    CHECK(format_stable(input) == "module m(\n"
                                  "  input logic clk,\n"
                                  "  input logic [7:0] data,\n"
                                  "  output logic valid\n"
                                  ");\n"
                                  "endmodule\n");

    FormatOptions opts;
    opts.port_declaration.align = true;
    // Five 12-column sections; the old 10/20/20/30/30 put the comma past
    // column 110.
    CHECK(format_stable(input, opts) == "module m(\n"
                                        "  input       logic                   clk                     ,\n"
                                        "  input       logic       [7:0]       data                    ,\n"
                                        "  output      logic                   valid\n"
                                        ");\n"
                                        "endmodule\n");
}

TEST_CASE("formatter regression: a spaced conditional after a literal stays a conditional", "[formatter][regression]") {
    const std::string out = format_stable("assign y = 4'hc ? a : b;\n");
    CHECK(out == "assign y = 4'hc ? a : b;\n");
}

TEST_CASE("formatter regression: prototypes and interface classes open no indent scope", "[formatter][regression]") {
    const std::string input = R"SV(package dpi_pkg;
  export "DPI-C" function sv_get_status;
  import "DPI-C" context function int c_step(input int n);
  function int sv_get_status();
    return 0;
  endfunction
  interface class resettable;
    pure virtual function void reset();
  endclass
  virtual class base_driver implements resettable;
    function new();
    endfunction : new
    pure virtual task drive(input int n);
    virtual function void reset();
    endfunction
  endclass
endpackage

module after_pkg;
endmodule
)SV";
    const std::string expected = R"SV(package dpi_pkg;
  export "DPI-C" function sv_get_status;
  import "DPI-C" context function int c_step(input int n);
  function int sv_get_status();
    return 0;
  endfunction
  interface class resettable;
    pure virtual function void reset();
  endclass
  virtual class base_driver implements resettable;
    function new();
    endfunction: new
    pure virtual task drive(input int n);
    virtual function void reset();
    endfunction
  endclass
endpackage

module after_pkg;
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: specify paths are not a port list", "[formatter][regression]") {
    const std::string input = R"SV(module dff_timing (input d, clk, output q);
  specify
    specparam tCQ = 1.2;
    (clk => q) = (tCQ, tCQ);
    (posedge clk => (q +: d)) = 1.0;
    $setup(d, posedge clk, 0.5);
  endspecify
endmodule
)SV";
    const std::string expected = R"SV(module dff_timing(
  input d, clk,
  output q
);
  specify
    specparam tCQ = 1.2;
    (clk => q) = (tCQ, tCQ);
    (posedge clk => (q +: d)) = 1.0;
    $setup(d, posedge clk, 0.5);
  endspecify
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a macro as a body's declarator stays on its line",
          "[formatter][regression]") {
    // As a name does there.
    const std::string sources[] = {
        "typedef struct packed {\n  logic a;\n} NAME;\n",
        "typedef union {\n  int b;\n} NAME;\n",
        "module m;\n  struct {\n    int a;\n  } NAME;\n  union tagged {\n    int a;\n  } NAME, w;\n"
        "  struct {\n    int a;\n  } NAME = 3;\n  enum {\n    A,\n    B\n  } NAME;\nendmodule\n",
        "module m;\n  struct {\n    struct {\n      int a;\n    } NAME;\n    int b;\n  } "
        "NAME;\nendmodule\n",
        "typedef struct packed {\n  int a;\n} // c\n    NAME;\n",
    };
    for (const std::string& source : sources)
        for (const std::string name : {"t", "`T", "`T(a)", "`T `U", "`T t"}) {
            std::string text = source;
            for (size_t at = 0; (at = text.find("NAME", at)) != std::string::npos;
                 at += name.size())
                text.replace(at, 4, name);
            CHECK(format_source(text, FormatOptions{}) == text);
        }
    CHECK(format_source("typedef struct packed { `X } `T;\n", FormatOptions{}) ==
          "typedef struct packed {\n  `X\n} `T;\n");
    CHECK(format_source("typedef struct {\n  int a;\n}\n`T;\n", FormatOptions{}) ==
          "typedef struct {\n  int a;\n} `T;\n");
    // A macro after a statement block is an item.
    CHECK(format_source("class c;\n  constraint x {\n    a < 1;\n  } `M(a)\nendclass\n",
                        FormatOptions{}) ==
          "class c;\n  constraint x {\n    a < 1;\n  }\n  `M(a)\nendclass\n");
}

TEST_CASE("formatter regression: UDP table rows keep their columns and endtable its level", "[formatter][regression]") {
    const std::string input = R"SV(primitive udp_dff (q, d, clk);
  output q; reg q;
  input d, clk;
  // d  clk  : q : q+
  table
     0  (01) : ? : 0 ;
     1  (01) : ? : 1 ;
     ?  (1?) : ? : - ;
  endtable
endprimitive
)SV";
    const std::string expected = R"SV(primitive udp_dff(q, d, clk);
  output q;
  reg q;
  input d, clk;
  // d  clk  : q : q+
  table
    0  (01) : ? : 0;
    1  (01) : ? : 1;
    ?  (1?) : ? : -;
  endtable
endprimitive
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

// A row's comments are comments: what the row holds is its symbols.
TEST_CASE("formatter regression: comments and directives in a UDP table", "[formatter][regression]") {
    auto table = [](const std::string& rows) {
        return "primitive p(output reg y, input a);\n  table\n" + rows + "  endtable\nendprimitive\n";
    };
    const std::pair<const char*, const char*> cases[] = {
        // Before the `;`, and inside the row.
        {"0 : 0 // c\n;\n1 : 1;\n", "    0 : 0 // c\n    ;\n    1 : 1;\n"},
        {"0 // c\n: 0;\n", "    0 // c\n        : 0;\n"},
        {"(01)  0 : ? : 1 // c\n;\n(1?) // x\n: ? /* y */ : -;\n",
         "    (01)  0 : ? : 1 // c\n    ;\n    (1?) // x\n        : ? /* y */ : -;\n"},
        {"0 // c\n// d\n: 0\n// e\n;\n", "    0 // c\n        // d\n        : 0\n    // e\n    ;\n"},
        {"0 : 0 /* c */ ;\n", "    0 : 0 /* c */;\n"},
        {"0 /* c\nd */ : 0;\n", "    0 /* c\nd */ : 0;\n"},
        // A `;` or an `endtable` in one ends nothing.
        {"0 // a; b\n: 0; // endtable\n1 /* ; */ : 1; // t\n",
         "    0 // a; b\n        : 0; // endtable\n    1 /* ; */ : 1; // t\n"},
        // Between the rows.
        {"/* a */ 0 : 0;\n// b\n1 : 1;\n", "    /* a */\n    0 : 0;\n    // b\n    1 : 1;\n"},
        {"0 /* c */\n: 0;\n0 /* d */ /* e */ : 1;\n", "    0 /* c */ : 0;\n    0 /* d */ /* e */ : 1;\n"},
        // A macro on a line of its own is a row, but for one a `:` carries on.
        {"`ROW(0, (1))\n0 : 1;\n`R\n// c\n`R(1);\n`L\n: 1;\n`L 0 : 1;\n",
         "    `ROW(0, (1))\n    0 : 1;\n    `R\n    // c\n    `R(1);\n    `L\n        : 1;\n    `L 0 : 1;\n"},
        // A row on two lines keeps them.
        {"0  1\n: 0;\n", "    0  1\n        : 0;\n"},
        {"`ifdef A\n0 : 0;\n`else\n0 : 1;\n`endif\n1 : 1;\n",
         "`ifdef A\n    0 : 0;\n`else\n    0 : 1;\n`endif\n    1 : 1;\n"},
    };
    for (const auto& [rows, want] : cases) {
        INFO(rows);
        CHECK(format_stable(table(rows)) == table(want));
        FormatOptions narrow;
        narrow.column_limit = 60;
        CHECK(format_source(table(rows), narrow) == table(want));
        CHECK(format_source(table(want), narrow) == table(want));
    }
}

TEST_CASE("formatter regression: modport port expressions and prototypes stay inline", "[formatter][regression]") {
    const std::string input = R"SV(interface bus_if;
  logic [31:0] addr, data;
  modport mon (input .a(addr), .d(data));
  modport drv (output addr, import task send(input int n));
  task send(input int n); endtask
endinterface
)SV";
    const std::string expected = R"SV(interface bus_if;
  logic [31:0] addr, data;
  modport mon (
    input .a(addr), .d(data)
  );
  modport drv (
    output addr,
    import task send(input int n)
  );
  task send(input int n);
  endtask
endinterface
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: if-else and case inside a property stay property expressions", "[formatter][regression]") {
    const std::string input = R"SV(module req_checks (input logic clk, req, gnt, busy);
  a_resp: assert property (@(posedge clk) if (req) gnt else !busy);
  a_sel: assert property (@(posedge clk) case (busy) 1'b0: !gnt; default: 1; endcase);
endmodule
)SV";
    const std::string expected = R"SV(module req_checks(
  input logic clk, req, gnt, busy
);
  a_resp: assert property (@(posedge clk) if (req) gnt else !busy);
  a_sel: assert property (@(posedge clk) case (busy) 1'b0: !gnt; default: 1; endcase);
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a do-while with a single-statement body keeps its while", "[formatter][regression]") {
    const std::string input = R"SV(module tb;
  int n;
  initial begin
    do n++; while (n < 10);
    $display("n=%0d", n);
  end
endmodule
)SV";
    const std::string expected = R"SV(module tb;
  int n;
  initial begin
    do
      n++;
    while (n < 10);
    $display("n=%0d", n);
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: nested do-while bodies and a do-while as an if body", "[formatter][regression]") {
    const std::string input = R"SV(module m;
  int n;
  initial begin
    do begin n++; end while (n < 5);
    do do n--; while (n > 2); while (n > 0);
    if (n) do n++; while (n < 9); else n = 0;
    n = 1;
  end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  int n;
  initial begin
    do begin
      n++;
    end while (n < 5);
    do
      do
        n--;
      while (n > 2);
    while (n > 0);
    if (n)
      do
        n++;
      while (n < 9);
    else
      n = 0;
    n = 1;
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: brace-less bodies inside a constraint are indented", "[formatter][regression]") {
    const std::string input = R"SV(class pkt;
  rand int len, kind;
  rand int payload[4];
  constraint c_shape {
    if (kind == 0) len < 4; else { len >= 4; }
    foreach (payload[i]) payload[i] > 0;
  }
endclass
)SV";
    const std::string expected = R"SV(class pkt;
  rand int len, kind;
  rand int payload [4];
  constraint c_shape {
    if (kind == 0)
      len < 4;
    else {
      len >= 4;
    }
    foreach (payload[i])
      payload[i] > 0;
  }
endclass
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a constraint whose only item is a braced block still indents", "[formatter][regression]") {
    const std::string input = R"SV(class c;
  rand int q[4]; int N;
  constraint a { foreach (q[i]) { i < N -> q[i] != 0; } }
  constraint b { foreach (q[i]) { q[i] != 0; } }
  constraint d { foreach (q[i]) { i -> q[i] != 0; } }
  constraint e { foreach (q[i]) { i < N; } }
endclass
)SV";
    const std::string expected = R"SV(class c;
  rand int q [4];
  int N;
  constraint a {
    foreach (q[i]) {
      i < N -> q[i] != 0;
    }
  }
  constraint b {
    foreach (q[i]) {
      q[i] != 0;
    }
  }
  constraint d {
    foreach (q[i]) {
      i -> q[i] != 0;
    }
  }
  constraint e {
    foreach (q[i]) {
      i < N;
    }
  }
endclass
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an indexed name after a control header or pattern key is not a declarator", "[formatter][regression]") {
    const std::string input = R"SV(module clr (input logic [31:0] a, input logic sel);
  typedef struct packed { logic [15:0] hi, lo; } pair_t;
  logic [7:0] mem [4];
  pair_t p;
  always_comb begin
    foreach (mem[i]) mem[i] = '0;
    if (sel) mem[0] = a[7:0];
    p = '{hi: a[31:16], lo: a[15:0]};
  end
endmodule
)SV";
    const std::string expected = R"SV(module clr(
  input logic [31:0] a,
  input logic sel
);
  typedef struct packed {
    logic [15:0] hi, lo;
  } pair_t;
  logic [7:0] mem [4];
  pair_t p;
  always_comb begin
    foreach (mem[i])
      mem[i] = '0;
    if (sel)
      mem[0] = a[7:0];
    p = '{hi: a[31:16], lo: a[15:0]};
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: the last port's unpacked dimension is spaced like the others", "[formatter][regression]") {
    const std::string input = R"SV(module lanes (input logic [7:0] din [4], output logic [7:0] dout [4]);
endmodule
)SV";
    const std::string expected = R"SV(module lanes(
  input logic [7:0] din [4],
  output logic [7:0] dout [4]
);
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: postfix increments space like operands", "[formatter][regression]") {
    const std::string input = R"SV(module cnt;
  int x, y;
  initial begin
    for (int i = 0; i < 4; i++) y = i;
    if (x++ > 3) y = x-- + 1;
  end
endmodule
)SV";
    const std::string expected = R"SV(module cnt;
  int x, y;
  initial begin
    for (int i = 0; i < 4; i++)
      y = i;
    if (x++ > 3)
      y = x-- + 1;
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: unary signs and reductions bind; binary xnor spaces", "[formatter][regression]") {
    const std::string input = R"SV(module ops (input logic [3:0] a, b, c, output logic [3:0] y, output logic p);
  assign y = -a + (b ^~ c);
  assign p = &c | ^c;
endmodule
)SV";
    const std::string expected = R"SV(module ops(
  input logic [3:0] a, b, c,
  output logic [3:0] y,
  output logic p
);
  assign y = -a + (b ^~ c);
  assign p = &c | ^c;
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: operator position under every binary spacing style", "[formatter][regression]") {
    const std::string input = R"SV(module m (input logic [3:0] a, b, c, output logic [3:0] y);
  int x, v;
  always_comb begin
    y = -a + +b - -c;
    y = (a ^~ b) | (b ~^ a) ^ ~a;
    y = a & |c & ~&c | ^c;
    y = f(-1, -a, ~b);
    v = x++ + ++x;
    v = x-- - --x;
    if (x++ > 3) v = x-- + 1;
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    for (const char* style : {"both", "none"}) {
        FormatOptions opts;
        opts.spacing.binary_operator_spacing = style;
        const std::string out = format_stable(input, opts);
        INFO("style " << style << ":\n" << out);
        CHECK(parses_cleanly(out));
        CHECK(out.find("f(-1, -a, ~b)") != std::string::npos);
    }
}

TEST_CASE("formatter regression: SVA repetition operators bind to their brackets", "[formatter][regression]") {
    const std::string input = R"SV(module handshake (input logic clk, req, ack);
  a_ack: assert property (@(posedge clk) req |-> ack[->1] ##1 !ack[=2]);
endmodule
)SV";
    const std::string expected = R"SV(module handshake(
  input logic clk, req, ack
);
  a_ack: assert property (@(posedge clk) req |-> ack[->1] ##1 !ack[=2]);
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: every SVA repetition form stays closed up", "[formatter][regression]") {
    const std::string input = R"SV(module m (input logic clk, a, b);
  property p; @(posedge clk) a[->1:3] |-> b[=1:$] ##1 b[*2:4] ##1 b[+] ##1 b[*]; endproperty
  assert property (@(posedge clk) a |-> b[->1] ##1 b[=2] ##1 b[*3]);
endmodule
)SV";
    CHECK(parses_cleanly(input));
    const std::string out = format_stable(input);
    CHECK(parses_cleanly(out));
    CHECK(out.find("a[->1:3] |-> b[=1:$] ##1 b[*2:4] ##1 b[+] ##1 b[*];") != std::string::npos);
    CHECK(out.find("a |-> b[->1] ##1 b[=2] ##1 b[*3]);") != std::string::npos);
}

TEST_CASE("formatter regression: a deferred assertion's final opens no block", "[formatter][regression]") {
    const std::string input = R"SV(module deferred (input logic a, b);
  always_comb begin
    a_x: assert final (!(a && b)) else $error("both");
  end
endmodule
)SV";
    const std::string expected = R"SV(module deferred(
  input logic a, b
);
  always_comb begin
    a_x: assert final (!(a && b))
    else
      $error("both");
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a chain of trailing comments after end stays on its line", "[formatter][regression]") {
    const std::string input = R"SV(module fsm;
  always_comb begin
  end /* p_next */ // combinational
endmodule /* fsm */ // end of file
)SV";
    const std::string expected = R"SV(module fsm;
  always_comb begin
  end /* p_next */ // combinational
endmodule /* fsm */ // end of file
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an attribute on a design unit has its own line", "[formatter][regression]") {
    const std::string input = R"SV((* keep_hierarchy = "yes" *)
module sync2 (input logic clk, d, output logic q);
  (* ASYNC_REG = "TRUE" *) logic s0;
endmodule
)SV";
    const std::string expected = R"SV((* keep_hierarchy = "yes" *)
module sync2(
  input logic clk, d,
  output logic q
);
  (* ASYNC_REG = "TRUE" *) logic s0;
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

// An attribute above a design unit keeps the comments that trail it, as any
// line does.
TEST_CASE("formatter regression: a comment after a design unit's attribute stays on its line",
          "[formatter][regression]") {
    struct Case {
        const char* src;
        const char* expected;
    };
    const Case cases[] = {
        {"(* keep *) // c\nmodule m;\nendmodule\n", "(* keep *) // c\nmodule m;\nendmodule\n"},
        {"(* keep *) /* c */\nmodule m;\nendmodule\n", "(* keep *) /* c */\nmodule m;\nendmodule\n"},
        {"(* keep *) /* c */ module m;\nendmodule\n", "(* keep *) /* c */\nmodule m;\nendmodule\n"},
        {"(* a *) // c\n(* b *) // d\npackage p;\nendpackage\n",
         "(* a *) // c\n(* b *) // d\npackage p;\nendpackage\n"},
        {"(* keep *)\n// c\nmodule m;\nendmodule\n", "(* keep *)\n// c\nmodule m;\nendmodule\n"},
    };
    for (const Case& c : cases) {
        const std::string out = format_source(c.src, FormatOptions{});
        CHECK(out == c.expected);
        CHECK(format_source(out, FormatOptions{}) == out);
    }
}

TEST_CASE("formatter regression: new, type and dimension spacing after keywords", "[formatter][regression]") {
    const std::string input = R"SV(module misc;
  int da[], q[$];
  event done;
  initial begin
    da = new[4];
    wait (q.size() > 0);
    q[0] = type(q[0])'(3);
  end
endmodule
)SV";
    const std::string expected = R"SV(module misc;
  int da [], q [$];
  event done;
  initial begin
    da = new[4];
    wait(q.size() > 0);
    q[0] = type(q[0])'(3);
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: binsof and tagged pattern variables", "[formatter][regression]") {
    const std::string input = R"SV(module m;
  typedef union tagged { void Invalid; int Valid; } maybe_t;
  maybe_t v;
  bit [3:0] a, b;
  covergroup cg;
    cp: coverpoint a;
    cq: coverpoint b;
    x: cross cp, cq { ignore_bins i1 = binsof(cp) intersect {1}; }
  endgroup
  initial begin
    case (v) matches
      tagged Valid .n: $display(n);
      default: ;
    endcase
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    const std::string out = format_stable(input);
    CHECK(parses_cleanly(out));
    CHECK(out.find("binsof(cp) intersect {1};") != std::string::npos);
    CHECK(out.find("tagged Valid .n: $display(n);") != std::string::npos);
}

TEST_CASE("formatter regression: a configured statement terminator macro ends its statement", "[formatter][regression]") {
    const std::string input = R"SV(`define SEMI ;
module m (input logic en, rst_n, output logic st);
  always_comb begin
    st = en `SEMI
    if (!rst_n) st = '0;
  end
endmodule
)SV";
    const std::string expected = R"SV(`define SEMI ;
module m(
  input logic en, rst_n,
  output logic st
);
  always_comb begin
    st = en `SEMI
    if (!rst_n)
      st = '0;
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(parses_cleanly(expected));
    FormatOptions opts;
    opts.macros.statement_terminator_like = {"SEMI"};
    CHECK(format_stable(input, opts) == expected);
    // Without the role the macro is an unknown operand.  On two lines the
    // user's break before a keyword that only starts a statement ends the
    // statement there too (see the next test); on one line only the role
    // ends it.
    CHECK(format_stable(input) == expected);
    std::string one_line = input;
    one_line.replace(one_line.find("`SEMI\n    if"), 12, "`SEMI if");
    CHECK(format_stable(one_line, opts) == expected);
    CHECK(format_stable(one_line) != expected);
}

TEST_CASE("formatter regression: an unknown macro the user ended a line after ends its statement before a control keyword",
          "[formatter][regression][continuation]") {
    // `` st = en `SEMI `` / `if (!rst_n)`: an `if` cannot continue the
    // assignment, so the statement ends at the macro, as the line break says;
    // the `if` starts a statement, and its body and `else` nest under it.
    const std::string input = "module m;\n"
                              "always_comb begin\n"
                              "st = en `SEMI\n"
                              "if (!rst_n) st = '0;\n"
                              "else st = 1;\n"
                              "x = 1;\n"
                              "end\n"
                              "endmodule\n";
    const std::string expected = "module m;\n"
                                 "  always_comb begin\n"
                                 "    st = en `SEMI\n"
                                 "    if (!rst_n)\n"
                                 "      st = '0;\n"
                                 "    else\n"
                                 "      st = 1;\n"
                                 "    x = 1;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_stable(input) == expected);
    // A line the user broke after the macro that an operator carries on
    // still continues the assignment.
    const std::string carried = "module m;\n"
                                "assign y = `A\n"
                                "+ b;\n"
                                "endmodule\n";
    CHECK(format_stable(carried) == "module m;\n"
                                    "  assign y = `A\n"
                                    "             + b;\n"
                                    "endmodule\n");
}

// FORMAT_BUG_FIX3.md: K-1 .. K-15.

TEST_CASE("formatter regression: wrapped call arguments follow statement-alignment padding (hanging)", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
y = f(arg_one,
arg_two, arg_three);
long_name_zz = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        y          = f(arg_one,
                       arg_two,
                       arg_three);
        long_name_zz = 1;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    opts.function_call.layout = "hanging";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: wrapped call arguments follow statement-alignment padding (block)", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
y = f(arg_one,
arg_two, arg_three);
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        y          = f(
                         arg_one,
                         arg_two,
                         arg_three
                     );
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    opts.function_call.layout = "block";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: declaration alignment stays off casts, return types and hanging argument lists", "[formatter][regression]") {
    const std::string input = R"SV(class c;
task run();
void'(arr.sum() with (int'(item)));
endtask
static function base#(T, W) create();
endfunction
function void do_it(input int a, output int bbbbbbbbbb);
endfunction
logic [3:0] a;
endclass
)SV";
    const std::string expected = R"SV(class c;
    task run();
        void'(arr.sum() with (int'(item)));
    endtask
    static function base #(T, W) create();
    endfunction
    function void do_it(
        input int a, output int bbbbbbbbbb);
    endfunction
    logic [3:0]       a       ;
endclass
)SV";
    FormatOptions opts = indent4();
    opts.var_declaration.align = true;
    opts.var_declaration.section2_min_width = 12;
    opts.var_declaration.section3_min_width = 8;
    opts.function_declaration.layout = "hanging";
    // do_it's header (59 columns to its `)`) hangs; `base #(T, W) create()` (41) fits.
    // Calls and declarations share column_limit, so it is not 30 any more.
    opts.column_limit = 45;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an own-line comment inside a continued expression keeps the continuation indent", "[formatter][regression]") {
    const std::string input = R"SV(module m;
assign d = a +
// c
b;
initial begin
x = a +
// c
b;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    assign d = a +
               // c
               b;
    initial begin
        x = a +
            // c
            b;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a parameter override list with a comment expands", "[formatter][regression]") {
    const std::string input = R"SV(module m;
fifo #(.W(8), .D(4) // depth
) u (.clk(clk));
endmodule
)SV";
    const std::string expected = R"SV(module m;
    fifo #(
        .W(8),
        .D(4) // depth
    ) u(
        .clk(clk)
    );
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an empty positional connection takes the port indent", "[formatter][regression]") {
    const std::string input = R"SV(module m;
sub u (
.a(a),
.b(b)
);
sub u2 (clk,
 a,
 ,
 y);
endmodule
)SV";
    const std::string expected = R"SV(module m;
    sub u(
        .a(a),
        .b(b)
    );
    sub u2(
        clk,
        a,
        ,
        y
    );
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an inline constraint block stays on its line", "[formatter][regression]") {
    const std::string input = R"SV(class c;
task run();
if (!this.randomize() with {data < 5; id == 3;}) $error("f");
endtask
endclass
)SV";
    const std::string expected = R"SV(class c;
    task run();
        if (!this.randomize() with { data < 5; id == 3; })
            $error("f");
    endtask
endclass
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a class specialization parameter list stays inline", "[formatter][regression]") {
    const std::string input = R"SV(class c extends p #(T);
endclass
class d extends p #(.T(byte), .W(4));
endclass
class e #(type T = int) extends p #(T, 4);
endclass
)SV";
    const std::string expected = R"SV(class c extends p #(T);
endclass
class d extends p #(.T(byte), .W(4));
endclass
class e #(
    type T = int
) extends p #(T, 4);
endclass
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a member-select LHS joins assignment alignment", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always_ff @(posedge clk) begin
s.a <= d;
s.bb <= 1'b1;
y <= 1'b0;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    always_ff @(posedge clk) begin
        s.a        <= d;
        s.bb       <= 1'b1;
        y          <= 1'b0;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the first assign in a labelled generate block keeps its select", "[formatter][regression]") {
    const std::string input = R"SV(module m;
for (genvar g = 0; g < 2; g++) begin : gen
assign wl[g] = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    for (genvar g = 0; g < 2; g++) begin: gen
        assign wl[g] = 1;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an assignment pattern after a key keeps its space", "[formatter][regression]") {
    const std::string input = R"SV(module m;
parameter pkt_t DEF = '{tag: 4'h1, data: '{raw: 8'h0}};
initial x = c ? '{1} : '{2};
endmodule
)SV";
    const std::string expected = R"SV(module m;
    parameter pkt_t DEF = '{tag: 4'h1, data: '{raw: 8'h0}};
    initial
        x = c ? '{1} : '{2};
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: new with a size and an initializer stays joined", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial d = new[10](d);
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial
        d = new[10](d);
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: gate and bind instances are laid out as instances", "[formatter][regression]") {
    const std::string input = R"SV(module m;
and #1 g1 (o1, i1, i2), g2 (o2, i3, i4);
bind fifo chk u_chk (.clk(clk), .a(a));
initial f(a, b);
endmodule
)SV";
    const std::string expected = R"SV(module m;
    and #1 g1(o1, i1, i2), g2(o2, i3, i4);
    bind fifo chk u_chk(
        .clk(clk),
        .a(a)
    );
    initial
        f( a, b );
endmodule
)SV";
    FormatOptions opts = indent4();
    // Options only a call follows: the call `f` takes the inside-paren
    // space, the gate terminals do not; the bind instance's ports keep the
    // instance's block layout where a call would hang.
    opts.function_call.space_inside_paren = true;
    opts.function_call.layout = "hanging";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: space_inside_parens is symmetric on overrides and after a concatenation", "[formatter][regression]") {
    const std::string input = R"SV(module m;
fifo #(.WIDTH(8)) u (.d({d[3:0], d[7:4]}), .q(q));
endmodule
)SV";
    const std::string expected = R"SV(module m;
    fifo #( .WIDTH( 8 ) ) u(
        .d( {d[3:0], d[7:4]} ),
        .q( q )
    );
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.spacing.space_inside_parens = true;
    opts.function_call.space_inside_paren = true;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: port alignment covers interface ports and comment-led rows", "[formatter][regression]") {
    const std::string input = R"SV(module p (
input logic a,
interface.slave bus,
bus_if.master mbus,
/* c */ input logic b,
output logic [7:0] q
);
endmodule
)SV";
    const std::string expected = R"SV(module p(
    input   logic           a     ,
    interface.slave         bus   ,
    bus_if.master           mbus  ,
    /* c */ input logic     b     ,
    output  logic   [7:0]   q
);
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 8;
    opts.port_declaration.section2_min_width = 8;
    opts.port_declaration.section3_min_width = 8;
    opts.port_declaration.section4_min_width = 6;
    opts.port_declaration.section5_min_width = 0;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: timing controls align like the assignment they lead", "[formatter][regression]") {
    const std::string input = R"SV(module m;
wire #(1,2) w1, w2;
initial begin
#(2) a = b;
cc = d;
@(posedge clk) e = f;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    wire #(1, 2)               w1, w2;
    initial begin
        #(2) a           = b;
        cc               = d;
        @(posedge clk) e = f;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.section2_min_width = 14;
    opts.var_declaration.section3_min_width = 6;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an event-control star and a case-inside header continue no expression", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always @*
o = clk;
always_comb begin
priority case (s) inside
[0:1]: y = 0;
default: y = 1;
endcase
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    always @*
        o = clk;
    always_comb begin
        priority case (s) inside
            [0:1]: y = 0;
            default: y = 1;
        endcase
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a long interface type widens a non-adaptive port group", "[formatter][regression]") {
    const std::string input = R"SV(module p (
input logic a,
some_long_interface_name.master mbus,
input logic bb
);
endmodule
)SV";
    const std::string expected = R"SV(module p(
    input logic                     a     ,
    some_long_interface_name.master mbus  ,
    input logic                     bb
);
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 6;
    opts.port_declaration.section2_min_width = 6;
    opts.port_declaration.section3_min_width = 4;
    opts.port_declaration.section4_min_width = 6;
    opts.port_declaration.section5_min_width = 0;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an SVA not before a sequence instance is no gate", "[formatter][regression]") {
    const std::string input = R"SV(module m;
and g1 (o1, i1, i2);
sequence s1(x); x; endsequence
property pr(a);
not s1(a);
endproperty
endmodule
)SV";
    const std::string expected = R"SV(module m;
    and g1(o1, i1, i2);
    sequence s1(x);
        x;
    endsequence
    property pr(a);
        not s1(a);
    endproperty
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: each ifdef branch continues the expression before it", "[formatter][regression]") {
    const std::string input = R"SV(module m;
localparam int W =
`ifdef WIDE
64;
`else
32;
`endif
endmodule
)SV";
    const std::string expected = R"SV(module m;
    localparam int W =
`ifdef WIDE
        64;
`else
        32;
`endif
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an inline constraint holding a line comment breaks after its brace", "[formatter][regression]") {
    // Broken in an `if`'s condition: the `}` at the column after the `(`,
    // the body one indent in (clang's NestedBlockIndent there).
    const std::string input = R"SV(class c;
task run();
if (!randomize() with { a < 5; // c
b > 2; }) $error("x");
endtask
endclass
)SV";
    const std::string expected = R"SV(class c;
    task run();
        if (!randomize() with {
                a < 5; // c
                b > 2;
            })
            $error("x");
    endtask
endclass
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the implicit event list is spaced like a first token", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always @(*) o = a;
always @( * ) o = b;
endmodule
)SV";
    const std::string expected = R"SV(module m;
    always @(*)
        o = a;
    always @(*)
        o = b;
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the implicit event list takes the event-control paren padding", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always @(*) o = a;
always @(posedge c) o = b;
endmodule
)SV";
    const std::string expected = R"SV(module m;
    always @( * )
        o = a;
    always @( posedge c )
        o = b;
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.spacing.space_inside_event_control_parens = true;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a concatenation target aligns like a single name", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
{p, q} = r;
x = 1;
'{s, t} = u;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        {p, q}     = r;
        x          = 1;
        '{s, t}    = u;
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a line after a conditional colon or an event or continues the expression", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always @(posedge clk or // c
negedge rst_n)
q <= d;
assign w = sel ? f(a) : // c
g(b);
initial case (s)
1: x = 1;
default: x = 2;
endcase
endmodule
)SV";
    const std::string expected = R"SV(module m;
    always @(posedge clk or // c
             negedge rst_n)
        q <= d;
    assign w = sel ? f(a) : // c
                   g(b);
    initial
        case (s)
            1: x = 1;
            default: x = 2;
        endcase
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: hanging arguments after an inline block comment start under the paren", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
x = 1;
zz = /* c */ f(aaaa,
bbbb, cccc);
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        x          = 1;
        zz         = /* c */ f(aaaa,
                               bbbb,
                               cccc);
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    opts.function_call.layout = "hanging";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a blank line inside a statement starts a continuation line", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
y = a +

f(aaaa,
bbbb, cccc);
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        y = a +

            f(aaaa,
              bbbb,
              cccc);
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.function_call.layout = "hanging";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a blank line inside a statement continues the statement", "[formatter][regression]") {
    FormatOptions opts;
    opts.column_limit = 50;
    // The lines after the blank line take the columns the search gives them,
    // as with a comment after the blank line.
    const std::string before = "module m;\nassign apb_resp = apb_resp_i_sel ?\n\n";
    const std::string after = "axi_pkg_RESP_SLVERR_aaaaaaaaaaaa + axi_bbbbb : axi_pkg_RESP_OKAY;\nendmodule\n";
    const std::string head = R"SV(module m;
  assign apb_resp =
             apb_resp_i_sel ?

)SV";
    const std::string rest = R"SV(                 axi_pkg_RESP_SLVERR_aaaaaaaaaaaa +
                     axi_bbbbb
                            : axi_pkg_RESP_OKAY;
endmodule
)SV";
    CHECK(format_stable(before + after, opts) == head + rest);
    CHECK(format_stable(before + "// c\n" + after, opts) == head + "                 // c\n" + rest);
    // As clang-format has it: `else if` over a blank line is one statement.
    CHECK(format_stable("module m;\ninitial begin\nif (a) x = 1;\nelse\n\nif (b) begin\nx = 2;\nend\nend\nendmodule\n",
                        opts) == R"SV(module m;
  initial begin
    if (a)
      x = 1;
    else

        if (b) begin
      x = 2;
    end
  end
endmodule
)SV");
    // A blank line that is removed leaves no trace.
    opts.blank_lines_between_items = 0;
    CHECK(format_stable(before + after, opts) ==
          format_stable("module m;\nassign apb_resp = apb_resp_i_sel ?\n" + after, opts));
}

TEST_CASE("formatter regression: hanging arguments after a multi-line block comment start from its last line", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
x = 1;
y = /* a
b */ func(aaaa,
bbbb, cccc);
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial begin
        x          = 1;
        y          = /* a
b */ func(aaaa,
          bbbb,
          cccc);
    end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 10;
    opts.function_call.layout = "hanging";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

// A line a comment breaks inside the header of a class, function, task or any other
// scope continues the header, whatever qualifier comes first (issue #417).  What a
// module puts on lines of its own (`#(`, `(`, `import`) stays where it is.
TEST_CASE("formatter regression: a scope's header goes on one level past its body", "[formatter][regression]") {
    for (const std::string q : {"", "virtual ", "interface "}) {
        CAPTURE(q);
        CHECK(format_stable(q + "class c // c\n#(int A = 1) // d\nextends base;\nint x;\nendclass\n") ==
              q + "class c // c\n    #(\n      int A = 1\n    ) // d\n    extends base;\n  int x;\nendclass\n");
    }
    for (const std::string q : {"", "static ", "virtual ", "local ", "protected "})
        for (const std::string kind : {"function", "task"}) {
            const std::string head = q + kind + (kind == "function" ? " int // c\n" : " // c\n");
            CAPTURE(head);
            CHECK(format_stable("class k;\n" + head + "f(int a);\nx = 1;\nend" + kind + "\nendclass\n") ==
                  "class k;\n  " + head + "      f(int a);\n    x = 1;\n  end" + kind + "\nendclass\n");
        }
    CHECK(format_stable("function int // c\nf(int a);\nreturn 1;\nendfunction\n") ==
          "function int // c\n    f(int a);\n  return 1;\nendfunction\n");
    // A prototype opens no scope: a plain continuation.
    CHECK(format_stable("class k;\nextern function int // c\nf(int a);\nint x;\nendclass\n") ==
          "class k;\n  extern function int // c\n      f(int a);\n  int x;\nendclass\n");
    CHECK(format_stable("module m;\nproperty p // c\n(a, b);\na |-> b;\nendproperty\nendmodule\n") ==
          "module m;\n  property p // c\n      (a, b);\n    a |-> b;\n  endproperty\nendmodule\n");
    CHECK(format_stable("module automatic m // c\n#(int A = 1) // d\n(input a);\nendmodule\n") ==
          "module automatic m // c\n#(\n  int A = 1\n) // d\n(\n  input a\n);\nendmodule\n");
}

TEST_CASE("formatter regression: a line led by the conditional colon or after a property or continues the expression", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial y = sel ? a // why
: b;
property p;
a or // c
b;
endproperty
endmodule
)SV";
    const std::string expected = R"SV(module m;
    initial
        y = sel ? a // why
                : b;
    property p;
        a or // c
            b;
    endproperty
endmodule
)SV";
    FormatOptions opts = indent4();
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a generic interface port opens no scope", "[formatter][regression]") {
    const std::string input = R"SV(module m (interface g);
wire a;
endmodule
module n;
wire c;
endmodule
module m2 (interface.mst g, input logic x);
wire a;
endmodule
class c; virtual interface bus_if vif; endclass
)SV";
    const std::string expected = R"SV(module m(
  interface g
);
  wire a;
endmodule
module n;
  wire c;
endmodule
module m2(
  interface.mst g,
  input logic x
);
  wire a;
endmodule
class c;
  virtual interface bus_if vif;
endclass
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a nested module closes at its own depth", "[formatter][regression]") {
    const std::string input = R"SV(module outer;
module inner;
wire a;
endmodule
wire b;
endmodule
module next;
wire c;
endmodule
)SV";
    const std::string expected = R"SV(module outer;
  module inner;
    wire a;
  endmodule
  wire b;
endmodule
module next;
  wire c;
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: alternative module headers under ifdef are one unit", "[formatter][regression]") {
    const std::string input = R"SV(`ifdef A
module m (input a);
`else
module m (input b);
`endif
wire w;
endmodule
module n;
wire c;
endmodule
)SV";
    const std::string expected = R"SV(`ifdef A
module m(
  input a
);
`else
module m(
  input b
);
`endif
  wire w;
endmodule
module n;
  wire c;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: always inside a property is an operator, not a block", "[formatter][regression]") {
    const std::string input = R"SV(module m;
a1: assert property (@(posedge clk) s_eventually always a);
a2: assert property (@(posedge clk) a |-> always [1:3] b);
always @(posedge clk) x <= y;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  a1: assert property (@(posedge clk) s_eventually always a);
  a2: assert property (@(posedge clk) a |-> always [1:3] b);
  always @(posedge clk)
    x <= y;
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: every ifdef branch of a brace-less body keeps its indent", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always_comb
`ifdef FAST
x = 1;
`else
x = 2;
`endif
initial
if (a)
`ifdef FAST
x = 1;
`elsif MID
x = 3;
`else
x = 2;
`endif
assign y = 1;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always_comb
`ifdef FAST
    x = 1;
`else
    x = 2;
`endif
  initial
    if (a)
`ifdef FAST
      x = 1;
`elsif MID
      x = 3;
`else
      x = 2;
`endif
  assign y = 1;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: instances as generate bodies or with attributes are instances", "[formatter][regression]") {
    const std::string input = R"SV(module m;
if (N > 2)
sub u_b (.a(a));
for (genvar k = 0; k < 4; k++)
sub u_c [3:0] (.a(a));
(* keep *) sub u_d (.a(a));
endmodule
)SV";
    const std::string expected = R"SV(module m;
  if (N > 2)
    sub u_b(
      .a(a)
    );
  for (genvar k = 0; k < 4; k++)
    sub u_c[3:0](
      .a(a)
    );
  (* keep *) sub u_d(
    .a(a)
  );
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a hanging call whose paren is past the limit is not broken", "[formatter][regression]") {
    const std::string input =
        "module m;\n"
        "assign y = aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb + "
        "cccccccccccccccccccc + g(d);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign y = aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb + "
        "cccccccccccccccccccc + g(d);\n"
        "endmodule\n";
    for (const char* layout : {"hanging", "block"}) {
        FormatOptions opts;
        opts.function_call.layout = layout;
        INFO("layout = " << layout);
        CHECK(format_stable(input, opts) == expected);
    }
}

TEST_CASE("formatter regression: every unpacked declarator is spaced from its name", "[formatter][regression]") {
    const std::string input = R"SV(module m;
logic a [4];
logic b [2][3];
int e [2], f [3][4];
initial m2[1][2] = 0;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  logic a [4];
  logic b [2][3];
  int e [2], f [3][4];
  initial
    m2[1][2] = 0;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a macro-call declarator is aligned as one name", "[formatter][regression]") {
    const std::string input = R"SV(module m;
logic [3:0] `CAT(foo, _q);
logic [7:0] bar;
endmodule
)SV";
    const std::string expected = R"SV(module m;
logic               [3:0]               `CAT(foo, _q)                       ;
logic               [7:0]               bar                                 ;
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.default_indent_level_inside_outmost_block = 0;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a leading comma after an ifdef stays with its item", "[formatter][regression]") {
    const std::string input = R"SV(module m #(
parameter int W = 8
`ifdef WIDE
, parameter int X = 64
`endif
) (
input logic a
`ifdef WIDE
, input logic b
`endif
);
endmodule
)SV";
    const std::string expected = R"SV(module m #(
  parameter int W = 8
`ifdef WIDE
  , parameter int X = 64
`endif
)(
  input logic a
`ifdef WIDE
  , input logic b
`endif
);
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a comma inside a bins item does not split the item", "[formatter][regression]") {
    const std::string input = R"SV(module m;
covergroup cg @(posedge clk);
cp: coverpoint a {
bins tr = (1 => 2), (4 => 5);
bins s = {1, 2}, t = {3};
}
endgroup
endmodule
)SV";
    const std::string expected = R"SV(module m;
  covergroup cg @(posedge clk);
    cp: coverpoint a {
      bins tr = (1 => 2), (4 => 5);
      bins s = {1, 2}, t = {3};
    }
  endgroup
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: every procedural event control follows the options", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
@(posedge clk);
@(ev1 or ev2);
@(negedge clk) x = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
initial begin
    @ ( posedge clk );
    @ ( ev1 or ev2 );
    @ ( negedge clk ) x = 1;
end
endmodule
)SV";
    FormatOptions opts = indent4();
    opts.default_indent_level_inside_outmost_block = 0;
    opts.spacing.procedural_event_control_at_spacing = "both";
    opts.spacing.space_inside_event_control_parens = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a statement label after an end label is a label", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial begin
begin : blk end : blk
lbl: x = 3;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    begin: blk
    end: blk
    lbl: x = 3;
  end
endmodule
)SV";
    CHECK(parses_cleanly(input));
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an attribute is spaced as one unit", "[formatter][regression]") {
    const std::string input = R"SV(module m;
sub (* keep *) u (.a(a));
function (* noinline *) int f(); return 1; endfunction
(* keep *) wire w;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sub (* keep *) u(
    .a(a)
  );
  function (* noinline *) int f();
    return 1;
  endfunction
  (* keep *) wire w;
endmodule
)SV";
    CHECK(format_stable(input) == expected);

    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";
    const std::string none = format_stable(input, opts);
    CHECK(none.find("(* keep *)") != std::string::npos);
    CHECK(none.find("(* noinline *)") != std::string::npos);
}

TEST_CASE("formatter regression: SVA repetition brackets bind whatever the dimension options", "[formatter][regression]") {
    const std::string input = R"SV(module m;
sequence s; a ##1 b [*1:3] ##1 c [->2] ##1 d [=3]; endsequence
assign z = q[1:0];
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sequence s;
    a ##1 b[*1:3] ##1 c[->2] ##1 d[=3];
  endsequence
  assign z = q[ 1 : 0 ];
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.space_inside_dimension_brackets = true;
    opts.spacing.range_colon_spacing = "both";
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: empty for clauses add no padding", "[formatter][regression]") {
    const std::string input = R"SV(module m;
initial for (;;) break;
initial for (i = 0; i < 3;) i++;
endmodule
)SV";
    for (const char* mode : {"none", "after", "both"}) {
        FormatOptions opts;
        opts.spacing.semicolon_spacing = mode;
        INFO("semicolon_spacing = " << mode);
        const std::string out = format_stable(input, opts);
        CHECK(out.find("for (;;)") != std::string::npos);
        // The last clause is empty: nothing between its `;` and the `)`.
        CHECK(out.find(";)") != std::string::npos);
        CHECK(out.find("; )") == std::string::npos);
    }
}

TEST_CASE("formatter regression: an operator is never glued to a comment", "[formatter][regression]") {
    const std::string input = R"SV(module m;
assign y = a + // carry-in
b;
assign z = a && /* gate */ b;
always_ff /* c */ @(posedge clk) q <= d;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  assign y=a+ // carry-in
           b;
  assign z=a&& /* gate */ b;
  always_ff /* c */ @(posedge clk)
    q<=d;
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";
    opts.spacing.assignment_operator_spacing = "none";
    opts.spacing.procedural_event_control_at_spacing = "none";
    CHECK(format_stable(input, opts) == expected);
}

// Round 5 (M-1..M-12).

TEST_CASE("formatter regression: a select target with <= or += is not a declaration", "[formatter][regression]") {
    const std::string input = R"SV(module m;
logic [7:0] q;
always_ff @(posedge clk) begin
mem[w] <= d;
cnt[i] += d;
pkg::arr[i] = d;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  logic   [7:0]   q       ;
  always_ff @(posedge clk) begin
    mem[w] <= d;
    cnt[i] += d;
    pkg::arr[i] = d;
  end
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 8;
    opts.var_declaration.section2_min_width = 8;
    opts.var_declaration.section3_min_width = 8;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an own-line comment before a brace-less body is indented with it", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always_comb begin
if (a)
// c1
x = 1;
else
// c2
x = 0;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always_comb begin
    if (a)
      // c1
      x = 1;
    else
      // c2
      x = 0;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a case item's statement is a controlled body", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always_comb begin
case (s)
A: if (go) n = B; else n = A;
B:
// c
z = 2;
endcase
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always_comb begin
    case (s)
      A: if (go)
          n = B;
        else
          n = A;
      B:
        // c
        z = 2;
    endcase
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an ANSI list led by an interface port is not packed as non-ANSI", "[formatter][regression]") {
    const std::string input = R"SV(module m (axi_if.master m_axi, input logic b, output logic c);
endmodule
)SV";
    const std::string expected = R"SV(module m(
  axi_if.master m_axi,
  input logic b,
  output logic c
);
endmodule
)SV";
    FormatOptions opts;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the statement after a format-off region is aligned", "[formatter][regression]") {
    const std::string input = R"SV(module m;
always_comb begin
x = 1;
// verilog_format: off
q   =    r;
// verilog_format: on
yy = zz;
yyy = zzz;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always_comb begin
    x    = 1;
// verilog_format: off
q   =    r;
// verilog_format: on
    yy   = zz;
    yyy  = zzz;
  end
endmodule
)SV";
    FormatOptions opts;
    opts.statement.align = true;
    opts.statement.lhs_min_width = 4;
    CHECK(format_stable(input, opts) == expected);
}

// A call inside a dimension or a select breaks for width only, like any
// other: no rule breaks it by its number of arguments (the removed
// `break_policy = "always"` and `arg_count` split `[clog(A, B, C)-1:0]`
// over five lines).
TEST_CASE("formatter regression: a call inside brackets stays whole when it fits", "[formatter][regression]") {
    const std::string input = R"SV(module m;
logic [clog(A,B,C)-1:0] w;
logic [7:0] q;
always_comb y = mem[hash(a,b,c)];
endmodule
)SV";
    const std::string expected = R"SV(module m;
  logic [clog(A, B, C)-1:0] w;
  logic [7:0] q;
  always_comb
    y = mem[hash(a, b, c)];
endmodule
)SV";
    FormatOptions opts;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: scoped and var-led declarations are aligned", "[formatter][regression]") {
    const std::string input = R"SV(module m;
pkg::cfg_t cfg;
var logic vl;
logic [7:0] data_q;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  pkg::cfg_t       cfg   ;
  var logic        vl    ;
  logic      [7:0] data_q;
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.section1_min_width = 4;
    opts.var_declaration.section2_min_width = 4;
    opts.var_declaration.section3_min_width = 4;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: instance port name width counts the dot", "[formatter][regression]") {
    const std::string input = R"SV(module m;
sub u (.a(a), .long_port(long_signal), .z(z));
sub v (.abcdefghijklmnopqrs(x), .b(y));
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sub u (
    .a                  (a          ),
    .long_port          (long_signal),
    .z                  (z          )
  );
  sub v (
    .abcdefghijklmnopqrs (x),
    .b                   (y)
  );
endmodule
)SV";
    FormatOptions opts;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 20;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: hanging function arguments get no port-list dimension padding", "[formatter][regression]") {
    const std::string input = R"SV(module m;
function automatic logic f(input logic a, input logic [7:0] b);
return a;
endfunction
endmodule
)SV";
    const std::string expected = R"SV(module m;
  function automatic logic f(
      input logic a,
      input logic [7:0] b);
    return a;
  endfunction
endmodule
)SV";
    FormatOptions opts;
    opts.function_declaration.layout = "hanging";
    opts.column_limit = 40;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: strength parens and comment-only parens space like code", "[formatter][regression]") {
    const std::string input = R"SV(module m;
wire (pull1, pull0) [3:0] pw = 4'h0;
trireg (small) [7:0] tr;
sub u (.a(/* unused */), .b(q));
endmodule
)SV";
    const std::string expected = R"SV(module m;
  wire (pull1, pull0) [3:0] pw = 4'h0;
  trireg (small) [7:0] tr;
  sub u(
    .a(/* unused */),
    .b(q)
  );
endmodule
)SV";
    CHECK(format_stable(input) == expected);
    CHECK(parses_cleanly(expected));
}

TEST_CASE("formatter regression: a scoped name before a select is not a declaration", "[formatter][regression]") {
    const std::string input = R"SV(module m;
pkg::type_t arr [4];
always_comb pkg::arr[i] = d;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  pkg::type_t arr [4];
  always_comb
    pkg::arr[i] = d;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a parameter's unpacked dimension is spaced like a variable's", "[formatter][regression]") {
    const std::string input = R"SV(module m #(parameter int P[2] = '{0, 1}, parameter type T = logic [3:0]) ();
localparam logic [7:0] LUT[4] = '{1, 2, 3, 4};
parameter int A[2] = '{0, 1};
localparam int B[2][3] = '{default: 0};
localparam int W = C[1] + $size(A[0]);
parameter int X = 1, Y[2] = '{0, 1};
logic t[2];
endmodule
)SV";
    const std::string expected = R"SV(module m #(
  parameter int P [2] = '{0, 1},
  parameter type T = logic [3:0]
)();
  localparam logic [7:0] LUT [4] = '{1, 2, 3, 4};
  parameter int A [2] = '{0, 1};
  localparam int B [2][3] = '{default: 0};
  localparam int W = C[1] + $size(A[0]);
  parameter int X = 1, Y [2] = '{0, 1};
  logic t [2];
endmodule
)SV";
    CHECK(format_stable(input) == expected);
    CHECK(parses_cleanly(expected));
}

// ---------------------------------------------------------------------------
// Round 6 (FORMAT_BUG_FIX6.md)
// ---------------------------------------------------------------------------

TEST_CASE("formatter regression: a CRLF multi-line define stays verbatim", "[formatter][regression]") {
    // N-1: `\` `\r` `\n` is a continuation.  Missing it reformatted the body
    // as module text, moved the `\` to its own line and spaced the `` paste.
    const std::string lf = "`define REG(n) \\\n"
                           "\tlogic n``_q; \\\n"
                           "  always_ff @(posedge clk) n``_q <= n``_d;\n"
                           "module m;\n"
                           "endmodule\n";
    std::string crlf;
    for (char c : lf) {
        if (c == '\n')
            crlf += '\r';
        crlf += c;
    }
    CHECK(format_stable(lf) == lf);
    // format_source() emits LF; the caller restores the buffer's line ending.
    std::string out = format_stable(crlf);
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    CHECK(out == lf);
}

TEST_CASE("formatter regression: a macro after a name is text of the name's field", "[formatter][regression]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = opts.var_declaration.align = true;
    opts.port_declaration.align_adaptive = opts.var_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width =
        opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width =
            opts.port_declaration.section5_min_width = 0;
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width =
        opts.var_declaration.section3_min_width = opts.var_declaration.section4_min_width = 0;
    // As before for a later name of the line, so for the first.
    const std::string expected = "module m(\n"
                                 "  input  logic a `KEEP,\n"
                                 "  output logic bbbb\n"
                                 ");\n"
                                 "  logic a `KEEP   ;\n"
                                 "  my_t  bb, c `ATT;\n"
                                 "endmodule\n";
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("formatter regression: declaration alignment keeps the declarators of one line together", "[formatter][regression]") {
    // N-2: the name column must not go to the last identifier -- `ready` in
    // `logic valid, ready;`, `N` in `d [N]`.
    FormatOptions opts;
    opts.var_declaration.align = true;
    const std::string input = R"SV(module m;
int a;
logic b;
int unsigned c;
logic [3:0] d [N];
logic valid, ready;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  int                                        a                             ;
  logic                                      b                             ;
  int unsigned                               c                             ;
  logic        [3:0]                         d [N]                         ;
  logic                                      valid, ready                  ;
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a long override list breaks per override and not inside one", "[formatter][regression]") {
    // N-3: the `#(...)` list was never measured, so the only paren the
    // line-length rule found was `.USER_WIDTH(`, broken as a one-argument
    // call and hung at column 98.
    const std::string input = R"SV(module m;
axi_xbar #(.NUM_MASTERS(4), .NUM_SLAVES(8), .ADDR_WIDTH(64), .DATA_WIDTH(512), .ID_WIDTH(8), .USER_WIDTH(16)) u_xbar (.clk(clk));
axi_xbar #(.NUM_MASTERS(4), .NUM_SLAVES(8)) u_short (.clk(clk));
endmodule
)SV";
    const std::string expected = R"SV(module m;
  axi_xbar #(
    .NUM_MASTERS(4),
    .NUM_SLAVES(8),
    .ADDR_WIDTH(64),
    .DATA_WIDTH(512),
    .ID_WIDTH(8),
    .USER_WIDTH(16)
  ) u_xbar(
    .clk(clk)
  );
  axi_xbar #(.NUM_MASTERS(4), .NUM_SLAVES(8)) u_short(
    .clk(clk)
  );
endmodule
)SV";
    FormatOptions o;
    o.column_limit = 100;
    CHECK(format_stable(input, o) == expected);
    CHECK(parses_cleanly(expected));
}

TEST_CASE("formatter regression: an intra-assignment repeat is not a loop", "[formatter][regression]") {
    // N-4: `repeat (n)` right after `<=`/`=` times the assignment; its body
    // was broken onto a line of its own as though it were a loop's.
    const std::string input = R"SV(module m;
initial begin
q <= repeat (2) @(posedge clk) d;
q = repeat (3) @(negedge clk) d;
repeat (4) x = x + 1;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    q <= repeat (2) @(posedge clk) d;
    q = repeat (3) @(negedge clk) d;
    repeat (4)
      x = x + 1;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a call in a brace-less body is measured from its own line", "[formatter][regression]") {
    // N-5: the body wrap ran after the call-break loop, so the call was
    // measured as though it still followed its `if (...)` header.
    const std::string input = R"SV(module m;
initial begin
if (some_long_condition_signal && another_long_condition_signal && third_cond) report_error("ID", "failed");
if (some_long_condition_signal && another_long_condition_signal && third_cond) `uvm_error("ID", "failed")
end
always @(posedge clk_with_a_long_name or negedge rst_with_a_long_name_n or posedge x) q <= compute(a, b);
function (* noinline *) int f(input int x); return x; endfunction
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    if (some_long_condition_signal && another_long_condition_signal && third_cond)
      report_error("ID", "failed");
    if (some_long_condition_signal && another_long_condition_signal && third_cond)
      `uvm_error("ID", "failed")
  end
  always @(posedge clk_with_a_long_name or negedge rst_with_a_long_name_n or posedge x)
    q <= compute(a, b);
  function (* noinline *) int f(input int x);
    return x;
  endfunction
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: sequence property and let formals are declarations and not calls", "[formatter][regression]") {
    // N-6: `name(` after `sequence`/`property`/`let` was laid out as a
    // call.  They follow `function_declaration.*` now, like a function's
    // formals: broken, they take the block layout while the call hangs.
    const std::string input = R"SV(module m;
sequence s_req(sig,
n);
sig ##n !sig;
endsequence
property p_x(a,
b);
@(posedge clk) a |-> s_req(a,
2);
endproperty
let max(a,
b) = (a > b) ? a : b;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sequence s_req(
    sig,
    n
  );
    sig ##n !sig;
  endsequence
  property p_x(
    a,
    b
  );
    @(posedge clk) a |-> s_req(a,
                               2);
  endproperty
  let max(
    a,
    b
  ) = (a > b) ? a : b;
endmodule
)SV";
    FormatOptions opts;
    opts.function_call.layout = "hanging";
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: hanging items line up with the first item after a spaced paren", "[formatter][regression]") {
    // N-7: the hanging column was taken right after `(`, ignoring the space
    // the inside-paren options put there, so every continuation line sat
    // one column left of the first item.
    const std::string input = R"SV(module exprs #(parameter int W = 32, parameter type T = logic) (input logic a);
function int add(int alpha, int beta); return alpha + beta; endfunction
initial x = foo(alpha_arg, beta_arg);
endmodule
)SV";
    // At 32 the calls hang, their lines under the first item after `( `;
    // the parameter list, past the limit hanging, breaks after its `#(`
    // (clang's Align: the items at the ContinuationIndent).
    const std::string expected = R"SV(module exprs #(
    parameter int W = 32,
    parameter type T = logic )(
  input logic a
);
  function int add( int alpha,
                    int beta );
    return alpha + beta;
  endfunction
  initial
    x = foo( alpha_arg,
             beta_arg );
endmodule
)SV";
    FormatOptions opts;
    opts.function_call.layout = "hanging";
    opts.function_call.space_inside_paren = true;
    opts.column_limit = 32;
    opts.function_declaration.layout = "hanging";
    opts.module.parameter_layout = "hanging";
    opts.spacing.space_inside_parens = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the port list paren after a header import sits with its header", "[formatter][regression]") {
    // N-8: the `(` starting a line after `import p::*;` took the body's
    // indent, so it shared a column with its ports and `);` sat left of it.
    const std::string input = R"SV(module pkg_user
import my_pkg::*;
(
input logic a
);
endmodule
module outer;
module inner import p::*; (input a); endmodule
endmodule
)SV";
    const std::string expected = R"SV(module pkg_user
  import my_pkg::*;
(
  input logic a
);
endmodule
module outer;
  module inner
    import p::*;
  (
    input a
  );
  endmodule
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a select after a semicolonless macro line is not a declaration", "[formatter][regression]") {
    // N-9: the macro and the assignment after it read as one
    // `type name [dim]` declaration, so the select was spaced (`mem [0]`).
    // A macro-named type with a plain `;` after its dimensions still is one.
    const std::string input = R"SV(module m;
initial begin
`INIT_PROLOG
mem[0] = 1;
`MY_STMT
mem[1] = 2;
end
`WORD_T mem3 [4];
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    `INIT_PROLOG
    mem[0] = 1;
    `MY_STMT
    mem[1] = 2;
  end
  `WORD_T mem3 [4];
endmodule
)SV";
    FormatOptions opts;
    opts.macros.statement_like.push_back("MY_STMT");
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: rand and randc properties are declarations", "[formatter][regression]") {
    // N-10: `rand`/`randc` qualify a property as `static` does, but neither
    // the declaration aligner nor the declarator-dimension spacing took a
    // line starting with them as a declaration.
    const std::string input = R"SV(class c;
int da[];
rand int ra[];
rand bit [7:0] rb;
randc logic [3:0] rc;
static int s;
endclass
)SV";
    const std::string expected = R"SV(class c;
  int da [];
  rand int ra [];
  rand bit [7:0] rb;
  randc logic [3:0] rc;
  static int s;
endclass
)SV";
    CHECK(format_stable(input) == expected);

    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 12;
    opts.var_declaration.section2_min_width = 8;
    opts.var_declaration.section3_min_width = 6;
    opts.var_declaration.section4_min_width = 4;
    const std::string aligned = R"SV(class c;
  int                 da []     ;
  rand int            ra []     ;
  rand bit    [7:0]   rb        ;
  randc logic [3:0]   rc        ;
  static int          s         ;
endclass
)SV";
    CHECK(format_stable(input, opts) == aligned);
}

TEST_CASE("formatter regression: a relational less-equal on the right is spaced as a comparison", "[formatter][regression]") {
    // N-11: only a `<=` inside parentheses counted as a comparison, so the
    // one after `=`/`assign`/another `<=` took the assignment spacing.
    const std::string input = R"SV(module m;
assign z = a <= b;
always_ff @(posedge clk) begin
q <= d;
q <= a <= b;
y = (a <= b) && c;
end
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";
    CHECK(format_stable(input, opts) == R"SV(module m;
  assign z = a<=b;
  always_ff @(posedge clk) begin
    q <= d;
    q <= a<=b;
    y = (a<=b)&&c;
  end
endmodule
)SV");

    FormatOptions assign_none;
    assign_none.spacing.assignment_operator_spacing = "none";
    CHECK(format_stable(input, assign_none) == R"SV(module m;
  assign z=a <= b;
  always_ff @(posedge clk) begin
    q<=d;
    q<=a <= b;
    y=(a <= b) && c;
  end
endmodule
)SV");
}

TEST_CASE("formatter regression: procedural event at spacing none does not glue an intra-statement event", "[formatter][regression]") {
    // N-12: the `@` option is about the keyword an event control follows
    // (`always@(e)`).  It also closed the `@` up against an assignment
    // operator, a `wait (...)`, a delay and an intra-assignment `repeat`.
    const std::string input = R"SV(module m;
always @(posedge clk) q <= d;
initial begin
q <= @(posedge clk) d;
q = @(negedge clk) d;
q <= repeat (2) @(posedge clk) d;
wait (a) @(posedge clk) q = 2;
#5 @(posedge clk) q = 3;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always@(posedge clk)
    q <= d;
  initial begin
    q <= @(posedge clk) d;
    q = @(negedge clk) d;
    q <= repeat (2) @(posedge clk) d;
    wait(a) @(posedge clk) q = 2;
    #5 @(posedge clk) q = 3;
  end
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.procedural_event_control_at_spacing = "none";
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a replicated assignment pattern binds its multiplier", "[formatter][regression]") {
    // N-13: only a `{` could open a replication, so `'{4{8'hAA}}` came out
    // as `'{4 {8'hAA}}` beside an untouched `{4{8'hAA}}`.
    const std::string input = R"SV(module m;
initial begin
arr = '{4{8'hAA}};
arr = '{2{a, b}};
arr = '{(N){1'b0}};
cat = {4{8'hAA}};
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    arr = '{4{8'hAA}};
    arr = '{2{a, b}};
    arr = '{(N){1'b0}};
    cat = {4{8'hAA}};
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: min typ max colons are spaced as a range and not a ternary", "[formatter][regression]") {
    // N-14: every colon outside `[...]` took the ternary's spacing, so a
    // min:typ:max triple came out as `#(1 : 2 : 3)`.  It follows
    // `range_colon_spacing` now; a real ternary in a delay keeps its own.
    const std::string input = R"SV(module m;
bufif0 #(1:2:3, 4:5:6) b1 (o1, i1, en);
assign #(1:2:3) w = x;
assign #(c ? 1 : 2) v = x;
specify
(posedge CK => (Q +: D)) = (0.15:0.2:0.25, 0.18:0.22:0.3);
endspecify
endmodule
)SV";
    const std::string expected = R"SV(module m;
  bufif0 #(1:2:3, 4:5:6) b1(o1, i1, en);
  assign #(1:2:3) w = x;
  assign #(c ? 1 : 2) v = x;
  specify
    (posedge CK => (Q +: D)) = (0.15:0.2:0.25, 0.18:0.22:0.3);
  endspecify
endmodule
)SV";
    CHECK(format_stable(input) == expected);

    FormatOptions both;
    both.spacing.range_colon_spacing = "both";
    CHECK(format_stable("module m;\nassign #(1:2:3) w = x;\nendmodule\n", both) ==
          "module m;\n  assign #(1 : 2 : 3) w = x;\nendmodule\n");
}

TEST_CASE("formatter regression: binary spacing none separates a unary operator only where it would merge", "[formatter][regression]") {
    // N-15: every unary operator after a binary one kept a space, although
    // only a pair that lexes as one token (`a- -b`, `a& &b`, `a^ ~b`) needs it.
    const std::string input = R"SV(module m;
assign y = a * -b + c & ~d;
assign y = ~&a | ~|b;
assign y = a - -b;
assign y = a + +b;
assign y = a & &b;
assign y = a && &b;
assign y = a ^ ~b;
assign y = a | |b;
assign y = a - !b;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  assign y = a*-b+c&~d;
  assign y = ~&a|~|b;
  assign y = a- -b;
  assign y = a+ +b;
  assign y = a& &b;
  assign y = a&& &b;
  assign y = a^ ~b;
  assign y = a| |b;
  assign y = a-!b;
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";
    CHECK(format_stable(input, opts) == expected);
    CHECK(parses_cleanly(expected));
}

TEST_CASE("formatter regression: an instance array spaces its paren like a plain instance", "[formatter][regression]") {
    // N-16: `u_one(` follows `function_call.space_before_paren`, but an
    // array's `(` after `]` fell through to the default space.
    const std::string input = R"SV(module m;
stage u_arr [3:0] (.a(a));
stage u_one (.a(a));
and g_arr [3:0] (o, a, b);
endmodule
)SV";
    const std::string expected = R"SV(module m;
  stage u_arr[3:0](
    .a(a)
  );
  stage u_one(
    .a(a)
  );
  and g_arr[3:0](o, a, b);
endmodule
)SV";
    CHECK(format_stable(input) == expected);

    FormatOptions spaced;
    spaced.function_call.space_before_paren = true;
    const std::string out = format_stable(input, spaced);
    CHECK(out.find("u_arr[3:0] (") != std::string::npos);
    CHECK(out.find("u_one (") != std::string::npos);
}

TEST_CASE("formatter regression: the last enum item's trailing comment is aligned", "[formatter][regression]") {
    // N-17: enum alignment pads through each item's comma, and the last item
    // has none, so its trailing comment sat right after the value.
    const std::string input = R"SV(typedef enum logic [1:0] {
S_IDLE = 2'b00, // idle
S_RUN = 2'b01, // run
S_ERR = 2'b11 // error
} st_t;
)SV";
    const std::string expected = R"SV(typedef enum logic [1:0] {
  S_IDLE = 2'b00, // idle
  S_RUN  = 2'b01, // run
  S_ERR  = 2'b11  // error
} st_t;
)SV";
    FormatOptions opts;
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    CHECK(format_stable(input, opts) == expected);
}

// ---------------------------------------------------------------------------
// Round 7 (FORMAT_BUG_FIX7.md)
// ---------------------------------------------------------------------------

TEST_CASE("formatter regression: a list after a format-on marker keeps its indent", "[formatter][regression]") {
    // P-1: a verbatim region ends a line.  The first statement after
    // `// verilog_format: on` was measured and indented from inside the region,
    // so its wrapped list sat at column 0.
    const std::string input = R"SV(module m;
  // verilog_format: off
  wire   a  =  1;
  // verilog_format: on
  sub u (
    .a(a),
    .d(d)
  );
  initial begin
    // verilog_format: off
    x  =  1;
    // verilog_format: on
    foo(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb, cccccccccccccccccccccccccc, dddddddddddd);
  end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  // verilog_format: off
  wire   a  =  1;
  // verilog_format: on
  sub u(
    .a(a),
    .d(d)
  );
  initial begin
    // verilog_format: off
    x  =  1;
    // verilog_format: on
    foo(
      aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa,
      bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb,
      cccccccccccccccccccccccccc,
      dddddddddddd
    );
  end
endmodule
)SV";
    FormatOptions o;
    o.column_limit = 100;
    CHECK(format_stable(input, o) == expected);
}

TEST_CASE("formatter regression: ifdef branches that each open a begin count one scope", "[formatter][regression]") {
    // P-2: both branches open the same `begin`; only one is ever compiled, so
    // the scope is opened once.  The second input is the neighbour that must not
    // move: a brace-less body split across the branches.
    {
        const std::string input = R"SV(module m;
`ifdef A
  always_ff @(posedge clk) begin
`else
  always_ff @(posedge clk or negedge rst_n) begin
`endif
    q <= d;
  end
  assign z = 1;
endmodule
)SV";
        const std::string expected = R"SV(module m;
`ifdef A
  always_ff @(posedge clk) begin
`else
  always_ff @(posedge clk or negedge rst_n) begin
`endif
    q <= d;
  end
  assign z = 1;
endmodule
)SV";
        CHECK(format_stable(input) == expected);
    }
    {
        const std::string input = R"SV(module m;
always_comb
`ifdef A
x = 1;
`elsif B
x = 3;
`else
x = 2;
`endif
assign z = 1;
endmodule
)SV";
        const std::string expected = R"SV(module m;
  always_comb
`ifdef A
    x = 1;
`elsif B
    x = 3;
`else
    x = 2;
`endif
  assign z = 1;
endmodule
)SV";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("formatter regression: a case label with a select is not a declaration", "[formatter][regression]") {
    // P-3: `x[0]: y = 1;` read as type `x`, packed dimension `[0]` and
    // declarator `y`.
    const std::string input = R"SV(module m;
logic [7:0] x;
int unsigned cnt;
always_comb begin
case (1'b1)
x[0]: y = 1;
mem[i][j]: y = 2;
default: y = 0;
endcase
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  logic               [7:0]               x                                   ;
  int unsigned                            cnt                                 ;
  always_comb begin
    case (1'b1)
      x[0]: y = 1;
      mem[i][j]: y = 2;
      default: y = 0;
    endcase
  end
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: a parenthesised expression after a clocking or iff paren is not a call", "[formatter][regression]") {
    // P-5: `disable iff (!rst_n) (req && ...)` -- the second paren follows a
    // `)`, which is what an argument list does, but this `)` closes an `iff` or
    // an event control and what follows is an expression.
    {
        const std::string input = R"SV(module m;
ap1: assert property (@(posedge clk) disable iff (!rst_n) (req && some_long_signal_name && another_long_signal_name) |-> ##[1:10] (gnt || timeout_signal_name));
endmodule
)SV";
        const std::string expected = R"SV(module m;
  ap1: assert property (@(posedge clk) disable iff (!rst_n) (req && some_long_signal_name && another_long_signal_name) |-> ##[1:10] (gnt || timeout_signal_name));
endmodule
)SV";
        CHECK(format_stable(input) == expected);
    }
    {
        const std::string input = R"SV(module m;
property p; @(posedge clk) (req, v = d) |-> gnt; endproperty
initial foo(a, b);
endmodule
)SV";
        // The call takes the call's inside-paren space; the sequence's
        // parenthesised expression does not.
        const std::string expected = R"SV(module m;
  property p;
    @(posedge clk) (req, v = d) |-> gnt;
  endproperty
  initial
    foo( a, b );
endmodule
)SV";
        FormatOptions opts;
        opts.function_call.space_inside_paren = true;
        CHECK(format_stable(input, opts) == expected);
    }
}

TEST_CASE("formatter regression: an attribute in front of a brace-less body does not end it", "[formatter][regression]") {
    // P-6: the controlled body was measured from the attribute, so it ended
    // at `*)` and the statement behind it lost its level.
    const std::string input = R"SV(module m;
always @(posedge clk)
  (* full_case *) case (x)
    1: y = 1;
  endcase
always_comb (* mark *) if (a) b = 1; else b = 2;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always @(posedge clk)
    (* full_case *) case (x)
      1: y = 1;
    endcase
  always_comb
    (* mark *) if (a)
      b = 1;
    else
      b = 2;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a select in a sequence or property is not an unpacked dimension", "[formatter][regression]") {
    // P-7: `b[0];` and `d[0] [=2];` end a property expression, not a
    // declaration, and take no space before `[`.
    const std::string input = R"SV(module m;
property p; @(posedge clk) a |-> b[0]; endproperty
sequence s; !gnt ##1 d[0] [=2]; endsequence
endmodule
)SV";
    const std::string expected = R"SV(module m;
  property p;
    @(posedge clk) a |-> b[0];
  endproperty
  sequence s;
    !gnt ##1 d[0][=2];
  endsequence
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a macro-sized literal takes no space before its base", "[formatter][regression]") {
    // P-8: `` `WIDTH'h3 `` is one literal the way `8'h3` is.
    const std::string input = R"SV(module m;
assign a = `WIDTH'h3;
assign b = `W(8)'d1;
assign d = 8'hFF;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  assign a = `WIDTH'h3;
  assign b = `W(8)'d1;
  assign d = 8'hFF;
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a packed dimension after a struct body stays on the brace line", "[formatter][regression]") {
    // P-9: `} [1:0] pair_t;` -- the dimension belongs with the `}` the way
    // the name does.
    const std::string input = R"SV(typedef struct packed { logic a; logic b; } [1:0] pair_t;
typedef struct packed { logic a; } one_t;
)SV";
    const std::string expected = R"SV(typedef struct packed {
  logic a;
  logic b;
} [1:0] pair_t;
typedef struct packed {
  logic a;
} one_t;
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: declaration alignment takes user types and qualifiers", "[formatter][regression]") {
    // P-10: only a leading type keyword was a declaration here, so `req_t r;`
    // and `rand int r;` were skipped.  A wider user type widens its own group
    // of declarations and nothing else: the lines of module `n` keep theirs.  `memory u_mem();` is an instance and is left alone.
    const std::string input = R"SV(module m;
logic [7:0] x;
int a;
req_t req_q, req_d;
pkg::cfg_t cfg;
rand bit [3:0] k;
memory u_mem();
endmodule
module n;
logic [7:0] x;
int a;
endmodule
)SV";
    const std::string expected = R"SV(module m;
  logic      [7:0]                         x                             ;
  int                                      a                             ;
  req_t                                    req_q, req_d                  ;
  pkg::cfg_t                               cfg                           ;
  rand bit   [3:0]                         k                             ;
  memory u_mem();
endmodule
module n;
  logic [7:0]                         x                             ;
  int                                 a                             ;
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: net types, genvar, class qualifiers and parameterized types are declarations", "[formatter][regression]") {
    // P-11: none of these were aligned.  `virtual task`, `virtual class` and
    // a parameterized instance must stay as they are.
    const std::string input = R"SV(virtual class base;
local int b;
protected bit [3:0] p;
virtual my_if vif;
mailbox #(item_c) mbx;
base_c #(int)::this_t h;
virtual task t();
endtask
endclass
module m;
logic [7:0] x;
tri0 t0;
supply0 gnd;
tri [3:0] tb;
genvar g;
memory #(8) u_mem();
endmodule
)SV";
    const std::string expected = R"SV(virtual class base;
  local int                               b                                   ;
  protected bit       [3:0]               p                                   ;
  virtual my_if                           vif                                 ;
  mailbox #(item_c)                       mbx                                 ;
  base_c #(int)::this_t                   h                                   ;
  virtual task t();
  endtask
endclass
module m;
  logic               [7:0]               x                                   ;
  tri0                                    t0                                  ;
  supply0                                 gnd                                 ;
  tri                 [3:0]               tb                                  ;
  genvar                                  g                                   ;
  memory #(8) u_mem();
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: an unpacked dimension is spaced the same in every declaration", "[formatter][regression]") {
    // P-12: the space before `[` was lost after `endfunction`, in a typedef
    // and behind an attribute.
    const std::string input = R"SV(module m;
function void g();
endfunction
int q[$], da[];
typedef int aa_t[string];
typedef req_t r_t[4];
(* ram_style = "block" *) reg [7:0] mem[0:255];
logic u[4];
endmodule
)SV";
    const std::string expected = R"SV(module m;
  function void g();
  endfunction
  int q [$], da [];
  typedef int aa_t [string];
  typedef req_t r_t [4];
  (* ram_style = "block" *) reg [7:0] mem [0:255];
  logic u [4];
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a comment after a function header's paren keeps the arguments indented", "[formatter][regression]") {
    // P-13: the comment forces the list onto separate lines; the arguments
    // take the list indent and `);` the header's.
    const std::string input = R"SV(module m;
function int f( // after paren
    int a,
    int b
);
return a + b;
endfunction
endmodule
)SV";
    const std::string expected = R"SV(module m;
  function int f( // after paren
    int a,
    int b
  );
    return a + b;
  endfunction
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an ifdef inside an event control continues the line", "[formatter][regression]") {
    // P-14: `or negedge rst_n` on its own line inside the `@(...)`.
    const std::string input = R"SV(module m;
always @(posedge clk
`ifdef HAS_RST
         or negedge rst_n
`endif
) begin
q <= d;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  always @(posedge clk
`ifdef HAS_RST
           or negedge rst_n
`endif
  ) begin
    q <= d;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an own-line comment inside a continued expression takes its indent", "[formatter][regression]") {
    // P-15: the comment sat at statement level between two continuation
    // lines.
    const std::string input = R"SV(module m;
initial begin
y = a + // plus
    b - c
    // own-line in expr
    + d;
// statement level
z = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    y = a + // plus
        b - c
        // own-line in expr
        + d;
    // statement level
    z = 1;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: the last port's trailing comment is aligned", "[formatter][regression]") {
    // P-16: the port analogue of N-17 -- the last port has no comma to pad
    // through.
    const std::string input = R"SV(module m (
  input [W-1:0] d, // data in
  output reg [W-1:0] q // data out
);
endmodule
module n (
  input a, // a
  output logic b [3:0] /* blk */
);
endmodule
)SV";
    const std::string expected = R"SV(module m(
  input                   [W-1:0]     d                       , // data in
  output      reg         [W-1:0]     q                         // data out
);
endmodule
module n(
  input                               a                       , // a
  output      logic                   b           [3:0]         /* blk */
);
endmodule
)SV";
    FormatOptions opts;
    opts.port_declaration.align = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: every row leaves room for the blank before a value or a dimension", "[formatter][regression]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = opts.enum_declaration.align = opts.var_declaration.align = true;
    opts.port_declaration.align_adaptive = opts.enum_declaration.align_adaptive = opts.var_declaration.align_adaptive =
        false;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width =
        opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width =
            opts.port_declaration.section5_min_width = 0;
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width =
        opts.var_declaration.section3_min_width = opts.var_declaration.section4_min_width = 0;
    opts.enum_declaration.enum_name_min_width = opts.enum_declaration.enum_value_min_width = 0;
    const std::string input = "module m(\n"
                              "  input logic aaaa    ,\n"
                              "  input logic b    [2]\n"
                              ");\n"
                              "  enum {\n"
                              "    AAAA    ,\n"
                              "    B    = 1\n"
                              "  } e;\n"
                              "  int aaaa    ;\n"
                              "  int b    = 1;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
    // Before a value broken over lines it is a column like any other; what
    // follows that value is a group of its own.
    opts.column_limit = 24;
    const std::string broken = "module m;\n"
                               "  int a    ;\n"
                               "  int bbbb =\n"
                               "      f(\n"
                               "        aaaaaaaaaaaa,\n"
                               "        bbbbbbbbbbbb\n"
                               "      );\n"
                               "  int cc =\n"
                               "      f(\n"
                               "        aaaaaaaaaaaa,\n"
                               "        bbbbbbbbbbbb\n"
                               "      );\n"
                               "endmodule\n";
    CHECK(format_stable(broken, opts) == broken);
}

TEST_CASE("formatter regression: an enum's name minimum is the name's alone", "[formatter][regression]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.enum_declaration.align = opts.enum_declaration.align_adaptive = true;
    opts.enum_declaration.enum_name_min_width = 8;
    opts.enum_declaration.enum_value_min_width = 0;
    const auto in_module = [](const std::string& body) { return "module m;\n  enum {\n" + body + "  } e;\nendmodule\n"; };
    // The blank before `=` comes on top of it only where there is a `=`.
    const std::string own = in_module("    FIFO_ERR = 0,\n    FIFO_BAD,\n    A,\n    B        = 1\n");
    CHECK(format_stable(own, opts) == in_module("    FIFO_ERR = 0,\n    FIFO_BAD,\n    A       ,\n    B        = 1\n"));
    // A minimum for the value is a column every member has, and so the blank:
    // whatever the name's minimum, with a value in the list or none.
    opts.enum_declaration.enum_value_min_width = 2;
    CHECK(format_stable(own, opts) ==
          in_module("    FIFO_ERR = 0 ,\n    FIFO_BAD     ,\n    A            ,\n    B        = 1\n"));
    opts.enum_declaration.align_adaptive = false;
    for (int name_min : {0, 2, 3}) {
        opts.enum_declaration.enum_name_min_width = name_min;
        CHECK(format_stable(in_module("    BBB,\n    A,\n    C\n"), opts) ==
              in_module("    BBB     ,\n    A       ,\n    C\n"));
    }
}

TEST_CASE("formatter regression: the last element's trailing comment follows the column in every list", "[formatter][regression]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = opts.enum_declaration.align = opts.instance.align = opts.modport.align = true;
    opts.port_declaration.align_adaptive = opts.enum_declaration.align_adaptive = opts.instance.align_adaptive =
        opts.modport.align_adaptive = false;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width =
        opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width =
            opts.port_declaration.section5_min_width = 0;
    opts.enum_declaration.enum_name_min_width = opts.enum_declaration.enum_value_min_width = 0;
    opts.instance.instance_port_name_width = opts.instance.instance_port_between_paren_width = 0;
    opts.modport.direction_min_width = opts.modport.signal_min_width = 0;
    const std::string shared = "module m(\n"
                               "  input a , // a\n"
                               "  input bb  // b\n"
                               ");\n"
                               "  sub u (\n"
                               "    .a  (xx), // a\n"
                               "    .bb (y )  // b\n"
                               "  );\n"
                               "  enum {\n"
                               "    AA, // a\n"
                               "    B   // b\n"
                               "  } e;\n"
                               "endmodule\n"
                               "interface i;\n"
                               "  modport p (\n"
                               "    input  aa, // a\n"
                               "    output b   // b\n"
                               "  );\n"
                               "endinterface\n";
    CHECK(format_stable(shared, opts) == shared);
    // Past its own column a row's comment is like any other.
    opts.port_declaration.align_adaptive = opts.enum_declaration.align_adaptive = opts.instance.align_adaptive =
        opts.modport.align_adaptive = true;
    const std::string own = "module m(\n"
                            "  input a, // a\n"
                            "  input bb // b\n"
                            ");\n"
                            "  sub u (\n"
                            "    .a (xx), // a\n"
                            "    .bb (y) // b\n"
                            "  );\n"
                            "  enum {\n"
                            "    AA, // a\n"
                            "    B // b\n"
                            "  } e;\n"
                            "endmodule\n"
                            "interface i;\n"
                            "  modport p (\n"
                            "    input  aa, // a\n"
                            "    output b // b\n"
                            "  );\n"
                            "endinterface\n";
    CHECK(format_stable(own, opts) == own);
}

TEST_CASE("formatter regression: a leading comma after a line comment stays with its item", "[formatter][regression]") {
    // P-17: the comma cannot move up behind the `//` comment, and breaking
    // after it left `,` alone on a line.
    const std::string input = R"SV(module n (input a // c
  , input b
);
endmodule
)SV";
    const std::string expected = R"SV(module n(
  input a // c
  , input b
);
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a leading comma after an own-line comment stays with its item", "[formatter][regression]") {
    // The comment's kind does not matter: its line has ended, so the comma
    // starts the next one, in every kind of list.
    struct Case {
        const char* before;
        const char* after;
        const char* expected;
    };
    const Case cases[] = {
        {"module m(\ninput a\n", ", input b\n);\nendmodule\n",
         "module m(\n  input a\n  COMMENT\n  , input b\n);\nendmodule\n"},
        {"module m;\nsub u(\n.a(a)\n", ", .b(b)\n);\nendmodule\n",
         "module m;\n  sub u(\n    .a(a)\n    COMMENT\n    , .b(b)\n  );\nendmodule\n"},
        {"module m;\ntypedef enum {\nA\n", ", B\n} e_t;\nendmodule\n",
         "module m;\n  typedef enum {\n    A\n    COMMENT\n    , B\n  } e_t;\nendmodule\n"},
        {"module m;\nassign x = foo(a\n", ", b);\nendmodule\n",
         "module m;\n  assign x = foo(\n               a\n               COMMENT\n               , b\n             );\nendmodule\n"},
    };
    for (const Case& c : cases) {
        for (const std::string comment : {"// c", "/* c */"}) {
            CAPTURE(c.before, comment);
            std::string expected = c.expected;
            expected.replace(expected.find("COMMENT"), 7, comment);
            CHECK(format_stable(std::string(c.before) + comment + "\n" + c.after) == expected);
        }
    }
}

TEST_CASE("formatter regression: a second declarator inside a parameter list is not an assignment line", "[formatter][regression]") {
    // P-18: `D2 = 4` continues the `parameter` above it; statement alignment
    // padded its `=` as if it began a statement.
    const std::string input = R"SV(module m #(
  parameter W2 = DATA_W * 2, D2 = 4,
  parameter real R = 1.5
) (input logic clk);
assign a = 1;
assign bbb = 2;
endmodule
)SV";
    const std::string expected = R"SV(module m #(
  parameter W2 = DATA_W * 2,
  D2 = 4,
  parameter real R = 1.5
)(
  input logic clk
);
  assign a   = 1;
  assign bbb = 2;
endmodule
)SV";
    FormatOptions opts;
    opts.statement.align = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: first_match takes no space before its paren", "[formatter][regression]") {
    // P-20: `first_match(s)` is spelled like a call.
    const std::string input = R"SV(module m;
sequence s; first_match(a ##[1:3] b) ##1 c; endsequence
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sequence s;
    first_match(a ##[1:3] b) ##1 c;
  endsequence
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: begin_newline moves a struct or union brace, by design", "[formatter][regression]") {
    // P-21 was reported as a bug and is not one: `begin_newline` puts every
    // block-opening brace on its own line, a struct or union body's included.
    // An enum's `{` holds a list, not a block, and stays.  Do not "fix" this.
    const std::string input = R"SV(typedef struct packed { logic a; } s_t;
typedef union packed { logic [1:0] a; logic [1:0] b; } u_t;
typedef enum logic { A, B } e_t;
module m;
always_comb begin
x = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(typedef struct packed
{
  logic a;
} s_t;
typedef union packed
{
  logic [1:0] a;
  logic [1:0] b;
} u_t;
typedef enum logic {
  A,
  B
} e_t;
module m;
  always_comb
  begin
    x = 1;
  end
endmodule
)SV";
    FormatOptions opts;
    opts.statement.begin_newline = true;
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("formatter regression: the call length check counts the line's indentation", "[formatter][regression]") {
    FormatOptions o;
    o.column_limit = 100;
    // P-4: WrapPass measured a line from its first token, so a call was only
    // broken at `line_length` plus its own indent.  The first line is 101
    // columns wide with its `;` and is broken; the second is 100 and is not.
    {
        const std::string input = R"SV(module m;
function automatic int f();
return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argumen);
return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argume);
endfunction
endmodule
)SV";
        const std::string expected = R"SV(module m;
  function automatic int f();
    return compute_something(
             argument_one_long,
             argument_two_long,
             argument_three_long_xyz,
             argumen
           );
    return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argume);
  endfunction
endmodule
)SV";
        CHECK(format_stable(input, o) == expected);
    }
    {
        const std::string input = R"SV(package p;
function automatic int f();
if (a) begin
return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argum);
return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argu);
end
endfunction
endpackage
)SV";
        const std::string expected = R"SV(package p;
  function automatic int f();
    if (a) begin
      return compute_something(
               argument_one_long,
               argument_two_long,
               argument_three_long_xyz,
               argum
             );
      return compute_something(argument_one_long, argument_two_long, argument_three_long_xyz, argu);
    end
  endfunction
endpackage
)SV";
        CHECK(format_stable(input, o) == expected);
    }
}

TEST_CASE("formatter regression: several leading comments break in one run", "[formatter][regression]") {
    // Q-1: only the first comment was own-line, so each run split one more.
    const std::string input = R"SV(module m;
/* a */ /* b */ /* c */ assign x = 1;
/* d */ // e
assign y = 1; /* f */ /* g */
endmodule
)SV";
    const std::string expected = R"SV(module m;
  /* a */
  /* b */
  /* c */
  assign x = 1;
  /* d */
  // e
  assign y = 1; /* f */ /* g */
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: a select in a later argument is not a declarator's dimension", "[formatter][regression]") {
    // Q-3: `w[i][j]` counted as three names, which made `a[i]` a later
    // declarator of a declaration and spaced it `a [i]`.
    const std::string input = R"SV(module m;
initial begin
f(w[i][j], a[i], a[j]);
x = g(w[i], a[i][j], b[k]);
end
and g1(w[i][j], a[i], a[j]);
logic a [3], b [4];
my_t [N-1:0] c [2], d [3];
endmodule
)SV";
    const std::string expected = R"SV(module m;
  initial begin
    f(w[i][j], a[i], a[j]);
    x = g(w[i], a[i][j], b[k]);
  end
  and g1(w[i][j], a[i], a[j]);
  logic a [3], b [4];
  my_t [N-1:0] c [2], d [3];
endmodule
)SV";
    CHECK(format_stable(input) == expected);
}

TEST_CASE("formatter regression: an expression statement led by a select is not a declaration", "[formatter][regression]") {
    // Q-2: `data[0] < data[1];` read as type `data`, packed dimension `[0]`
    // and a declarator, and was padded into the declaration columns.
    const std::string input = R"SV(class c;
rand bit [7:0] data[4];
my_t [3:0] x;
constraint c_d { data[0] < data[1]; foreach (data[i]) { if (i > 0) data[i] > data[i-1]; } }
endclass
module m;
sequence s; a[0] ##1 b[1]; endsequence
property p; a[0] |-> b[1]; endproperty
endmodule
)SV";
    for (const bool widths : {false, true}) {
        FormatOptions opts;
        opts.var_declaration.align = true;
        if (widths) {
            opts.var_declaration.align_adaptive = true;
            opts.var_declaration.section1_min_width = 20;
            opts.var_declaration.section2_min_width = 20;
            opts.var_declaration.section3_min_width = 20;
            opts.var_declaration.section4_min_width = 16;
        }
        const std::string out = format_stable(input, opts);
        INFO(out);
        CHECK(out.find("    data[0] < data[1];\n") != std::string::npos);
        CHECK(out.find("        data[i] > data[i-1];\n") != std::string::npos);
        CHECK(out.find("    a[0] ##1 b[1];\n") != std::string::npos);
        CHECK(out.find("    a[0] |-> b[1];\n") != std::string::npos);
        // The real declarations beside them are still aligned.
        CHECK(out.find("  my_t [3:0] x;") == std::string::npos);
        CHECK(out.find("  rand bit [7:0] data") == std::string::npos);
    }
}

TEST_CASE("formatter regression: an instance after a keyword-closed item is an instance", "[formatter][regression]") {
    // Q-5: `endclocking` was not an item boundary, so the instance after it
    // was laid out as a call and stayed on one line.
    const std::string input = R"SV(module m;
clocking cb @(posedge clk); input a; endclocking
sub u2(.a(a), .b(b));
clocking cc @(posedge clk); input a; endclocking : cc
sub u3(.a(a), .b(b));
covergroup cg; coverpoint x; endgroup
sub u4(.a(a), .b(b));
property p; a |-> b; endproperty
sub u5(.a(a), .b(b));
sequence s; a ##1 b; endsequence
sub u6(.a(a), .b(b));
specify (a => b) = 1; endspecify
sub u7(.a(a), .b(b));
class k; endclass
sub u8(.a(a), .b(b));
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  clocking cb @(posedge clk);
    input a;
  endclocking
  sub u2(
    .a(a),
    .b(b)
  );
  clocking cc @(posedge clk);
    input a;
  endclocking: cc
  sub u3(
    .a(a),
    .b(b)
  );
  covergroup cg;
    coverpoint x;
  endgroup
  sub u4(
    .a(a),
    .b(b)
  );
  property p;
    a |-> b;
  endproperty
  sub u5(
    .a(a),
    .b(b)
  );
  sequence s;
    a ##1 b;
  endsequence
  sub u6(
    .a(a),
    .b(b)
  );
  specify
    (a => b) = 1;
  endspecify
  sub u7(
    .a(a),
    .b(b)
  );
  class k;
  endclass
  sub u8(
    .a(a),
    .b(b)
  );
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: covergroup and checker formals are a declaration's", "[formatter][regression]") {
    // Q-8: covergroup and checker formals were laid out like a call's
    // arguments.  Broken, they take the declaration's block layout while
    // the calls beside them hang.
    const std::string input = R"SV(module m;
covergroup cg(int lo,
int hi) @(posedge clk); coverpoint x; endgroup
function int f(int lo, int hi); return lo; endfunction
initial begin cg_inst = new(1,
2); foo(a,
b); end
chk u_chk(clk, a, b);
endmodule
checker chk(logic clk,
logic a, b); endchecker
)SV";
    FormatOptions opts;
    opts.function_call.layout = "hanging";
    const std::string expected = R"SV(
module m;
  covergroup cg(
    int lo,
    int hi
  ) @(posedge clk);
    coverpoint x;
  endgroup
  function int f(int lo, int hi);
    return lo;
  endfunction
  initial begin
    cg_inst = new(1,
                  2);
    foo(a,
        b);
  end
  chk u_chk(
    clk,
    a,
    b
  );
endmodule
checker chk(
  logic clk,
  logic a,
  b
);
endchecker
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: strong and weak take no space, a tagged pattern keeps one", "[formatter][regression]") {
    // Q-13: `strong (s)` beside `first_match(s)`, and `tagged Pair'{...}`
    // written as if `Pair` were a cast's type.
    const std::string input = R"SV(module m;
property p6; req |-> strong(##[1:$] gnt); endproperty
property p7; req |-> weak(gnt[*1:$]); endproperty
initial begin u = tagged Pair '{.a, .b}; v = tagged Valid 5; w = my_t'{1, 2}; x = int'(y); end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  property p6;
    req |-> strong(##[1:$] gnt);
  endproperty
  property p7;
    req |-> weak(gnt[*1:$]);
  endproperty
  initial begin
    u = tagged Pair '{.a, .b};
    v = tagged Valid 5;
    w = my_t'{1, 2};
    x = int'(y);
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: the widest instance connection closes without padding", "[formatter][regression]") {
    // Q-7: a connection holding a select or a call was measured wider than
    // it renders, so the widest row came out as `.a (a[n] )`.
    const std::string input = R"SV(module m;
sub u (.a(a[n]), .b(b));
sub v (.a(x), .b(f(x, y)));
sub w (.c(c[3:0]), .d(d));
sub x (.c({a, b[1]}), .d(d), .e(), .f(p.q[2] + 1), .g(g(h(1), 2)));
endmodule
)SV";
    FormatOptions opts;
    opts.instance.align = true;
    const std::string expected = R"SV(
module m;
  sub u (
    .a (a[n]),
    .b (b   )
  );
  sub v (
    .a (x      ),
    .b (f(x, y))
  );
  sub w (
    .c (c[3:0]),
    .d (d     )
  );
  sub x (
    .c ({a, b[1]} ),
    .d (d         ),
    .e (          ),
    .f (p.q[2] + 1),
    .g (g(h(1), 2))
  );
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    // With padding inside the parens the column includes it, or the widest
    // row overruns the others.
    opts.spacing.space_inside_parens = true;
    opts.spacing.space_inside_dimension_brackets = true;
    const std::string spaced = format_stable("module m;\nsub u (.a(a[0]), .b(b[1][2]), .c(c));\nendmodule\n", opts);
    INFO(spaced);
    CHECK(spaced.find("    .a ( a[ 0 ]      ),\n"
                      "    .b ( b[ 1 ][ 2 ] ),\n"
                      "    .c ( c           )\n") != std::string::npos);
}

TEST_CASE("formatter regression: a user-typed parameter joins its alignment group", "[formatter][regression]") {
    // Q-9: `localparam my_t B = 2;` holds two names and was skipped like
    // `packet_t v = f();`, which also split the group around it.
    const std::string input = R"SV(module m #(parameter my_t P = 1, parameter int QQQ = 2) ();
localparam int A = 1;
localparam my_t BBBB = 2;
localparam int CC = 3;
localparam int unsigned DDDDD = 3;
localparam pkg::t D = 4;
parameter state_e INIT = IDLE;
packet_t v = f();
x = 1;
endmodule
)SV";
    FormatOptions opts;
    opts.statement.align = true;
    const std::string expected = R"SV(
module m #(
  parameter my_t P = 1,
  parameter int QQQ = 2
)();
  localparam int A              = 1;
  localparam my_t BBBB          = 2;
  localparam int CC             = 3;
  localparam int unsigned DDDDD = 3;
  localparam pkg::t D           = 4;
  parameter state_e INIT        = IDLE;
  packet_t v = f();
  x = 1;
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: a DPI alias is not an assignment line", "[formatter][regression]") {
    // Q-11: the `=` of `import "DPI-C" c_name = function ...` was aligned
    // with the assignments below it and set their column.
    const std::string input = R"SV(module m;
import "DPI-C" c_name = function void sv_alias(string s);
export "DPI-C" c_exp = function sv_fn;
assign aaaa = 1;
assign b = 2;
endmodule
)SV";
    FormatOptions opts;
    opts.statement.align = true;
    const std::string expected = R"SV(
module m;
  import "DPI-C" c_name = function void sv_alias(string s);
  export "DPI-C" c_exp = function sv_fn;
  assign aaaa = 1;
  assign b    = 2;
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

// The break between two modport items goes after the comments that trail the
// `),` on its line; a comment with code after it leads the next item.
TEST_CASE("formatter regression: a comment after a modport item's comma stays on its line",
          "[formatter][regression]") {
    struct Case {
        const char* between;  // after the first item's `)`
        const char* expected; // ... as formatted, up to the second item's name
    };
    const Case cases[] = {
        {", // c\n", ", // c\n  "},
        {", /* c */\n", ", /* c */\n  "},
        {", /* c */ // d\n", ", /* c */ // d\n  "},
        {", /* c */ ", ",\n  /* c */ "},
        {", // c\n/* d */ ", ", // c\n  /* d */ "},
        {",\n// own\n", ",\n  // own\n  "},
        {" /* c */, ", " /* c */,\n  "},
    };
    for (const Case& c : cases) {
        CAPTURE(c.between);
        const std::string src =
            std::string("interface i;\nmodport m1 (input a)") + c.between + "m2 (input b);\nendinterface\n";
        const std::string want = std::string("interface i;\n  modport m1 (\n    input a\n  )") + c.expected +
                                 "m2 (\n    input b\n  );\nendinterface\n";
        const std::string out = format_source(src, FormatOptions{});
        CHECK(out == want);
        CHECK(format_source(out, FormatOptions{}) == out);
    }
    // A format-off marker is such a comment; on a line of its own it opened
    // the region one line later, and the file was refused.
    const std::string off = "interface i;\n  modport m1 (\n    input a\n  ), // verilog_format: off\n"
                            "m2 (input b);\n// verilog_format: on\nendinterface\n";
    CHECK(format_source("interface i;\nmodport m1 (input a), // verilog_format: off\n"
                        "m2 (input b);\n// verilog_format: on\nendinterface\n",
                        FormatOptions{}) == off);
    CHECK(format_source(off, FormatOptions{}) == off);
}

// A comma after a `//` leads the next item, between two modport items as in
// any list, and that line starts at the item's column.
TEST_CASE("formatter regression: a comma that starts a line leads the next modport item", "[formatter][regression]") {
    struct Case {
        const char* between;
        const char* expected;
    };
    const Case cases[] = {
        {" // c\n, ", " // c\n  , "},
        {"\n// c\n, ", "\n  // c\n  , "},
        {"\n`ifdef X\n`endif\n, ", "\n`ifdef X\n`endif\n  , "},
        {" // c\n, // d\n", " // c\n  , // d\n  "},
        {" /* c */, ", " /* c */,\n  "},
    };
    for (const Case& c : cases) {
        CAPTURE(c.between);
        const std::string src = std::string("interface i;\nmodport m1 (input a)") + c.between +
                                "m2 (input b), m3 (input d);\nendinterface\n";
        const std::string want = std::string("interface i;\n  modport m1 (\n    input a\n  )") + c.expected +
                                 "m2 (\n    input b\n  ),\n  m3 (\n    input d\n  );\nendinterface\n";
        const std::string out = format_source(src, FormatOptions{});
        CHECK(out == want);
        CHECK(format_source(out, FormatOptions{}) == out);
    }
}

// A format-off region ends its lines as a comment does: the `with` block that
// holds it breaks after its `{`, in a macro argument that holds statements too.
TEST_CASE("formatter regression: a format-off region breaks the constraint block around it",
          "[formatter][regression]") {
    const std::string src = "module m;\ninitial begin\n"
                            "`CHK(x = 1; assert(r.randomize() with { a < 1;\n"
                            "// verilog_format: off\n  b  < 2;\n// verilog_format: on\n});, y)\n"
                            "end\nendmodule\n";
    const std::string out = format_source(src, FormatOptions{});
    INFO(out);
    CHECK(out.find("with {\n") != std::string::npos);
    CHECK(out.find("\n// verilog_format: off\n  b  < 2;\n// verilog_format: on\n") != std::string::npos);
    CHECK(format_source(out, FormatOptions{}) == out);
}

TEST_CASE("formatter regression: a modport comma follows a multi-line prototype", "[formatter][regression]") {
    // Q-12: the prototype's whole width went into the signal column, so
    // the comma after its closing `)` was padded far to the right.
    const std::string input = R"SV(interface i;
modport mp (input a, import task send(input int x, output bit ok), output b);
modport m2 (input a, import task t(input int x), output bbbbbbbbbbbbb, cc);
endinterface
)SV";
    FormatOptions opts;
    opts.indent_size = 4;
    opts.default_indent_level_inside_outmost_block = 0;
    opts.modport.align = true;
    opts.modport.align_adaptive = true;
    opts.modport.direction_min_width = 15;
    opts.modport.signal_min_width = 10;
    opts.function_declaration.layout = "block";
    // The prototypes break; `output bbbbbbbbbbbbb, cc` aligned is past it.
    opts.column_limit = 30;
    const std::string expected = R"SV(
interface i;
modport mp (
    input          a         ,
    import         task send(
        input int x,
        output bit ok
    ),
    output         b
);
modport m2 (
    input          a         ,
    import         task t(
        input int x
    ),
    output bbbbbbbbbbbbb, cc
);
endinterface
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    // A prototype that stays on its line is still an aligned item.
    FormatOptions plain;
    plain.modport.align = true;
    const std::string out = format_stable(input, plain);
    INFO(out);
    CHECK(out.find("    import task t(input int x),\n"
                   // Names sharing a row keep their commas (S-4).
                   "    output bbbbbbbbbbbbb, cc\n") != std::string::npos);
}

TEST_CASE("formatter regression: a comment ending its line stays with the comma before it", "[formatter][regression]") {
    // Q-6: `rst_n, /* reset */` moved in front of the next port and read as
    // describing it.  A comment with code after it on its line still leads
    // that code.
    const std::string input = R"SV(module m (
  input logic clk,
  input logic rst_n, /* reset */
  output logic q, /* lead */ output logic r,
  /* own */ output logic s
);
typedef enum { A, /* ea */
  B, /* eb */ C } e_t;
sub u (.a(a), /* ca */
  .b(b));
initial foo(a, b, /* second */
  c);
endmodule
)SV";
    FormatOptions opts;
    const std::string expected = R"SV(
module m(
  input logic clk,
  input logic rst_n, /* reset */
  output logic q,
  /* lead */ output logic r,
  /* own */ output logic s
);
  typedef enum {
    A, /* ea */
    B,
    /* eb */ C
  } e_t;
  sub u(
    .a(a), /* ca */
    .b(b)
  );
  initial
    foo(
      a,
      b, /* second */
      c
    );
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: a comment between call arguments breaks the whole list", "[formatter][regression]") {
    // Q-10: the comment forced one break and the rest of the list was
    // joined after it at a single indent.
    const std::string input = R"SV(module m;
initial begin
foo(a, // first
  b, c);
x = bar(aaaa, bbbb, // why
  cccc, dddd, eeee);
baz(a, b); // after
qux(a,
  // own
  b);
end
endmodule
)SV";
    const std::string block = R"SV(
module m;
  initial begin
    foo(
      a, // first
      b,
      c
    );
    x = bar(
          aaaa,
          bbbb, // why
          cccc,
          dddd,
          eeee
        );
    baz(a, b); // after
    qux(
      a,
      // own
      b
    );
  end
endmodule
)SV";
    CHECK(format_stable(input) == block.substr(1));

    FormatOptions opts;
    opts.function_call.layout = "hanging";
    const std::string hanging = R"SV(
module m;
  initial begin
    foo(a, // first
        b,
        c);
    x = bar(aaaa,
            bbbb, // why
            cccc,
            dddd,
            eeee);
    baz(a, b); // after
    qux(a,
        // own
        b);
  end
endmodule
)SV";
    CHECK(format_stable(input, opts) == hanging.substr(1));
}

TEST_CASE("formatter regression: var alignment leaves a body port declaration to the port aligner", "[formatter][regression]") {
    // Q-4: with port_declaration.align off, a non-ANSI `input a, b;` was
    // half placed by the variable aligner: `input       a,  b          ;`.
    const std::string input = R"SV(module m(a, b, c, d, e, f);
input a, b;
input [7:0] c;
output d;
input logic e;
output logic [3:0] f, g;
wire [3:0] w;
function automatic int fn;
input [3:0] x;
reg [3:0] t;
fn = x;
endfunction
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    const std::string expected = R"SV(
module m(
  a,
  b,
  c,
  d,
  e,
  f
);
  input a, b;
  input [7:0] c;
  output d;
  input logic e;
  output logic [3:0] f, g;
  wire [3:0]                         w                             ;
  function automatic int fn;
    input [3:0] x;
    reg [3:0]                         t                             ;
    fn = x;
  endfunction
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    // With the port aligner on, the same lines take its columns as before.
    opts.port_declaration.align = true;
    const std::string both = R"SV(
module m(
  a,
  b,
  c,
  d,
  e,
  f
);
  input                               a, b                    ;
  input                   [7:0]       c                       ;
  output                              d                       ;
  input       logic                   e                       ;
  output      logic       [3:0]       f, g                    ;
  wire [3:0]                         w                             ;
  function automatic int fn;
    input                   [3:0]       x                       ;
    reg [3:0]                         t                             ;
    fn = x;
  endfunction
endmodule
)SV";
    CHECK(format_stable(input, opts) == both.substr(1));
}

TEST_CASE("formatter regression: an attribute-led declaration joins the declaration columns", "[formatter][regression]") {
    // Q-14: the line starts with `(*`, so the declaration aligners passed
    // over it and it sat unaligned between its neighbours.
    const std::string input = R"SV(module m;
logic [7:0] a;
(* keep *) logic dbg;
logic signed [3:0] bb;
(* ram_style = "block", very_long_attribute_name = "x" *) reg [7:0] mem [256];
(* dont_touch *) sub u_s (.a(a));
(* keep *) my_t [1:0] ut = 0;
(* full_case *) case (x) 1: y = 1; endcase
endmodule
)SV";
    FormatOptions opts;
    opts.var_declaration.align = true;
    const std::string defaults = R"SV(
module m;
  logic        [7:0]                         a                             ;
  (* keep *) logic                           dbg                           ;
  logic signed [3:0]                         bb                            ;
  (* ram_style = "block", very_long_attribute_name = "x" *) reg [7:0] mem [256];
  (* dont_touch *) sub u_s(
    .a(a)
  );
  (* keep *) my_t [1:0]              ut                            = 0;
  (* full_case *) case (x)
    1: y = 1;
  endcase
endmodule
)SV";
    CHECK(format_stable(input, opts) == defaults.substr(1));

    opts.var_declaration.align_adaptive = true;
    opts.var_declaration.section1_min_width = 20;
    opts.var_declaration.section2_min_width = 20;
    opts.var_declaration.section3_min_width = 20;
    opts.var_declaration.section4_min_width = 16;
    const std::string sections = R"SV(
module m;
  logic               [7:0]               a                                   ;
  (* keep *) logic                        dbg                                 ;
  logic signed        [3:0]               bb                                  ;
  (* ram_style = "block", very_long_attribute_name = "x" *) reg [7:0] mem [256];
  (* dont_touch *) sub u_s(
    .a(a)
  );
  (* keep *) my_t     [1:0]               ut                  = 0             ;
  (* full_case *) case (x)
    1: y = 1;
  endcase
endmodule
)SV";
    CHECK(format_stable(input, opts) == sections.substr(1));
}

TEST_CASE("formatter regression: every comparison, power and equivalence operator is binary", "[formatter][regression]") {
    // R-3: `===`, `!==`, `==?`, `!=?`, `**` and `<->` were missing from the
    // binary-operator set, so a line broken at one got no continuation
    // indent and `binary_operator_spacing` skipped them.
    const std::string input = R"SV(module m;
assign a = b && // c1
c;
assign a = b === // c2
c;
assign a = b // c3
<-> c;
assign a = b ** // c4
c;
assign a = b // c5
!=? c;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign a = b && // c1
             c;
  assign a = b === // c2
             c;
  assign a = b // c3
             <-> c;
  assign a = b ** // c4
             c;
  assign a = b // c5
             !=? c;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));

    FormatOptions opts;
    opts.spacing.binary_operator_spacing = "none";
    const std::string tight_input = R"SV(module m;
assign a = b != c; assign a = b !== c; assign a = b ==? c; assign a = b !=? c;
assign a = b ** c; assign a = b <-> c; assign a = b === -c; assign a = b ** -1;
endmodule
)SV";
    const std::string tight = R"SV(
module m;
  assign a = b!=c;
  assign a = b!==c;
  assign a = b==?c;
  assign a = b!=?c;
  assign a = b**c;
  assign a = b<->c;
  assign a = b===-c;
  assign a = b**-1;
endmodule
)SV";
    CHECK(format_stable(tight_input, opts) == tight.substr(1));
}

TEST_CASE("formatter regression: a method named by a keyword is called without a space", "[formatter][regression]") {
    // R-5: `unique`, `and`, `or` and `xor` are array methods as well as
    // keywords, and the call rule only knew identifier-like callees.
    const std::string input = R"SV(module m;
initial begin
u = q.unique(); v = q.and(); w = q.or() with (item); x = q.xor(); y = q.min();
unique case (a) 1: b = 1; endcase
@(a or (b));
end
sub u_s (.a(a), .b (b));
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    u = q.unique();
    v = q.and();
    w = q.or() with (item);
    x = q.xor();
    y = q.min();
    unique case (a)
      1: b = 1;
    endcase
    @(a or (b));
  end
  sub u_s(
    .a(a),
    .b(b)
  );
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));

    FormatOptions opts;
    opts.function_call.space_before_paren = true;
    CHECK(format_stable("module m;\ninitial u = q.unique();\nendmodule\n", opts) ==
          "module m;\n  initial\n    u = q.unique ();\nendmodule\n");
}

TEST_CASE("formatter regression: an unpacked dimension is spaced whatever type leads the declaration", "[formatter][regression]") {
    // R-9: `logic a [2]` but `tri t[2]`, `local int x[2]`, `my_if.mp i[2]`,
    // `mailbox #(int) mb[2]` and `struct {...} s[4]`.
    const std::string input = R"SV(module m;
logic a[2]; my_t mt[2];
tri t[2]; supply0 g[2]; var v[2]; interconnect ic[2]; my_if.mp ifa[2]; mailbox #(int) mb[2];
struct { int x; } sb[4];
enum {P, Q} en[2];
initial begin
foo.bar[3:0] = x; w = obj.arr[i].fld[3:0]; q[0] <= d; #(D) m[0] = x; x = a.b[2];
end
sub #(.W(8)) u[3:0] (.a(a));
endmodule
class c;
static local int z[2]; local int x[2]; protected bit y[2];
endclass
)SV";
    const std::string expected = R"SV(
module m;
  logic a [2];
  my_t mt [2];
  tri t [2];
  supply0 g [2];
  var v [2];
  interconnect ic [2];
  my_if.mp ifa [2];
  mailbox #(int) mb [2];
  struct {
    int x;
  } sb [4];
  enum {
    P,
    Q
  } en [2];
  initial begin
    foo.bar[3:0] = x;
    w = obj.arr[i].fld[3:0];
    q[0] <= d;
    #(D) m[0] = x;
    x = a.b[2];
  end
  sub #(.W(8)) u[3:0](
    .a(a)
  );
endmodule
class c;
  static local int z [2];
  local int x [2];
  protected bit y [2];
endclass
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a comment after an opening brace keeps its space", "[formatter][regression]") {
    // R-10: `typedef enum {// open` -- the no-space-after-`{` rule reached
    // the comment, which a struct's block brace already escaped.
    const std::string input = R"SV(module m;
typedef enum { // open
A0, A1 } e_t;
typedef struct packed { // s
logic a; } s_t;
assign x = {/* c */ a, b}; assign y = {/* only */}; assign w = {a, /* d */ b};
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  typedef enum { // open
    A0,
    A1
  } e_t;
  typedef struct packed { // s
    logic a;
  } s_t;
  assign x = { /* c */ a, b};
  assign y = {/* only */};
  assign w = {a, /* d */ b};
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: the item after a statement block's brace starts a line", "[formatter][regression]") {
    // R-2: `} name` was kept together for every `}`, which is right only for
    // the declarator after a struct, union or enum body.
    const std::string input = R"SV(class c;
constraint c2 { foreach (arr[i]) { arr[i] > 0; } a == 1; if (a) { b == 1; } else { b == 2; } d == 3; a -> { b == 1; } e == 4; }
covergroup cg;
cx: cross cp, cp2 { bins x = binsof(cp); } cy: cross cp, cp2;
endgroup
struct { int x; } sa; struct packed { logic y; } [1:0] sb; enum { A, B } ea;
endclass
)SV";
    const std::string expected = R"SV(
class c;
  constraint c2 {
    foreach (arr[i]) {
      arr[i] > 0;
    }
    a == 1;
    if (a) {
      b == 1;
    }
    else {
      b == 2;
    }
    d == 3;
    a -> {
      b == 1;
    }
    e == 4;
  }
  covergroup cg;
    cx: cross cp, cp2 {
      bins x = binsof(cp);
    }
    cy: cross cp, cp2;
  endgroup
  struct {
    int x;
  } sa;
  struct packed {
    logic y;
  } [1:0] sb;
  enum {
    A,
    B
  } ea;
endclass
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: an empty constraint or coverpoint body stays closed", "[formatter][regression]") {
    // R-4: `constraint c {}` was split after `{`, and its `}` -- closing a
    // brace nothing had classified as a block -- took a continuation indent.
    const std::string input = R"SV(class c;
constraint c6 {}
constraint c7 { }
constraint c9 {
// own
}
covergroup cg; cp: coverpoint a {} cq: coverpoint b { } cr: coverpoint c; endgroup
endclass
)SV";
    const std::string expected = R"SV(
class c;
  constraint c6 {}
  constraint c7 {}
  constraint c9 {
    // own
  }
  covergroup cg;
    cp: coverpoint a {}
    cq: coverpoint b {}
    cr: coverpoint c;
  endgroup
endclass
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    FormatOptions opts;
    opts.statement.begin_newline = true;
    const std::string bnl = format_stable(input, opts);
    CHECK(bnl.find("constraint c6 {}\n") != std::string::npos);
    CHECK(bnl.find("  {\n    // own\n  }\n") != std::string::npos);
}

TEST_CASE("formatter regression: a dist list inside an inline constraint stays on its line", "[formatter][regression]") {
    // R-6: the inline `with { ... }` of a condition is kept on one line, and
    // the `dist` list inside it was expanded anyway.
    const std::string input = R"SV(class c;
task t();
if (!randomize(x) with { x < 9; x dist {1:=1, 2:=2}; }) $error("f");
randomize(x) with { x dist {1:=1, 2:=2}; };
endtask
endclass
)SV";
    const std::string expected = R"SV(
class c;
  task t();
    if (!randomize(x) with { x < 9; x dist {1 := 1, 2 := 2}; })
      $error("f");
    randomize(x) with {
      x dist {
        1 := 1,
        2 := 2
      };
    };
  endtask
endclass
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    FormatOptions opts;
    opts.statement.begin_newline = true;
    CHECK(format_stable(input, opts).find("with { x < 9; x dist {1 := 1, 2 := 2}; })\n") != std::string::npos);
}

TEST_CASE("formatter regression: a block event's begin and end are not blocks", "[formatter][regression]") {
    // R-1: `@@(begin f)` names the entry of a block.  Treated as a block
    // keyword, the unmatched `begin` indented everything after it.
    const std::string input = R"SV(module m;
covergroup cg3 @@(begin f1 or end f2); cp: coverpoint a; endgroup
covergroup cg4 @@( begin  f1 ); endgroup
always @(posedge clk) begin a <= b; end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  covergroup cg3 @@(begin f1 or end f2);
    cp: coverpoint a;
  endgroup
  covergroup cg4 @@(begin f1);
  endgroup
  always @(posedge clk) begin
    a <= b;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    FormatOptions opts;
    opts.statement.begin_newline = true;
    CHECK(format_stable(input, opts).find("  covergroup cg3 @@(begin f1 or end f2);\n") != std::string::npos);
}

TEST_CASE("formatter regression: a broken qualified call indents from where the callee starts", "[formatter][regression]") {
    // R-7: block layout measured from the last name segment, so a longer
    // `obj.sub.` / `pkg::cls::` prefix pushed the arguments further right.
    FormatOptions opts;
    const std::string input = R"SV(module m;
initial begin
foo(a,
b);
uvm_config_db#(virtual my_if)::set(a,
b);
obj.sub.meth(a,
b);
x = pkg::cls::fn(a,
b);
arr[i].q.push_back(a,
b);
y = a.b(c,
d).e(f,
g);
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    foo(
      a,
      b
    );
    uvm_config_db #(virtual my_if)::set(
      a,
      b
    );
    obj.sub.meth(
      a,
      b
    );
    x = pkg::cls::fn(
          a,
          b
        );
    arr[i].q.push_back(
      a,
      b
    );
    y = a.b(
          c,
          d
        ).e(
          f,
          g
        );
  end
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: a modport-typed declaration joins the declaration columns", "[formatter][regression]") {
    // R-11: `my_if.mp ifp;` -- an interface and its modport are one type.
    // The `.` made the line read as a statement and it was left unaligned.
    FormatOptions opts;
    opts.var_declaration.align = true;
    const std::string input = R"SV(module m;
my_if.mp ifp;
my_if ifq;
logic [3:0] a;
my_if.mp arr [2];
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  my_if.mp                               ifp                           ;
  my_if                                  ifq                           ;
  logic    [3:0]                         a                             ;
  my_if.mp                               arr [2]                       ;
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
    // A member select is not a type: nothing names a declarator after it.
    const std::string stmt = "module m;\n  initial begin\n    obj.field = 1;\n    obj.run();\n  end\nendmodule\n";
    CHECK(format_stable(stmt, opts) == stmt);
}

TEST_CASE("formatter regression: the operand of a prefix operator split by a directive is a continuation", "[formatter][regression]") {
    // R-12: `` `ifdef INV ~ `endif clk; `` -- `clk` is the operand of `~`, and
    // it fell back to the statement's indent because `~` is no binary operator.
    const std::string input = R"SV(module m;
assign y = `ifdef INV ~ `endif clk;
assign z = a &
`ifdef X
b &
`endif
c;
always_comb begin
x =
`ifdef A
1;
`else
2;
`endif
y = 3;
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign y =
`ifdef INV
             ~
`endif
             clk;
  assign z = a &
`ifdef X
             b &
`endif
             c;
  always_comb begin
    x =
`ifdef A
        1;
`else
        2;
`endif
    y = 3;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a block comment's later lines move with its first", "[formatter][regression]") {
    // R-8: only the line holding `/*` was re-indented, so the ` *` column
    // under it stayed wherever the source had it.
    const std::string input = R"SV(module m;
/**
 * doc comment
 *   keeps stars
 */
logic a;
always_comb begin
        /*
         * deep

      less
         */
a = 2; /* t1
   t2 */
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  /**
   * doc comment
   *   keeps stars
   */
  logic a;
  always_comb begin
    /*
     * deep

  less
     */
    a = 2; /* t1
   t2 */
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    // Already where it belongs: nothing moves.
    CHECK(format_stable(expected.substr(1)) == expected.substr(1));
}

TEST_CASE("formatter regression: a select on a concatenation has no space", "[formatter][regression]") {
    // S-6: the rule that closes up an index listed a name, `]` and `)` as the
    // token before it, and not the `}` of a concatenation.  A struct body ends
    // no expression, so its packed dimension keeps the gap.
    const std::string input = R"SV(module m;
assign a = {b, c} [3:0];
assign d = {2{e}}[1];
initial x = '{1, 2} [0];
typedef struct packed {logic f;} [3:0] s_t;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign a = {b, c}[3:0];
  assign d = {2{e}}[1];
  initial
    x = '{1, 2}[0];
  typedef struct packed {
    logic f;
  } [3:0] s_t;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a repetition in a transition bin is not a dimension", "[formatter][regression]") {
    // S-7: `[->2]` and `[=1:3]` were recognised as repetitions only inside a
    // property, so in a covergroup `->` and `=` were spaced as operators.
    const std::string input = R"SV(module m;
covergroup cg @(posedge clk);
cp: coverpoint v {
bins t1 = (3 [*2] => 4);
bins t2 = (1 [->2] => 0);
bins t3 = (2 [=1:3] => 5), ([1:2] => 3);
bins b[4] = {[0:15]};
}
endgroup
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  covergroup cg @(posedge clk);
    cp: coverpoint v {
      bins t1 = (3 [*2] => 4);
      bins t2 = (1 [->2] => 0);
      bins t3 = (2 [=1:3] => 5), ([1:2] => 3);
      bins b[4] = {[0:15]};
    }
  endgroup
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    // The dimension options pad a range and leave a repetition alone.
    FormatOptions opts;
    opts.spacing.space_inside_dimension_brackets = true;
    const std::string padded = format_stable(input, opts);
    CHECK(padded.find("(3 [*2] => 4)") != std::string::npos);
    CHECK(padded.find("(1 [->2] => 0)") != std::string::npos);
    CHECK(padded.find("{[ 0:15 ]}") != std::string::npos);
}

TEST_CASE("formatter regression: a virtual interface's specialization is not a header's parameter list", "[formatter][regression]") {
    // S-5: the optional `interface` keyword made `#(16)` look like an
    // interface declaration's parameter port list, one parameter per line.
    const std::string input = R"SV(class drv;
virtual interface bus_if #(16) vif;
virtual bus_if #(16) vif2;
virtual interface bus_if #(.AW(16), .DW(8)).mp vif3;
function new(virtual interface bus_if #(16) v, int a); endfunction
endclass
interface bus_if #(parameter W = 8) (input clk);
endinterface
)SV";
    const std::string expected = R"SV(
class drv;
  virtual interface bus_if #(16) vif;
  virtual bus_if #(16) vif2;
  virtual interface bus_if #(.AW(16), .DW(8)).mp vif3;
  function new(virtual interface bus_if #(16) v, int a);
  endfunction
endclass
interface bus_if #(
  parameter W = 8
)(
  input clk
);
endinterface
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a port list led by an interface port keeps names on their declaration", "[formatter][regression]") {
    // S-3: names stayed on their declaration's line only when the *first*
    // port started with a keyword, so `bus_if.master bus` ahead of the
    // directed ports split every later name onto its own line.
    const std::string input = R"SV(module m (bus_if.master bus, input logic clk, rst_n, output logic [7:0] q, r);
endmodule
module m3 (my_t t, u, interface g, h, input x, y);
endmodule
module m4 (.a(x), b, input c, d);
endmodule
module m2 (a, b, c);
endmodule
)SV";
    const std::string expected = R"SV(
module m(
  bus_if.master bus,
  input logic clk, rst_n,
  output logic [7:0] q, r
);
endmodule
module m3(
  my_t t, u,
  interface g, h,
  input x, y
);
endmodule
module m4(
  .a(x),
  b,
  input c, d
);
endmodule
module m2(
  a,
  b,
  c
);
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: rand join in a production closes no block", "[formatter][regression]") {
    // S-1: `join` is a block closer by kind.  After `rand` in a randsequence
    // production it closes nothing, and every later line lost a level.
    const std::string input = R"SV(module m;
initial begin
randsequence (main)
main: rand join first second;
alt: rand join (0.5) first second;
first: { a = 1; };
endsequence
fork a = 1; join
c = 1;
end
assign d = e;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    randsequence (main)
      main: rand join first second;
      alt: rand join (0.5) first second;
      first: {
        a = 1;
      };
    endsequence
    fork
      a = 1;
    join
    c = 1;
  end
  assign d = e;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: an empty instance port list spaces like a filled one", "[formatter][regression]") {
    // S-11: the instance gap was keyed on the list WrapPass tags, and an
    // empty `()` is no list, so `u0()` sat beside `u1 (`.
    const std::string input = R"SV(module m;
sub u0 ();
sub u1 (.a(a));
sub u2 (), u3 (.*);
sub #() u4 ();
sub arr [3:0] ();
initial f();
endmodule
)SV";
    FormatOptions opts;
    opts.instance.align = true;
    const std::string expected = R"SV(
module m;
  sub u0 ();
  sub u1 (
    .a (a)
  );
  sub u2 (), u3 (
    .*
  );
  sub #() u4 ();
  sub arr[3:0] ();
  initial
    f();
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
    // Without the option an instance spaces like a call, array or not.
    const std::string plain = format_stable(input);
    CHECK(plain.find("  sub u0();\n") != std::string::npos);
    CHECK(plain.find("  sub arr[3:0]();\n") != std::string::npos);
}

TEST_CASE("formatter regression: statement.align leaves enum members to their own option", "[formatter][regression]") {
    // S-13: `NAME = value,` read as an assignment, so `statement.align`
    // aligned enum values with `enum_declaration.align` off -- in runs that
    // restarted at every member without a value.
    const std::string input = R"SV(module m;
typedef enum logic [2:0] { IDLE = 3'd0, RUNNING = 3'd1, DONE, ERR = 3'd7, LAST_ONE = 3'd6 } st_t;
initial begin
a = 1;
long_name = 2;
end
endmodule
)SV";
    FormatOptions opts;
    opts.statement.align = true;
    const std::string expected = R"SV(
module m;
  typedef enum logic [2:0] {
    IDLE = 3'd0,
    RUNNING = 3'd1,
    DONE,
    ERR = 3'd7,
    LAST_ONE = 3'd6
  } st_t;
  initial begin
    a         = 1;
    long_name = 2;
  end
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
    // The enum option still aligns them, with or without statement.align.
    FormatOptions only_enum;
    only_enum.enum_declaration.align = true;
    FormatOptions both = only_enum;
    both.statement.align = true;
    const std::string enum_part = format_stable(input, only_enum);
    const std::string both_part = format_stable(input, both);
    CHECK(enum_part.substr(0, enum_part.find("  initial")) == both_part.substr(0, both_part.find("  initial")));
}

TEST_CASE("formatter regression: a clocking or covergroup name is separated from its event", "[formatter][regression]") {
    // S-8: the `@` option is about the keyword an event control follows.  It
    // also glued the event to the name a clocking block or covergroup declares.
    const std::string input = R"SV(module m;
clocking cb @(posedge clk);
endclocking
global clocking gcb @(posedge clk);
endclocking
covergroup cg @(posedge clk);
endgroup
covergroup cg2 @@(begin f);
endgroup
always @(posedge clk) q <= d;
endmodule
)SV";
    FormatOptions opts;
    opts.spacing.procedural_event_control_at_spacing = "none";
    const std::string expected = R"SV(
module m;
  clocking cb @(posedge clk);
  endclocking
  global clocking gcb @(posedge clk);
  endclocking
  covergroup cg @(posedge clk);
  endgroup
  covergroup cg2 @@(begin f);
  endgroup
  always@(posedge clk)
    q <= d;
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
    opts.spacing.procedural_event_control_at_spacing = "after";
    const std::string after = format_stable(input, opts);
    CHECK(after.find("  clocking cb @ (posedge clk);\n") != std::string::npos);
    CHECK(after.find("  covergroup cg @(posedge clk);\n") != std::string::npos);
    CHECK(after.find("  always@ (posedge clk)\n") != std::string::npos);
}

TEST_CASE("formatter regression: a leading-comma connection row keeps the paren column", "[formatter][regression]") {
    // S-12: a comma that follows a `//` comment stays in front of the next
    // connection.  The `(` column was computed as if it were not there.
    const std::string input = R"SV(module m;
sub u (
    .clk(clk) // clock
  , .rst_n(rst_n) // reset
  , .q(q)
);
sub v (.a(a), .bb(b));
endmodule
)SV";
    FormatOptions opts;
    opts.instance.align = true;
    const std::string expected = R"SV(
module m;
  sub u (
    .clk     (clk  ) // clock
    , .rst_n (rst_n) // reset
    , .q     (q    )
  );
  sub v (
    .a  (a),
    .bb (b)
  );
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: port and modport alignment keep a row's names together", "[formatter][regression]") {
    // S-4: only the first name of `input logic clk, rst_n` was measured, so
    // its comma went to the comma column and the other names trailed it:
    // `clk          , rst_n,`.  The names sharing a row are one field.
    FormatOptions opts;
    opts.port_declaration.align = true;
    const std::string input = R"SV(module m (input logic clk, rst_n, output logic [7:0] q, r, input wire en);
endmodule
)SV";
    const std::string expected = R"SV(
module m(
  input       logic                   clk, rst_n              ,
  output      logic       [7:0]       q, r                    ,
  input       wire                    en
);
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    FormatOptions mp;
    mp.modport.align = true;
    const std::string mp_input = R"SV(interface bus_if;
modport master (output addr, wdata, valid, input rdata, ready);
modport s (input a, output bb);
endinterface
)SV";
    const std::string mp_expected = R"SV(
interface bus_if;
  modport master (
    output addr, wdata, valid,
    input  rdata, ready
  );
  modport s (
    input  a ,
    output bb
  );
endinterface
)SV";
    CHECK(format_stable(mp_input, mp) == mp_expected.substr(1));
}

TEST_CASE("formatter regression: a declarator after a commented comma is a continuation", "[formatter][regression]") {
    // S-2: one declarator per line with a comment each.  The comment forces
    // the break, and the next declarator landed at the statement's own
    // indent, where it read as a new statement.
    const std::string input = R"SV(module m;
logic [3:0] g, // gg
            h; // hh
localparam A = 1, // a
           B = 2;
assign x = y, // c
       z = w ? 1 : 0;
sub u1 (.a(a)), // c
    u2 (.b(b));
always_comb begin
case (s)
S1, // c
S2: x = 1;
default: x = 0;
endcase
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  logic [3:0] g, // gg
      h; // hh
  localparam A = 1, // a
      B = 2;
  assign x = y, // c
         z = w ? 1 : 0;
  sub u1(
    .a(a)
  ), // c
  u2(
    .b(b)
  );
  always_comb begin
    case (s)
      S1, // c
      S2: x = 1;
      default: x = 0;
    endcase
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a property's case is laid out as a block", "[formatter][regression]") {
    // S-9: each item of a property `case` ends its line at its `;`, but the
    // keyword was treated as an operator, so the first item stayed on the
    // header's line and the others were not indented.
    const std::string input = R"SV(module m;
property p;
@(posedge clk) case (mode)
2'd0: req |-> gnt;
default: 1'b1;
endcase
endproperty
property r; @(posedge clk) a |-> case (m) 0: a; default: if (b) c else d; endcase; endproperty
a1: assert property (@(posedge clk) case (m) 0: a; default: b; endcase);
a2: assert property (@(posedge clk) if (a) b else c);
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  property p;
    @(posedge clk) case (mode)
      2'd0: req |-> gnt;
      default: 1'b1;
    endcase
  endproperty
  property r;
    @(posedge clk) a |-> case (m)
      0: a;
      default: if (b) c else d;
    endcase;
  endproperty
  a1: assert property (@(posedge clk) case (m) 0: a; default: b; endcase);
  a2: assert property (@(posedge clk) if (a) b else c);
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a randsequence production is not laid out as statements", "[formatter][regression]") {
    // S-10: `if`, `else` and `repeat` in a production choose between
    // productions.  They were broken like the procedural keywords, and a
    // brace-less `initial randsequence` ended its body at the first `;`.
    const std::string input = R"SV(module m;
initial
randsequence (main)
main: first second;
first: if (a) x else y;
second: repeat (3) x;
third: case (b) 0: x; default: y; endcase;
fourth: { if (a) b = 1; else b = 2; };
endsequence
initial begin
repeat (3) c = 1;
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial
    randsequence (main)
      main: first second;
      first: if (a) x else y;
      second: repeat (3) x;
      third: case (b)
        0: x;
        default: y;
      endcase;
      fourth: {
        if (a)
          b = 1;
        else
          b = 2;
      };
    endsequence
  initial begin
    repeat (3)
      c = 1;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: default sequence in a bin opens no block", "[formatter][regression]") {
    // T-1: `bins b = default sequence;` is the catch-all transition bin.  The
    // keyword was read as the start of a sequence declaration, and with no
    // `endsequence` to close it every later line gained an indent level.
    const std::string input = R"SV(module m;
covergroup cg @(posedge clk);
cp: coverpoint a {
bins seq = default sequence;
bins lo = {0};
}
cq: coverpoint b;
endgroup
sequence s;
a ##1 b;
endsequence
default clocking cb @(posedge clk);
endclocking
logic z;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  covergroup cg @(posedge clk);
    cp: coverpoint a {
      bins seq = default sequence;
      bins lo = {0};
    }
    cq: coverpoint b;
  endgroup
  sequence s;
    a ##1 b;
  endsequence
  default clocking cb @(posedge clk);
  endclocking
  logic z;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: space_before_paren finds the header past a type(x) return type", "[formatter][regression]") {
    // T-10: the first `(` after `function` was taken to be the header's.  With
    // a `type(x)` return type the space went into the type and the function
    // name got none.
    FormatOptions opts;
    opts.function_declaration.space_before_paren = true;
    const std::string input = R"SV(class c;
function automatic type(x) tfn(int a); endfunction
function void g(int a = h(1)); y = h(2); endfunction
extern function type(x) proto(int a);
endclass
)SV";
    const std::string expected = R"SV(
class c;
  function automatic type(x) tfn (int a);
  endfunction
  function void g (int a = h(1));
    y = h(2);
  endfunction
  extern function type(x) proto (int a);
endclass
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

TEST_CASE("formatter regression: an attribute keeps a space before the connection it annotates", "[formatter][regression]") {
    // T-12: `(* keep *) .p(x)` was closed up to `(* keep *).p(x)`, the only
    // place an attribute instance had no space after it.
    const std::string input = R"SV(module m;
sub u ((* keep *) .p(x), (* a = 1 *).q(y), .r(z));
sub #((* b *) .W(1)) v (.p(x));
(* keep *) logic w;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  sub u(
    (* keep *) .p(x),
    (* a = 1 *) .q(y),
    .r(z)
  );
  sub #((* b *) .W(1)) v(
    .p(x)
  );
  (* keep *) logic w;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a config use clause keeps cell:config closed up", "[formatter][regression]") {
    // T-9: the colon of `lib.cell:cfg` was spaced like a conditional's.
    const std::string input = R"SV(config c;
design lib.top;
default liblist lib;
instance top.a use lib.cell:cfg;
cell lib.b use other : config;
endconfig
module m;
assign y = s ? a:b;
initial begin : blk
x = c ? 1:0;
end
endmodule
)SV";
    const std::string expected = R"SV(
config c;
  design lib.top;
  default liblist lib;
  instance top.a use lib.cell:cfg;
  cell lib.b use other:config;
endconfig
module m;
  assign y = s ? a : b;
  initial begin: blk
    x = c ? 1 : 0;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a coverpoint's concatenation is not its bins body", "[formatter][regression]") {
    // T-2: any `{` after `coverpoint` was laid out as the body, so the
    // concatenation being sampled was broken one signal per line and the real
    // body after it landed on a line of its own.
    const std::string input = R"SV(module m;
covergroup cg @(posedge clk);
cp: coverpoint {a, b};
cq: coverpoint {a, b} iff (v) {
bins z = {0};
}
cr: coverpoint x + {a, b} { bins lo = {0}; bins hi = {1}; }
cs: coverpoint a[1:0] { bins lo = {0}; }
ct: coverpoint f(x) iff (v) { bins lo = {0}; }
endgroup
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  covergroup cg @(posedge clk);
    cp: coverpoint {a, b};
    cq: coverpoint {a, b} iff (v) {
      bins z = {0};
    }
    cr: coverpoint x + {a, b} {
      bins lo = {0};
      bins hi = {1};
    }
    cs: coverpoint a[1:0] {
      bins lo = {0};
    }
    ct: coverpoint f(x) iff (v) {
      bins lo = {0};
    }
  endgroup
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));

    // The body brace still moves under begin_newline; the concatenation's
    // does not.
    FormatOptions opts;
    opts.statement.begin_newline = true;
    const std::string allman = R"SV(
module m;
  covergroup cg @(posedge clk);
    cq: coverpoint {a, b} iff (v)
    {
      bins z = {0};
    }
  endgroup
endmodule
)SV";
    CHECK(format_stable(R"SV(module m;
covergroup cg @(posedge clk);
cq: coverpoint {a, b} iff (v) { bins z = {0}; }
endgroup
endmodule
)SV", opts) == allman.substr(1));
}

TEST_CASE("formatter regression: a single argument with a comment breaks like a list", "[formatter][regression]") {
    // T-8: the comment rule for calls needed more than one argument, so
    // `foo(a // why` kept its argument on the call's line and dropped the `)`
    // to the statement's indent.
    const std::string input = R"SV(module m;
initial begin
foo(a // why
);
foo(a, // why
b);
foo(a); // after
foo(a /* in */);
bar(
// own line
a);
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    foo(
      a // why
    );
    foo(
      a, // why
      b
    );
    foo(a); // after
    foo(a /* in */);
    bar(
      // own line
      a
    );
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: a comment after the opener turns a hanging list into a block", "[formatter][regression]") {
    // T-4: a hanging list lines up under its first item, on the opener's
    // line.  With a comment there instead, the items hung one column to the
    // right of nothing and the `)` stayed on the last one.
    FormatOptions params;
    params.module.parameter_layout = "hanging";
    const std::string module_input = R"SV(module a #( // params
parameter A = 1,
parameter B = 2
) (input x);
endmodule
module b #(parameter A = 1, // one
parameter B = 2
) (input x);
endmodule
)SV";
    const std::string module_expected = R"SV(
module a #( // params
  parameter A = 1,
  parameter B = 2
)(
  input x
);
endmodule
module b #(parameter A = 1, // one
           parameter B = 2)(
  input x
);
endmodule
)SV";
    CHECK(format_stable(module_input, params) == module_expected.substr(1));

    FormatOptions calls;
    calls.function_call.layout = "hanging";
    const std::string call_input = R"SV(module m;
initial begin
foo( // why
a, b);
foo(a, // why
b);
end
endmodule
)SV";
    const std::string call_expected = R"SV(
module m;
  initial begin
    foo( // why
      a,
      b
    );
    foo(a, // why
        b);
  end
endmodule
)SV";
    CHECK(format_stable(call_input, calls) == call_expected.substr(1));
}

TEST_CASE("formatter regression: a line led by ? after a directive continues its statement", "[formatter][regression]") {
    // T-7: after a conditional directive a line led by `&` or by the
    // conditional's `:` kept its continuation indent, and one led by `?` fell
    // back to the statement's own.
    const std::string input = R"SV(module m;
assign q = en
`ifdef INV
? ~d
`else
? d
`endif
: 0;
assign r = en
`ifdef INV
& ~d
`endif
;
always_comb
casez (s)
3'b1??: y = 1;
default: y = 0;
endcase
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign q = en
`ifdef INV
                 ? ~d
`else
                 ? d
`endif
                 : 0;
  assign r = en
`ifdef INV
             & ~d
`endif
  ;
  always_comb
    casez (s)
      3'b1??: y = 1;
      default: y = 0;
    endcase
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: space_inside_paren pads a constructor like any call", "[formatter][regression]") {
    // T-11: `new` is a keyword, so its `(` is not an argument list to the
    // wrapping passes, and the option skipped it -- in a call and in the
    // constructor's own header.
    FormatOptions opts;
    opts.function_call.space_inside_paren = true;
    const std::string input = R"SV(class c;
function new(string name); super.new(name); endfunction
function void g(int a); x = new(a); y = f(a); q = new[4]; z = new; w = (a + b); endfunction
endclass
)SV";
    const std::string expected = R"SV(
class c;
  function new( string name );
    super.new( name );
  endfunction
  function void g( int a );
    x = new( a );
    y = f( a );
    q = new[4];
    z = new;
    w = (a + b);
  endfunction
endclass
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    const std::string plain = R"SV(
class c;
  function new(string name);
    super.new(name);
  endfunction
endclass
)SV";
    CHECK(format_stable(R"SV(class c;
function new(string name); super.new(name); endfunction
endclass
)SV") == plain.substr(1));
}

TEST_CASE("formatter regression: port alignment keeps an explicit port whole", "[formatter][regression]") {
    // T-3: `.name(expr)` after a direction was read as a declaration: the `.`
    // went to the type column and a `[` inside the expression was padded apart
    // as an unpacked dimension.
    FormatOptions opts;
    opts.port_declaration.align = true;
    const std::string input = R"SV(module dut (input logic [3:0] x, input .named({a, b}), output .o(y[1]), input wire z);
endmodule
)SV";
    const std::string expected = R"SV(
module dut(
  input       logic       [3:0]       x                       ,
  input                               .named({a, b})          ,
  output                              .o(y[1])                ,
  input       wire                    z
);
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    const std::string plain = R"SV(
module dut(
  input logic [3:0] x,
  input .named({a, b}),
  output .o(y[1]),
  input wire z
);
endmodule
)SV";
    CHECK(format_stable(input) == plain.substr(1));
}

TEST_CASE("formatter regression: a comment inside a pattern or concatenation breaks it at every element", "[formatter][regression]") {
    // T-5: a pattern stays on its line, and a `//` inside one forced a single
    // break: the first element stayed glued to the opener and the rest landed
    // at the statement's continuation indent.
    const std::string input = R"SV(module m;
localparam int SIZES [3] = '{
8,  // byte
16, // half
32  // word
};
assign bus = {hdr, // header
payload};
localparam t T = '{'{1, // one
2}, '{3, 4}};
initial begin
u = '{
// own line
a, b};
w = {a, b}; // after
v = '{a, /* in */ b};
p = '{mode: A, sub: '{en: 1, w: 4}, default: 0};
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  localparam int SIZES [3] = '{
    8, // byte
    16, // half
    32 // word
  };
  assign bus = {hdr, // header
                payload};
  localparam t T = '{'{1, // one
                       2},
                     '{3, 4}};
  initial begin
    u = '{
      // own line
      a,
      b
    };
    w = {a, b}; // after
    v = '{a, /* in */ b};
    p = '{mode: A, sub: '{en: 1, w: 4}, default: 0};
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: wrap_end_else_clauses joins end else as it joins } else", "[formatter][regression]") {
    // T-6: the option was documented as joining `end else` when off, and
    // only `} else` followed it: `end` ended its line under either value.
    // Both kinds of block follow it now.  The default is on, which is the
    // layout `end` always had.
    const std::string input = R"SV(module m;
always_comb begin
if (a) begin
x = 1;
end else begin
x = 0;
end
end
constraint c { if (a) { x == 1; } else { x == 0; } }
endmodule
)SV";
    const std::string joined = R"SV(
module m;
  always_comb begin
    if (a) begin
      x = 1;
    end else begin
      x = 0;
    end
  end
  constraint c {
    if (a) {
      x == 1;
    } else {
      x == 0;
    }
  }
endmodule
)SV";
    const std::string wrapped = R"SV(
module m;
  always_comb begin
    if (a) begin
      x = 1;
    end
    else begin
      x = 0;
    end
  end
  constraint c {
    if (a) {
      x == 1;
    }
    else {
      x == 0;
    }
  }
endmodule
)SV";
    FormatOptions opts;
    opts.statement.wrap_end_else_clauses = false;
    CHECK(format_stable(input, opts) == joined.substr(1));
    opts.statement.wrap_end_else_clauses = true;
    CHECK(format_stable(input, opts) == wrapped.substr(1));
    CHECK(format_stable(input) == wrapped.substr(1));
}

TEST_CASE("formatter regression: an alignment group takes the widest line, not the widest prefix plus the widest field", "[formatter][regression]") {
    // U-10: the group column was the longest `assign `/case-label prefix plus
    // the longest LHS field, which belong to different lines.  `defparam` has
    // no prefix and a long field, so beside `assign` every `=` moved a whole
    // `assign ` right of the longest line.
    FormatOptions opts;
    opts.statement.align = true;
    const std::string input = R"SV(module m;
assign a = 1;
defparam u.P = 1, u.QQQQ = 2;
assign zz = 1;
always_comb case (s)
pkg::RUN, pkg::WAIT: n = 1;
default: next_state = 0;
endcase
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign a     = 1;
  defparam u.P = 1, u.QQQQ = 2;
  assign zz    = 1;
  always_comb
    case (s)
      pkg::RUN, pkg::WAIT: n = 1;
      default: next_state    = 0;
    endcase
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));

    // Lines that share a prefix are unchanged.
    const std::string only_assign = R"SV(
module m;
  assign a  = 1, b = 2;
  assign zz = 1;
endmodule
)SV";
    CHECK(format_stable("module m;\nassign a = 1, b = 2;\nassign zz = 1;\nendmodule\n", opts) == only_assign.substr(1));

    // A minimum field still starts after each line's own prefix.
    opts.statement.lhs_min_width = 6;
    const std::string with_min = R"SV(
module m;
  assign a      = 1;
  assign zz     = 1;
endmodule
)SV";
    CHECK(format_stable("module m;\nassign a = 1;\nassign zz = 1;\nendmodule\n", opts) == with_min.substr(1));
}

TEST_CASE("formatter regression: an index after a property's else is not a dimension", "[formatter][regression]") {
    // U-7: `if (a) s[1] else s[2];` has no `;` between its branches, so the
    // search for a declaration's start ran back past `else` and found two
    // names -- a type and a declarator -- and spaced `s [2]`.
    const std::string input = R"SV(module m;
property p;
@(posedge clk) if (s[0]) s[1] else s[2];
endproperty
property q;
if (a) b[0] else c[1];
endproperty
int d [2];
always_comb if (a) y[0] = 1; else y[1] = 2;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  property p;
    @(posedge clk) if (s[0]) s[1] else s[2];
  endproperty
  property q;
    if (a) b[0] else c[1];
  endproperty
  int d [2];
  always_comb
    if (a)
      y[0] = 1;
    else
      y[1] = 2;
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
}

TEST_CASE("formatter regression: tab_align puts the declaration type column on the grid", "[formatter][regression]") {
    // U-3: with the default section1_min_width the dimension column was the
    // widest type keyword plus one -- 13 here -- and the name and `;`
    // columns were measured from it, so all three sat off the 4-column grid.
    FormatOptions opts;
    opts.tab_align = true;
    opts.indent_size = 4;
    opts.var_declaration.align = true;
    const std::string input = R"SV(module m;
wire [7:0] w;
logic [3:0] y;
logic z;
shortint unsigned [1:0] s;
endmodule
)SV";
    const std::string expected = R"SV(
module m;
    wire                [7:0]                           w                               ;
    logic               [3:0]                           y                               ;
    logic                                               z                               ;
    shortint unsigned   [1:0]                           s                               ;
endmodule
)SV";
    opts.var_declaration.align_adaptive = false;
    CHECK(format_stable(input, opts) == expected.substr(1));

    // Adaptive: each line's dimension is on the first grid column past its
    // own type.
    const std::string adaptive = R"SV(
module m;
    wire    [7:0]                   w                               ;
    logic   [3:0]                   y                               ;
    logic                           z                               ;
    shortint unsigned   [1:0]       s                               ;
endmodule
)SV";
    opts.var_declaration.align_adaptive = true;
    CHECK(format_stable(input, opts) == adaptive.substr(1));

    // Without tab_align the columns are the widths themselves.
    opts.tab_align = false;
    opts.var_declaration.align_adaptive = true;
    const std::string plain = R"SV(
module m;
    wire [7:0]                    w                             ;
    logic [3:0]                   y                             ;
    logic                         z                             ;
    shortint unsigned [1:0]       s                             ;
endmodule
)SV";
    CHECK(format_stable(input, opts) == plain.substr(1));
}

TEST_CASE("formatter regression: a comment between formals breaks the header at every formal", "[formatter][regression]") {
    // U-1: only a comment right after the `(` made a function or task header
    // a block.  One after a formal left its own break as the only break: the
    // first formal stayed on the `(`, the rest sat at a continuation indent
    // and the `)` a level in -- and a header written as a block was undone.
    const std::string input = R"SV(module m;
function int h(
int a, // first
int b // second
);
return a;
endfunction
task t(input int a, // first
output int b);
endtask
function int own(int a,
// own line
int b);
endfunction
function int g(int a); // after
endfunction
function int k(int a /* in */, int b);
endfunction
import "DPI-C" function int dpi(int a, // c
int b);
endmodule
)SV";
    const std::string block = R"SV(
module m;
  function int h(
    int a, // first
    int b // second
  );
    return a;
  endfunction
  task t(
    input int a, // first
    output int b
  );
  endtask
  function int own(
    int a,
    // own line
    int b
  );
  endfunction
  function int g(int a); // after
  endfunction
  function int k(int a /* in */, int b);
  endfunction
  import "DPI-C" function int dpi(
    int a, // c
    int b
  );
endmodule
)SV";
    CHECK(format_stable(input) == block.substr(1));

    // A hanging layout hangs the formals from the `(`, unless a comment
    // leaves the `)` nothing to close on.
    const std::string hanging = R"SV(
module m;
  function int h(
    int a, // first
    int b // second
  );
    return a;
  endfunction
  task t(input int a, // first
         output int b);
  endtask
  function int own(int a,
                   // own line
                   int b);
  endfunction
  function int g(int a); // after
  endfunction
  function int k(int a /* in */, int b);
  endfunction
  import "DPI-C" function int dpi(int a, // c
                                  int b);
endmodule
)SV";
    FormatOptions opts;
    opts.function_declaration.layout = "hanging";
    CHECK(format_stable(input, opts) == hanging.substr(1));
}

TEST_CASE("formatter regression: a block inside a macro argument stays on the macro's line", "[formatter][regression]") {
    // U-11: a `;` inside a macro's parentheses ends no line, but `begin`,
    // `end`, `else` and a brace-less controlled body did, so an argument
    // holding a block was half expanded and the macro's `)` was left on a
    // line of its own.
    const std::string input = R"SV(module m;
initial begin
`FOO(x = 1; y = 2;)
`FOO(begin x = 1; end)
`FOO(begin
x = 1;
y = 2;
end)
`BAR(if (a) x = 1; else x = 2;)
`BAR(if (a) begin x = 1; end else begin x = 2; end)
`BAR(fork a(); b(); join_none)
if (a) begin `FOO(begin x = 1; end) end
if (a) x = 1; else x = 2;
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    `FOO(x = 1; y = 2;)
    `FOO(begin x = 1; end)
    `FOO(begin x = 1; y = 2; end)
    `BAR(if (a) x = 1; else x = 2;)
    `BAR(if (a) begin x = 1; end else begin x = 2; end)
    `BAR(fork a(); b(); join_none)
    if (a) begin
      `FOO(begin x = 1; end)
    end
    if (a)
      x = 1;
    else
      x = 2;
  end
endmodule
)SV";
    CHECK(format_stable(input) == expected.substr(1));
    FormatOptions opts;
    opts.statement.begin_newline = true;
    opts.statement.wrap_end_else_clauses = false;
    const std::string out = format_stable(input, opts);
    CHECK(out.find("    `FOO(begin x = 1; y = 2; end)\n") != std::string::npos);
    CHECK(out.find("    `BAR(if (a) begin x = 1; end else begin x = 2; end)\n") != std::string::npos);
}

TEST_CASE("formatter regression: instance.align leaves a connection that spans lines unpadded", "[formatter][regression]") {
    // U-2: a connection broken over lines (a commented concatenation) was
    // measured as if it were flat: its width set every other row's field and
    // its own `)`, on another line, was padded out to that column.
    FormatOptions opts;
    opts.instance.align = true;
    const std::string input = R"SV(module m;
sub u (.aaaa({x, // hi
y}), .b(b), .cc(c));
sub u3 (.a(a), .bbb(bbb), .c);
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  sub u (
    .aaaa ({x, // hi
            y}),
    .b    (b),
    .cc   (c)
  );
  sub u3 (
    .a   (a  ),
    .bbb (bbb),
    .c
  );
endmodule
)SV";
    opts.instance.align_adaptive = false;
    CHECK(format_stable(input, opts) == expected.substr(1));

    // Adaptive sizes each row by itself; the broken one is still unpadded.
    const std::string adaptive = R"SV(
module m;
  sub u (
    .aaaa ({x, // hi
            y}),
    .b (b),
    .cc (c)
  );
  sub u3 (
    .a (a),
    .bbb (bbb),
    .c
  );
endmodule
)SV";
    opts.instance.align_adaptive = true;
    CHECK(format_stable(input, opts) == adaptive.substr(1));
}

TEST_CASE("formatter regression: a macro statement after a terminator macro still ends its line", "[formatter][regression]") {
    // U-5: whether a macro can be a statement is decided from the token in
    // front of it, and a `statement_terminator_like` macro there is a
    // statement end only by configuration.  The macro after it was never
    // asked, so it swallowed the statement that followed.
    FormatOptions opts;
    opts.macros.statement_terminator_like = {"SEMI"};
    const std::string input = R"SV(module m;
initial begin
x = 3 `SEMI
`FOO(a, b)
if (a) x = 1;
y = 7;
`FOO(a, b)
if (a) x = 1;
x = 3 `SEMI y = 4 `SEMI
`REG = 1;
x = 3 `SEMI
`MY_T(8) sig;
end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    x = 3 `SEMI
    `FOO(a, b)
    if (a)
      x = 1;
    y = 7;
    `FOO(a, b)
    if (a)
      x = 1;
    x = 3 `SEMI
    y = 4 `SEMI
    `REG = 1;
    x = 3 `SEMI
    `MY_T(8) sig;
  end
endmodule
)SV";
    CHECK(format_stable(input, opts) == expected.substr(1));
}

// U-8: the `;` of a `for` header separates clauses; a clause a comment pushed
// onto its own line continues the header and takes the continuation indent.
TEST_CASE("formatter regression: a for header split by comments indents its clauses",
          "[formatter][regression]") {
    FormatOptions opts;
    const std::string input = R"SV(
module m;
  initial begin
    for (int i = 0; // init
         i < 4; // cond
         i++) // step
      x = i;
    for (int i = 0;
         // own
         i < 4; i++)
      x = i;
    for (int i = 0; i < 4; i++)
      x = i;
    for (;;)
      x = 1;
  end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    for (int i = 0; // init
         i < 4; // cond
         i++) // step
      x = i;
    for (int i = 0;
         // own
         i < 4;
         i++)
      x = i;
    for (int i = 0; i < 4; i++)
      x = i;
    for (;;)
      x = 1;
  end
endmodule
)SV";
    CHECK(format_stable(input.substr(1), opts) == expected.substr(1));
}

// U-9: a comment between a declaration's type and its first name (or between
// an assignment's target and its `=`) splits a statement that has not ended;
// the rest of it takes the continuation indent.  A block label, an instance
// and a function header's tail are not such a split.
TEST_CASE("formatter regression: a statement split by a comment before its first name is indented",
          "[formatter][regression]") {
    FormatOptions opts;
    const std::string input = R"SV(
module m;
  logic [7:0] // width
  a, b;
  typedef logic [7:0] // width
  byte_t;
  assign x // lhs
  = y;
  my_t // t
  v;
  typedef struct packed {
    logic [3:0] // w
    f;
  } s_t;
  function automatic int // ret
    f(int a);
    return a;
  endfunction
  initial begin: blk // c
    x = 1;
  end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  logic [7:0] // width
      a, b;
  typedef logic [7:0] // width
      byte_t;
  assign x // lhs
         = y;
  my_t // t
      v;
  typedef struct packed {
    logic [3:0] // w
        f;
  } s_t;
  function automatic int // ret
      f(int a);
    return a;
  endfunction
  initial begin: blk // c
    x = 1;
  end
endmodule
)SV";
    CHECK(format_stable(input.substr(1), opts) == expected.substr(1));
    // The instance name stays at the statement's indent.
    const std::string instance = R"SV(
module m;
  sub // s
  u_sub (
    .a(a)
  );
endmodule
)SV";
    CHECK(format_stable(instance.substr(1), opts).find("  sub // s\n  u_sub") != std::string::npos);
}

// U-6: a format-off marker after code is a trailing comment on a line that is
// still formatted.  It keeps one space from the code instead of dropping to
// column 0 or gluing to it, and the region still starts on the next line.
TEST_CASE("formatter regression: a trailing format-off marker stays a trailing comment",
          "[formatter][regression]") {
    FormatOptions opts;
    const std::string input = R"SV(
module m;
  assign   a = b;   // verilog_format: off
  assign   c   =   d;
  // verilog_format: on
  assign   e   =   f;
  assign g = h +// verilog_format: off
      i   +   j;
  // verilog_format: on
  assign   k   =   l;
  // verilog_format: off
  assign   n   =   o;
  // verilog_format: on
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  assign a = b; // verilog_format: off
  assign   c   =   d;
  // verilog_format: on
  assign e = f;
  assign g = h + // verilog_format: off
      i   +   j;
  // verilog_format: on
  assign k = l;
  // verilog_format: off
  assign   n   =   o;
  // verilog_format: on
endmodule
)SV";
    CHECK(format_stable(input.substr(1), opts) == expected.substr(1));
}

// U-4: the arguments of a `whitespace_sensitive` macro are left exactly as
// written -- gaps, line breaks and comments -- because the macro may stringify
// them.  The lexer freezes the text between the parentheses; the invocation
// itself is still placed, indented and ended like any other macro.
TEST_CASE("formatter regression: whitespace_sensitive macro arguments are verbatim",
          "[formatter][regression]") {
    FormatOptions opts;
    opts.macros.whitespace_sensitive = {"DV_CHECK_FATAL"};
    const std::string input = R"SV(
module m;
  initial begin
      `DV_CHECK_FATAL(a   ==   b ,  "msg" )
    `DV_CHECK_FATAL(  a==b,"msg")
    `DV_CHECK_FATAL(a ,  // why
          b /* x */ ,   c)
    x   =   1;
    if (a)   `DV_CHECK_FATAL( a,b )
    y = `DV_CHECK_FATAL( f( x ,y ) , ")" )   +   1;
    `DV_CHECK_FATAL( )
    `OTHER(a   ==   b ,  "msg" )
  end
endmodule
)SV";
    const std::string expected = R"SV(
module m;
  initial begin
    `DV_CHECK_FATAL(a   ==   b ,  "msg" )
    `DV_CHECK_FATAL(  a==b,"msg")
    `DV_CHECK_FATAL(a ,  // why
          b /* x */ ,   c)
    x = 1;
    if (a)
      `DV_CHECK_FATAL( a,b )
    y = `DV_CHECK_FATAL( f( x ,y ) , ")" ) + 1;
    `DV_CHECK_FATAL()
    `OTHER(a == b, "msg")
  end
endmodule
)SV";
    CHECK(format_stable(input.substr(1), opts) == expected.substr(1));

    // The list takes the name with its backtick too.
    opts.macros.whitespace_sensitive = {"`OTHER"};
    CHECK(format_stable(input.substr(1), opts).find("`OTHER(a   ==   b ,  ") != std::string::npos);

    // Off the list, the same macro is spaced like any other call.
    opts.macros.whitespace_sensitive.clear();
    const std::string unlisted = format_stable(input.substr(1), opts);
    CHECK(unlisted.find("`DV_CHECK_FATAL(a == b, \"msg\")") != std::string::npos);
}

TEST_CASE("formatter regression: broken code damages only its own lines", "[formatter][regression]") {
    // Each snippet is broken; the code after it must format exactly as it
    // does without the snippet.  An unclosed `(` once joined the rest of
    // the file onto one line, and an extra `end` dedented it to column 0.
    const std::string tail = R"SV(
  always_ff @(posedge clk) begin
    if (en) q <= d;
    else q <= 0;
  end
  assign y = q;
endmodule

module n (input a, output b);
  assign b = a;
endmodule
)SV";
    const std::string clean = format_stable("module m;" + tail);
    const std::string expected_tail = clean.substr(clean.find('\n') + 1);
    const char* broken[] = {
        "  assign w = (a + b;\n",
        "  foo u (.a(a), .b(b);\n",
        "  logic [7:0 v;\n",
        "  assign c = {a, b;\n",
        "  always_comb begin\n    if (x begin\n      z = 1;\n    end\n  end\n",
        "  always_comb begin\n    z = 1;\n  end\n  end\n",
        "  function int f(int a);\n    begin\n      return a;\n  endfunction\n",
    };
    for (const char* snippet : broken) {
        INFO(snippet);
        const std::string out = format_stable("module m;\n" + std::string(snippet) + tail.substr(1));
        REQUIRE(out.size() >= expected_tail.size());
        CHECK(out.substr(out.size() - expected_tail.size()) == expected_tail);
    }
}

TEST_CASE("formatter regression: merge conflict markers stay intact", "[formatter][regression]") {
    // slang lexes `<<<<<<<` as `<<<` `<<<` `<`; formatted as code it became
    // `<<< <<< < HEAD assign ...` and git no longer saw the conflict.  Each
    // marker line is kept verbatim at column 0, and each side is formatted
    // like an `ifdef branch.  A diff3 conflict is a chain with three branches;
    // the code after it follows the first side, as clang-format does when
    // branches differ in block depth.  The markers stay at column 0.
    const std::string src =
        "module m (input clk, output q);\n"
        "  always_comb begin\n"
        "<<<<<<< HEAD\n"
        "    if (b) begin\n"
        "      q = bar(a,c);\n"
        "||||||| base\n"
        "      q = 0;\n"
        "=======\n"
        "  q=foo(a);\n"
        ">>>>>>> feature/foo\n"
        "  end\n"
        "  assign z = y;\n"
        "endmodule\n";
    CHECK(format_stable(src) ==
          "module m(\n"
          "  input clk,\n"
          "  output q\n"
          ");\n"
          "  always_comb begin\n"
          "<<<<<<< HEAD\n"
          "    if (b) begin\n"
          "      q = bar(a, c);\n"
          "||||||| base\n"
          "    q = 0;\n"
          "=======\n"
          "    q = foo(a);\n"
          ">>>>>>> feature/foo\n"
          "    end\n"
          "    assign z = y;\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: line length counts paren spacing and a broken call's close", "[formatter][regression]") {
    // WrapPass measured `$display( "done", x )` without the spaces
    // space_inside_parens adds, so a call that fit by the estimate ran past
    // the limit once printed.
    FormatOptions spaced;
    spaced.spacing.space_inside_parens = true;
    spaced.column_limit = 24;
    const std::string call = "module m;\n  initial begin\n    $display(\"done\", x);\n  end\nendmodule\n";
    CHECK(format_stable(call, spaced) ==
          "module m;\n  initial begin\n    $display(\n      \"done\",\n      x\n    );\n  end\nendmodule\n");
    spaced.spacing.space_inside_parens = false;
    CHECK(format_stable(call, spaced) == call);

    // The line after a call broken one argument per line starts under the
    // call's name, not at the scope indent: the second call was measured
    // from column 2 and left running to column 54.
    FormatOptions narrow;
    narrow.default_indent_level_inside_outmost_block = 0;
    narrow.column_limit = 40;
    CHECK(format_stable("module g;\ninitial begin\n  result_value = compute(alpha_value, beta_value) + "
                        "compute(gamma_value, delta_value) - offset_x;\nend\nendmodule\n",
                        narrow) ==
          "module g;\n"
          "initial begin\n"
          "  result_value =\n"
          "      compute(alpha_value, beta_value) +\n"
          "      compute(\n"
          "        gamma_value,\n"
          "        delta_value\n"
          "      ) -\n"
          "      offset_x;\n"
          "end\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: var_declaration columns never sit inside the text before them", "[formatter][regression]") {
    // With section2/section3 narrower than a line's dimension or name, the
    // name's and `=`'s columns were placed inside the text before them.
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.align_adaptive = true;
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    CHECK(format_stable("module m;\n  logic signed [7:0] a = 1, b;\n  wire [3:0] c;\nendmodule\n", o) ==
          "module m;\n  logic signed [7:0] a = 1, b;\n  wire [3:0] c;\nendmodule\n");
}

TEST_CASE("formatter regression: an adaptive var_declaration delimiter column is one the line can reach", "[formatter][regression]") {
    // With section1_min_width set and adaptive section3/section4 narrower
    // than a name, the `,` and `;` columns were promised at section1 +
    // section2 + section3 + section4 past the indent, inside the name.  The
    // renderer only pads, so the text came out right, but AlignPass broke
    // its promise (align-miss in test_formatter_invariants.cpp).
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.align_adaptive = true;
    o.var_declaration.section1_min_width = 10;
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    const std::string src =
        "module m;\n  logic a;\n  logic valid, ready;\n  int q [$];\n  string s = \"abc\";\nendmodule\n";
    CHECK(format_stable(src, o) ==
          "module m;\n  logic     a;\n  logic     valid, ready;\n  int       q [$];\n  string    s = \"abc\";\nendmodule\n");

    svfmt::TokenStream tokens = svfmt::TokenCollector(src, o).collect();
    svfmt::format_tokens(tokens, o);
    svfmt::RenderTrace trace;
    svfmt::render_tokens(tokens, &trace);
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& a = tokens[i].mutable_.align;
        if (!a.enabled || a.target_column < 0 || trace.line[i] < 0 || svfmt::is_passthrough(tokens[i]))
            continue;
        INFO("`" << tokens[i].lex.text << "` on line " << trace.line[i] + 1);
        CHECK(trace.column[i] == a.target_column);
    }
}

TEST_CASE("formatter regression: a define whose formals span lines stays frozen", "[formatter][regression]") {
    // Only the define's first line was checked for a `\`, so a formal list
    // broken over lines left the body to the passes: `begin` lost its `\`
    // and a blank line ended the macro early.
    const std::string src = "`define M(a,\n"
                            "          b) \\\n"
                            "  begin \\\n"
                            "    x = a; \\\n"
                            "  end\n"
                            "`define S(a,\n"
                            "          b)   `\"a   b`\"\n"
                            "module m;\n"
                            "endmodule\n";
    CHECK(format_stable(src) == src);
}

TEST_CASE("formatter regression: the safety check sees a broken line continuation", "[formatter][regression]") {
    // A `;` in the formals is no formal list, so this body is not frozen.
    // Moving a `\` off its line, or a blank line after one, ends the macro
    // there; the token stream itself does not change, so only the
    // continuation's line facts can tell.
    const std::string src = "`define M(a;\n"
                            "          b) \\\n"
                            "  begin \\\n"
                            "    x = a; \\\n"
                            "  end\n";
    CHECK_THROWS_AS(format_source(src, FormatOptions{}), SafeModeError);
}

TEST_CASE("formatter regression: a whitespace-sensitive macro call is stable with paren padding", "[formatter][regression]") {
    // The frozen arguments hold the gap before `)`; padding the `)` as
    // well added one space per format.
    for (int option = 0; option < 2; ++option) {
        FormatOptions o;
        o.macros.whitespace_sensitive = {"DV_CHECK_FATAL"};
        if (option == 0)
            o.spacing.space_inside_parens = true;
        else
            o.function_call.space_inside_paren = true;
        INFO("option " << option);
        const std::string once = format_stable("module m;\n  initial `DV_CHECK_FATAL(a == b, \"msg\")\nendmodule\n", o);
        CHECK(once.find("`DV_CHECK_FATAL(a == b, \"msg\")\n") != std::string::npos);
        CHECK(format_source(format_source(once, o), o) == once);
    }
}

TEST_CASE("formatter regression: paren padding applies before an assignment pattern", "[formatter][regression]") {
    FormatOptions parens;
    parens.spacing.space_inside_parens = true;
    CHECK(format_stable("assign z = fn('{1, 2}, {a, b});\n", parens) == "assign z = fn( '{1, 2}, {a, b} );\n");
    FormatOptions call;
    call.function_call.space_inside_paren = true;
    CHECK(format_stable("assign z = fn('{1, 2}, x);\n", call) == "assign z = fn( '{1, 2}, x );\n");
    FormatOptions dims;
    dims.spacing.space_inside_dimension_brackets = true;
    CHECK(format_stable("assign z = b['{1}];\n", dims) == "assign z = b[ '{1} ];\n");
    // Unpadded, the pattern still binds to its delimiter.
    CHECK(format_stable("assign z = fn('{1, 2}, b['{1}]);\n") == "assign z = fn('{1, 2}, b['{1}]);\n");
}

TEST_CASE("formatter regression: instance connections take their own paren padding", "[formatter][regression]") {
    const std::string input = "module m;\n"
                              "  fifo #(.WIDTH(8), .T(pkg::f(x))) u_fifo [1:0] (.clk(clk), .d(f(a, b)), .nc());\n"
                              "  sub u1 (.a(a)), u2 (.a({b, g(.x(c))}));\n"
                              "  bind top chk u_chk (.a(a));\n"
                              "  initial h(.x(c), .y((d)));\n"
                              "  cls #(.T(int)) obj = cls#(.T(int))::make(1);\n"
                              "endmodule\n";
    // function_call.space_inside_paren pads calls, also inside a connection,
    // and no connection or parameter override.
    FormatOptions call;
    call.function_call.space_inside_paren = true;
    CHECK(format_stable(input, call) == "module m;\n"
                                        "  fifo #(.WIDTH(8), .T(pkg::f( x ))) u_fifo[1:0](\n"
                                        "    .clk(clk),\n"
                                        "    .d(f( a, b )),\n"
                                        "    .nc()\n"
                                        "  );\n"
                                        "  sub u1(\n"
                                        "    .a(a)\n"
                                        "  ), u2(\n"
                                        "    .a({b, g( .x( c ) )})\n"
                                        "  );\n"
                                        "  bind top chk u_chk(\n"
                                        "    .a(a)\n"
                                        "  );\n"
                                        "  initial\n"
                                        "    h( .x( c ), .y( (d) ) );\n"
                                        "  cls #(.T(int)) obj = cls #(.T(int))::make( 1 );\n"
                                        "endmodule\n");
    // Nor does it pad a gate's terminals or a port expression.
    const std::string gate = "module m(\n  .a(x)\n);\n  and g1(y, f( a ), b), g2(z, a, b);\nendmodule\n";
    CHECK(format_stable(gate, call) == gate);
    CHECK(format_stable("interface i;\nmodport mp(input .a(x), .b(y));\nendinterface\n", call).find("( ") ==
          std::string::npos);
    // A macro may hold the connections before one, their last comma included.
    const std::string macros = "module m;\nsub #(`PARAMS .W(8), .D(4)) u (`CONN(m0, s0) .clk(clk), .rst(rst));\nendmodule\n";
    const std::string unpadded = format_stable(macros, call);
    for (const char* connection : {".W(8)", ".D(4)", ".clk(clk)", ".rst(rst)"})
        CHECK(unpadded.find(connection) != std::string::npos);
    // instance.space_inside_paren pads exactly the others.
    FormatOptions inst;
    inst.instance.space_inside_paren = true;
    CHECK(format_stable(input, inst) == "module m;\n"
                                        "  fifo #(.WIDTH( 8 ), .T( pkg::f(x) )) u_fifo[1:0](\n"
                                        "    .clk( clk ),\n"
                                        "    .d( f(a, b) ),\n"
                                        "    .nc()\n"
                                        "  );\n"
                                        "  sub u1(\n"
                                        "    .a( a )\n"
                                        "  ), u2(\n"
                                        "    .a( {b, g(.x(c))} )\n"
                                        "  );\n"
                                        "  bind top chk u_chk(\n"
                                        "    .a( a )\n"
                                        "  );\n"
                                        "  initial\n"
                                        "    h(.x(c), .y((d)));\n"
                                        "  cls #(.T( int )) obj = cls #(.T( int ))::make(1);\n"
                                        "endmodule\n");
    const std::string padded = format_stable(macros, inst);
    for (const char* connection : {".W( 8 )", ".D( 4 )", ".clk( clk )", ".rst( rst )"})
        CHECK(padded.find(connection) != std::string::npos);
    // The padding is part of the aligned field.
    inst.instance.align = true;
    CHECK(format_stable("module m;\nfifo u (.clk(clk), .din(d), .nc());\nendmodule\n", inst) ==
          "module m;\n"
          "  fifo u (\n"
          "    .clk ( clk ),\n"
          "    .din ( d   ),\n"
          "    .nc  (     )\n"
          "  );\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: named parameter overrides align like ports", "[formatter][regression]") {
    const std::string ports = " u_fifo (\n"
                              "    .clk  (clk ),\n"
                              "    .data (data)\n"
                              "  );\n"
                              "endmodule\n";
    const std::string input = "module m;\n  m_fifo #(.WIDTH(8), .DEPTH(16), .ALMOST_FULL_LEVEL(14))"
                              " u_fifo (.clk(clk), .data(data));\nendmodule\n";
    FormatOptions o;
    o.instance.align = true;
    // The module's own layout is another option.
    o.module.parameter_layout = "hanging";
    CHECK(format_stable(input, o) == "module m;\n"
                                     "  m_fifo #(\n"
                                     "    .WIDTH             (8 ),\n"
                                     "    .DEPTH             (16),\n"
                                     "    .ALMOST_FULL_LEVEL (14)\n"
                                     "  )" + ports);
    o.module.parameter_layout = "block";
    o.instance.parameter_layout = "hanging";
    CHECK(format_stable(input, o) == "module m;\n"
                                     "  m_fifo #(.WIDTH             (8 ),\n"
                                     "           .DEPTH             (16),\n"
                                     "           .ALMOST_FULL_LEVEL (14))" + ports);
    o.instance.space_inside_paren = true;
    CHECK(format_stable(input, o).find("  m_fifo #(.WIDTH             ( 8  ),\n"
                                       "           .DEPTH             ( 16 ),\n") != std::string::npos);
    o.instance.space_inside_paren = false;

    // Its own widths; the ports' do not apply.
    o.instance.parameter_layout = "block";
    o.instance.instance_parameter_name_width = 10;
    o.instance.instance_parameter_between_paren_width = 4;
    o.instance.port_indent_level = 2;
    const std::string two = "module m;\n  sub #(.A(1), .LONG_NAME_B(2)) u (.clk(clk), .d(d));\nendmodule\n";
    CHECK(format_stable(two, o) == "module m;\n"
                                   "  sub #(\n"
                                   "      .A           (1   ),\n"
                                   "      .LONG_NAME_B (2   )\n"
                                   "  ) u (\n"
                                   "      .clk (clk),\n"
                                   "      .d   (d  )\n"
                                   "  );\n"
                                   "endmodule\n");
    o.instance.align_adaptive = true;
    CHECK(format_stable(two, o).find("      .A        (1   ),\n"
                                     "      .LONG_NAME_B (2)\n") != std::string::npos);
}

TEST_CASE("formatter regression: parameter overrides that stay on their line", "[formatter][regression]") {
    FormatOptions o;
    o.instance.align = true;
    // One override, positional ones, and a class type, which is no instance.
    const std::string kept = "module m;\n"
                             "  sub #(.WIDTH(8)) u1 (\n"
                             "    .a (a)\n"
                             "  );\n"
                             "  sub #(8, 16) u2 (\n"
                             "    .a (a)\n"
                             "  );\n"
                             "  cls #(.T(int), .N(2)) obj = new();\n"
                             "endmodule\n";
    CHECK(format_stable(kept, o) == kept);
    // Without alignment the list breaks only when it does not fit, in the
    // instance's own layout.
    FormatOptions plain;
    plain.column_limit = 40;
    plain.module.parameter_layout = "hanging";
    const std::string fits = "module m;\n"
                             "  sub #(.A(1), .B(2)) u(\n"
                             "    .a(a)\n"
                             "  );\n"
                             "endmodule\n";
    CHECK(format_stable(fits, plain) == fits);
    const std::string wide = "module m;\n  sub #(.PARAMETER_A(1), .PARAMETER_B(2)) u(.a(a));\nendmodule\n";
    CHECK(format_stable(wide, plain) == "module m;\n"
                                        "  sub #(\n"
                                        "    .PARAMETER_A(1),\n"
                                        "    .PARAMETER_B(2)\n"
                                        "  ) u(\n"
                                        "    .a(a)\n"
                                        "  );\n"
                                        "endmodule\n");
    plain.instance.parameter_layout = "hanging";
    CHECK(format_stable(wide, plain).find("  sub #(.PARAMETER_A(1),\n"
                                          "        .PARAMETER_B(2)) u(\n") != std::string::npos);
}

TEST_CASE("formatter regression: parameter overrides align around comments, directives and arrays",
          "[formatter][regression]") {
    FormatOptions o;
    o.instance.align = true;
    CHECK(format_stable("module m;\n"
                        "  sub #(.A(1), // first\n"
                        "`ifdef X\n"
                        "    .LONG(2),\n"
                        "`endif\n"
                        "    .C({a, b})) u[1:0] (.clk(clk)), v (.clk(clk));\n"
                        "endmodule\n",
                        o) == "module m;\n"
                              "  sub #(\n"
                              "    .A    (1     ), // first\n"
                              "`ifdef X\n"
                              "    .LONG (2     ),\n"
                              "`endif\n"
                              "    .C    ({a, b})\n"
                              "  ) u[1:0] (\n"
                              "    .clk (clk)\n"
                              "  ), v (\n"
                              "    .clk (clk)\n"
                              "  );\n"
                              "endmodule\n");
    // A comment before an override shifts its own row only.
    CHECK(format_stable("module m;\n  sub #(.A(1), /* c */ .LONG(2), .B(3)) u (.clk(clk));\nendmodule\n", o) ==
          "module m;\n"
          "  sub #(\n"
          "    .A (1),\n"
          "    /* c */ .LONG (2),\n"
          "    .B (3)\n"
          "  ) u (\n"
          "    .clk (clk)\n"
          "  );\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: comments and macros between aligned parameter overrides", "[formatter][regression]") {
    FormatOptions o;
    o.instance.align = true;
    auto params = [&](const std::string& list) {
        const std::string out = format_stable("module m;\nsub #(" + list + ") u (.q(q));\nendmodule\n", o);
        return out.substr(out.find('\n') + 1, out.find(") u (") - out.find('\n') - 1);
    };
    // A comment on a line of its own shares no row.
    const std::string own = "  sub #(\n    /* size */\n    .WIDTH (8 ),\n    /* depth */\n    .DEPTH (16)\n  ";
    CHECK(params("\n/* size */\n.WIDTH(8),\n/* depth */\n.DEPTH(16)\n") == own);
    CHECK(params(".A(1), /* a */ /* b */ .CC(3)") == "  sub #(\n    .A (1),\n    /* a */ /* b */ .CC (3)\n  ");
    CHECK(params(".WIDTH(8),\n/* this is a\nlong comment */ .DEPTH(16)").find("long comment */ .DEPTH (16)\n") !=
          std::string::npos);
    // Two named ones, wherever a macro stands.
    CHECK(params("`PARAMS, .WIDTH(8), .D(4)") ==
          "  sub #(\n    `PARAMS,\n    .WIDTH (8),\n    .D     (4)\n  ");
    CHECK(params(".WIDTH(8), `PARAMS, .D(4)") ==
          "  sub #(\n    .WIDTH (8),\n    `PARAMS,\n    .D     (4)\n  ");
    CHECK(params("`PARAMS, .WIDTH(8)") == "  sub #(`PARAMS, .WIDTH(8)");
    // A port row led by `, /* c */` shares the column, measured with them:
    // the `(` of both rows line up.
    const std::string scan =
        format_stable("module m;\nsub u (\n.data_in_long(d)\n`ifdef SCAN\n, /* scan */ .se(se)\n`endif\n);\nendmodule\n", o);
    CHECK(scan.find("    .data_in_long    (d )\n") != std::string::npos);
    CHECK(scan.find("    , /* scan */ .se (se)\n") != std::string::npos);
    // Only the last line of a comment there is on the row.
    const std::string two_lines = format_stable(
        "module m;\nsub #(.P0(0) // l\n, /* a\nbb */ .P1(1), .PPPPPPP2(2)) u (.c(c));\nendmodule\n", o);
    CHECK(two_lines.find("    .P0       (0) // l\n    , /* a\nbb */ .P1     (1),\n    .PPPPPPP2 (2)\n") !=
          std::string::npos);
}

TEST_CASE("formatter regression: lists below a hanging parameter list", "[formatter][regression]") {
    FormatOptions o;
    o.instance.align = true;
    o.instance.parameter_layout = "hanging";
    // A directive right after the `(` leaves nothing to hang from: a block,
    // and the ports below it open from the `)`'s line.
    CHECK(format_stable("module m;\nsub #(\n`ifdef X\n.A(1),\n`endif\n.BBB(2)) u (.q(q));\nendmodule\n", o)
              .find("\n    .BBB (2)\n  ) u (\n    .q (q)\n") != std::string::npos);
    // Ports are measured from the module's line, where they are put.
    const std::string call = "    .data (f(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbb))\n";
    CHECK(format_stable("module m;\na_rather_long_module_name_here #(.W(1), .D(2)) u[2] (\n" + call + ");\nendmodule\n", o)
              .find(call) != std::string::npos);
}

TEST_CASE("formatter regression: a comment after a delay hash keeps its space", "[formatter][regression]") {
    CHECK(format_stable("module m;\n  initial # /* d */ 5 q = 1;\n  sub # /* p */ (1) u ();\nendmodule\n") ==
          "module m;\n  initial # /* d */ 5\n    q = 1;\n  sub # /* p */ (1) u();\nendmodule\n");
    CHECK(format_stable("module m;\n  initial #5 q = 1;\nendmodule\n") == "module m;\n  initial #5\n    q = 1;\nendmodule\n");
}

TEST_CASE("formatter regression: a stray format-on marker is indented like a comment", "[formatter][regression]") {
    CHECK(format_stable("module m;\n  assign a=b;\n// verilog_format:on\n  assign c=d;\nendmodule\n") ==
          "module m;\n  assign a = b;\n  // verilog_format:on\n  assign c = d;\nendmodule\n");
}

TEST_CASE("formatter regression: a format-off region that closes a block keeps later indent", "[formatter][regression]") {
    // The region is one verbatim token; the `end` inside it closed nothing,
    // and every line after it sat one level too deep.
    CHECK(format_stable("module m;\n"
                        "  always_comb begin\n"
                        "    // verilog_format: off\n"
                        "    if(x)y=1;\n"
                        "  end\n"
                        "  // verilog_format: on\n"
                        "  assign g=h;\n"
                        "endmodule\n") ==
          "module m;\n"
          "  always_comb begin\n"
          "    // verilog_format: off\n"
          "    if(x)y=1;\n"
          "  end\n"
          "  // verilog_format: on\n"
          "  assign g = h;\n"
          "endmodule\n");
    // A region that opens the block: what follows is inside it.
    CHECK(format_stable("module m;\n"
                        "  // verilog_format: off\n"
                        "  always_comb begin\n"
                        "  // verilog_format: on\n"
                        "  x=1;\n"
                        "  end\n"
                        "  always_comb\n"
                        "    // verilog_format: off\n"
                        "    begin\n"
                        "    // verilog_format: on\n"
                        "  w=1;\n"
                        "  end\n"
                        "  assign g=h;\n"
                        "endmodule\n") ==
          "module m;\n"
          "  // verilog_format: off\n"
          "  always_comb begin\n"
          "  // verilog_format: on\n"
          "    x = 1;\n"
          "  end\n"
          "  always_comb\n"
          "    // verilog_format: off\n"
          "    begin\n"
          "    // verilog_format: on\n"
          "    w = 1;\n"
          "  end\n"
          "  assign g = h;\n"
          "endmodule\n");
    // A balanced region changes nothing, nor do keywords in its comments.
    CHECK(format_stable("module m;\n"
                        "  always_comb begin\n"
                        "    // verilog_format: off\n"
                        "    if(x) begin y=1; end // end\n"
                        "    // verilog_format: on\n"
                        "    z=2;\n"
                        "  end\n"
                        "endmodule\n") ==
          "module m;\n"
          "  always_comb begin\n"
          "    // verilog_format: off\n"
          "    if(x) begin y=1; end // end\n"
          "    // verilog_format: on\n"
          "    z = 2;\n"
          "  end\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a declaration that fits only unaligned stays whole and gives way",
          "[formatter][regression]") {
    // WrapPass counted the padding before the initializer's `=` and broke
    // the call.  Alignment moves no break now: the call fits as written, so
    // it stays whole, and its line, too long aligned, leaves the group.
    FormatOptions o;
    o.column_limit = 40;
    o.var_declaration.align = true;
    o.var_declaration.section1_min_width = 12;
    o.var_declaration.section2_min_width = 8;
    o.var_declaration.section3_min_width = 10;
    CHECK(format_stable("module m;\n  logic a = fn(aaaa, bbbb, ccc);\n  logic [3:0] b;\nendmodule\n", o) ==
          "module m;\n"
          "  logic a = fn(aaaa, bbbb, ccc);\n"
          "  logic       [3:0]   b         ;\n"
          "endmodule\n");
    o.var_declaration.align_adaptive = true;
    CHECK(format_stable("module m;\n  logic a = fn(aaaa, bbbb, ccc);\nendmodule\n", o) ==
          "module m;\n"
          "  logic a = fn(aaaa, bbbb, ccc);\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a range edit replaces the lines asked for", "[formatter][regression]") {
    // The class header breaks over three more lines.  Slicing the formatted
    // text at the range's own line numbers dropped the range's last lines.
    const std::string src = "package p;\n"
                            "  class c #(type T = int, int D = 4) extends b;\n"
                            "    int n;\n"
                            "    function void f();\n"
                            "      if (x) n++;\n"
                            "    endfunction\n"
                            "  endclass\n"
                            "endpackage\n";
    const std::string formatted = format_source(src, FormatOptions{});
    const size_t begin = src.find("  class");
    const size_t end = src.find("endpackage");
    const auto span = formatted_span(src, formatted, begin, end);
    REQUIRE(span);
    CHECK(span->source_begin == begin);
    CHECK(span->source_end == end - 1);
    const std::string edited = src.substr(0, span->source_begin) +
                               formatted.substr(span->formatted_begin, span->formatted_end - span->formatted_begin) +
                               src.substr(span->source_end);
    CHECK(edited == formatted);

    // A range of one line inside: only that line changes.
    const size_t line = src.find("      if");
    const auto one = formatted_span(src, formatted, line, src.find("    endfunction"));
    REQUIRE(one);
    CHECK(src.substr(one->source_begin, one->source_end - one->source_begin) == "      if (x) n++;");
    CHECK(formatted.substr(one->formatted_begin, one->formatted_end - one->formatted_begin) ==
          "      if (x)\n        n++;");
    // Nothing but blank lines: no edit.
    CHECK_FALSE(formatted_span("a;\n\n\nb;\n", "a;\n\nb;\n", 3, 5));
}

TEST_CASE("formatter regression: disable fork in a format-off region opens no scope", "[formatter][regression]") {
    // `fork` after `disable` / `wait` names the forks to stop or wait for;
    // counted as an opener, it put every later line one level deeper.
    for (const char* stmt : {"disable   fork;", "wait   fork;"}) {
        INFO(stmt);
        const std::string src = std::string("module m;\n"
                                            "  initial begin\n"
                                            "    // verilog_format: off\n"
                                            "    ") + stmt + "\n"
                                "    // verilog_format: on\n"
                                "    x=1;\n"
                                "  end\n"
                                "endmodule\n";
        const std::string want = std::string("module m;\n"
                                             "  initial begin\n"
                                             "    // verilog_format: off\n"
                                             "    ") + stmt + "\n"
                                 "    // verilog_format: on\n"
                                 "    x = 1;\n"
                                 "  end\n"
                                 "endmodule\n";
        CHECK(format_stable(src) == want);
        std::string crlf;
        for (char c : src)
            crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
        CHECK(format_stable(crlf).find("\n    x = 1;\n") != std::string::npos);
    }
}

TEST_CASE("formatter regression: a define body in a format-off region opens no scope", "[formatter][regression]") {
    // `` `define START begin `` writes a `begin` into the macro, not into the
    // code around it, whether the body fits one line or continues.
    for (const char* def : {"  `define START begin\n", "  `define START \\\n     begin\n"}) {
        INFO(def);
        CHECK(format_stable(std::string("module m;\n"
                                        "  // verilog_format: off\n") +
                            def +
                            "  // verilog_format: on\n"
                            "  assign g=h;\n"
                            "endmodule\n") ==
              std::string("module m;\n"
                          "  // verilog_format: off\n") +
                  def +
                  "  // verilog_format: on\n"
                  "  assign g = h;\n"
                  "endmodule\n");
    }
}

// Formats `text` and wants it back unchanged.
#define CHECK_STANDS(text) CHECK(format_stable(text) == (text))

TEST_CASE("formatter regression: the body of a format-off region is read as any other code", "[formatter][regression]") {
    // `sequence` in a bin, `function` and `task` in a modport and a prototype
    CHECK_STANDS("module m;\n"
                        "  covergroup cg;\n"
                        "// verilog_format: off\n"
                        "cp: coverpoint a { bins b = default sequence; }\n"
                        "// verilog_format: on\n"
                        "    cq: coverpoint c;\n"
                        "  endgroup\n"
                        "  logic a;\n"
                        "endmodule\n");
    // open nothing.
    CHECK_STANDS("interface i;\n"
                        "// verilog_format: off\n"
                        "modport mp (import function f(int a), task g(), input b);\n"
                        "// verilog_format: on\n"
                        "  logic a;\n"
                        "endinterface\n");
    // Nor does an `extern` unit,
    CHECK_STANDS("// verilog_format: off\n"
                        "extern program p (input a);\n"
                        "extern module m2 (input a);\n"
                        "// verilog_format: on\n"
                        "module q;\n"
                        "  logic a;\n"
                        "endmodule\n");
    // or the `config` of a cell clause.
    CHECK_STANDS("config c;\n"
                        "// verilog_format: off\n"
                        "cell x use lib.k:config;\n"
                        "// verilog_format: on\n"
                        "  default liblist a;\n"
                        "endconfig\n"
                        "module q;\n"
                        "  logic a;\n"
                        "endmodule\n");
    // Of a conditional the first branch counts.
    CHECK_STANDS("// verilog_format: off\n"
                        "`ifdef A\n"
                        "module m(input a);\n"
                        "`else\n"
                        "module m(input b);\n"
                        "`endif\n"
                        "// verilog_format: on\n"
                        "  logic a;\n"
                        "endmodule\n");
}

TEST_CASE("formatter regression: what holds a quote does not hide the end of a format-off region", "[formatter][regression]") {
    // In a branch no one compiles,
    CHECK_STANDS("module m;\n"
                        "// verilog_format: off\n"
                        "`ifdef NOTDEF\n"
                        "  don\"t touch\n"
                        "`endif\n"
                        "// verilog_format: on\n"
                        "  assign b = c;\n"
                        "endmodule\n");
    // a macro body,
    CHECK_STANDS("module m;\n"
                        "// verilog_format: off\n"
                        "`define X don\"t\n"
                        "logic   q;\n"
                        "// verilog_format: on\n"
                        "  assign b = c;\n"
                        "endmodule\n");
    // an escaped name,
    CHECK_STANDS("module m;\n"
                        "// verilog_format: off\n"
                        "wire \\a\"b ;\n"
                        "// verilog_format: on\n"
                        "  assign b = c;\n"
                        "endmodule\n");
    // and a triple-quoted string.
    CHECK_STANDS("module m;\n"
                        "// verilog_format: off\n"
                        "string s = \"\"\" a \" b \"\"\";\n"
                        "// verilog_format: on\n"
                        "  assign b = c;\n"
                        "endmodule\n");
}

TEST_CASE("formatter regression: a format-off region that turns formatting off again costs what it holds",
          "[formatter][regression][scaling]") {
    const auto region = [](size_t n) {
        std::string text = "module m;\n// verilog_format: off\n";
        for (size_t i = 0; i < n; ++i)
            text += "// verilog_format: off\nlogic a;\n";
        text += "// verilog_format: on\nendmodule\n";
        return [text] { return scaling::cost([&] { format_source(text, FormatOptions{}); }); };
    };
    scaling::check("format-off markers in a region", 2.5, 8, region(500), region(4000));
}

TEST_CASE("formatter regression: a block macro in a format-off region opens and closes its block", "[formatter][regression]") {
    FormatOptions opts;
    opts.macros.block_begin_like = {"MY_BEGIN"};
    opts.macros.block_end_like = {"MY_END"};
    const std::string opens = "class c;\n// verilog_format: off\n`MY_BEGIN(c)\n// verilog_format: on\n"
                              "    int a;\n  `MY_END\n  int b;\nendclass\n";
    CHECK(format_source(opens, opts) == opens);
    const std::string closes = "class c;\n  `MY_BEGIN(c)\n    int a;\n// verilog_format: off\n`MY_END\n"
                               "// verilog_format: on\n  int b;\nendclass\n";
    CHECK(format_source(closes, opts) == closes);
}

TEST_CASE("formatter regression: a port of any type declares", "[formatter][regression]") {
    // With non-ANSI ports packed on a line, an ANSI header keeps one a line.
    FormatOptions opts;
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 4;
    for (const char* ports : {"  C #(8) a,\n  C #(8) b\n", "  event a,\n  chandle b\n", "  wand a,\n  tri0 b\n",
                              "  interface.mp a,\n  C #(8) b\n", "  `T(3) a,\n  `T(4) b\n", "  a, b, c, d\n"}) {
        const std::string module = std::string("module m(\n") + ports + ");\nendmodule\n";
        CHECK(format_source(module, opts) == module);
    }
}

TEST_CASE("formatter regression: every net type starts a declaration after a macro", "[formatter][regression]") {
    for (const char* net : {"wire", "uwire", "wand", "wor", "tri", "tri0", "tri1", "triand", "trior", "trireg",
                            "supply0", "supply1", "interconnect"})
        CHECK_STANDS("module m;\n  `M(x)\n  " + std::string(net) + " w;\nendmodule\n");
}

TEST_CASE("formatter regression: a comment before else keeps it on the line of its end", "[formatter][regression]") {
    FormatOptions opts;
    const std::string split = "module m;\n  initial begin\n    if (a) begin\n      x = 1;\n    end /* c */\n"
                              "    else begin\n      x = 2;\n    end\n  end\nendmodule\n";
    CHECK(format_source(split, opts) == split);
    opts.statement.wrap_end_else_clauses = false;
    const std::string joined = "module m;\n  initial begin\n    if (a) begin\n      x = 1;\n    end /* c */ else begin\n"
                               "      x = 2;\n    end\n  end\nendmodule\n";
    CHECK(format_source(joined, opts) == joined);
    const std::string line = "module m;\n  initial begin\n    if (a) begin\n      x = 1;\n    end // c\n"
                             "    else begin\n      x = 2;\n    end\n  end\nendmodule\n";
    CHECK(format_source(line, opts) == line);
}

TEST_CASE("formatter regression: a format-off region that opens or closes a unit keeps later indent", "[formatter][regression]") {
    // W-4 for every scope pair, not only `begin`/`end`: a `module`,
    // `function` or `class` the region opens indents what follows it, and an
    // `endmodule` or `endclass` it holds ends the unit for what follows.
    CHECK(format_stable("// verilog_format: off\n"
                        "module m(input a);\n"
                        "// verilog_format: on\n"
                        "assign g=h;\n"
                        "endmodule\n"
                        "module n;\n"
                        "assign x=y;\n"
                        "endmodule\n") ==
          "// verilog_format: off\n"
          "module m(input a);\n"
          "// verilog_format: on\n"
          "  assign g = h;\n"
          "endmodule\n"
          "module n;\n"
          "  assign x = y;\n"
          "endmodule\n");
    CHECK(format_stable("module m;\n"
                        "assign a=b;\n"
                        "// verilog_format: off\n"
                        "endmodule\n"
                        "// verilog_format: on\n"
                        "module n;\n"
                        "assign x=y;\n"
                        "endmodule\n") ==
          "module m;\n"
          "  assign a = b;\n"
          "// verilog_format: off\n"
          "endmodule\n"
          "// verilog_format: on\n"
          "module n;\n"
          "  assign x = y;\n"
          "endmodule\n");
    CHECK(format_stable("module m;\n"
                        "  // verilog_format: off\n"
                        "  function int f(int a);\n"
                        "  // verilog_format: on\n"
                        "  return a;\n"
                        "  endfunction\n"
                        "  assign g=h;\n"
                        "endmodule\n") ==
          "module m;\n"
          "  // verilog_format: off\n"
          "  function int f(int a);\n"
          "  // verilog_format: on\n"
          "    return a;\n"
          "  endfunction\n"
          "  assign g = h;\n"
          "endmodule\n");
    CHECK(format_stable("class c;\n"
                        "  int x;\n"
                        "  // verilog_format: off\n"
                        "  endclass\n"
                        "  // verilog_format: on\n"
                        "class d;\n"
                        "int y;\n"
                        "endclass\n") ==
          "class c;\n"
          "  int x;\n"
          "  // verilog_format: off\n"
          "  endclass\n"
          "  // verilog_format: on\n"
          "class d;\n"
          "  int y;\n"
          "endclass\n");
    // Prototypes and references open nothing: `extern`/`pure virtual`/DPI
    // methods, `typedef class`, a covergroup's `with function sample`, an
    // assertion's `property` and `default clocking cb;`.
    CHECK(format_stable("class c;\n"
                        "  // verilog_format: off\n"
                        "  extern function void f();\n"
                        "  pure virtual task t();\n"
                        "  import \"DPI-C\" function int g();\n"
                        "  typedef class q;\n"
                        "  covergroup cg with function sample(int v);\n"
                        "  endgroup\n"
                        "  assert property (a);\n"
                        "  default clocking cb;\n"
                        "  // verilog_format: on\n"
                        "  int y;\n"
                        "endclass\n") ==
          "class c;\n"
          "  // verilog_format: off\n"
          "  extern function void f();\n"
          "  pure virtual task t();\n"
          "  import \"DPI-C\" function int g();\n"
          "  typedef class q;\n"
          "  covergroup cg with function sample(int v);\n"
          "  endgroup\n"
          "  assert property (a);\n"
          "  default clocking cb;\n"
          "  // verilog_format: on\n"
          "  int y;\n"
          "endclass\n");
    // Only one branch of an `ifdef compiles: the region opens one function,
    // not two.
    CHECK(format_stable("module n;\n"
                        "// verilog_format: off\n"
                        "`ifdef A\n"
                        "function int f(int a);\n"
                        "`else\n"
                        "function int f(int b);\n"
                        "`endif\n"
                        "// verilog_format: on\n"
                        "return a;\n"
                        "endfunction\n"
                        "assign x=y;\n"
                        "endmodule\n") ==
          "module n;\n"
          "// verilog_format: off\n"
          "`ifdef A\n"
          "function int f(int a);\n"
          "`else\n"
          "function int f(int b);\n"
          "`endif\n"
          "// verilog_format: on\n"
          "    return a;\n"
          "  endfunction\n"
          "  assign x = y;\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a call's line length counts its semicolon", "[formatter][regression]") {
    // W-7: the check stopped at the `)`, so a line one column past the limit
    // stayed whole.
    FormatOptions o;
    o.column_limit = 27;
    CHECK(format_stable("module m;\n  assign r = fn(aaaa, bbb);\n  assign r = fn(aaaa, bbbb);\nendmodule\n", o) ==
          "module m;\n"
          "  assign r = fn(aaaa, bbb);\n"
          "  assign r = fn(\n"
          "               aaaa,\n"
          "               bbbb\n"
          "             );\n"
          "endmodule\n");
    // The estimate is the printed width: no gap in `[3:0]`, `][`, `8'hFF`
    // or `-c` (it used to count `[3 : 0]`, `] [`, `8 'hFF`, `- c`), nor
    // before a label's `:`; one after the `,` of `, .k(`; and the `));` a
    // call inside a cast carries.
    // What follows the `)` is counted up to the next break point, through
    // operators, `?:` and commas of a list that stayed whole; an inline block
    // comment and the gaps of `+:` count as printed.
    for (const std::string fits : {"  assign r = fn(a[3:0], b[1][2], 8'hFF, -c);\n",
                                   "  a_l: assert property (p(aa, bb));\n",
                                   "  assign r = int'(o.f(.v(e), .k(K)));\n",
                                   "  assign r = fn(aa) ? g + h : k[2:0];\n",
                                   "  assign r = {fn(aa, bb), w[15:1]};\n",
                                   "  assign r = fn(aa /* c */, bb);\n",
                                   "  assign r = fn(a[i*8 +: 8], b);\n"}) {
        CAPTURE(fits);
        o.column_limit = static_cast<int>(fits.size()) - 1;
        CHECK(format_stable("module m;\n" + fits + "endmodule\n", o) == "module m;\n" + fits + "endmodule\n");
        o.column_limit -= 1;
        CHECK(format_stable("module m;\n" + fits + "endmodule\n", o).find(fits) == std::string::npos);
    }

    // An aligned declaration's padding before `=` gives way: the call fits
    // without it, so it stays whole and the line is not aligned.
    FormatOptions a;
    a.var_declaration.align = true;
    a.var_declaration.section2_min_width = 4;
    a.var_declaration.section3_min_width = 8;
    a.column_limit = 50;
    CHECK(format_stable("module m;\ninitial begin\nstring s = n.substr(p.len(), n.len() - 1);\nend\nendmodule\n", a) ==
          "module m;\n"
          "  initial begin\n"
          "    string s = n.substr(p.len(), n.len() - 1);\n"
          "  end\n"
          "endmodule\n");
    // A blank line kept before `extends` starts the line the `#(` is
    // measured on.
    // A brace-less body is a level in from the line its control starts on,
    // not from where a broken header's `)` ended up.
    FormatOptions b;
    b.column_limit = 35;
    CHECK(format_stable("module m;\ninitial\nif (fnc(aaaaaa, bbbbbb, cccccc))\n`uvm_fatal(get_name(), \"msg\")\n"
                        "endmodule\n", b)
              .find("\n      `uvm_fatal(get_name(), \"msg\")\n") != std::string::npos);
    FormatOptions e;
    const std::string ext = "class c #(\n  int W = 1\n)\n\n    extends b #(.WIDTH(W), .DEPTH(1));\nendclass\n";
    e.column_limit = 38; // `    extends b #(.WIDTH(W), .DEPTH(1));`
    CHECK(format_stable(ext, e) == ext);
    e.column_limit = 37;
    CHECK(format_stable(ext, e).find("extends b #(\n") != std::string::npos);

    FormatOptions d;
    const std::string header = "  function logic [15:0] f(logic [7:0] a);\n";
    d.column_limit = static_cast<int>(header.size()) - 1;
    const std::string src = "module m;\n" + header + "  endfunction\nendmodule\n";
    CHECK(format_stable(src, d) == src);
    d.column_limit -= 1;
    CHECK(format_stable(src, d).find(header) == std::string::npos);
}

TEST_CASE("formatter regression: a declaration's alignment gives way where its aligned line is too long",
          "[formatter][regression]") {
    // The padding AlignPass puts before a declaration's `=` comes from the
    // whole group: the widest type and name of the declarations around it,
    // and `a, b` before the `=` of a declarator list.  A line that fits
    // aligned stays aligned; a column less and the line leaves its group,
    // its call still whole, and every line fits.
    auto longest_line = [](const std::string& text) {
        size_t widest = 0;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);)
            widest = std::max(widest, line.size());
        return static_cast<int>(widest);
    };
    auto check_boundary = [&](const std::string& src, FormatOptions o, const std::string& call_line) {
        o.column_limit = 400;
        const std::string whole = format_stable(src, o);
        const size_t at = whole.find(call_line);
        REQUIRE(at != std::string::npos);
        const size_t bol = whole.rfind('\n', at) + 1;
        const int width = static_cast<int>(whole.find('\n', at) - bol);
        CAPTURE(whole, width);
        o.column_limit = width;
        CHECK(format_stable(src, o) == whole);
        o.column_limit = width - 1;
        const std::string yielded = format_stable(src, o);
        CAPTURE(yielded);
        CHECK(yielded != whole);
        CHECK(yielded.find(call_line) != std::string::npos);
        CHECK(longest_line(yielded) <= width - 1);
    };

    FormatOptions o;
    o.indent_size = 4;
    o.var_declaration.align = true;
    // A declarator list: its name field `a, b` ends at the `=`.
    check_boundary("module m;\nfunction void g();\nlogic a, b = f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);\n"
                   "endfunction\nendmodule\n",
                   o, "= f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);");
    // A longer name in the group pushes the `=` past section3_min_width.
    check_boundary("module m;\nfunction void g();\nlogic [31:0] a_very_long_signal_name_over_30_chars_x;\n"
                   "string s = n.substr(p.len(), n.len() - 1);\nendfunction\nendmodule\n",
                   o, "= n.substr(p.len(), n.len() - 1);");
    // A leading attribute does not hide the declaration's padding.
    check_boundary("module m;\nfunction void g();\n(* keep *) logic b = f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);\n"
                   "endfunction\nendmodule\n",
                   o, "= f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);");
    // Nor does a qualifier in front of the type.
    check_boundary("class c;\nlocal int b = f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);\nendclass\n", o,
                   "= f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);");
    // The widest type of the group sets the name column.
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    check_boundary("module m;\nfunction void g();\nint unsigned [WIDTH-1:0] counter_value;\n"
                   "logic a, b = f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);\nendfunction\nendmodule\n",
                   o, "= f(xxxxxxxxxxxxxxxxxxxx, yyyyyyyyyyyyyyyyyyyy);");
}

TEST_CASE("formatter regression: a declaration group WrapPass measures is the one AlignPass aligns",
          "[formatter][regression]") {
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.section1_min_width = 1;
    o.var_declaration.section2_min_width = 1;
    o.var_declaration.section3_min_width = 1;
    o.var_declaration.section4_min_width = 1;
    o.column_limit = 40;
    // A directive ends the group: the long name above it does not push this
    // `=`, so the call fits.
    for (const char* directive : {"`ifdef X\n", "`define W 4\n"}) {
        CAPTURE(directive);
        const std::string endif = directive[1] == 'i' ? "`endif\n" : "";
        const std::string out = format_stable("module m;\n  logic [31:0] long_name_long_name_long;\n" +
                                                  std::string(directive) +
                                                  "  logic b = f(xxxxxxxxxx, yyyyyy);\n" + endif + "endmodule\n",
                                              o);
        CAPTURE(out);
        CHECK(out.find("  logic  b = f(xxxxxxxxxx, yyyyyy);\n") != std::string::npos);
    }
    // The later lines of an initializer a comment breaks end the group, so
    // its name does not push the `=` of the call after it.
    const std::string out = format_stable("module m;\n"
                                          "  logic long_name_long_name_long = g(a, // why\n"
                                          "    b);\n"
                                          "  logic b = f(xxxxxxxxxx, yyyyyy);\n"
                                          "endmodule\n",
                                          o);
    CAPTURE(out);
    CHECK(out.find("\n  logic  b = f(xxxxxxxxxx, yyyyyy);\n") != std::string::npos);
}

TEST_CASE("formatter regression: a declaration whose type breaks leaves its group before calls are measured",
          "[formatter][regression]") {
    // AlignPass aligns neither `fifo #(` nor `) f = new();`, so their widths
    // pad no `=` around them.
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    const std::string type = "class c;\nuvm_tlm_analysis_fifo #(my_item_t) fifo = new();\n";
    o.column_limit = 40;
    CHECK(format_stable(type + "int cnt = f(aaaaaaaaaaaaa, bbbbbbbbbbbbbb, ccccccccccc);\nendclass\n", o)
              .find("  int cnt = f(\n") != std::string::npos);
    // The same before the type, where the calls are decided first.
    CHECK(format_stable("class c;\nint cnt = f(aaaaaaaaaaaa, bbbbbbbbb);\n"
                        "uvm_tlm_analysis_fifo #(my_item_t) fifo = new();\nendclass\n",
                        o)
              .find("  int cnt = f(aaaaaaaaaaaa, bbbbbbbbb);\n") != std::string::npos);
    // A list in the name's dimension breaks the header too.
    CHECK(format_stable("class c;\n"
                        "my_t a [c #(T)::N] = xxxxxxxxxx + yyyyyyyyyyyyyyyyy + zzzzzzzz;\n"
                        "int cnt = f(aaaaaaa, bbbbbbb);\nendclass\n",
                        o)
              .find("  int cnt = f(aaaaaaa, bbbbbbb);\n") != std::string::npos);
    // So does an enum's body, which always breaks.
    FormatOptions d;
    d.var_declaration.align = true;
    CHECK(format_stable("class c;\nrand enum {IDLE, BUSY} st;\nint cnt = f(aaaaaaa, bbbbbbb);\nendclass\n", d)
              .find("= f(aaaaaaa, bbbbbbb);\n") != std::string::npos);
    // `BUSY[2]} state [...]` ends an enum; it declares no `state` of type BUSY.
    const std::string members = "module m;\nint bbbbbb = f(aaaaaa, bb);\nenum {IDLE, // idle\n"
                                "BUSY[2]} state [cfg #(W)::N];\nint a = f(aaaaaaaaaaa, bb);\nendmodule\n";
    o.column_limit = 30;
    CHECK(format_stable(members, o).find("  } state [cfg #(W)::N];\n") != std::string::npos);
    o.column_limit = 36;
    CHECK(format_stable(members, o).find("  int a = f(aaaaaaaaaaa, bb);\n") != std::string::npos);
}

TEST_CASE("formatter regression: the blanks before an aligned `;` break no call", "[formatter][regression]") {
    FormatOptions o;
    o.var_declaration.align = true;
    o.column_limit = 100;
    // The first initializer has no call to break, and its `;` column is every
    // line's: the lines below pass the limit by blanks alone.
    const std::string src = "module m;\n"
                            "logic hit = (req_valid & req_ready) | flush_q;\n"
                            "logic a = f(x);\n"
                            "logic [3:0] w = $clog2(N);\n"
                            "endmodule\n";
    const std::string out = format_stable(src, o);
    CAPTURE(out);
    CHECK(out.find("f(\n") == std::string::npos);
    CHECK(out.find("$clog2(\n") == std::string::npos);
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);)
        CHECK(line.size() <= 100);
}

TEST_CASE("formatter regression: a call that fits unaligned stays whole whatever its padding",
          "[formatter][regression]") {
    // The declaration's aligned `=` is past column 70; alignment gives way
    // and the call, which fits as written, is never broken for it.
    FormatOptions o;
    o.var_declaration.align = true;
    const std::string src = "module m;\nlogic a = f(xxxxxxx, yyyyyyy);\nendmodule\n";
    for (int limit : {70, 72}) {
        o.column_limit = limit;
        CHECK(format_stable(src, o) == "module m;\n  logic a = f(xxxxxxx, yyyyyyy);\nendmodule\n");
    }
}

TEST_CASE("formatter regression: a localparam of a named type gives way to the limit",
          "[formatter][regression]") {
    FormatOptions o;
    o.statement.align = true;
    o.statement.lhs_min_width = 30;
    o.var_declaration.align = true;
    const std::string src = "module m;\nlocalparam my_t B = f(xxxxxxxxxxxx, yyyyyyyyyyyyy, zzz);\nendmodule\n";
    const std::string line = "  localparam my_t B              = f(xxxxxxxxxxxx, yyyyyyyyyyyyy, zzz);";
    o.column_limit = static_cast<int>(line.size());
    CHECK(format_stable(src, o).find(line + "\n") != std::string::npos);
    // A column less, the padding gives way; the call stays whole.
    o.column_limit = static_cast<int>(line.size()) - 1;
    CHECK(format_stable(src, o).find("  localparam my_t B = f(xxxxxxxxxxxx, yyyyyyyyyyyyy, zzz);\n") !=
          std::string::npos);
    // AlignPass leaves an attribute-led one alone: no padding to count.
    o.column_limit = 60;
    const std::string attribute = "  (* keep *) localparam my_t B = f(xxxxxxxxxx, yyyyyyyyyy);\n";
    CHECK(format_stable("module m;\n" + attribute + "endmodule\n", o).find(attribute) != std::string::npos);
}

TEST_CASE("formatter regression: an escaped name's blank is part of its delimiter column", "[formatter][regression]") {
    // `\bus+1 ;` -- the blank ends the name, so no delimiter can stand closer.
    FormatOptions e;
    e.enum_declaration.align = true;
    CHECK(format_stable("typedef enum {A, \\LONG+1 , BB, C} t;\n", e) == "typedef enum {\n"
                                                                         "  A       ,\n"
                                                                         "  \\LONG+1 ,\n"
                                                                         "  BB      ,\n"
                                                                         "  C\n"
                                                                         "} t;\n");
    FormatOptions v;
    v.var_declaration.align = true;
    v.var_declaration.section2_min_width = 0;
    v.var_declaration.section3_min_width = 0;
    CHECK(format_stable("module m;\nlogic \\bus[3] ;\nlogic b;\nendmodule\n", v) == "module m;\n"
                                                                                 "  logic \\bus[3] ;\n"
                                                                                 "  logic b       ;\n"
                                                                                 "endmodule\n");
    CHECK(format_stable("module m;\nlogic a = \\bus+1 ;\nlogic b = 1;\nendmodule\n", v) ==
          "module m;\n"
          "  logic a = \\bus+1 ;\n"
          "  logic b = 1      ;\n"
          "endmodule\n");
    FormatOptions p;
    p.port_declaration.align = true;
    p.port_declaration.align_adaptive = false;
    p.port_declaration.section1_min_width = 0;
    p.port_declaration.section2_min_width = 0;
    p.port_declaration.section3_min_width = 0;
    p.port_declaration.section4_min_width = 0;
    p.port_declaration.section5_min_width = 1;
    const std::string ansi =
        format_stable("module m(input logic \\esc2 , input logic a, input logic b);\nendmodule\n", p);
    const std::string body = format_stable("module m(\\esc2 , a);\ninput logic \\esc2 ;\ninput logic a;\nendmodule\n", p);
    auto column = [](const std::string& text, const std::string& line_start, char delim) {
        const size_t at = text.find(line_start);
        REQUIRE(at != std::string::npos);
        return text.find(delim, at) - text.rfind('\n', at);
    };
    CAPTURE(ansi, body);
    CHECK(column(ansi, "input logic \\esc2", ',') == column(ansi, "input logic a", ','));
    CHECK(column(body, "input logic \\esc2", ';') == column(body, "input logic a", ';'));
}

TEST_CASE("formatter regression: a declaration's `=` column clears a wider name that has no `=`",
          "[formatter][regression]") {
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.section1_min_width = 1;
    o.var_declaration.section2_min_width = 1;
    o.var_declaration.section3_min_width = 1;
    o.var_declaration.section4_min_width = 1;
    // `mem2 [D][2]` could take an initializer too: the column leaves it the
    // blank before a `=`.
    CHECK(format_stable("module m;\n"
                        "logic [W-1:0] mem2 [D][2];\n"
                        "logic [1:0] x = 2'b01, y = 2'b10;\n"
                        "int unsigned cnt = 0;\n"
                        "endmodule\n",
                        o) == "module m;\n"
                              "  logic        [W-1:0] mem2 [D][2]                   ;\n"
                              "  logic        [1:0]   x           = 2'b01, y = 2'b10;\n"
                              "  int unsigned         cnt         = 0               ;\n"
                              "endmodule\n");
    // Without an initializer in the group the `;` keeps no blank before it.
    o.var_declaration.section4_min_width = 0;
    CHECK(format_stable("module m;\nlogic [W-1:0] mem2 [D][2];\nlogic x;\nendmodule\n", o) ==
          "module m;\n"
          "  logic [W-1:0] mem2 [D][2];\n"
          "  logic         x          ;\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a call breaks only where its lines then fit", "[formatter][regression]") {
    FormatOptions o;
    // What follows the `)` moves down with it: `$past(` / `x) |-> long;` only
    // moves the overflow to the `)` line.  The search breaks after the
    // implication instead (clang-format breaks after `|->`), the call whole.
    const std::string sva = "module m;\n"
                            "  property p;\n"
                            "    $past(rst || zero) |-> aaaaaaaa && bbbbbbbb && cccccccc;\n"
                            "  endproperty\n"
                            "endmodule\n";
    o.column_limit = 42; // `    ) |-> aaaaaaaa && bbbbbbbb && cccccccc;` is 43
    const std::string implication = "module m;\n"
                                    "  property p;\n"
                                    "    $past(rst || zero) |->\n"
                                    "        aaaaaaaa && bbbbbbbb && cccccccc;\n"
                                    "  endproperty\n"
                                    "endmodule\n";
    CHECK(format_stable(sva, o) == "module m;\n"
                                   "  property p;\n"
                                   "    $past(rst || zero) |->\n"
                                   "        aaaaaaaa && bbbbbbbb && cccccccc;\n"
                                   "  endproperty\n"
                                   "endmodule\n");
    o.column_limit = 43;
    CHECK(format_stable(sva, o) == implication);

    // A blank line BlankLinePass keeps ends the line, and so does an
    // instance's port list `(`: neither counts what comes after it.
    const std::string blank = "class c;\n"
                              "  task t();\n"
                              "    `M(aaaa, bbbb)\n"
                              "\n"
                              "    super.f();\n"
                              "  endtask\n"
                              "endclass\n";
    o.column_limit = 18; // `    `M(aaaa, bbbb)`
    CHECK(format_stable(blank, o) == blank);
    const std::string inst = "module m;\n"
                             "  sub #(.W(1)) u[3:0](\n"
                             "    .a(a)\n"
                             "  );\n"
                             "endmodule\n";
    o.column_limit = 22; // `  sub #(.W(1)) u[3:0](`
    CHECK(format_stable(inst, o) == inst);

    // `var_declaration.align` with section1 = 0 still puts the name a type's
    // width and a space past the indent, and the `=` section2 + 3 past it.
    FormatOptions a;
    a.var_declaration.align = true;
    a.column_limit = 1000;
    const std::string decl = "module m;\n  int q = bar(aaaa, bbbb, cccc, dddd, eeee);\nendmodule\n";
    const std::string aligned = format_stable(decl, a);
    const size_t at = aligned.find("  int");
    REQUIRE(at != std::string::npos);
    const int width = static_cast<int>(aligned.find('\n', at) - at);
    a.column_limit = width;
    CHECK(format_stable(decl, a) == aligned);
    // A column less, the padding gives way and the call stays whole.
    a.column_limit = width - 1;
    CHECK(format_stable(decl, a) == "module m;\n  int q = bar(aaaa, bbbb, cccc, dddd, eeee);\nendmodule\n");
}

TEST_CASE("formatter: a statement of many calls formats in linear time", "[formatter][scaling]") {
    // WrapPass measured each call's line by walking back to the line's start,
    // asking spacing_gap() -- itself a walk back over the statement at every
    // `(` -- for each gap: O(n^3) in one statement's calls, 52 s for 2000.
    // Then SyntaxPass, WrapPass and SpacingPass each still walked back over
    // the statement from every `(` (header keyword, `function`/`task`
    // before it): O(n^2).
    auto statements = [](int copies, int n, const char* sep) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += "  assign x = ";
            for (int i = 0; i < n; ++i)
                s += (i ? std::string(sep) : std::string()) + "f" + std::to_string(i) + "(a, b)";
            s += ";\n";
        }
        return s + "endmodule\n";
    };
    constexpr int kCalls = 2000;
    for (const auto& [name, sep] : {std::pair{"calls on one line", " + "},
                                    std::pair{"calls on lines of their own", " +\n    "}})
        check_format_scales(name, 2.0, statements(4, kCalls, sep), statements(1, kCalls * 4, sep));
}

TEST_CASE("formatter: a run of comments in one statement formats in linear time", "[formatter][scaling]") {
    // 1 statement holding a run of 16000 comments against 160 holding 100, the
    // same tokens but for the statements' own.
    auto statements = [](const char* before, const char* after, int copies, int comments) {
        std::string s = "module m;\ninitial begin\n";
        for (int c = 0; c < copies; ++c) {
            s += before;
            for (int i = 0; i < comments; ++i)
                s += "/* c */ ";
            s += after;
        }
        return s + "end\nendmodule\n";
    };
    FormatOptions opts;
    opts.column_limit = 80;
    const std::pair<const char*, const char*> shapes[] = {
        {"x = a + ", "b;\n"}, {"foo(a, ", "b);\n"}, {"foo(", "b);\n"}, {"x = a ", "+ b;\n"}};
    for (const auto& [before, after] : shapes)
        check_format_scales(std::string("comments after `") + before + "`", 2.0,
                            statements(before, after, 160, 100),
                            statements(before, after, 1, 16000), opts);
}

TEST_CASE("formatter: a row of macros in one statement formats in linear time",
          "[formatter][macro][scaling]") {
    // The item parser asks, at every macro that ends its source line, where
    // its row starts and what the item assigned before it.  An answer that
    // walks the row again is O(n^2).  1 statement holding 16000 lines
    // against 80 holding 200.
    auto statements = [](const char* line, int copies, int lines) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += "assign x = a\n";
            for (int i = 0; i < lines; ++i)
                s += line;
            s += ";\n";
        }
        return s + "endmodule\n";
    };
    for (const auto& [name, line] :
         {std::pair{"macros", "`A\n"}, std::pair{"macros and operands", "`OP\nb\n"}})
        check_format_scales(name, 2.0, statements(line, 80, 200), statements(line, 1, 16000));
}

TEST_CASE(
    "formatter: blocks nested in each other's calls format in the time of blocks side by side",
    "[formatter][scaling]") {
    // The statement around a broken block is searched without the block's
    // body, which holds the next statement: what a search costs is its own
    // tokens, whatever lies between them.  Looked up for each token in a list
    // of every token of the bodies, 800 blocks took 4 s.  One nest against
    // the same blocks in nests of 50.
    auto nests = [](const char* open, const char* close, int count, int depth) {
        std::string s = "module m;\ninitial begin\n";
        for (int c = 0; c < count; ++c) {
            s += "foo(r.randomize() with { ";
            for (int i = 0; i < depth; ++i)
                s += open;
            s += "b < 1;";
            for (int i = 0; i < depth; ++i)
                s += close;
            s += " });\n";
        }
        return s + "end\nendmodule\n";
    };
    FormatOptions opts;
    opts.column_limit = 60;
    // Healthy is up to 2.2 and 3.0 on Linux, 2.9 and 4.3 on macOS; the lookup
    // above is 53 and 19.
    check_format_scales("nested constraint blocks", 6.0, nests("if (a) { ", " }", 16, 50),
                        nests("if (a) { ", " }", 1, 800), opts);
    check_format_scales("nested calls with blocks", 6.0,
                        nests("a == foo(r.randomize() with { ", " });", 8, 50),
                        nests("a == foo(r.randomize() with { ", " });", 1, 400), opts);
}

TEST_CASE("formatter: a statement of many brackets or directives formats in linear time",
          "[formatter][scaling]") {
    // What owns a `{` or a `#(` (an `enum`, a `constraint`, a `class`) is
    // carried along with the walk; walked back to from each one it cost
    // O(n^2) in a statement holding many.  So did conditional directives in
    // a row, walked over again from each of them.
    auto statements = [](const char* first, const std::string& line, const char* last, int copies,
                         int lines) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += first;
            for (int i = 0; i < lines; ++i)
                s += line;
            s += last;
        }
        return s + "endmodule\n";
    };
    const std::tuple<const char*, const char*, const char*, const char*> shapes[] = {
        {"concatenations", "initial foo(\n", "{a, b},\n", "c);\n"},
        {"parameter lists", "", "foo #(3) `I(a)\n", ";\n"},
        {"directives", "assign x = a\n", "`ifdef A\n+ b\n`endif\n", ";\n"}};
    for (const auto& [name, first, line, last] : shapes)
        check_format_scales(name, 2.0, statements(first, line, last, 80, 100),
                            statements(first, line, last, 1, 8000));
}

TEST_CASE("formatter: a file of many broken statements formats in linear time", "[formatter][scaling]") {
    // WrapPass collected each searched statement's lists by scanning every
    // list of the file (lists_within()): O(statements x lists), 10.5 s for
    // a 160k-line file of broken calls.  Each statement here is searched
    // (the user's break after `+` is kept, no limit).  25000 statements of
    // two lists against 2500 of twenty.
    auto file = [](int statements, int lists) {
        std::string s = "module m;\n";
        for (int i = 0; i < statements; ++i) {
            s += "  assign x = {a}";
            for (int k = 1; k < lists; ++k)
                s += " +\n    {b}";
            s += ";\n";
        }
        return s + "endmodule\n";
    };
    check_format_scales("broken statements", 2.0, file(2500, 20), file(25000, 2));
}

TEST_CASE("formatter: a header of many macro lines without a comma formats in linear time", "[formatter][scaling]") {
    // Each macro line ends an element (header_ports()); the search for the
    // next `,` started over after each, up to the header's `)`.  One header
    // against the same lines in headers of 250.
    auto headers = [](int count, int lines) {
        std::string s;
        for (int c = 0; c < count; ++c) {
            s += "module m (\n";
            for (int i = 0; i < lines; ++i)
                s += "  `M\n  input a\n";
            s += ");\nendmodule\n";
        }
        return s;
    };
    check_format_scales("macro lines in a header", 3.0, headers(64, 250), headers(1, 16000));
}

TEST_CASE("formatter: a file of many conditional chains formats in two runs' time", "[formatter][scaling]") {
    // Chains side by side share their branch runs (branch_runs()): 200
    // `ifdef/`else chains take two layout runs, not 2^200.  The runs are
    // counted; the cost, against the same file with each directive turned into
    // a comment (one run, the same tokens), is for what else a chain may cost.
    auto file = [](bool directives) {
        std::string s = "module m;\n";
        for (int i = 0; i < 200; ++i) {
            const std::string n = std::to_string(i);
            s += (directives ? "`ifdef A" : "// ifdef A") + n + "\n  assign a" + n + " = b" + n + " + c;\n" +
                 (directives ? "`else\n" : "// else\n") + "  assign a" + n + " = d" + n + ";\n" +
                 (directives ? "`endif\n" : "// endif\n");
        }
        return s + "endmodule\n";
    };
    svfmt::TokenStream tokens = svfmt::TokenCollector(file(true), FormatOptions{}).collect();
    std::vector<svfmt::TokenStream> runs;
    svfmt::format_tokens(tokens, FormatOptions{}, &runs);
    CHECK(runs.size() == 2);
    check_format_scales("conditional chains", 1.6, file(false), file(true));
}

TEST_CASE("formatter: a long parameter list formats in linear time with declaration alignment",
          "[formatter][scaling]") {
    // var_declaration.align asks, at each line inside parentheses, which
    // bracket encloses it (a struct body's members are declarations, a
    // parameter list's items are not).  That walked back over the list from
    // every line: O(n^2) in its length, 33 s for 32000 parameters.  It is a
    // SyntaxPass fact now.
    auto headers = [](int copies, int n) {
        std::string s;
        for (int c = 0; c < copies; ++c) {
            s += "module m #(\n";
            for (int i = 0; i < n; ++i)
                s += (i ? ",\n" : "") + std::string("  parameter int P") + std::to_string(i) + " = 1";
            s += "\n) ();\nendmodule\n";
        }
        return s;
    };
    FormatOptions opts;
    opts.var_declaration.align = true;
    constexpr int kParams = 2000;
    check_format_scales("parameters", 2.0, headers(4, kParams), headers(1, kParams * 4), opts);
}

TEST_CASE("formatter: calls in a concatenation after many arguments format in linear time",
          "[formatter][scaling]") {
    // `f(a0, ..., aN, {g(0), ..., g(N)})` -- WrapPass asks, at each `g(`,
    // whether a struct body lies between it and `f(`; that asked whether the
    // `{` opens one by walking back over every `aK`: O(n^2).  It is a
    // SyntaxPass fact now.
    auto statements = [](int copies, int n) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += "  initial x = f(";
            for (int i = 0; i < n; ++i)
                s += "a" + std::to_string(i) + ", ";
            s += "{";
            for (int i = 0; i < n; ++i)
                s += (i ? ", g(" : "g(") + std::to_string(i) + ")";
            s += "});\n";
        }
        return s + "endmodule\n";
    };
    constexpr int kArgs = 3000;
    check_format_scales("calls in a concatenation", 2.0, statements(4, kArgs), statements(1, kArgs * 4));
}

TEST_CASE("formatter: a statement searched again without its joined breaks formats in linear time",
          "[formatter][scaling]") {
    // With no limit, a statement the search refuses with the user's breaks in
    // it is searched again with all of them joined (break_long_lines()): once,
    // not once per break.
    auto statements = [](int copies, int n) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += "  and ";
            for (int i = 0; i < n; ++i)
                s += (i ? ", " : "") + std::string("g") + std::to_string(i) + " (y, a +\nb)";
            s += ";\n";
        }
        return s + "endmodule\n";
    };
    constexpr int kBlocks = 1500;
    check_format_scales("joined breaks", 2.0, statements(4, kBlocks), statements(1, kBlocks * 4));
}

TEST_CASE("formatter: alignment gives way in a bounded number of rounds", "[formatter][scaling]") {
    // Each round renders the file and takes the widest overflowing line out
    // of each run of them.  A run of lines all past the limit took one round
    // a line: O(n^2), 1.8 s for 1000 declarations.  They leave together now,
    // and past 16 rounds every overflowing line leaves at once.
    // Four modules of 150 lines against one of 600.
    auto groups = [](int copies, int n, bool already_long) {
        std::string s;
        for (int line = 0; line < copies * n; ++line) {
            const int i = line % n;
            if (i == 0)
                s += "module m;\n";
            // Already long: every line past 60 unaligned, each a
            // column wider: widths that repeat would leave several to a round,
            // and hide the fault.  Else every line fits alone and only the widest type's
            // padding pushes the rest past the limit.  No `=`: a line that is
            // too long breaks after it.
            const int type = already_long ? i % 2 : i * 30 / n;
            s += "t" + std::string(type, 'x') + " s" +
                 std::string(already_long ? 60 + i : 45 - type, 'y') + ";\n";
            if (i == n - 1)
                s += "endmodule\n";
        }
        return s;
    };
    FormatOptions o;
    o.column_limit = 60;
    o.var_declaration.align = true;
    o.var_declaration.section1_min_width = 0;
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    o.var_declaration.section4_min_width = 0;
    constexpr int kLines = 150;
    for (bool already_long : {true, false})
        check_format_scales(
            already_long ? "alignment, lines already long" : "alignment, lines pushed out", 2.0,
            groups(4, kLines, already_long), groups(1, kLines * 4, already_long), o);
}

TEST_CASE("formatter: members without a `;` align in linear time", "[formatter][scaling]") {
    // `struct { logic a } s;` -- while it is typed.  The search for the
    // member's `;` ends with the braces it is in, not with the file.
    const auto lines = [](const std::string& line) {
        std::string s = "module m;\n";
        for (int i = 0; i < 4000; ++i)
            s += line;
        return s + "endmodule\n";
    };
    FormatOptions o;
    o.var_declaration.align = true;
    check_format_scales("alignment, members without a `;`", 2.0, lines("struct { logic a; } s;\n"),
                        lines("struct { logic a } s;\n"), o);
}

TEST_CASE("formatter: a statement of many chained instances formats in linear time", "[formatter][scaling]") {
    // `sub u1 (...), u2 (...), ...;` -- the instance and gate predicates
    // (now the item parser's) asked each instance about the one before it,
    // all the way back to the first, and spacing_gap() walked back from
    // every `:` (`u1[1:0]`) looking for a config's `use`: O(n^2) in one
    // statement's instances.
    // `sub u0 (a, b), ...`, `sub u0[1:0] (a, b), ...`, `and g0 (a, b), ...`
    auto statements = [](int copies, int n, const char* head, const char* name, const char* dims) {
        std::string s = "module m;\n";
        for (int c = 0; c < copies; ++c) {
            s += std::string("  ") + head;
            for (int i = 0; i < n; ++i)
                s += (i ? ", " : " ") + std::string(name) + std::to_string(i) + dims + " (a, b)";
            s += ";\n";
        }
        return s + "endmodule\n";
    };
    struct Shape {
        const char* head;
        const char* name;
        const char* dims;
        int instances;
    };
    // The array shape was the slowest quadratic one (146 s for 16000), so it
    // runs smaller: a regression still fails in seconds, not minutes.
    const Shape shapes[] = {{"sub", "u", "", 4000}, {"and", "g", "", 4000}, {"sub", "u", "[1:0]", 1000}};
    for (const Shape& shape : shapes)
        check_format_scales(std::string("instances of ") + shape.head + shape.dims, 2.5,
                            statements(8, shape.instances, shape.head, shape.name, shape.dims),
                            statements(1, shape.instances * 8, shape.head, shape.name, shape.dims));
}

TEST_CASE("formatter: item parser is linear", "[formatter][scaling]") {
    // StructureParser (SyntaxPass's item step) is one forward pass.  Timed
    // alone, on streams SyntaxPass has annotated,
    // shapes whose ratio does not hang on the cache:
    // - depth: brace-less `if (c)` / `else` nested 25 deep (400 copies)
    //   against one nest 10000 deep, the same token count, so the cache is
    //   the same on both sides.  A body done pops every header above it, and
    //   each looks ahead for an `else`.  A linear parser is 1; a cost per item
    //   that grows with the depth adds the depth times itself, so the deepest
    //   nest shows the cheapest one.
    // - length: one file of 40000 `assign`s against 8 files of 5000: linear
    //   is 1, quadratic 8.  Eight files, not one eight times: that one would
    //   stay in the cache while the long file does not fit (3.5 on one CPU).
    auto nested = [](int depth, int copies) {
        std::string s = "module m;\ninitial begin\n";
        for (int copy = 0; copy < copies; ++copy) {
            for (int d = 0; d < depth; ++d)
                s += "if (c)\n";
            s += "x = 1;\n";
            for (int d = 0; d < depth; ++d)
                s += "else y = 1;\n";
        }
        return s + "end\nendmodule\n";
    };
    auto assigns = [](int lines) {
        std::string s = "module m;\n";
        for (int i = 0; i < lines; ++i)
            s += "assign a" + std::to_string(i) + " = b + c;\n";
        return s + "endmodule\n";
    };
    // Broken code: closers that close none of the blocks open around them.
    auto stray = [](int depth, int copies) {
        std::string s = "module m;\n";
        for (int copy = 0; copy < copies; ++copy)
            for (const char* line : {"begin\n", "endgroup\n", "end\n"})
                for (int d = 0; d < depth; ++d)
                    s += line;
        return s + "endmodule\n";
    };
    auto annotated = [](const std::string& src) {
        FormatOptions opts;
        svfmt::TokenStream tokens = svfmt::TokenCollector(src, opts).collect();
        svfmt::SyntaxPass{}.run(tokens);
        return tokens;
    };
    struct Shape {
        const char* name;
        std::string small, large;
        int copies; // streams of `small`, as many tokens as `large` in all
        double limit;
    };
    const Shape shapes[] = {
        {"nested if/else, depth 25 and 10000", nested(25, 400), nested(10000, 1), 1, 1.5},
        // A walk of the open blocks per closer measures far above 1.5.
        {"stray closers, depth 25 and 10000", stray(25, 400), stray(10000, 1), 1, 1.5},
        {"assigns, 5000 and 40000 lines", assigns(5000), assigns(40000), 8, 3.0},
    };
    for (const Shape& shape : shapes) {
        std::vector<svfmt::TokenStream> small, large;
        for (int copy = 0; copy < shape.copies; ++copy)
            small.push_back(annotated(shape.small));
        large.push_back(annotated(shape.large));
        const auto parsing = [](std::vector<svfmt::TokenStream>& streams) {
            return [&] {
                return scaling::cost([&] {
                    for (svfmt::TokenStream& tokens : streams)
                        svfmt::StructureParser(tokens).run();
                });
            };
        };
        scaling::check(shape.name, shape.limit, 1, parsing(small), parsing(large));
        REQUIRE(large[0].back().immutable.syntax.item_kind == svfmt::ItemKind::BlockFooter);
    }
}

TEST_CASE("formatter regression: a range edit on CRLF lines keeps the line ends", "[formatter][regression]") {
    // The span ended past the last line's `\r`, so applying the edit deleted
    // it and joined the line's CRLF into a bare LF.
    const std::string src = "module m;\r\nassign  a=b;\r\nassign c  =d;\r\nendmodule\r\n";
    const std::string formatted = format_source(src, FormatOptions{});
    const size_t begin = src.find("assign");
    const size_t end = src.find("endmodule");
    const auto span = formatted_span(src, formatted, begin, end);
    REQUIRE(span);
    CHECK(src.compare(span->source_end, 2, "\r\n") == 0);
    CHECK(formatted[span->formatted_end] == '\n');
    const std::string edited = src.substr(0, span->source_begin) +
                               formatted.substr(span->formatted_begin, span->formatted_end - span->formatted_begin) +
                               src.substr(span->source_end);
    const std::string tail = "  assign c = d;\r\nendmodule\r\n";
    CHECK(edited.compare(edited.size() - tail.size(), tail.size(), tail) == 0);
}

TEST_CASE("formatter regression: a line continuation after an ifdef stays on its line", "[formatter][regression]") {
    // The `\` was a token of its own after the `` `ifdef `` and moved to the
    // next line; the safety check then refused to format the file.
    const std::string src = "module m;\n"
                            "`ifdef X \\\n"
                            "  `dv_fatal(\"x\")\n"
                            "`endif\n"
                            "endmodule\n";
    const std::string once = format_stable(src);
    CHECK(once.find("`ifdef X \\\n") != std::string::npos);
}

TEST_CASE("formatter regression: comments that trail a list opener or separator stay on its line",
          "[formatter][regression]") {
    // A comment is trailing or own-line by where the input put it, and the
    // output must put it there again.  `( /* a */ /* b */` kept only the
    // first on the opener's line, and `, /* t */ // more` moved `/* t */` to
    // lead the next item; read again, either was an own-line comment, and
    // the second format moved it.
    const std::string input = R"SV(module m;
  sub u_p (/* a */ /* b */ .clk(clk), .dd(d));
  sub #(.A(1), /* t */ // more
        .C(3)) u_c (.x(x));
  initial z = fn(aa, /* t */ // more
                 bb);
endmodule
)SV";
    const std::string expected = R"SV(module m;
  sub u_p( /* a */ /* b */
    .clk(clk),
    .dd(d)
  );
  sub #(
    .A(1), /* t */ // more
    .C(3)
  ) u_c(
    .x(x)
  );
  initial
    z = fn(
          aa, /* t */ // more
          bb
        );
endmodule
)SV";
    CHECK(format_stable(input) == expected);
    // Between two connections: the comments the input ended a line with
    // stay at that line's end, and the ones that lead a connection lead it
    // on its line.  So does one after a comma kept in front of its item.
    const std::string ports = R"SV(module m;
  sub u_i (.a(a), /* a */ /* b */
           .b(b), /* c */
           /* d */ .c(c), // l
           /* e */ /* f */ .d(d));
  sub #(.P0(0) // l
        , /* a */
        .P1(1)) u_l (.c(c));
endmodule
)SV";
    const std::string ports_expected = R"SV(module m;
  sub u_i(
    .a(a), /* a */ /* b */
    .b(b), /* c */
    /* d */ .c(c), // l
    /* e */ /* f */ .d(d)
  );
  sub #(
    .P0(0) // l
    , /* a */
    .P1(1)
  ) u_l(
    .c(c)
  );
endmodule
)SV";
    CHECK(format_stable(ports) == ports_expected);
    // After a directive, the comment that starts a line keeps a line of its
    // own: read again it is that line's comment, not the comma's.
    const std::string directive = format_stable("module m;\nsub u (.a(a),\n`ifdef X\n/* t */ /* v */ .b(b),\n`endif\n.c(c));\nendmodule\n");
    CHECK(directive.find("`ifdef X\n    /* t */\n    /* v */\n    .b(b),\n") != std::string::npos);
}

TEST_CASE("formatter regression: a line is measured at the indent it prints at", "[formatter][regression]") {
    // WrapPass measured a line at the scope depth SyntaxPass counted, which
    // missed a scope a macro opens and gave a brace-less body in a case item
    // its control's level plus one.  Each line below printed past the limit
    // (the search breaks each where it takes fewest columns past it: at the
    // `=`, the call left whole).
    FormatOptions o;
    o.column_limit = 51;
    const std::string macro = format_stable("module m;\n`uvm_object_utils_begin(foo)\n"
                                            "  assign xxxxx = compute_value(alpha, beta, gamma);\n"
                                            "`uvm_object_utils_end\nendmodule\n",
                                            o);
    std::istringstream lines(macro);
    for (std::string line; std::getline(lines, line);)
        CHECK(line.size() <= 51);
    o.column_limit = 46;
    const std::string body = format_stable("module m;\nalways_comb case (s)\n"
                                           "  default: for (int i = 0; i < 4; i++) yyyy[i] = compute_value(alpha, beta, g);\n"
                                           "endcase\nendmodule\n",
                                           o);
    std::istringstream body_lines(body);
    for (std::string line; std::getline(body_lines, line);)
        CHECK(line.size() <= 46);
}

TEST_CASE("formatter regression: alignment gives way at column_limit, widest line first",
          "[formatter][regression]") {
    // Lines are broken as if nothing were aligned; then the widest line its
    // columns push past the limit leaves its group, and the lines around it
    // align again without it.
    FormatOptions d;
    d.default_indent_level_inside_outmost_block = 0;
    d.var_declaration.align = true;
    d.var_declaration.section1_min_width = 0;
    d.var_declaration.section2_min_width = 0;
    d.var_declaration.section3_min_width = 0;
    d.var_declaration.section4_min_width = 0;
    d.column_limit = 60;
    CHECK(format_stable("module m;\nlogic [7:0] a = 8'd5;\nlogic bb = 1'b0;\n"
                        "string s = \"a string literal long enough to pass the limit\";\nint cnt = 0;\nendmodule\n",
                        d) ==
          "module m;\n"
          "logic [7:0] a  = 8'd5;\n"
          "logic       bb = 1'b0;\n"
          "string s = \"a string literal long enough to pass the limit\";\n"
          "int cnt = 0;\n"
          "endmodule\n");

    // The widest connection fits unaligned (63 columns: WrapPass leaves it
    // whole) and would not aligned.
    FormatOptions i;
    i.instance.align = true;
    i.column_limit = 63;
    CHECK(format_stable("module m;\nsub u (\n.clk(clk),\n.data(data_q),\n"
                        ".a_much_longer_port_name(some_rather_long_signal_name_here)\n);\nendmodule\n",
                        i) ==
          "module m;\n"
          "  sub u (\n"
          "    .clk  (clk   ),\n"
          "    .data (data_q),\n"
          "    .a_much_longer_port_name(some_rather_long_signal_name_here)\n"
          "  );\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a declaration whose ; an unclosed comment swallows ends at the end of the file",
          "[formatter][regression]") {
    // Fuzz (nightly): `/*` never closes, so the declaration has no `;`; WrapPass
    // breaks it, and AlignPass read the depth of the token past its last line,
    // one past the end of the stream.
    FormatOptions o;
    o.var_declaration.align = true;
    const std::string src = "riscv_instr_group_t supported_isa[$] = {RV32I, RV32M, RV32C, RV32F, RV32FC, "
                            "RV/*32D, RV32DC, RV32A};\n";
    std::string out;
    REQUIRE_NOTHROW(out = format_source(src, o));
    CHECK(format_source(out, o) == out);
}

TEST_CASE("formatter regression: widths count columns, not bytes", "[formatter][regression]") {
    // "한글" is 6 bytes and 4 columns wide: the `;` after `"x"` lines up with
    // the one after it on screen.
    FormatOptions a;
    a.default_indent_level_inside_outmost_block = 0;
    a.var_declaration.align = true;
    a.var_declaration.section1_min_width = 0;
    a.var_declaration.section2_min_width = 0;
    a.var_declaration.section3_min_width = 0;
    a.var_declaration.section4_min_width = 0;
    CHECK(format_stable("module m;\nstring a = \"\xED\x95\x9C\xEA\xB8\x80\";\nstring bb = \"x\";\nendmodule\n", a) ==
          "module m;\n"
          "string a  = \"\xED\x95\x9C\xEA\xB8\x80\";\n"
          "string bb = \"x\"   ;\n"
          "endmodule\n");

    // 32 columns, 36 bytes: it fits a limit of 32.
    FormatOptions c;
    c.default_indent_level_inside_outmost_block = 0;
    c.column_limit = 32;
    const std::string call = "assign r = f(\"\xED\x95\x9C\xEA\xB8\x80\xED\x95\x9C\xEA\xB8\x80\", aaaaa);\n";
    CHECK(format_stable("module m;\n" + call + "endmodule\n", c) == "module m;\n" + call + "endmodule\n");
    c.column_limit = 31;
    CHECK(format_stable("module m;\n" + call + "endmodule\n", c).find(call) == std::string::npos);
}

TEST_CASE("formatter regression: column_limit 0, the default, is no limit", "[formatter][regression]") {
    FormatOptions o;
    CHECK(o.column_limit == 0);
    const std::string line =
        "  assign r = foo(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb, "
        "cccccccccccccccccccccccccccccccccccccccc, dddddddddddddddddddddddddddddddddddd);\n";
    CHECK(format_stable("module m;\n" + line + "endmodule\n", o) == "module m;\n" + line + "endmodule\n");
    o.column_limit = 100;
    CHECK(format_stable("module m;\n" + line + "endmodule\n", o).find(line) == std::string::npos);
}

TEST_CASE("formatter regression: a trailing comment with blanks after it does not count toward the limit",
          "[formatter][regression]") {
    // The blanks after the comment are trimmed from the output, so the line
    // is measured where the comment starts, not by finding its text.
    FormatOptions o;
    o.default_indent_level_inside_outmost_block = 0;
    o.var_declaration.align = true;
    o.var_declaration.section1_min_width = 0;
    o.var_declaration.section2_min_width = 0;
    o.var_declaration.section3_min_width = 0;
    o.var_declaration.section4_min_width = 0;
    o.column_limit = 20;
    CHECK(format_stable("module m;\nlogic a; // a long comment past the limit   \nlogic [7:0] bb;\nendmodule\n", o) ==
          "module m;\n"
          "logic       a ; // a long comment past the limit\n"
          "logic [7:0] bb;\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: wide emoji and symbols count two columns", "[formatter][regression]") {
    // U+1F680 (rocket), U+2705 (check mark), U+26A1 (high voltage): East Asian
    // Width W.  "🚀🚀" and "✅⚡" are 6 columns, as wide as "abcd".
    FormatOptions a;
    a.default_indent_level_inside_outmost_block = 0;
    a.var_declaration.align = true;
    a.var_declaration.section1_min_width = 0;
    a.var_declaration.section2_min_width = 0;
    a.var_declaration.section3_min_width = 0;
    a.var_declaration.section4_min_width = 0;
    CHECK(format_stable("module m;\nstring a = \"\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\";\nstring bb = \"\xE2\x9C\x85\xE2\x9A\xA1\";\n"
                        "string ccc = \"abcd\";\nendmodule\n",
                        a) ==
          "module m;\n"
          "string a   = \"\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80\";\n"
          "string bb  = \"\xE2\x9C\x85\xE2\x9A\xA1\";\n"
          "string ccc = \"abcd\";\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a directive on a hanging list's first or last line makes it a block",
          "[formatter][regression]") {
    // A hanging list lines its items up under the first one, on the `(`'s
    // line, and closes on the last one's.  A directive takes a line of its
    // own: right after the `(` there is no first item to hang from, and
    // right before the `)` no last item to close on -- as with a comment
    // there, the list is a block.
    FormatOptions hanging;
    hanging.module.parameter_layout = "hanging";
    hanging.instance.parameter_layout = "hanging";
    hanging.function_declaration.layout = "hanging";

    CHECK(format_stable("module m #(\n"
                        "`ifdef WIDE\n"
                        "  parameter int W = 64,\n"
                        "`else\n"
                        "  parameter int W = 32,\n"
                        "`endif\n"
                        "  parameter int D = 4\n"
                        ") ();\n"
                        "endmodule\n",
                        hanging) == "module m #(\n"
                                    "`ifdef WIDE\n"
                                    "  parameter int W = 64,\n"
                                    "`else\n"
                                    "  parameter int W = 32,\n"
                                    "`endif\n"
                                    "  parameter int D = 4\n"
                                    ")();\n"
                                    "endmodule\n");

    CHECK(format_stable("module m #(\n"
                        "  parameter int D = 4,\n"
                        "`ifdef WIDE\n"
                        "  parameter int W = 64\n"
                        "`else\n"
                        "  parameter int W = 32\n"
                        "`endif\n"
                        ") ();\n"
                        "endmodule\n",
                        hanging) == "module m #(\n"
                                    "  parameter int D = 4,\n"
                                    "`ifdef WIDE\n"
                                    "  parameter int W = 64\n"
                                    "`else\n"
                                    "  parameter int W = 32\n"
                                    "`endif\n"
                                    ")();\n"
                                    "endmodule\n");

    // An instance's overrides decide the same way.
    CHECK(format_stable("module t;\n"
                        "  sub #(\n"
                        "`ifdef WIDE\n"
                        "    .W(64),\n"
                        "`endif\n"
                        "    .D(4)\n"
                        "  ) u ();\n"
                        "endmodule\n",
                        hanging) == "module t;\n"
                                    "  sub #(\n"
                                    "`ifdef WIDE\n"
                                    "    .W(64),\n"
                                    "`endif\n"
                                    "    .D(4)\n"
                                    "  ) u();\n"
                                    "endmodule\n");

    // So do a function's formals.
    CHECK(format_stable("function automatic int f(\n"
                        "`ifdef WIDE\n"
                        "  input longint a,\n"
                        "`endif\n"
                        "  input int b);\n"
                        "  return b;\n"
                        "endfunction\n",
                        hanging) == "function automatic int f(\n"
                                    "`ifdef WIDE\n"
                                    "  input longint a,\n"
                                    "`endif\n"
                                    "  input int b\n"
                                    ");\n"
                                    "  return b;\n"
                                    "endfunction\n");

    // Between two items a directive leaves the list hanging.
    CHECK(format_stable("module m #(parameter int D = 4,\n"
                        "`ifdef WIDE\n"
                        "  parameter int W = 64,\n"
                        "`endif\n"
                        "  parameter int E = 1) ();\n"
                        "endmodule\n",
                        hanging) == "module m #(parameter int D = 4,\n"
                                    "`ifdef WIDE\n"
                                    "           parameter int W = 64,\n"
                                    "`endif\n"
                                    "           parameter int E = 1)();\n"
                                    "endmodule\n");
}

TEST_CASE("formatter regression: a directive among a function's formals breaks the list",
          "[formatter][regression]") {
    // Like a comment that ends a line between the formals: a list that
    // breaks breaks at every formal.  Left to "fits", only the directive's
    // own lines broke, and the formals after it landed at a continuation
    // indent with the `)` on the last one.
    CHECK(format_stable("function automatic int f(input int b,\n"
                        "`ifdef WIDE\n"
                        "  input longint a,\n"
                        "`endif\n"
                        "  input int c);\n"
                        "  return b;\n"
                        "endfunction\n") == "function automatic int f(\n"
                                            "  input int b,\n"
                                            "`ifdef WIDE\n"
                                            "  input longint a,\n"
                                            "`endif\n"
                                            "  input int c\n"
                                            ");\n"
                                            "  return b;\n"
                                            "endfunction\n");

    FormatOptions hanging;
    hanging.function_declaration.layout = "hanging";
    CHECK(format_stable("function automatic int f(input int b,\n"
                        "`ifdef WIDE\n"
                        "  input longint a,\n"
                        "`endif\n"
                        "  input int c);\n"
                        "  return b;\n"
                        "endfunction\n",
                        hanging) == "function automatic int f(input int b,\n"
                                    "`ifdef WIDE\n"
                                    "                         input longint a,\n"
                                    "`endif\n"
                                    "                         input int c);\n"
                                    "  return b;\n"
                                    "endfunction\n");
}

TEST_CASE("formatter regression: a directive at a list's edge counts past a comment, and one in a formal's parentheses too",
          "[formatter][regression]") {
    FormatOptions hanging;
    hanging.module.parameter_layout = "hanging";
    hanging.function_declaration.layout = "hanging";
    // `` `endif // WIDE `` -- the comment ends the directive's line; the
    // directive still stands right before the `)`.
    const std::string param = format_stable("module m #(parameter int D = 4,\n"
                                            "`ifdef WIDE\n"
                                            "  parameter int W = 64\n"
                                            "`endif // WIDE\n"
                                            ") ();\n"
                                            "endmodule\n",
                                            hanging);
    INFO("formatted:\n" << param);
    CHECK(param.find("module m #(\n  parameter int D = 4,\n") != std::string::npos);
    CHECK(param.find("`endif // WIDE\n)();\n") != std::string::npos);

    const std::string formals = format_stable("function automatic int f(input int b,\n"
                                              "`ifdef WIDE\n"
                                              "  input int c\n"
                                              "`endif /* WIDE */\n"
                                              ");\n"
                                              "  return b;\n"
                                              "endfunction\n",
                                              hanging);
    INFO("formatted:\n" << formals);
    CHECK(formals.find("function automatic int f(\n  input int b,\n") != std::string::npos);
    CHECK(formals.find("\n);\n") != std::string::npos);

    // A directive inside a formal's own parentheses still spans lines:
    // the formals break, one a line.
    const std::string nested = format_stable("function automatic int f(input int b = h(\n"
                                             "`ifdef X\n"
                                             "1\n"
                                             "`else\n"
                                             "2\n"
                                             "`endif\n"
                                             "), input int c);\n"
                                             "  return b;\n"
                                             "endfunction\n");
    INFO("formatted:\n" << nested);
    CHECK(nested.find("function automatic int f(\n  input int b = h(\n") != std::string::npos);
    CHECK(nested.find("  input int c\n);\n") != std::string::npos);
}

TEST_CASE("formatter regression: a declaration its attribute pushes off the columns widens none of them",
          "[formatter][regression]") {
    // `(* keep *) logic [3:0] a;` -- the attribute is no part of the
    // declaration, so the line joins its neighbours' columns where it can;
    // when the attribute pushes its type past the group's type column, it
    // lands on none of them and must not pad the others for its dimension.
    FormatOptions o;
    o.var_declaration.align = true;
    o.var_declaration.align_adaptive = false;
    o.var_declaration.section1_min_width = o.var_declaration.section2_min_width =
        o.var_declaration.section3_min_width = o.var_declaration.section4_min_width = 0;
    const std::string out = format_stable("module m;\n"
                                          "  (* keep *) logic [3:0] a, b;\n"
                                          "  integer cycles;\n"
                                          "  byte buf_q;\n"
                                          "endmodule\n",
                                          o);
    INFO("formatted:\n" << out);
    CHECK(out.find("  (* keep *) logic [3:0] a, b;\n  integer cycles;\n  byte    buf_q ;\n") != std::string::npos);

    // A short attribute before a narrow type still fits the column, and its
    // line aligns with the rest.
    const std::string fits = format_stable("module m;\n"
                                           "  longint unsigned wide_q;\n"
                                           "  (* k *) bit [3:0] n;\n"
                                           "endmodule\n",
                                           o);
    INFO("formatted:\n" << fits);
    CHECK(fits.find("  longint unsigned       wide_q;\n  (* k *) bit      [3:0] n     ;\n") != std::string::npos);

    // Pushed past the type column but still on the name column: it lands
    // there, so it widens the columns after it as any line does.
    const std::string lands = format_stable("module m;\n"
                                            "  logic [31:0] d;\n"
                                            "  (* k *) bit b_long_name = 1'b0;\n"
                                            "  logic c = 0;\n"
                                            "endmodule\n",
                                            o);
    INFO("formatted:\n" << lands);
    CHECK(lands.find("  logic [31:0] d                 ;\n"
                     "  (* k *) bit  b_long_name = 1'b0;\n"
                     "  logic        c           = 0   ;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a call in a block opened on a broken call's `)` line is measured at its own indent",
          "[formatter][regression]") {
    // `1) {` -- the `{` is on a line the broken list indents, but its
    // statements take the scope's indent.  Measured one level in from that
    // line, a line that fit was broken.
    FormatOptions opts;
    opts.column_limit = 70;
    const std::string out =
        format_stable("covergroup cg;\n"
                      "  cp_rs1: coverpoint get_value(instr.rvfi.rs1_rdata, $bits(instr.rvfi.rs1_rdata), 1) {\n"
                      "    ignore_bins POS_OFF = {POSITIVE} `WITH (!rs1_is_signed);\n"
                      "  }\n"
                      "endgroup\n",
                      opts);
    INFO("formatted:\n" << out);
    CHECK(out.find("\n    ignore_bins POS_OFF = {POSITIVE} `WITH(!rs1_is_signed);\n") != std::string::npos);

    // The `bins` line is 34 columns whole: it stays whole under a limit of
    // 40 and breaks under 28, where it was once left past the limit.
    const std::string bins = "covergroup cg;\n"
                             "  cp: coverpoint get_it(aaaaaaaaaa, bbbbbbbbbbbb) {\n"
                             "    bins a = zz(aaaaaaa, bbbbbbb);\n"
                             "  }\n"
                             "endgroup\n";
    const std::string whole = "\n    bins a = zz(aaaaaaa, bbbbbbb);\n";
    for (const char* layout : {"block", "hanging"}) {
        opts.function_call.layout = layout;
        opts.column_limit = 40;
        const std::string fits = format_stable(bins, opts);
        INFO(layout << ", limit 40:\n" << fits);
        CHECK(fits.find(whole) != std::string::npos);

        opts.column_limit = 28;
        const std::string breaks = format_stable(bins, opts);
        INFO(layout << ", limit 28:\n" << breaks);
        CHECK(breaks.find(whole) == std::string::npos);
    }
}

TEST_CASE("formatter regression: a label keeps its space before an event control",
          "[formatter][regression]") {
    // procedural_event_control_at_spacing is about the keyword before the
    // `@` (`always@(e)`).  It also closed the `@` up against a label, which
    // is always written `label: statement`; statement.align, counting on
    // that space, then put every `=` one column right.
    const std::string src = "module t;\n"
                            "  always_comb\n"
                            "    case (s)\n"
                            "      A: @(posedge clk) y = 1;\n"
                            "      BB: y = 3;\n"
                            "      `M: @(e);\n"
                            "      default: @(e);\n"
                            "    endcase\n"
                            "  initial begin\n"
                            "    lbl: @(posedge clk) y = 1;\n"
                            "  end\n"
                            "endmodule\n";
    for (const char* spacing : {"none", "before", "after", "both"}) {
        FormatOptions opts;
        opts.statement.align = true;
        opts.spacing.procedural_event_control_at_spacing = spacing;
        const bool after = std::string(spacing) == "after" || std::string(spacing) == "both";
        const std::string at = after ? "@ " : "@";
        const std::string out = format_stable(src, opts);
        INFO(spacing << " formatted:\n" << out);
        CHECK(out.find("      A: " + at + "(posedge clk) y = 1;\n"
                       "      BB: y " + std::string(after ? 15 : 14, ' ') + "= 3;\n") != std::string::npos);
        CHECK(out.find("      `M: " + at + "(e);\n") != std::string::npos);
        CHECK(out.find("      default: " + at + "(e);\n") != std::string::npos);
        CHECK(out.find("    lbl: " + at + "(posedge clk) y = 1;\n") != std::string::npos);
    }
}

TEST_CASE("formatter regression: a function in a cross body leaves the body a block",
          "[formatter][regression]") {
    // `endfunction` drops braces that broken code left open.  A cross body
    // holds function declarations, so its own `{` is open there by right:
    // dropped, the body lost its line breaks, its indent and its `}`.
    const std::string out = format_stable("module t;\n"
                                          "covergroup cg;\n"
                                          "cx: cross a, b {ignore_bins c = zz(d);\n"
                                          "function void q();\n"
                                          "endfunction\n"
                                          "bins one = q();\n"
                                          "}\n"
                                          "cy: cross a, b;\n"
                                          "endgroup\n"
                                          "endmodule\n",
                                          FormatOptions{});
    INFO("formatted:\n" << out);
    CHECK(out == "module t;\n"
                 "  covergroup cg;\n"
                 "    cx: cross a, b {\n"
                 "      ignore_bins c = zz(d);\n"
                 "      function void q();\n"
                 "      endfunction\n"
                 "      bins one = q();\n"
                 "    }\n"
                 "    cy: cross a, b;\n"
                 "  endgroup\n"
                 "endmodule\n");

    // A brace the function itself left open is still dropped there.
    const std::string broken = format_source("module t;\n"
                                             "covergroup cg;\n"
                                             "cx: cross a, b {\n"
                                             "function void q();\n"
                                             "r = {a, b;\n"
                                             "endfunction\n"
                                             "bins one = q();\n"
                                             "}\n"
                                             "endgroup\n"
                                             "endmodule\n",
                                             FormatOptions{});
    INFO("formatted:\n" << broken);
    CHECK(broken.find("\n      endfunction\n      bins one = q();\n    }\n  endgroup\nendmodule\n") !=
          std::string::npos);
}

TEST_CASE("formatter regression: a call on a continued line is measured at that line's indent",
          "[formatter][regression]") {
    // The line after the comment continues the expression, at its operand's
    // column (clang-format's).  Measured at the statement's indent, the call
    // looked shorter than it printed and ran past the limit.
    FormatOptions opts;
    opts.indent_size = 2;
    const std::string src = "class c;\n"
                            "constraint k {\n"
                            "a ==\n"
                            "// why\n"
                            "zz(aaaaaaa, bbbbbbb);\n"
                            "}\n"
                            "function void g();\n"
                            "x = a + // why\n"
                            "zz(aaaaaaa, bbbbbbb);\n"
                            "endfunction\n"
                            "endclass\n";
    // 8 columns of indent (the operand's column after `a ==`, clang's +4)
    // and 21 of text.
    const std::string whole = "\n        zz(aaaaaaa, bbbbbbb);\n";
    opts.column_limit = 29;
    const std::string fits = format_stable(src, opts);
    INFO("formatted:\n" << fits);
    CHECK(fits.find(whole) != std::string::npos);
    CHECK(fits.find(whole) != fits.rfind(whole));

    opts.column_limit = 28;
    const std::string over = format_stable(src, opts);
    INFO("formatted:\n" << over);
    CHECK(over.find(whole) == std::string::npos);
    std::istringstream in(over);
    for (std::string line; std::getline(in, line);)
        CHECK(line.size() <= 28);

    // A list that breaks after the line was marked owns its layout: the
    // declarator after its `)` and the items of a `{` that starts the line
    // are no continuation, and a call there still breaks only past the limit.
    const std::string call = "zz(aaaaaaa, bbbbbbb)";
    auto keeps_call = [&](const std::string& text, int limit) {
        opts.column_limit = limit;
        const std::string out = format_stable(text, opts);
        INFO("limit " << limit << " formatted:\n" << out);
        return out.find(call) != std::string::npos;
    };
    const std::string declarator = "module t;\n"
                                   "logic a = ff(aaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, cccccccccc), // c\n"
                                   "b = zz(aaaaaaa, bbbbbbb);\n"
                                   "endmodule\n";
    CHECK(keeps_call(declarator, 31));
    CHECK_FALSE(keeps_call(declarator, 30));
    const std::string concatenation = "module t;\n"
                                      "assign x = // c\n"
                                      "{zz(aaaaaaa, bbbbbbb), // d\n"
                                      "b};\n"
                                      "endmodule\n";
    CHECK(keeps_call(concatenation, 40));
    CHECK_FALSE(keeps_call(concatenation, 39));

    // An `else branch comes after what precedes the `ifdef, here the list
    // that broke, not after the branch above it: at the column the `ifdef
    // branch's declarator has (6, and 25 of text).
    const std::string branches = "module t;\n"
                                 "logic a = ff(aaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, cccccccccc),\n"
                                 "`ifdef A\n"
                                 "b = gg(1, 2),\n"
                                 "`else\n"
                                 "b = zz(aaaaaaa, bbbbbbb),\n"
                                 "`endif\n"
                                 "c = 1;\n"
                                 "endmodule\n";
    CHECK(keeps_call(branches, 31));
    CHECK_FALSE(keeps_call(branches, 30));
    opts.column_limit = 31;
    const std::string columns = format_stable(branches, opts);
    INFO("formatted:\n" << columns);
    CHECK(columns.find("\n      b = gg(1, 2),\n") != std::string::npos);
    CHECK(columns.find("\n      b = zz(aaaaaaa, bbbbbbb),\n") != std::string::npos);
}

TEST_CASE("formatter regression: a call in a struct body in a broken list is measured where it prints",
          "[formatter][regression]") {
    // The body's lines move with the formal that holds it.  Measured at
    // their scope's indent, the members' calls ran past the limit.
    FormatOptions opts;
    opts.indent_size = 2;
    opts.function_declaration.layout = "hanging";
    opts.function_call.layout = "hanging";
    const std::string src = "module t;\n"
                            "function void f(int q, input struct {\n"
                            "int a = zz(aaaaaaa, bbbbbbb);\n"
                            "int b = zz(aaaaaaa, bbbbbbb);\n"
                            "} x);\n"
                            "endfunction\n"
                            "endmodule\n";
    // 20 columns of indent and 29 of text.
    const std::string whole = "\n                    int a = zz(aaaaaaa, bbbbbbb);\n";
    opts.column_limit = 49;
    const std::string fits = format_stable(src, opts);
    INFO("formatted:\n" << fits);
    CHECK(fits.find(whole) != std::string::npos);

    opts.column_limit = 48;
    const std::string over = format_stable(src, opts);
    INFO("formatted:\n" << over);
    std::istringstream in(over);
    for (std::string line; std::getline(in, line);)
        CHECK(line.size() <= 48);

    // The same wherever the body sits: in the first item, which shares the
    // opener's line; inside another body, or after one; and for a line of an
    // item that is in no body but continues the item's expression.
    const std::string call = "zz(aaaaaaa, bbbbbbb)";
    auto format_at = [&](const std::string& formals, int limit) {
        opts.column_limit = limit;
        return format_stable("module t;\nfunction void f(" + formals + ");\nendfunction\nendmodule\n", opts);
    };
    auto fits_limit = [](const std::string& out, int limit) {
        std::istringstream lines(out);
        for (std::string line; std::getline(lines, line);)
            if (static_cast<int>(line.size()) > limit)
                return false;
        return true;
    };
    const std::string member = "int a = " + call + ";\n";
    const std::pair<std::string, int> cases[] = {
        // A member breaks at its `=` (`int a =` / the call, at the
        // target + 4) before its call does, where that fits.
        // The list breaks after its `(`, so the member starts further left.
        {"input struct {\n" + member + "} x, int q", 33},
        {"int q, input struct {\nunion {\n" + member + "} y;\n} x", 47},
        {"int q, input struct {\nunion {\nint z;\n} y;\n" + member + "} x", 45},
        // The line after the comment is 4 past the target, as after the `=`.
        {"int q, input struct {\nint a = // c\n" + call + ";\n} x", 45},
        {"int q, int a = 1 + // c\n" + call, 44},
        // The line after an own-line comment takes the operand's column, as
        // the comment does (clang-format).
        {"int q, int a = 1 +\n// own\n" + call, 44},
    };
    // One column less, the layout changes and still fits: the call breaks,
    // or (the comment cases) the formals break after `f(` and the call
    // stays whole on the line they then start.
    for (const auto& [formals, width] : cases) {
        INFO(formals);
        const std::string at = format_at(formals, width);
        INFO("limit " << width << " formatted:\n" << at);
        CHECK(at.find(call) != std::string::npos);
        CHECK(fits_limit(at, width));
        const std::string less = format_at(formals, width - 1);
        INFO("limit " << width - 1 << " formatted:\n" << less);
        CHECK(less != at);
        CHECK(fits_limit(less, width - 1));
    }
}

TEST_CASE("formatter regression: a call is measured at the indent its line prints at, across branches and verbatim lines",
          "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    const std::string call = "zz(aaaaaaa, bbbbbbb)";
    auto keeps_call = [&](const std::string& text, int limit) {
        opts.column_limit = limit;
        const std::string out = format_stable(text, opts);
        INFO("limit " << limit << " formatted:\n" << out);
        return out.find(call) != std::string::npos;
    };
    // `, // c` in an `else branch: the line after it continues the
    // declaration, as the `ifdef branch's leading comma does.
    const std::string leading_comma = "module t;\n"
                                      "logic a = ff(1, 2)\n"
                                      "`ifdef A\n"
                                      ", b = gg(aaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, cccccccccc)\n"
                                      "`else\n"
                                      ", // c\n"
                                      "c = " + call + "\n"
                                      "`endif\n"
                                      ";\n"
                                      "endmodule\n";
    CHECK(keeps_call(leading_comma, 30));
    CHECK_FALSE(keeps_call(leading_comma, 29));
    // An `else with no `ifdef has no branch to restore.
    const std::string unmatched = "module t;\n"
                                  "logic a = ff(aaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbb, cccccccccc),\n"
                                  "`else\n"
                                  "b = " + call + ";\n"
                                  "endmodule\n";
    CHECK(keeps_call(unmatched, 31));
    CHECK_FALSE(keeps_call(unmatched, 30));
    // The line after `// verilog_format: on` in a struct body of a broken
    // formal list is a member like the others.
    const std::string verbatim = "module t;\n"
                                 "function void f(int q, input struct {\n"
                                 "// verilog_format: off\n"
                                 "int   c;\n"
                                 "// verilog_format: on\n"
                                 "int a = " + call + ";\n"
                                 "} x);\n"
                                 "endfunction\n"
                                 "endmodule\n";
    CHECK(keeps_call(verbatim, 31));
    CHECK_FALSE(keeps_call(verbatim, 30));

    // The `?` line a trailing comment starts continues the statement; the
    // call on it was measured a level left of where it prints and stayed
    // whole past the limit.
    opts.column_limit = 40;
    opts.spacing.binary_operator_spacing = "none";
    const std::string conditional = format_stable("module t;\n"
                                                  "assign x = (aa||bb) // why\n"
                                                  " ? 2 - signed'(fpnew_pkg::bias(dst_fmt_q)) : aaaaaaaaaaa + "
                                                  "bbbbbbbbbbb + ccccccccccc + ddddddddddd + eeee;\n"
                                                  "endmodule\n",
                                                  opts);
    INFO("formatted:\n" << conditional);
    CHECK(conditional.find("bias(dst_fmt_q)") == std::string::npos);

    // A run of macro calls continuing an expression (ibex compare_helper.sv):
    // the joined line is a continuation, and its last call ending at column
    // 101 stayed on it at a limit of 100.  It moves to a line of its own,
    // whole: calls side by side break between each other.
    opts.spacing.binary_operator_spacing = "both";
    const std::string macros = "module t;\n"
                               "assign m =\n"
                               "`define X(c) post_``c == w_``c &&\n"
                               "`X(mstatus.mprv) `X(mstatus.tw) `X(mie) `X(mtvec) "
                               "`X(mscratch) `X(mcounteren) `X(pmp_cfg) `X(ppp)\n"
                               "`undef X\n"
                               "1;\n"
                               "endmodule\n";
    for (const int limit : {101, 100}) {
        opts.column_limit = limit;
        const std::string out = format_stable(macros, opts);
        INFO("limit " << limit << " formatted:\n" << out);
        CHECK(out.find("`X(ppp)") != std::string::npos);
        CHECK((out.find("`X(pmp_cfg) `X(ppp)") != std::string::npos) == (limit == 101));
        std::istringstream in(out);
        for (std::string line; std::getline(in, line);)
            CHECK(static_cast<int>(line.size()) <= limit);
    }
}

// tools/mutate_formatter.py: decisions no other test pinned.

TEST_CASE("formatter regression: var_declaration.align leaves a non-ANSI port declaration to the port aligner",
          "[formatter][regression]") {
    // `input logic [3:0] bb;` in a module body is a port declaration:
    // port_declaration.align owns it, and with that off it is not aligned.
    FormatOptions opts;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    const std::string out = format_stable("module m(a, bb);\n"
                                          "  input logic a;\n"
                                          "  input logic [3:0] bb;\n"
                                          "  logic c;\n"
                                          "  logic [7:0] dd;\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << out);
    CHECK(out.find("  input logic a;\n  input logic [3:0] bb;\n") != std::string::npos);
}

TEST_CASE("formatter regression: an empty struct body stays one `{}`", "[formatter][regression]") {
    // A body's `}` starts its line only when the body has members.
    CHECK(format_stable("typedef struct packed {} e_t;\n") == "typedef struct packed {} e_t;\n");
    const std::string out = format_stable("module m #(parameter type t = struct packed {}) ();\nendmodule\n");
    INFO("formatted:\n" << out);
    CHECK(out.find("struct packed {}\n") != std::string::npos);
}

TEST_CASE("formatter regression: statement.align counts the blank a comment or an escaped name puts before `=`",
          "[formatter][regression]") {
    // assignment_operator_spacing = "after" closes `=` up to its target, but
    // a block comment or an escaped identifier in front of it keeps a blank.
    // That blank is part of the line's own field: left out, the widest line's
    // `=` landed one column right of the column it had set.
    FormatOptions opts;
    opts.statement.align = true;
    opts.spacing.assignment_operator_spacing = "after";
    auto equals_columns = [](const std::string& text) {
        std::vector<size_t> cols;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);)
            if (const size_t at = line.find("= "); at != std::string::npos)
                cols.push_back(at);
        return cols;
    };

    const std::string comments = format_stable("module t;\n"
                                               "  always_comb begin\n"
                                               "    a /* op */ = 1;\n"
                                               "    b /* dest */ = 2;\n"
                                               "    c = 3;\n"
                                               "  end\n"
                                               "endmodule\n",
                                               opts);
    INFO("formatted:\n" << comments);
    CHECK(equals_columns(comments) == std::vector<size_t>{17, 17, 17});

    const std::string escaped = format_stable("module t;\n"
                                              "  always_comb begin\n"
                                              "    \\bus+1 = 1;\n"
                                              "    b = 2;\n"
                                              "  end\n"
                                              "endmodule\n",
                                              opts);
    INFO("formatted:\n" << escaped);
    CHECK(equals_columns(escaped) == std::vector<size_t>{11, 11});

    // A comment spanning lines is no part of the field, nor is its blank.
    const std::string spanning = format_stable("module t;\n"
                                               "  always_comb begin\n"
                                               "    a /* x\n"
                                               "    y */ = 1;\n"
                                               "    b = 2;\n"
                                               "    c = 3;\n"
                                               "  end\n"
                                               "endmodule\n",
                                               opts);
    INFO("formatted:\n" << spanning);
    CHECK(spanning.find("\n    b= 2;\n    c= 3;\n") != std::string::npos);

    // After an `assign ` prefix too.
    const std::string prefixes = format_stable("module t;\n"
                                               "  assign a /* op */ = 1;\n"
                                               "  assign b = 2;\n"
                                               "endmodule\n",
                                               opts);
    INFO("formatted:\n" << prefixes);
    CHECK(equals_columns(prefixes) == std::vector<size_t>{20, 20});

    // The blank is inside lhs_min_width, not added to it: `a /* op */ ` is
    // 11 wide, so a minimum of 10 gives way and one of 12 holds.
    opts.statement.lhs_min_width = 10;
    const std::string under = format_stable("module t;\n"
                                            "  always_comb begin\n"
                                            "    a /* op */ = 1;\n"
                                            "    c = 3;\n"
                                            "  end\n"
                                            "endmodule\n",
                                            opts);
    INFO("formatted:\n" << under);
    CHECK(equals_columns(under) == std::vector<size_t>{15, 15});

    opts.statement.lhs_min_width = 12;
    const std::string min_width = format_stable("module t;\n"
                                                "  always_comb begin\n"
                                                "    a /* op */ = 1;\n"
                                                "    c = 3;\n"
                                                "  end\n"
                                                "endmodule\n",
                                                opts);
    INFO("formatted:\n" << min_width);
    CHECK(equals_columns(min_width) == std::vector<size_t>{16, 16});

    opts.statement.lhs_min_width = 0;
    opts.spacing.assignment_operator_spacing = "none";
    const std::string none = format_stable("module t;\n"
                                           "  always_comb begin\n"
                                           "    a /* op */ = 1;\n"
                                           "    c = 3;\n"
                                           "  end\n"
                                           "endmodule\n",
                                           opts);
    INFO("formatted:\n" << none);
    CHECK(none.find("\n    a /* op */ =1;\n    c          =3;\n") != std::string::npos);
}

TEST_CASE("formatter regression: a second attribute is not a call chained onto the first",
          "[formatter][regression][attribute]") {
    FormatOptions opts;
    opts.column_limit = 40;
    // One attribute, two, or one whose value is a call: the call after them
    // is `f`'s, broken in its block layout from `f` (fewer columns past the
    // limit, clang-format's cost), not a call chained onto the attribute.
    for (const std::string attrs : {"(* a, a_long_name, another_long_name *)",
                                    "(* a *) (* a_long_name, another_long_name *)",
                                    "(* a = f(arg_one, arg_two_long_name) *)"}) {
        const std::string out = format_stable(
            "module m;\n" + attrs + " assign x = f(arg_one, arg_two);\nendmodule\n", opts);
        INFO("formatted:\n" << out);
        const std::string callee(2 + attrs.size() + std::string(" assign x = ").size(), ' ');
        CHECK(out == "module m;\n  " + attrs + " assign x = f(\n" + callee + "  arg_one,\n" + callee +
                         "  arg_two\n" + callee + ");\nendmodule\n");
    }

    // An attribute between a function's name and its arguments leaves the
    // arguments a list, which still breaks past the limit.
    const std::string call = format_stable("module m;\n"
                                           "assign x = ff (* attr_name *) (arg_one_long, arg_two_long);\n"
                                           "endmodule\n",
                                           opts);
    INFO("attributed call:\n" << call);
    CHECK(call.find("(* attr_name *) (\n") != std::string::npos);
    CHECK(call.find(" arg_one_long,\n") != std::string::npos);
}

TEST_CASE("formatter regression: a broken call indents from its callee across an attribute",
          "[formatter][regression][attribute]") {
    // As in a call with no attribute: the arguments one level in from `ff`,
    // the `)` under it.
    FormatOptions opts;
    opts.column_limit = 30;
    CHECK(format_stable("module m;\ninitial y = ff (* a *) (xxxxxxxx, yyyyyyyy, zzzzzzzz);\nendmodule\n", opts) ==
          "module m;\n"
          "  initial\n"
          "    y = ff (* a *) (\n"
          "          xxxxxxxx,\n"
          "          yyyyyyyy,\n"
          "          zzzzzzzz\n"
          "        );\n"
          "endmodule\n");
    // Measured from `ff`, breaking brings the arguments inside the limit;
    // measured from the attribute's `)` they would start past it.
    CHECK(format_stable("module m;\ninitial y = ff (* attribute_name_long *) (xxxxxxxx, yyyyyyyy);\nendmodule\n",
                        opts) ==
          "module m;\n"
          "  initial\n"
          "    y = ff (* attribute_name_long *) (\n"
          "          xxxxxxxx,\n"
          "          yyyyyyyy\n"
          "        );\n"
          "endmodule\n");
}

TEST_CASE("formatter regression: a row of macro calls breaks between the calls", "[formatter][regression]") {
    // `` `X(a) `X(b) `` -- each call supplies its own operator, so the line
    // can end between two calls.  Breaking inside the last call's `(` put its
    // argument far right and every call after it further right, past the
    // limit (ibex compare_helper.sv).
    FormatOptions opts;
    opts.column_limit = 60;
    const std::string src = "module m;\n"
                            "assign y =\n"
                            "  `X(aaaaaaaa) `X(bbbbbbbb) `X(cccccccc) `X(dddddddd) `X(eeeeeeee) `X(ffffffff) 1;\n"
                            "endmodule\n";
    const std::string out = format_stable(src, opts);
    INFO("formatted:\n" << out);
    std::istringstream in(out);
    for (std::string line; std::getline(in, line);) {
        CHECK(line.size() <= 60);
        // No call is split: each `X(...)` stays whole.
        CHECK(line.find("`X(\n") == std::string::npos);
        CHECK(line.substr(line.find_first_not_of(' ') == std::string::npos ? 0 : line.find_first_not_of(' '))
                  .rfind(")", 0) != 0);
    }
    CHECK(out.find("`X(dddddddd)") != std::string::npos);
    CHECK(out.find("`X(ffffffff)") != std::string::npos);

    // With no limit the row stays on one line; the user's break after the
    // `=` stays, as clang-format keeps it, the row at the target + 4.
    opts.column_limit = 0;
    CHECK(format_stable(src, opts).find("assign y =\n             `X(aaaaaaaa) `X(bbbbbbbb)") != std::string::npos);
}

TEST_CASE("formatter regression: a role macro's own line break is no continuation", "[formatter][regression]") {
    // `` `uvm_object_utils_begin(c) `` ends its line by its role; the field
    // macros after it are its block, not the rest of an expression.
    FormatOptions opts;
    opts.column_limit = 100;
    // After a constraint whose last item is a macro (dv_base_env_cfg.sv).
    const std::string src = "class c extends uvm_object;\n"
                            "  constraint k {\n"
                            "    `A(f)\n"
                            "    foreach (x[i]) {\n"
                            "      `A(x[i])\n"
                            "    }\n"
                            "  }\n"
                            "\n"
                            "  `uvm_object_utils_begin(c)\n"
                            "    `uvm_field_int(is_active, UVM_DEFAULT)\n"
                            "    `uvm_field_int(addr, UVM_DEFAULT)\n"
                            "  `uvm_object_utils_end\n"
                            "endclass\n";
    CHECK(format_stable(src, opts) == src);
}

TEST_CASE("formatter regression: macros side by side that start a statement keep main's layout",
          "[formatter][regression]") {
    // Only a row inside an expression breaks between its calls.  A row that
    // starts a statement is a type and a name, or items: breaking there, the
    // second pass took each macro for an item of its own, a layout the first
    // pass did not give.
    FormatOptions opts;
    opts.column_limit = 60;
    for (const std::string src : {
             std::string("module m;\n  `REG `NAME(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa);\nendmodule\n"),
             std::string("class c;\n  constraint k {\n    `C(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa) "
                         "`C(bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb)\n    `C(x)\n    `C(y)\n  }\nendclass\n"),
         }) {
        CAPTURE(src);
        const std::string once = format_source(src, opts);
        CHECK(format_source(once, opts) == once);
    }
}

TEST_CASE("formatter regression: an instance after endcase is an instance", "[formatter][regression]") {
    // `endcase` ends a generate case with no `;`: the instance after it was
    // taken for a call and kept on one line, unlike the same instance below.
    const std::string src = "module m;\n"
                            "  case (P)\n"
                            "    0: sub u0 (.a(a));\n"
                            "  endcase\n"
                            "  sub u1 (.a(a), .bb(bb));\n"
                            "  sub u2 (.a(a), .bb(bb));\n"
                            "endmodule\n";
    CHECK(format_stable(src) == "module m;\n"
                                "  case (P)\n"
                                "    0: sub u0(\n"
                                "      .a(a)\n"
                                "    );\n"
                                "  endcase\n"
                                "  sub u1(\n"
                                "    .a(a),\n"
                                "    .bb(bb)\n"
                                "  );\n"
                                "  sub u2(\n"
                                "    .a(a),\n"
                                "    .bb(bb)\n"
                                "  );\n"
                                "endmodule\n");
}

TEST_CASE("formatter regression: an instance after join or a nested unit's end is an instance",
          "[formatter][regression]") {
    // `join*` and a nested design unit's `end*` close with no `;`: the
    // instance after one was taken for a call and kept on one line.
    // A checker may be instantiated in procedural code, after a fork.
    for (const std::string join : {"join", "join_any", "join_none"}) {
        CAPTURE(join);
        const std::string src = "module m;\n"
                                "  initial begin\n"
                                "    fork\n"
                                "      #1;\n"
                                "    " + join + "\n"
                                "    chk u1 (.a(a), .bb(bb));\n"
                                "    chk u2 (.a(a), .bb(bb));\n"
                                "  end\n"
                                "endmodule\n";
        CHECK(parses_cleanly(src));
        CHECK(format_stable(src) == "module m;\n"
                                    "  initial begin\n"
                                    "    fork\n"
                                    "      #1;\n"
                                    "    " + join + "\n"
                                    "    chk u1(\n"
                                    "      .a(a),\n"
                                    "      .bb(bb)\n"
                                    "    );\n"
                                    "    chk u2(\n"
                                    "      .a(a),\n"
                                    "      .bb(bb)\n"
                                    "    );\n"
                                    "  end\n"
                                    "endmodule\n");
    }
    // Modules, interfaces and programs nest in a module.
    for (const std::string unit : {"module", "interface", "program"}) {
        CAPTURE(unit);
        const std::string src = "module m;\n"
                                "  " + unit + " inner;\n"
                                "  end" + unit + "\n"
                                "  sub u1 (.a(a), .bb(bb));\n"
                                "  sub u2 (.a(a), .bb(bb));\n"
                                "endmodule\n";
        CHECK(parses_cleanly(src));
        CHECK(format_stable(src) == "module m;\n"
                                    "  " + unit + " inner;\n"
                                    "  end" + unit + "\n"
                                    "  sub u1(\n"
                                    "    .a(a),\n"
                                    "    .bb(bb)\n"
                                    "  );\n"
                                    "  sub u2(\n"
                                    "    .a(a),\n"
                                    "    .bb(bb)\n"
                                    "  );\n"
                                    "endmodule\n");
    }
}

TEST_CASE("formatter regression: error recovery -- final and program end an illegal unclosed `(` as initial and module do",
          "[formatter][regression]") {
    // Illegal on purpose (error recovery): a `(` left open before a
    // `final` block or a `program` header was
    // still open inside it: the `if` body stayed on the `if` line and the
    // program's ports were laid out as an expression, unlike after
    // `initial` and `module`.
    CHECK(format_stable("module m;\n"
                        "  assign a = (b, c\n"
                        "  final if (x) y = 1;\n"
                        "  assign c = d;\n"
                        "endmodule\n") == "module m;\n"
                                          "  assign a = (b, c final\n"
                                          "    if (x)\n"
                                          "      y = 1;\n"
                                          "  assign c = d;\n"
                                          "endmodule\n");
    CHECK(format_stable("module m;\n"
                        "  assign a = (b, c\n"
                        "  program p(input x, input y);\n"
                        "    assign c = d;\n"
                        "  endprogram\n"
                        "endmodule\n") == "module m;\n"
                                          "  assign a = (b, c program p(\n"
                                          "    input x,\n"
                                          "    input y\n"
                                          "  );\n"
                                          "    assign c = d;\n"
                                          "  endprogram\n"
                                          "endmodule\n");
    // A deferred assertion's `final` is no block: the code block's brace
    // around it stays open.
    const std::string deferred = "module m;\n"
                                 "  initial begin\n"
                                 "    randsequence (main)\n"
                                 "      main: first;\n"
                                 "      first: {\n"
                                 "        assert final (x == (y + 1));\n"
                                 "        $display(\"a\", b);\n"
                                 "      };\n"
                                 "    endsequence\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_stable(deferred) == deferred);
}

TEST_CASE("formatter regression: a do-while whose body is a macro closes with its while", "[formatter][regression]") {
    // The `while` after a macro body is the `do`'s, as after `x++;`: no
    // loop header whose body is the `;`.
    const std::string plain = "module m;\n"
                              "  initial begin\n"
                              "    do\n"
                              "      x++;\n"
                              "    while (c);\n"
                              "  end\n"
                              "endmodule\n";
    CHECK(format_stable("module m;\ninitial begin\ndo x++; while (c);\nend\nendmodule\n") == plain);
    const std::string step = "module m;\n"
                             "  initial begin\n"
                             "    do\n"
                             "      `STEP(i)\n"
                             "    while (i < 4);\n"
                             "    x = 1;\n"
                             "  end\n"
                             "endmodule\n";
    CHECK(format_stable("module m;\ninitial begin\ndo `STEP(i) while (i < 4);\nx = 1;\nend\nendmodule\n") == step);
    const std::string input = "module m;\ninitial begin\ndo `MY_STMT(x) while (c);\nx = 1;\nend\nendmodule\n";
    const std::string my_stmt = "module m;\n"
                                "  initial begin\n"
                                "    do\n"
                                "      `MY_STMT(x)\n"
                                "    while (c);\n"
                                "    x = 1;\n"
                                "  end\n"
                                "endmodule\n";
    CHECK(format_stable(input) == my_stmt);
    FormatOptions opts;
    opts.macros.statement_like.push_back("MY_STMT");
    CHECK(format_stable(input, opts) == my_stmt);
}

TEST_CASE("formatter regression: a `<=` with no left operand continues no line", "[formatter][regression]") {
    // Half-written input: the `<=` after `q = 1;` starts its own line at
    // the statement indent, as before the item parser wrote the `<=`'s role.
    const std::string plain = "module m;\n"
                              "  always_ff @(posedge clk) begin\n"
                              "    q = 1;\n"
                              "    <= d;\n"
                              "  end\n"
                              "endmodule\n";
    CHECK(format_stable(plain) == plain);
    // A branch run that ends `q = 1;` puts the `<=` in prefix position too.
    const std::string branches = "module m;\n"
                                 "  initial begin\n"
                                 "`ifdef A\n"
                                 "    q = 1;\n"
                                 "`else\n"
                                 "    q = 1\n"
                                 "`endif\n"
                                 "    <= d;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_stable(branches) == branches);
}

TEST_CASE("formatter regression: an array instance's ports wrap like a plain instance's", "[formatter][regression]") {
    // `u_arr[1:0] (...)` is an InstancePorts list like `u_one (...)`: a call
    // in a connection is an operand and stays whole (owner's ruling, part 3
    // task 4; it used to break as a call of its own).
    FormatOptions opts;
    opts.column_limit = 40;
    const std::string input =
        "module m;\n"
        "sub u_arr[1:0] (.a(a), .bbbbbbbbbbbbbbbbbb(fffffffffffffff(xxxxxxxxxxxxx, yyyyyyyyyyyyyyyy, zzzzzzzz)));\n"
        "sub u_arr2[1:0] (aaaaaaaaaaaaaaaa, fffffffffffffff(xxxxxxxxxxxxx, yyyyyyyyyyyyyyyy, zzzzzzzz));\n"
        "sub u_e[1:0] ();\n"
        "endmodule\n";
    const std::string expected = "module m;\n"
                                 "  sub u_arr[1:0](\n"
                                 "    .a(a),\n"
                                 "    .bbbbbbbbbbbbbbbbbb(\n"
                                 "      fffffffffffffff(\n"
                                 "        xxxxxxxxxxxxx,\n"
                                 "        yyyyyyyyyyyyyyyy,\n"
                                 "        zzzzzzzz\n"
                                 "      )\n"
                                 "    )\n"
                                 "  );\n"
                                 "  sub u_arr2[1:0](\n"
                                 "    aaaaaaaaaaaaaaaa,\n"
                                 "    fffffffffffffff(\n"
                                 "      xxxxxxxxxxxxx,\n"
                                 "      yyyyyyyyyyyyyyyy,\n"
                                 "      zzzzzzzz\n"
                                 "    )\n"
                                 "  );\n"
                                 "  sub u_e[1:0]();\n"
                                 "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
}

TEST_CASE("body extents: simple_statement_end_from case still formats the same", "[formatter][regression][body-extents]") {
    // A statement that is a body ends where its item ends: a nested if / else if / else chain, a
    // randsequence at its endsequence, a block macro at its block-end macro.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "if (a) x = 1;\n"
                                  "else if (b) x = 2;\n"
                                  "else if (c)\n"
                                  "if (d) x = 3;\n"
                                  "else x = 4;\n"
                                  "else x = 5;\n"
                                  "initial\n"
                                  "// lead\n"
                                  "if (a)\n"
                                  "// body comment\n"
                                  "x = 1;\n"
                                  "else\n"
                                  "// else comment\n"
                                  "y = 2;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    if (a)\n"
                                     "      x = 1;\n"
                                     "    else if (b)\n"
                                     "      x = 2;\n"
                                     "    else if (c)\n"
                                     "      if (d)\n"
                                     "        x = 3;\n"
                                     "      else\n"
                                     "        x = 4;\n"
                                     "    else\n"
                                     "      x = 5;\n"
                                     "  initial\n"
                                     "    // lead\n"
                                     "    if (a)\n"
                                     "      // body comment\n"
                                     "      x = 1;\n"
                                     "    else\n"
                                     "      // else comment\n"
                                     "      y = 2;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "initial\n"
                                  "randsequence (main)\n"
                                  "main : first second;\n"
                                  "first : if (a) x else y;\n"
                                  "second : repeat (2) z;\n"
                                  "x : { $display(\"x\"); };\n"
                                  "y : { if (b) $display(\"y\"); else $display(\"n\"); };\n"
                                  "z : { for (int i = 0; i < 2; i++) $display(i); };\n"
                                  "endsequence\n"
                                  "initial begin\n"
                                  "randsequence (top)\n"
                                  "top : a b;\n"
                                  "a : { x = 1; };\n"
                                  "b : { y = 2; };\n"
                                  "endsequence\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial\n"
                                     "    randsequence (main)\n"
                                     "      main: first second;\n"
                                     "      first: if (a) x else y;\n"
                                     "      second: repeat (2) z;\n"
                                     "      x: {\n"
                                     "        $display(\"x\");\n"
                                     "      };\n"
                                     "      y: {\n"
                                     "        if (b)\n"
                                     "          $display(\"y\");\n"
                                     "        else\n"
                                     "          $display(\"n\");\n"
                                     "      };\n"
                                     "      z: {\n"
                                     "        for (int i = 0; i < 2; i++)\n"
                                     "          $display(i);\n"
                                     "      };\n"
                                     "    endsequence\n"
                                     "  initial begin\n"
                                     "    randsequence (top)\n"
                                     "      top: a b;\n"
                                     "      a: {\n"
                                     "        x = 1;\n"
                                     "      };\n"
                                     "      b: {\n"
                                     "        y = 2;\n"
                                     "      };\n"
                                     "    endsequence\n"
                                     "  end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
    {
        FormatOptions opts;
        opts.macros.block_begin_like.push_back("MY_BEGIN");
        opts.macros.block_end_like.push_back("MY_END");
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "`MY_BEGIN(foo)\n"
                                  "x = 1;\n"
                                  "y = 2;\n"
                                  "`MY_END\n"
                                  "initial\n"
                                  "if (a)\n"
                                  "`MY_BEGIN\n"
                                  "x = 1;\n"
                                  "`MY_END\n"
                                  "else\n"
                                  "x = 2;\n"
                                  "initial if (a) `uvm_info(\"a\", \"b\", UVM_LOW)\n"
                                  "else `uvm_error(\"a\", \"c\")\n"
                                  "always_comb if (a) `FOO(x) else y = 1;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    `MY_BEGIN(foo)\n"
                                     "      x = 1;\n"
                                     "      y = 2;\n"
                                     "    `MY_END\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "      `MY_BEGIN\n"
                                     "        x = 1;\n"
                                     "      `MY_END\n"
                                     "    else\n"
                                     "      x = 2;\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "      `uvm_info(\"a\", \"b\", UVM_LOW)\n"
                                     "    else\n"
                                     "      `uvm_error(\"a\", \"c\")\n"
                                     "  always_comb\n"
                                     "    if (a)\n"
                                     "      `FOO(x)\n"
                                     "    else\n"
                                     "      y = 1;\n"
                                     "endmodule\n";
        CHECK(format_stable(input, opts) == expected);
    }
}

TEST_CASE("body extents: begin_end_statement_end_from case still formats the same", "[formatter][regression][body-extents]") {
    // A body that ends in a begin-end block ends at its `end`.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always_comb if (a) begin x = 1; y = 2; end else x = 3;\n"
                                  "initial\n"
                                  "if (a) x = 1;\n"
                                  "else for (int i = 0; i < 2; i++) begin\n"
                                  "a[i] = 0;\n"
                                  "end\n"
                                  "always_comb\n"
                                  "case (s)\n"
                                  "A: begin x = 1; end\n"
                                  "B: if (c) begin x = 2; end else begin x = 3; end\n"
                                  "endcase\n"
                                  "initial begin : blk\n"
                                  "if (a) begin : inner\n"
                                  "x = 1;\n"
                                  "end : inner\n"
                                  "else y = 2;\n"
                                  "end : blk\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    if (a) begin\n"
                                     "      x = 1;\n"
                                     "      y = 2;\n"
                                     "    end\n"
                                     "    else\n"
                                     "      x = 3;\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "      x = 1;\n"
                                     "    else\n"
                                     "      for (int i = 0; i < 2; i++) begin\n"
                                     "        a[i] = 0;\n"
                                     "      end\n"
                                     "  always_comb\n"
                                     "    case (s)\n"
                                     "      A: begin\n"
                                     "        x = 1;\n"
                                     "      end\n"
                                     "      B: if (c) begin\n"
                                     "          x = 2;\n"
                                     "        end\n"
                                     "        else begin\n"
                                     "          x = 3;\n"
                                     "        end\n"
                                     "    endcase\n"
                                     "  initial begin: blk\n"
                                     "    if (a) begin: inner\n"
                                     "      x = 1;\n"
                                     "    end: inner\n"
                                     "    else\n"
                                     "      y = 2;\n"
                                     "  end: blk\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("body extents: single_statement_control_body_start case still formats the same", "[formatter][regression][body-extents]") {
    // The body of for / foreach / repeat / forever / while / do starts after its header.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "initial begin\n"
                                  "for (int i = 0; i < 4; i++) a[i] = 0;\n"
                                  "foreach (b[j]) b[j] = j;\n"
                                  "repeat (3) @(posedge clk);\n"
                                  "repeat (2) #5 x = ~x;\n"
                                  "while (busy) @(posedge clk) cnt++;\n"
                                  "forever #5 clk = ~clk;\n"
                                  "for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) if (i == j) m[i][j] = 1;\n"
                                  "do x++; while (x < 3);\n"
                                  "do\n"
                                  "if (a) b = 1; else b = 2;\n"
                                  "while (c);\n"
                                  "end\n"
                                  "always @(posedge clk) if (rst) q <= 0; else q <= d;\n"
                                  "always #5 clk = ~clk;\n"
                                  "initial forever begin #1 x = 1; end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial begin\n"
                                     "    for (int i = 0; i < 4; i++)\n"
                                     "      a[i] = 0;\n"
                                     "    foreach (b[j])\n"
                                     "      b[j] = j;\n"
                                     "    repeat (3)\n"
                                     "      @(posedge clk);\n"
                                     "    repeat (2)\n"
                                     "      #5 x = ~x;\n"
                                     "    while (busy)\n"
                                     "      @(posedge clk) cnt++;\n"
                                     "    forever\n"
                                     "      #5 clk = ~clk;\n"
                                     "    for (int i = 0; i < 2; i++)\n"
                                     "      for (int j = 0; j < 2; j++)\n"
                                     "        if (i == j)\n"
                                     "          m[i][j] = 1;\n"
                                     "    do\n"
                                     "      x++;\n"
                                     "    while (x < 3);\n"
                                     "    do\n"
                                     "      if (a)\n"
                                     "        b = 1;\n"
                                     "      else\n"
                                     "        b = 2;\n"
                                     "    while (c);\n"
                                     "  end\n"
                                     "  always @(posedge clk)\n"
                                     "    if (rst)\n"
                                     "      q <= 0;\n"
                                     "    else\n"
                                     "      q <= d;\n"
                                     "  always #5\n"
                                     "    clk = ~clk;\n"
                                     "  initial\n"
                                     "    forever begin\n"
                                     "      #1 x = 1;\n"
                                     "    end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("body extents: procedural_body_start case still formats the same", "[formatter][regression][body-extents]") {
    // A process body starts after the process keyword and its timing control.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always @(posedge clk) q <= d;\n"
                                  "always @* y = a & b;\n"
                                  "always @ev x = 1;\n"
                                  "always_ff @(posedge clk or negedge rst_n) if (!rst_n) q <= 0; else q <= d;\n"
                                  "initial #10 $finish;\n"
                                  "final $display(\"done\");\n"
                                  "always_latch if (en) l = d;\n"
                                  "initial\n"
                                  "fork\n"
                                  "a = 1;\n"
                                  "join\n"
                                  "initial lbl: x = 1;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always @(posedge clk)\n"
                                     "    q <= d;\n"
                                     "  always @*\n"
                                     "    y = a & b;\n"
                                     "  always @ev\n"
                                     "    x = 1;\n"
                                     "  always_ff @(posedge clk or negedge rst_n)\n"
                                     "    if (!rst_n)\n"
                                     "      q <= 0;\n"
                                     "    else\n"
                                     "      q <= d;\n"
                                     "  initial #10\n"
                                     "    $finish;\n"
                                     "  final\n"
                                     "    $display(\"done\");\n"
                                     "  always_latch\n"
                                     "    if (en)\n"
                                     "      l = d;\n"
                                     "  initial fork\n"
                                     "    a = 1;\n"
                                     "  join\n"
                                     "  initial\n"
                                     "    lbl: x = 1;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("body extents: controlled_body_extents case still formats the same", "[formatter][regression][body-extents]") {
    // A case item body, an own-line comment before a body, an attribute-led body; an assertion's action is
    // no indented body.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "case (s)\n"
                                  "A: x = 1;\n"
                                  "B:\n"
                                  "// comment\n"
                                  "x = 2;\n"
                                  "C: if (c) x = 3; else x = 4;\n"
                                  "D: for (int i = 0; i < 2; i++) y[i] = 0;\n"
                                  "default: ;\n"
                                  "endcase\n"
                                  "always_comb\n"
                                  "unique case (s)\n"
                                  "A: x = 1;\n"
                                  "endcase\n"
                                  "initial randcase\n"
                                  "1: x = 1;\n"
                                  "2: x = 2;\n"
                                  "endcase\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    case (s)\n"
                                     "      A: x = 1;\n"
                                     "      B:\n"
                                     "        // comment\n"
                                     "        x = 2;\n"
                                     "      C: if (c)\n"
                                     "          x = 3;\n"
                                     "        else\n"
                                     "          x = 4;\n"
                                     "      D: for (int i = 0; i < 2; i++)\n"
                                     "          y[i] = 0;\n"
                                     "      default:;\n"
                                     "    endcase\n"
                                     "  always_comb\n"
                                     "    unique case (s)\n"
                                     "      A: x = 1;\n"
                                     "    endcase\n"
                                     "  initial\n"
                                     "    randcase\n"
                                     "      1: x = 1;\n"
                                     "      2: x = 2;\n"
                                     "    endcase\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "(* full_case *) case (x)\n"
                                  "A: y = 1;\n"
                                  "default: y = 0;\n"
                                  "endcase\n"
                                  "initial\n"
                                  "if (a)\n"
                                  "(* keep *) x = 1;\n"
                                  "else\n"
                                  "(* keep *) x = 2;\n"
                                  "always_comb\n"
                                  "(* parallel_case *)\n"
                                  "unique case (s)\n"
                                  "0: z = 1;\n"
                                  "endcase\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    (* full_case *) case (x)\n"
                                     "      A: y = 1;\n"
                                     "      default: y = 0;\n"
                                     "    endcase\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "      (* keep *) x = 1;\n"
                                     "    else\n"
                                     "      (* keep *) x = 2;\n"
                                     "  always_comb\n"
                                     "    (* parallel_case *) unique case (s)\n"
                                     "      0: z = 1;\n"
                                     "    endcase\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "initial begin\n"
                                  "assert (x) $display(\"ok\"); else $error(\"bad\");\n"
                                  "assert (y) else $error(\"no\");\n"
                                  "assert (z) if (q) $display(\"q\"); else $display(\"nq\");\n"
                                  "a1: assert property (@(posedge clk) a |-> b) else $error(\"p\");\n"
                                  "end\n"
                                  "always_comb\n"
                                  "case (s)\n"
                                  "default x = 0;\n"
                                  "endcase\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial begin\n"
                                     "    assert (x) $display(\"ok\");\n"
                                     "    else\n"
                                     "      $error(\"bad\");\n"
                                     "    assert (y)\n"
                                     "    else\n"
                                     "      $error(\"no\");\n"
                                     "    assert (z) if (q)\n"
                                     "      $display(\"q\");\n"
                                     "    else\n"
                                     "      $display(\"nq\");\n"
                                     "    a1: assert property (@(posedge clk) a |-> b)\n"
                                     "    else\n"
                                     "      $error(\"p\");\n"
                                     "  end\n"
                                     "  always_comb\n"
                                     "    case (s)\n"
                                     "      default x = 0;\n"
                                     "    endcase\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("body extents: extend_over_conditional_branches case still formats the same", "[formatter][regression][body-extents]") {
    // A body that opens with a conditional directive is one statement per branch.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "`ifdef FAST\n"
                                  "x = 1;\n"
                                  "`else\n"
                                  "x = 2;\n"
                                  "`endif\n"
                                  "initial\n"
                                  "if (a)\n"
                                  "`ifdef X\n"
                                  "b = 1;\n"
                                  "`else\n"
                                  "b = 2;\n"
                                  "`endif\n"
                                  "else\n"
                                  "c = 3;\n"
                                  "always_ff @(posedge clk)\n"
                                  "`ifndef SYNTH\n"
                                  "if (rst) q <= 0; else\n"
                                  "`endif\n"
                                  "q <= d;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "`ifdef FAST\n"
                                     "    x = 1;\n"
                                     "`else\n"
                                     "    x = 2;\n"
                                     "`endif\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "`ifdef X\n"
                                     "      b = 1;\n"
                                     "`else\n"
                                     "      b = 2;\n"
                                     "`endif\n"
                                     "    else\n"
                                     "      c = 3;\n"
                                     "  always_ff @(posedge clk)\n"
                                     "`ifndef SYNTH\n"
                                     "    if (rst)\n"
                                     "      q <= 0;\n"
                                     "    else\n"
                                     "`endif\n"
                                     "      q <= d;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("body extents: apply_single_statement_control_wrap case still formats the same", "[formatter][regression][body-extents]") {
    // A format-off region inside a body; a format-off region that opens the body's block.
    // Expected: the output before brace-less body extents came from items.
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "if (a)\n"
                                  "x = {b,\n"
                                  "// verilog_format: off\n"
                                  "c,   d,\n"
                                  "// verilog_format: on\n"
                                  "e};\n"
                                  "else\n"
                                  "y = 2;\n"
                                  "always_comb\n"
                                  "// verilog_format: off\n"
                                  "begin\n"
                                  "// verilog_format: on\n"
                                  "z = 1;\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "    if (a)\n"
                                     "      x = {b,\n"
                                     "// verilog_format: off\n"
                                     "c,   d,\n"
                                     "// verilog_format: on\n"
                                     "      e};\n"
                                     "    else\n"
                                     "      y = 2;\n"
                                     "  always_comb\n"
                                     "// verilog_format: off\n"
                                     "begin\n"
                                     "// verilog_format: on\n"
                                     "    z = 1;\n"
                                     "  end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
    }
}

TEST_CASE("formatter regression: a process body after two timing controls is the whole block", "[formatter][regression][body-extents]") {
    // `always @(e) #d begin ... end`: the body is `#d begin ... end`, every statement one level in and
    // `end` under the `#d` line (the token walk once ended it at the first `;`).
    {
        const std::string input = "module m;\n"
                                  "always @(addr_map_i) #0 begin : proc_check\n"
                                  "check_a : assume (a < b) else $fatal(1, \"a\");\n"
                                  "check_b : assume (c < d) else $fatal(1, \"b\");\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always @(addr_map_i)\n"
                                     "    #0 begin: proc_check\n"
                                     "      check_a: assume (a < b)\n"
                                     "      else\n"
                                     "        $fatal(1, \"a\");\n"
                                     "      check_b: assume (c < d)\n"
                                     "      else\n"
                                     "        $fatal(1, \"b\");\n"
                                     "    end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "always @(a) @(b) begin x = 1; y = 2; end\n"
                                  "wire w;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always @(a)\n"
                                     "    @(b) begin\n"
                                     "      x = 1;\n"
                                     "      y = 2;\n"
                                     "    end\n"
                                     "  wire w;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: an SVA `always` in a macro argument stays on its line", "[formatter][regression][body-extents]") {
    // `` `ASSERT(n, always (...), ...) ``: a macro's arguments are part of its item and hold no body to
    // break before.
    {
        const std::string input = "module m;\n"
                                  "`ASSERT(TagValidChk_A, always (&ic_tag_rvalid == (|ic_tag_rvalid)), clk, rst_n)\n"
                                  "`ASSERT(DataValidChk_A, always (|ic_data_rvalid) == (&ic_data_rvalid), clk, rst_n)\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  `ASSERT(TagValidChk_A, always (&ic_tag_rvalid == (|ic_tag_rvalid)), clk, rst_n)\n"
                                     "  `ASSERT(DataValidChk_A, always (|ic_data_rvalid) == (&ic_data_rvalid), clk, rst_n)\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: an assertion as a body keeps its else", "[formatter][regression][body-extents]") {
    // `if (a) assert (c) x; else y;` and `always @(clk) assert ... else ...`: the `else` is the
    // assertion's (IEEE 1800 16.3) and stands under it, inside the body.
    {
        const std::string input = "module m;\n"
                                  "initial begin\n"
                                  "if (a) assert (c) x = 1; else y = 2;\n"
                                  "z = 3;\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial begin\n"
                                     "    if (a)\n"
                                     "      assert (c) x = 1;\n"
                                     "      else\n"
                                     "        y = 2;\n"
                                     "    z = 3;\n"
                                     "  end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "always @(posedge clk) assert (c) x = 1; else y = 2;\n"
                                  "wire w;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always @(posedge clk)\n"
                                     "    assert (c) x = 1;\n"
                                     "    else\n"
                                     "      y = 2;\n"
                                     "  wire w;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: a labelled block as a body closes at its label", "[formatter][regression][body-extents]") {
    // `if (a) lbl: begin ... end`: the `end` lines up with `lbl:`.
    {
        const std::string input = "module m;\n"
                                  "initial begin\n"
                                  "if (a) lbl: begin\n"
                                  "x = 1;\n"
                                  "end\n"
                                  "y = 2;\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial begin\n"
                                     "    if (a)\n"
                                     "      lbl: begin\n"
                                     "        x = 1;\n"
                                     "      end\n"
                                     "    y = 2;\n"
                                     "  end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: a format-off region as a body ends the body", "[formatter][regression][body-extents]") {
    // A balanced format-off block, or a format-off statement, is the whole body: the statement after it is
    // not indented as the body, and an `else` after it is the `if`'s.
    {
        const std::string input = "module m;\n"
                                  "initial\n"
                                  "// verilog_format: off\n"
                                  "begin   x = 1;   end\n"
                                  "// verilog_format: on\n"
                                  "y = 2;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial\n"
                                     "// verilog_format: off\n"
                                     "begin   x = 1;   end\n"
                                     "// verilog_format: on\n"
                                     "  y = 2;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
    {
        const std::string input = "module m;\n"
                                  "initial\n"
                                  "// verilog_format: off\n"
                                  "x   =   1;\n"
                                  "// verilog_format: on\n"
                                  "y = 2;\n"
                                  "initial\n"
                                  "if (a)\n"
                                  "// verilog_format: off\n"
                                  "p   =  1;\n"
                                  "// verilog_format: on\n"
                                  "else q = 2;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial\n"
                                     "// verilog_format: off\n"
                                     "x   =   1;\n"
                                     "// verilog_format: on\n"
                                     "  y = 2;\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "// verilog_format: off\n"
                                     "p   =  1;\n"
                                     "// verilog_format: on\n"
                                     "    else\n"
                                     "      q = 2;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: a format-off region that opens a body's block joins its header", "[formatter][regression][body-extents]") {
    // `if (a)` / off `begin` / on / ... / `end` / `else`: `end` and `else` line up with the `if`.
    {
        const std::string input = "module m;\n"
                                  "always_comb\n"
                                  "// lead comment\n"
                                  "// verilog_format: off\n"
                                  "begin\n"
                                  "// verilog_format: on\n"
                                  "z = 1;\n"
                                  "end\n"
                                  "initial\n"
                                  "if (a)\n"
                                  "// verilog_format: off\n"
                                  "begin\n"
                                  "// verilog_format: on\n"
                                  "x = 1;\n"
                                  "end\n"
                                  "else y = 2;\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  always_comb\n"
                                     "  // lead comment\n"
                                     "// verilog_format: off\n"
                                     "begin\n"
                                     "// verilog_format: on\n"
                                     "    z = 1;\n"
                                     "  end\n"
                                     "  initial\n"
                                     "    if (a)\n"
                                     "// verilog_format: off\n"
                                     "begin\n"
                                     "// verilog_format: on\n"
                                     "      x = 1;\n"
                                     "    end\n"
                                     "    else\n"
                                     "      y = 2;\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("formatter regression: a control keyword after an unexpanded macro starts a statement", "[formatter][regression][body-extents]") {
    // `` x = 3 `SEMI `FOO(a, b) if (a) y = 1; ``: an `if` cannot continue an expression, so it starts the
    // next item and its body takes the body layout; the macros' line goes on.
    {
        const std::string input = "module m;\n"
                                  "initial begin\n"
                                  "x = 3 `SEMI `FOO(a, b) if (a) y = 1;\n"
                                  "z = 1;\n"
                                  "end\n"
                                  "endmodule\n";
        const std::string expected = "module m;\n"
                                     "  initial begin\n"
                                     "    x = 3 `SEMI `FOO(a, b) if (a)\n"
                                     "      y = 1;\n"
                                     "    z = 1;\n"
                                     "  end\n"
                                     "endmodule\n";
        CHECK(format_stable(input) == expected);
        CHECK(format_stable(expected) == expected);
    }
}

TEST_CASE("item starts: at_statement_start case still formats the same", "[formatter][regression][item-starts]") {
    // An item starts after a `;`, a block keyword, an `else`, a `do`, a `forever`, a block name, a delay and a
    // control header: a macro there is a statement of its own.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "x = 1; `STEP(a)\n"
        "if (c) `STEP(b) else `STEP(c)\n"
        "do `STEP(d) while (c);\n"
        "forever `STEP(e)\n"
        "begin : blk `STEP(f) end\n"
        "#5 `STEP(g)\n"
        "@(posedge clk) `STEP(h)\n"
        "for (int i = 0; i < 4; i++) `STEP(i)\n"
        "y = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    x = 1;\n"
        "    `STEP(a)\n"
        "    if (c)\n"
        "      `STEP(b)\n"
        "    else\n"
        "      `STEP(c)\n"
        "    do\n"
        "      `STEP(d)\n"
        "    while (c);\n"
        "    forever\n"
        "      `STEP(e)\n"
        "    begin: blk\n"
        "      `STEP(f)\n"
        "    end\n"
        "    #5 `STEP(g)\n"
        "    @(posedge clk) `STEP(h)\n"
        "    for (int i = 0; i < 4; i++)\n"
        "      `STEP(i)\n"
        "    y = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: prefixed_item_start case still formats the same", "[formatter][regression][item-starts]") {
    // A statement label or attributes before a macro are part of its item: the item starts at them.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "(* keep *) `DECL(a)\n"
        "wire w;\n"
        "initial begin\n"
        "lbl: `STEP(a)\n"
        "x = 1;\n"
        "lbl2: (* full *) `STEP(b)\n"
        "y = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  (* keep *) `DECL(a)\n"
        "  wire w;\n"
        "  initial begin\n"
        "    lbl: `STEP(a)\n"
        "    x = 1;\n"
        "    lbl2: (* full *) `STEP(b)\n"
        "    y = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: after_timing_control case still formats the same", "[formatter][regression][item-starts]") {
    // A bare-operand timing control (`@ev`, `@ev.triggered`, `##1`, `` #`DLY ``) prefixes the statement after it.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "@ev `STEP(a)\n"
        "x = 1;\n"
        "@ev.triggered `STEP(b)\n"
        "##1 `STEP(c)\n"
        "#`DLY `STEP(d)\n"
        "y = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    @ev `STEP(a)\n"
        "    x = 1;\n"
        "    @ev.triggered `STEP(b)\n"
        "    ##1 `STEP(c)\n"
        "    #`DLY `STEP(d)\n"
        "    y = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: follows_module_item_boundary case still formats the same", "[formatter][regression][item-starts]") {
    // An instance starts a module item after a `;`, a generate `begin`/`else`, a macro item and a label.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "sub u0 (.a(a));\n"
        "generate\n"
        "if (P) begin : g\n"
        "sub u1 (.a(a));\n"
        "end else\n"
        "sub u2 (.a(a));\n"
        "endgenerate\n"
        "`ASSERT(A, b)\n"
        "sub u3 (.a(a));\n"
        "lbl: sub u4 (.a(a));\n"
        "and g0 (y, a, b);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  sub u0(\n"
        "    .a(a)\n"
        "  );\n"
        "  generate\n"
        "    if (P) begin: g\n"
        "      sub u1(\n"
        "        .a(a)\n"
        "      );\n"
        "    end\n"
        "    else\n"
        "      sub u2(\n"
        "        .a(a)\n"
        "      );\n"
        "  endgenerate\n"
        "  `ASSERT(A, b)\n"
        "  sub u3(\n"
        "    .a(a)\n"
        "  );\n"
        "  lbl: sub u4(\n"
        "    .a(a)\n"
        "  );\n"
        "  and g0(y, a, b);\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: starts_new_statement_keyword case still formats the same", "[formatter][regression][item-starts]") {
    // A keyword that can never continue an expression starts the item after a macro on the same line.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "`FOO(a) assign x = 1;\n"
        "`BAR(b) always_comb y = 2;\n"
        "initial begin\n"
        "`STEP(a) if (c) z = 1;\n"
        "`STEP(b) return;\n"
        "`STEP(c) $display(\"x\");\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  `FOO(a)\n"
        "  assign x = 1;\n"
        "  `BAR(b)\n"
        "  always_comb\n"
        "    y = 2;\n"
        "  initial begin\n"
        "    `STEP(a)\n"
        "    if (c)\n"
        "      z = 1;\n"
        "    `STEP(b)\n"
        "    return;\n"
        "    `STEP(c)\n"
        "    $display(\"x\");\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: wrap_starts_line case still formats the same", "[formatter][regression][item-starts]") {
    // A kept blank line and a format-on marker start a line; after a blank line inside a statement the
    // next line continues it.
    // Expected: the output before consumers read item starts, but for `+ c`: it
    // stands under `b`, as after a comment or any other line break.
    FormatOptions opts;
    opts.blank_lines_between_items = 1;
    const std::string input =
        "module m;\n"
        "assign a = b\n"
        "\n"
        "+ c;\n"
        "wire w;\n"
        "\n"
        "wire v;\n"
        "initial begin\n"
        "// verilog_format: off\n"
        "x   =   1;\n"
        "// verilog_format: on\n"
        "y = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign a = b\n"
        "\n"
        "             + c;\n"
        "  wire w;\n"
        "\n"
        "  wire v;\n"
        "  initial begin\n"
        "// verilog_format: off\n"
        "x   =   1;\n"
        "// verilog_format: on\n"
        "    y = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
    // The line after a format-off region starts a statement of its own (`z = 1;`), not a continuation.
    {
        const std::string input2 =
            "module m;\n"
            "initial begin\n"
            "// verilog_format: off\n"
            "x   =   1;\n"
            "// verilog_format: on\n"
            "+ y;\n"
            "a = b\n"
            "// verilog_format: off\n"
            "+   c;\n"
            "// verilog_format: on\n"
            "z = 1;\n"
            "end\n"
            "wire w;\n"
            "\n"
            "wire v;\n"
            "endmodule\n";
        const std::string expected2 =
            "module m;\n"
            "  initial begin\n"
            "// verilog_format: off\n"
            "x   =   1;\n"
            "// verilog_format: on\n"
            "    +y;\n"
            "    a = b\n"
            "// verilog_format: off\n"
            "+   c;\n"
            "// verilog_format: on\n"
            "    z = 1;\n"
            "  end\n"
            "  wire w;\n"
            "\n"
            "  wire v;\n"
            "endmodule\n";
        CHECK(format_stable(input2) == expected2);
        CHECK(format_stable(expected2) == expected2);
    }
}

TEST_CASE("item starts: stmt_end case still formats the same", "[formatter][regression][item-starts]") {
    // A process body ends where its item ends: past a `,` and a call's arguments.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "always @(posedge clk) q <= d;\n"
        "always @(e) #5 x = 1, y = 2;\n"
        "always_ff @(posedge clk)\n"
        "if (r) q <= 0; else q <= d;\n"
        "initial x = f(a, b);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  always @(posedge clk)\n"
        "    q <= d;\n"
        "  always @(e)\n"
        "    #5 x = 1, y = 2;\n"
        "  always_ff @(posedge clk)\n"
        "    if (r)\n"
        "      q <= 0;\n"
        "    else\n"
        "      q <= d;\n"
        "  initial\n"
        "    x = f(a, b);\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: case item seeking case still formats the same", "[formatter][regression][item-starts]") {
    // Case items start after a header, an item's statement, and a macro statement that ends its item.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m;\n"
        "always_comb begin\n"
        "case (s)\n"
        "A: `STEP(a)\n"
        "B: `STEP(b) `STEP(c)\n"
        "`OP: x = 1;\n"
        "default: `STEP(f)\n"
        "endcase\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  always_comb begin\n"
        "    case (s)\n"
        "      A: `STEP(a)\n"
        "      B: `STEP(b)\n"
        "      `STEP(c)\n"
        "      `OP: x = 1;\n"
        "      default: `STEP(f)\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: the macro list rule case still formats the same", "[formatter][regression][item-starts]") {
    // In a broken list, an unknown macro the user ended a line after ends an item: the next line starts
    // in the item column.
    // Expected: the output before consumers read item starts.
    const std::string input =
        "module m (\n"
        "input logic a,\n"
        "`PORTS\n"
        "output logic b\n"
        ");\n"
        "sub u (\n"
        ".a(a),\n"
        "`CONN\n"
        ".b(b)\n"
        ");\n"
        "endmodule\n";
    const std::string expected =
        "module m(\n"
        "  input logic a,\n"
        "  `PORTS\n"
        "  output logic b\n"
        ");\n"
        "  sub u(\n"
        "    .a(a),\n"
        "    `CONN\n"
        "    .b(b)\n"
        "  );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("item starts: the AlignPass port-row split case still formats the same", "[formatter][regression][item-starts]") {
    // A macro row that ends an item of its own is not part of the port after it.
    // Expected: the output before consumers read item starts.
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.instance.align = true;
    const std::string input =
        "module m (\n"
        "input logic a,\n"
        "`PORTS\n"
        "output logic b\n"
        ");\n"
        "sub u (\n"
        ".a(a),\n"
        "`CONN\n"
        ".b(b)\n"
        ");\n"
        "endmodule\n"
        "module n (\n"
        "input logic a,\n"
        "`PORTS // c\n"
        "output logic [3:0] bbbb,\n"
        "input ccc\n"
        ");\n"
        "endmodule\n";
    const std::string expected =
        "module m(\n"
        "  input       logic                   a                       ,\n"
        "  `PORTS\n"
        "  output      logic                   b\n"
        ");\n"
        "  sub u (\n"
        "    .a (a),\n"
        "    `CONN\n"
        "    .b (b)\n"
        "  );\n"
        "endmodule\n"
        "module n(\n"
        "  input       logic                   a                       ,\n"
        "  `PORTS // c\n"
        "  output      logic       [3:0]       bbbb                    ,\n"
        "  input                               ccc\n"
        ");\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("a declaration keyword followed by a comment continues on the next line", "[formatter][regression]") {
    // `localparam // p` / `P = 1;` is one declaration broken by a comment: its second line continues it,
    // as `wire // n` / `e;` does.
    const std::string input =
        "module m;\n"
        "localparam // p\n"
        "P = 1;\n"
        "wire // n\n"
        "e;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  localparam // p\n"
        "      P = 1;\n"
        "  wire // n\n"
        "      e;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("a timing control followed by a comment continues", "[formatter][regression]") {
    // `#5 // wait` / `y = 1;` is one statement: the delay is its prefix, the line after the comment continues it.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "#5 // wait\n"
        "y = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    #5 // wait\n"
        "        y = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("an event control followed by a comment continues", "[formatter][regression][continuation]") {
    // `@* // c` / `y = 1;` inside a block is one statement, as `#5 // wait` / `y = 1;` is.  (After
    // `always @* // c` the body is an item of its own; that is the process header's.)
    const std::string input =
        "module m;\n"
        "always begin\n"
        "@* // c\n"
        "y = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  always begin\n"
        "    @* // c\n"
        "        y = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("a statement label followed by a comment continues", "[formatter][regression]") {
    // `l1: // first` / `x = 1;` is one labelled statement: the line after the comment continues it.  A case
    // item's body is an item of its own, one level deeper, not a continuation.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "l1: // first\n"
        "x = 1;\n"
        "case (s)\n"
        "A: // c\n"
        "x = 2;\n"
        "endcase\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    l1: // first\n"
        "        x = 1;\n"
        "    case (s)\n"
        "      A: // c\n"
        "        x = 2;\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

// The "continuation:" cases pin line_continues()'s rules.  Their expected
// outputs were the formatter's before those rules moved into SyntaxPass
// facts; since every statement is laid out by the cost search, with or
// without a column limit, a line after a comment's, a directive's or a
// kept break takes clang-format's column there (under the first operand, or
// the item + 4) instead of the statement's indent + one level.
TEST_CASE("continuation: a passthrough token still formats the same", "[formatter][regression][continuation]") {
    // Verbatim text (a multi-line `define body) starts a line of its own and continues nothing.
    // The user's break after `+` is kept (no limit), the macro's line under the
    // first operand; the macro's frozen argument does not keep the statement
    // from the search.
    const std::string input =
        "`define TWO(a) \\\n"
        "  a + \\\n"
        "  a\n"
        "module m;\n"
        "assign x = a +\n"
        "`TWO(b);\n"
        "endmodule\n";
    const std::string expected =
        "`define TWO(a) \\\n"
        "  a + \\\n"
        "  a\n"
        "module m;\n"
        "  assign x = a +\n"
        "             `TWO(b);\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a token that starts no line still formats the same", "[formatter][regression][continuation]") {
    // Only a line start can continue; the line after a format-on marker starts afresh.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = a + b;\n"
        "initial begin\n"
        "// verilog_format: off\n"
        "x   =   1;\n"
        "// verilog_format: on\n"
        "y = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = a + b;\n"
        "  initial begin\n"
        "// verilog_format: off\n"
        "x   =   1;\n"
        "// verilog_format: on\n"
        "    y = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: no code before the line still formats the same", "[formatter][regression][continuation]") {
    // The first line of a file continues nothing.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "// head\n"
        "module m;\n"
        "endmodule\n";
    const std::string expected =
        "// head\n"
        "module m;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a directive line still formats the same", "[formatter][regression][continuation]") {
    // A directive inside an item stays a line of its own at column 0.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = a +\n"
        "`ifdef X\n"
        "b;\n"
        "`else\n"
        "c;\n"
        "`endif\n"
        "assign y = 1;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = a +\n"
        "`ifdef X\n"
        "             b;\n"
        "`else\n"
        "             c;\n"
        "`endif\n"
        "  assign y = 1;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a whitespace-sensitive macro argument still formats the same", "[formatter][regression][continuation]") {
    // A whitespace-sensitive macro's arguments keep the user's lines.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "`define WS(a) \\\n"
        "  a\n"
        "module m;\n"
        "assign x = `WS(a + // c\n"
        "b);\n"
        "endmodule\n";
    const std::string expected =
        "`define WS(a) \\\n"
        "  a\n"
        "module m;\n"
        "  assign x = `WS(\n"
        "               a + // c\n"
        "  b\n"
        "             );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line inside an attribute instance still formats the same", "[formatter][regression][continuation]") {
    // A line inside an attribute instance stands at the item's column.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "(* a = 1, // c\n"
        "b = 2 *)\n"
        "wire w;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  (* a = 1, // c\n"
        "  b = 2 *) wire w;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line that opens a list still formats the same", "[formatter][regression][continuation]") {
    // A list's opener starting a line (an instance's `#(`) stands at the item's column.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "sub // s\n"
        "#(.P(1)) u (.a(a), .b(b));\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  sub // s\n"
        "  #(.P(1)) u(\n"
        "    .a(a),\n"
        "    .b(b)\n"
        "  );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a close-block keyword still formats the same", "[formatter][regression][continuation]") {
    // `end` closes its block, never the rest of an expression.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "x = a | // c\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    x = a | // c\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a broken list's item still formats the same", "[formatter][regression][continuation]") {
    // An item of a broken list, after its `(` or a `,`, takes the list's indent.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "sub u (.a(a), // c\n"
        ".b(b));\n"
        "sub v ( // c\n"
        ".a(a));\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  sub u(\n"
        "    .a(a), // c\n"
        "    .b(b)\n"
        "  );\n"
        "  sub v( // c\n"
        "    .a(a)\n"
        "  );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the line after a brace body's opener still formats the same", "[formatter][regression][continuation]") {
    // A constraint body's first item after `{ // c` is an item of its own.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "class c;\n"
        "constraint k { // c\n"
        "x < 5;\n"
        "}\n"
        "endclass\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  class c;\n"
        "    constraint k { // c\n"
        "      x < 5;\n"
        "    }\n"
        "  endclass\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the line after a case header's inside or matches still formats the same", "[formatter][regression][continuation]") {
    // The first case item after `case (s) inside` is an item of its own.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "case (s) inside\n"
        "1: x = 1;\n"
        "endcase\n"
        "case (t) matches\n"
        "tagged A: y = 1;\n"
        "endcase\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    case (s) inside\n"
        "      1: x = 1;\n"
        "    endcase\n"
        "    case (t) matches\n"
        "      tagged A: y = 1;\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the line after an event control star still formats the same", "[formatter][regression][continuation]") {
    // The body after `always @* // c` is an item of its own.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "always @* // c\n"
        "x = 1;\n"
        "always @(*) // c\n"
        "y = 1;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  always @* // c\n"
        "    x = 1;\n"
        "  always @(*) // c\n"
        "    y = 1;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: an empty closer holding a directive still formats the same", "[formatter][regression][continuation]") {
    // `f(` / `` `ifdef W `` / `` `endif `` / `)` closes at its opener's line.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = f(\n"
        "`ifdef W\n"
        "`endif\n"
        ");\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = f(\n"
        "`ifdef W\n"
        "`endif\n"
        "  );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the line after an attribute instance still formats the same", "[formatter][regression][continuation]") {
    // The item after `(* keep *) // c` stands at the attribute's column.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "(* keep *) // c\n"
        "wire w;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  (* keep *) // c\n"
        "  wire w;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a binary operator still formats the same", "[formatter][regression][continuation]") {
    // The line after `a +` continues the expression.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = a + // c\n"
        "b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = a + // c\n"
        "             b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: an assignment operator still formats the same", "[formatter][regression][continuation]") {
    // The line after `=` or `<=` continues the statement.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = // c\n"
        "b;\n"
        "initial begin\n"
        "y <= // c\n"
        "b;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = // c\n"
        "             b;\n"
        "  initial begin\n"
        "    y <= // c\n"
        "        b;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a conditional question mark still formats the same", "[formatter][regression][continuation]") {
    // The line after `?` continues the conditional.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = s ? // c\n"
        "a : b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = s ? // c\n"
        "                 a\n"
        "               : b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: an opening delimiter still formats the same", "[formatter][regression][continuation]") {
    // The line after `(`, `[`, `{` or `'{` continues the expression.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = ( // c\n"
        "a + b);\n"
        "assign y = a[ // c\n"
        "3];\n"
        "assign z = { // c\n"
        "a, b};\n"
        "assign w = '{ // c\n"
        "1, 2};\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = ( // c\n"
        "             a + b);\n"
        "  assign y = a[// c\n"
        "             3];\n"
        "  assign z = { // c\n"
        "    a,\n"
        "    b\n"
        "  };\n"
        "  assign w = '{// c\n"
        "    1,\n"
        "    2\n"
        "  };\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: macro calls side by side still formats the same", "[formatter][regression][continuation]") {
    // A macro call side by side with the one before it in an expression continues it; a row that starts a statement does not.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = `A(a) // c\n"
        "`B(b);\n"
        "initial begin\n"
        "`REG `NAME(x) // c\n"
        "`NAME(y);\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = `A(a) // c\n"
        "             `B(b);\n"
        "  initial begin\n"
        "    `REG\n"
        "    `NAME(x) // c\n"
        "    `NAME(y);\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a user break after an unknown macro still formats the same", "[formatter][regression][continuation]") {
    // `` assign y = `A `` / `+ b;` continues (MacroLineBreak).
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign y = `A\n"
        "+ b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign y = `A\n"
        "             + b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a macro item end inside a delimiter still formats the same", "[formatter][regression][continuation]") {
    // `` f(a, `M `` / `b)` continues the statement.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = f(a, `M\n"
        "b);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = f(a, `M\n"
        "    b);\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a prefix-only operator still formats the same", "[formatter][regression][continuation]") {
    // The line after `~` or `!` continues to its operand.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = ~ // c\n"
        "a;\n"
        "assign y = ! // c\n"
        "a;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = ~// c\n"
        "             a;\n"
        "  assign y = !// c\n"
        "             a;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a comma at statement level still formats the same", "[formatter][regression][continuation]") {
    // A declarator after `,` continues; the next instance after a broken list and the next case label do not.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "logic a, // why\n"
        "b;\n"
        "sub u1 (.a(a)), // c\n"
        "u2 (.a(b));\n"
        "initial begin\n"
        "case (s)\n"
        "S1, // c\n"
        "S2: x = 1;\n"
        "endcase\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  logic a, // why\n"
        "      b;\n"
        "  sub u1(\n"
        "    .a(a)\n"
        "  ), // c\n"
        "  u2(\n"
        "    .a(b)\n"
        "  );\n"
        "  initial begin\n"
        "    case (s)\n"
        "      S1, // c\n"
        "      S2: x = 1;\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a for header semicolon still formats the same", "[formatter][regression][continuation]") {
    // The clauses of a `for` header continue it.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "for (int i = 0; // init\n"
        "i < 4; // cond\n"
        "i++) x = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    for (int i = 0; // init\n"
        "         i < 4; // cond\n"
        "         i++)\n"
        "      x = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a declaration head before a comment still formats the same", "[formatter][regression][continuation]") {
    // A declaration's rest after its type and a comment continues; an instance's name, a function header's tail and a block label's next item do not.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "logic [7:0] // width\n"
        "a, b;\n"
        "typedef logic [7:0] // w\n"
        "byte_t;\n"
        "assign x // lhs\n"
        "= y;\n"
        "wire // n\n"
        "e;\n"
        "sub // s\n"
        "u_sub (.a(a));\n"
        "function int // ret\n"
        "f();\n"
        "return 1;\n"
        "endfunction\n"
        "initial begin : blk // c\n"
        "x = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  logic [7:0] // width\n"
        "      a, b;\n"
        "  typedef logic [7:0] // w\n"
        "      byte_t;\n"
        "  assign x // lhs\n"
        "         = y;\n"
        "  wire // n\n"
        "      e;\n"
        "  sub // s\n"
        "  u_sub(\n"
        "    .a(a)\n"
        "  );\n"
        "  function int // ret\n"
        "      f();\n"
        "    return 1;\n"
        "  endfunction\n"
        "  initial begin: blk // c\n"
        "    x = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the conditional colon still formats the same", "[formatter][regression][continuation]") {
    // The line after a conditional's `:` continues it.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = s ? a : // c\n"
        "b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = s ? a : // c\n"
        "                 b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line after an event or stands after the paren",
          "[formatter][regression][continuation]") {
    // The line after an event list's `or` stands as the first edge does, as
    // clang-format puts it.
    const std::string input =
        "module m;\n"
        "always @(posedge a or // c\n"
        "negedge b) x <= 1;\n"
        "endmodule\n";
    const std::string expected = "module m;\n"
                                 "  always @(posedge a or // c\n"
                                 "           negedge b)\n"
                                 "    x <= 1;\n"
                                 "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line led by the conditional colon still formats the same", "[formatter][regression][continuation]") {
    // `: b;` continues the conditional.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = s ? a // c\n"
        ": b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = s ? a // c\n"
        "               : b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line led by the conditional question mark still formats the same", "[formatter][regression][continuation]") {
    // `? a : b;` continues the conditional.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = s // c\n"
        "? a : b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = s // c\n"
        "                 ? a\n"
        "                 : b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a comma inside a delimiter still formats the same", "[formatter][regression][continuation]") {
    // The line after a `,` inside braces continues (a broken list places it).
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = {a, // c\n"
        "b};\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = {a, // c\n"
        "              b};\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line led by a binary operator still formats the same", "[formatter][regression][continuation]") {
    // `| b;` and `- b;` continue the expression.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = a // c\n"
        "| b;\n"
        "assign y = a // c\n"
        "- b;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = a // c\n"
        "             | b;\n"
        "  assign y = a // c\n"
        "             - b;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a line led by an event or stands after the paren",
          "[formatter][regression][continuation]") {
    // `or negedge b)` stands as the first edge does, as clang-format puts it.
    const std::string input =
        "module m;\n"
        "always @(posedge a // c\n"
        "or negedge b) x <= 1;\n"
        "endmodule\n";
    const std::string expected = "module m;\n"
                                 "  always @(posedge a // c\n"
                                 "           or negedge b)\n"
                                 "    x <= 1;\n"
                                 "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: what follows endif inside a delimiter still formats the same", "[formatter][regression][continuation]") {
    // What follows `` `endif `` inside the delimiter the `` `ifdef `` opened in continues from before it.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "logic [\n"
        "`ifdef W\n"
        "63\n"
        "`else\n"
        "31\n"
        "`endif\n"
        ":0] d;\n"
        "initial begin\n"
        "if (a ||\n"
        "`ifdef A\n"
        "b) begin\n"
        "`else\n"
        "c) begin\n"
        "`endif\n"
        "x = 1;\n"
        "end\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  logic [\n"
        "`ifdef W\n"
        "      63\n"
        "`else\n"
        "      31\n"
        "`endif\n"
        "      :0] d;\n"
        "  initial begin\n"
        "    if (a ||\n"
        "`ifdef A\n"
        "        b) begin\n"
        "`else\n"
        "        c) begin\n"
        "`endif\n"
        "      x = 1;\n"
        "    end\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the item's semicolon on a line of its own still formats the same", "[formatter][regression][continuation]") {
    // `;` alone after `` `endif `` closes the statement at its first line's column.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign x = a +\n"
        "`ifdef X\n"
        "b\n"
        "`else\n"
        "c\n"
        "`endif\n"
        ";\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = a +\n"
        "`ifdef X\n"
        "             b\n"
        "`else\n"
        "             c\n"
        "`endif\n"
        "  ;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a closer after a comment still formats the same", "[formatter][regression][continuation]") {
    // `g( // c` / `);` -- a delimiter holding only a comment still continues.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "assign y = g( // c\n"
        ");\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign y = g( // c\n"
        "    );\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a format-off region starting mid-statement still formats the same", "[formatter][regression][continuation]") {
    // The line after a format-off region that starts inside a statement starts afresh.
    // Expected: the output before line breaks inside items were continuations.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "a = b\n"
        "// verilog_format: off\n"
        "+   c;\n"
        "// verilog_format: on\n"
        "z = 1;\n"
        "x = y +\n"
        "// verilog_format: off\n"
        "w  ;\n"
        "// verilog_format: on\n"
        "q = 2;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    a = b\n"
        "// verilog_format: off\n"
        "+   c;\n"
        "// verilog_format: on\n"
        "    z = 1;\n"
        "    x = y +\n"
        "// verilog_format: off\n"
        "w  ;\n"
        "// verilog_format: on\n"
        "    q = 2;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("a call's parentheses after a comment continue", "[formatter][regression][continuation]") {
    // `f // c` / `(a, b);` is one statement broken by a comment: its second line continues it.
    const std::string input =
        "module m;\n"
        "assign x = f // c\n"
        "(a, b);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  assign x = f // c\n"
        "             (a, b);\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("a case item after a commented case inside header is an item", "[formatter][regression][continuation]") {
    // The first case item after `case (s) inside // c` is an item of its own, not a continuation.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "case (s) inside // c\n"
        "1: x = 1;\n"
        "endcase\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    case (s) inside // c\n"
        "      1: x = 1;\n"
        "    endcase\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("an inline block comment between else and if nests the if", "[formatter][regression][continuation]") {
    // `else /* c */ if (b)` -- a comment between them makes the `if` the else's body (as clang-format
    // does), so it starts its own line one level in, whatever kind the comment is.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "if (a) x = 1;\n"
        "else /* c */ if (b) y = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    if (a)\n"
        "      x = 1;\n"
        "    else /* c */\n"
        "      if (b)\n"
        "        y = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("a comment between else and if nests the if", "[formatter][regression][continuation]") {
    // `else` / `// c` / `if (b)` -- the `if` is the else's body, as clang-format nests it.
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "if (a) x = 1;\n"
        "else\n"
        "// c\n"
        "if (b) begin\n"
        "y = 1;\n"
        "end\n"
        "else // d\n"
        "if (c) z = 1;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    if (a)\n"
        "      x = 1;\n"
        "    else\n"
        "      // c\n"
        "      if (b) begin\n"
        "        y = 1;\n"
        "      end\n"
        "      else // d\n"
        "        if (c)\n"
        "          z = 1;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("align by item: what the aligners take as a declaration", "[formatter][regression][align]") {
    // One parser fact says where a declaration starts (DeclarationStart):
    // `const int c` and `tri0 t` take var_declaration's columns and keep
    // out of the statement group; `local::x`, `pkg::y` and `@e l : z`
    // assign, and join it; `logic y;`, which the items put inside
    // `` x = `FOO ``'s statement, is no declaration of its own.
    // Expected: the owner's decision (2026-12-23); before it, `local::x`
    // took var_declaration's columns, `pkg::y` and `@e l : z` split the
    // group, and `logic y;` was padded.
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = true;
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "a = 1;\n"
        "const int c = 2;\n"
        "bbb = 3;\n"
        "local::x = 4;\n"
        "cc = 5;\n"
        "pkg::y = 6;\n"
        "dd = 7;\n"
        "@e l: z = 8;\n"
        "eee = 9;\n"
        "end\n"
        "tri0 t = 1'b0;\n"
        "assign f = g;\n"
        "always_comb begin\n"
        "x = `FOO\n"
        "logic y;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    a = 1;\n"
        "    const int                               c                             = 2;\n"
        "    bbb      = 3;\n"
        "    local::x = 4;\n"
        "    cc       = 5;\n"
        "    pkg::y   = 6;\n"
        "    dd       = 7;\n"
        "    @e l: z  = 8;\n"
        "    eee      = 9;\n"
        "  end\n"
        "  tri0                               t                             = 1'b0;\n"
        "  assign f = g;\n"
        "  always_comb begin\n"
        "    x = `FOO\n"
        "        logic y;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("continuation: a brace-body member still formats the same", "[formatter][regression][continuation]") {
    // A struct body's and a `with {` block's members start afresh after a
    // `;`, a macro that ends one and a nested block's `}` (member_kind).
    // Expected: the output before members were a parser fact, but for the
    // `with {` block's indent in the `if` condition (from the column after
    // the `(`, clang's NestedBlockIndent).
    const std::string input =
        "module m;\n"
        "typedef struct packed {\n"
        "logic [7:0] a;\n"
        "`DEFINE_CSR(b)\n"
        "logic c;\n"
        "union packed { logic x; logic y; } u;\n"
        "} s_t;\n"
        "function void f();\n"
        "if (!randomize() with { a < b; // first\n"
        "if (a) { b > 2; } // second\n"
        "c; }) x = 1;\n"
        "endfunction\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  typedef struct packed {\n"
        "    logic [7:0] a;\n"
        "    `DEFINE_CSR(b)\n"
        "    logic c;\n"
        "    union packed {\n"
        "      logic x;\n"
        "      logic y;\n"
        "    } u;\n"
        "  } s_t;\n"
        "  function void f();\n"
        "    if (!randomize() with {\n"
        "          a < b; // first\n"
        "          if (a) {\n"
        "            b > 2;\n"
        "          } // second\n"
        "          c;\n"
        "        })\n"
        "      x = 1;\n"
        "  endfunction\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: the part after a broken list's comma still formats the same", "[formatter][regression][continuation]") {
    // After a broken list's `),` (an ItemComma) the item's next part starts
    // at its column; macro calls side by side in an expression break between
    // the calls (ExpressionMacroEnd).
    // Expected: the output before the comma and macro-row roles, but for
    // the macro row's second line, which takes the statement's continuation
    // column, the target's after `assign`, as clang-format places a line
    // after a fixed break in an operand with no operator (read again, that
    // break is a MacroLineBreak).
    FormatOptions opts;
    opts.column_limit = 40;
    const std::string input =
        "module m;\n"
        "logic a = ff(aaaaaaaa, bbbbbbbb, cccccccc), b = 1;\n"
        "sub u1 (.a(aaaaaaaa), .b(bbbbbbbb), .c(cccccccc)), u2 (.a(a));\n"
        "assign x = `X(aaaaaaaaaa, bbbbbbb) `X(ccccccccc, ddddddd);\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  logic a = ff(\n"
        "              aaaaaaaa,\n"
        "              bbbbbbbb,\n"
        "              cccccccc\n"
        "            ), b = 1;\n"
        "  sub u1(\n"
        "    .a(aaaaaaaa),\n"
        "    .b(bbbbbbbb),\n"
        "    .c(cccccccc)\n"
        "  ), u2(\n"
        "    .a(a)\n"
        "  );\n"
        "  assign x = `X(aaaaaaaaaa, bbbbbbb)\n"
        "             `X(ccccccccc, ddddddd);\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("continuation: a line after a brace block's comma takes the block's indent", "[formatter][regression][continuation]") {
    // A coverpoint's or a constraint's `{` is a broken brace block whose
    // separators are its items' commas (ItemComma): the line after one, or a
    // leading one, takes the block's indent, as a list's line does.
    // Expected: the output before the commas had roles.
    const std::string input =
        "module m;\n"
        "covergroup cg;\n"
        "cp: coverpoint a {\n"
        "bins t = (1 => 2), // c\n"
        "(4 => 5);\n"
        "bins u = (1 => 2) // c\n"
        ", (4 => 5);\n"
        "}\n"
        "endgroup\n"
        "class k;\n"
        "constraint c {\n"
        "solve a, // c\n"
        "b before c;\n"
        "}\n"
        "endclass\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  covergroup cg;\n"
        "    cp: coverpoint a {\n"
        "      bins t = (1 => 2), // c\n"
        "      (4 => 5);\n"
        "      bins u = (1 => 2) // c\n"
        "      , (4 => 5);\n"
        "    }\n"
        "  endgroup\n"
        "  class k;\n"
        "    constraint c {\n"
        "      solve a, // c\n"
        "      b before c;\n"
        "    }\n"
        "  endclass\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("continuation: a declarator after a nested struct body's `}` continues the member", "[formatter][regression][continuation]") {
    // `union packed {...} // u` / `u;` -- `u` is the union member's
    // declarator: a line break inside the member continues it, as `wire // n`
    // / `e;` does (no member starts after a nested struct body's `}`).
    // Before brace-body members were a parser fact, `u;` started afresh at
    // the body's indent; the change is accepted.
    const std::string input =
        "module m;\n"
        "typedef struct packed {\n"
        "logic a;\n"
        "union packed { logic x; } // u\n"
        "u;\n"
        "logic b;\n"
        "} s_t;\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  typedef struct packed {\n"
        "    logic a;\n"
        "    union packed {\n"
        "      logic x;\n"
        "    } // u\n"
        "        u;\n"
        "    logic b;\n"
        "  } s_t;\n"
        "endmodule\n";
    CHECK(format_stable(input) == expected);
    CHECK(format_stable(expected) == expected);
}

TEST_CASE("align by item: a declaration inside another item is not var-aligned", "[formatter][regression][align]") {
    // `` x = `FOO `` / `logic y;` -- the user's break after the macro carries
    // the statement on (MacroLineBreak), so `logic y;` is part of it, no
    // declaration var_declaration lines up (the owner's decision).
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = true;
    const std::string input =
        "module m;\n"
        "always_comb begin\n"
        "x = `FOO\n"
        "logic y;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  always_comb begin\n"
        "    x = `FOO\n"
        "        logic y;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("align by item: a scoped target joins the statement group", "[formatter][regression][align]") {
    // `p::x = 2;` assigns: one group with the statements around it (the
    // owner's decision; it used to split the group by counting two names).
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = true;
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "a = 1;\n"
        "p::x = 2;\n"
        "ccc = 3;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    a    = 1;\n"
        "    p::x = 2;\n"
        "    ccc  = 3;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE(
    "formatter regression: a case item's statement on its own line continues as one outside a case",
    "[formatter][regression]") {
    // clang-format 23.1.8 at 40 lays the two alike: the statement under its
    // label is a line of its own, and its continuation is 4 from its column.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 40;
    const std::string statements[] = {"b // c\n@    = 3;", "foo // c\n@    (xx);",
                                      "b + // c\n@    c <= d;",
                                      "x = a // c\n@        ? b\n@        : c;",
                                      "bbbbbbbbbbbb.ccccccccc =\n@    aaaaaaa + ddddddddddddddd;"};
    auto at = [](std::string text, const std::string& indent) {
        for (size_t k = text.find('@'); k != std::string::npos; k = text.find('@'))
            text.replace(k, 1, indent);
        return text;
    };
    for (const std::string& statement : statements) {
        const std::string alone =
            "module m;\n  initial begin\n    " + at(statement, "    ") + "\n  end\nendmodule\n";
        const std::string item = "module m;\n  initial begin\n    case (a)\n      1:\n        " +
                                 at(statement, "        ") + "\n    endcase\n  end\nendmodule\n";
        CHECK(format_stable(alone, opts) == alone);
        CHECK(format_stable(item, opts) == item);
    }
    // With no limit the statement stays after its label, as clang-format's does.
    opts.column_limit = 0;
    const std::string kept =
        "module m;\n  initial begin\n    case (a)\n      1: b // c\n         = 3;\n"
        "    endcase\n  end\nendmodule\n";
    CHECK(format_stable(kept, opts) == kept);
}

TEST_CASE("align by item: a statement label does not split the group", "[formatter][regression][align]") {
    // The owner's decision.  First, in the middle and last.
    FormatOptions opts;
    opts.statement.align = true;
    const std::string first = "module m;\n  initial begin\n";
    const std::string last = "  end\nendmodule\n";
    const std::string aligned = first +
                                "    s0: a     = 1;\n    bbbb      = 2;\n    s1: cc    = 3;\n"
                                "    @(e) l: d = 3;\n    dddddd    = 4;\n    s2: e     = 5;\n" + last;
    std::string plain;
    for (const char c : aligned)
        if (c != ' ' || plain.empty() || plain.back() != ' ')
            plain += c;
    CHECK(format_stable(plain, opts) == aligned);
    // The label is a prefix, as a case item's and `assign ` are: the target
    // after it takes lhs_min_width.
    const std::string labelled = first + "a = 1;\nl1: b = 2;\ncase (s)\n1: a = 1;\n2: l2: b = 2;\nendcase\n" + last;
    opts.statement.lhs_min_width = 6;
    CHECK(format_stable(labelled, opts) ==
          first + "    a          = 1;\n    l1: b      = 2;\n    case (s)\n      1: a          = 1;\n"
                  "      2: l2: b      = 2;\n    endcase\n" + last);
    opts.statement.align_adaptive = true;
    CHECK(format_stable(labelled, opts) ==
          first + "    a      = 1;\n    l1: b      = 2;\n    case (s)\n      1: a      = 1;\n"
                  "      2: l2: b      = 2;\n    endcase\n" + last);
    opts = {};
    opts.statement.align = true;
    CHECK(format_stable(first + "case (s)\n1: a = 1;\n22: l: bbb = 2;\nendcase\n" + last, opts) ==
          first + "    case (s)\n      1: a       = 1;\n      22: l: bbb = 2;\n    endcase\n" + last);
}

TEST_CASE("formatter regression: a closer ends what is still open inside its pair", "[formatter][regression]") {
    // A half-typed `q[i` or `(a` must not change the lines after its own pair.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string rest = "  constraint k2 {\n    if (a) {\n      b < 1;\n    }\n  }\nendclass\nmodule m;\n"
                             "  assign z = a + b;\nendmodule\n";
    for (const std::string broken : {"foreach (q[i) {\n      q[i] > 1;\n    }", "a[(i] < 2;", "{a[i, b} < 2;"}) {
        const std::string text = "class k;\n  constraint k1 {\n    " + broken + "\n  }\n" + rest;
        INFO(text);
        CHECK(format_stable(text, opts) == text);
    }
    // What a macro takes may hold anything; its own `)` ends it.
    CHECK(format_source("module m;\nassign w = `M([a, b))+c;\nassign v = a[(i)] + c;\nendmodule\n", opts) ==
          "module m;\n  assign w = `M([a, b)) + c;\n  assign v = a[(i)] + c;\nendmodule\n");
}

TEST_CASE("align by item: a statement after a timing control and label joins the group", "[formatter][regression][align]") {
    // `@e l3: x = 3;` -- one group with the statements around it (the
    // owner's decision).
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = true;
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "a = 1;\n"
        "bb = 2;\n"
        "@e l3 : x = 3;\n"
        "dddd = 4;\n"
        "end\n"
        "endmodule\n";
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    a        = 1;\n"
                                 "    bb       = 2;\n"
                                 "    @e l3: x = 3;\n"
                                 "    dddd     = 4;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("align by item: a declaration between statements keeps out of their group", "[formatter][regression][align]") {
    // `packet_t v = x;` is a declaration (DeclarationStart): its columns are
    // var_declaration's, and the statements on either side group apart.
    FormatOptions opts;
    opts.statement.align = true;
    opts.var_declaration.align = true;
    const std::string input =
        "module m;\n"
        "initial begin\n"
        "a = 1;\n"
        "bb = 2;\n"
        "packet_t v = x;\n"
        "ccc = 3;\n"
        "dddd = 4;\n"
        "end\n"
        "endmodule\n";
    const std::string expected =
        "module m;\n"
        "  initial begin\n"
        "    a  = 1;\n"
        "    bb = 2;\n"
        "    packet_t                               v                             = x;\n"
        "    ccc  = 3;\n"
        "    dddd = 4;\n"
        "  end\n"
        "endmodule\n";
    CHECK(format_stable(input, opts) == expected);
    CHECK(format_stable(expected, opts) == expected);
}

TEST_CASE("formatter regression: a dist takes a line per row in a block broken for its width too",
          "[formatter][regression]") {
    // The block breaks before the search (two statements) or in it (one, past
    // the limit): the `dist` is laid out alike, and as in a constraint.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 40;
    const std::string dist = "      x dist {\n        1 := 2,\n        bb :/ 3\n      };\n";
    const std::string head = "module m;\n  initial begin\n    void'(r.randomize() with {";
    const std::string tail = "    });\n  end\nendmodule\n";
    const std::string row = "x dist {1 := 2, bb :/ 3};";
    CHECK(format_stable(head + row + "});\nend\nendmodule\n", opts) == head + "\n" + dist + tail);
    CHECK(format_stable(head + row + " e == 1;});\nend\nendmodule\n", opts) ==
          head + "\n" + dist + "      e == 1;\n" + tail);
    // A comment before the `dist` settled in the second run only.
    CHECK(format_stable(head + "/* b */ " + row + "});\nend\nendmodule\n", opts) ==
          head + " /* b */\n" + dist + tail);
    // On a line that fits it stays, as the block does.
    opts.column_limit = 80;
    const std::string kept = head + " " + row + " });\n  end\nendmodule\n";
    CHECK(format_stable(kept, opts) == kept);
}

TEST_CASE("align by item: an enum's `=` column takes no `=` of a macro's arguments", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    opts.enum_declaration.align_adaptive = false;
    const std::string input = "module m;\n"
                              "  typedef enum {\n"
                              "    `M(x = 1)    ,\n"
                              "    LONG_NAME = 2,\n"
                              "    `C(n = 1) = 3\n"
                              "  } e_t;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a modport's name without a direction of its own takes both columns",
          "[formatter][regression][align]") {
    // `.bb(y)` goes on with the `input` before it, as `c` does.  Its `,` stands
    // with the others where they share a column.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.modport.align = true;
    opts.modport.direction_min_width = 0;
    opts.modport.signal_min_width = 0;
    for (const bool adaptive : {true, false}) {
        INFO(adaptive);
        opts.modport.align_adaptive = adaptive;
        const std::string input = "interface i;\n"
                                  "  modport m (\n"
                                  "    input  a, // x\n"
                                  "    " +
                                  std::string(adaptive ? ".bb(y), // y\n    c,\n" : ".bb(y)  , // y\n    c       ,\n") +
                                  "    output d\n"
                                  "  );\n"
                                  "  modport n (\n"
                                  "    `PORTS(a),\n"
                                  "    output d\n"
                                  "  );\n"
                                  "endinterface\n";
        CHECK(format_stable(input, opts) == input);
    }
}

TEST_CASE("formatter regression: a declaration of any type name starts a line of its own after a macro",
          "[formatter][regression]") {
    // The user ended the macro's line and a declaration follows, so the macro
    // is an item: how the type is spelled does not matter.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    for (const char* declaration : {"my_t t;", "p::q::my_t t;", "my_if.mp ifp;", "my_if.mp ifp [2];",
                                    "base_c #(int)::this_t t;", "p::base_c #(int, 4)::this_t t;"}) {
        INFO(declaration);
        const std::string expected = "module m;\n  sub `FOO\n  " + std::string(declaration) + "\nendmodule\n";
        CHECK(format_stable(expected, opts) == expected);
    }
    // What is no declaration still continues the statement.
    const std::string call = "module m;\n  initial begin\n    x = `FOO\n        my_if.mp;\n  end\nendmodule\n";
    CHECK(format_stable(call, opts) == call);
}

TEST_CASE("align by item: an escaped name among several needs no blank but its own", "[formatter][regression][align]") {
    // The names of a port are one field: nothing stands in a column but the `;`.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 6;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module m(\n  a\n);\n"
                              "  input logic aaaaaaaa, b, c;\n"
                              "  input logic \\esc+aaaa , b, c;\n"
                              "  input logic a, \\esc+aaaa , c;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a comment after an escaped name ends it, so its delimiter needs no blank",
          "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module m(\n  a\n);\n"
                              "  input logic aaaaaaaa, \\b+ /* c */, d;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a macro on a line of its own is no part of the enum member below it",
          "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.enum_declaration.align = true;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    opts.enum_declaration.align_adaptive = false;
    const std::string input = "module m;\n"
                              "  enum {\n"
                              "    AA   = 1,\n"
                              "    `MEMBERS(1, 2)\n"
                              "    CCCC = 3,\n"
                              "    B    = 4\n"
                              "  } e;\n"
                              "  enum {\n"
                              "    AA  ,\n"
                              "    `MEMBERS(1, 2)\n"
                              "    CCCC,\n"
                              "    B\n"
                              "  } f;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a non-ANSI port's name is its declarator's", "[formatter][regression][align]") {
    // Not a word of its default, type or attribute, nor what a `,` inside
    // `{...}` or `(...)` ends.  A default stands in the trailing section, with
    // the names after it.
    struct Shape {
        const char* port;
        const char* shared;   // align_adaptive = false, no minimum
        const char* adaptive; // each on its own, with minimums
    };
    const Shape shapes[] = {
        {"output reg q = DEF;",
         "  output reg q = DEF;\n  input      z      ;\n",
         "  output  reg             q           = DEF         ;\n  input                   z                         ;\n"},
        {"output reg [1:0] r = {a, b};",
         "  output reg [1:0] r = {a, b};\n  input            z         ;\n",
         "  output  reg     [1:0]   r           = {a, b}      ;\n  input                   z                         ;\n"},
        {"input my_cls#(int, 3)::t x;",
         "  input my_cls #(int, 3)::t x;\n  input                     z;\n",
         "  input   my_cls #(int, 3)::t x                     ;\n  input                   z                         ;\n"},
        {"output logic `CAT(a, b);",
         "  output logic `CAT(a, b);\n  input        z         ;\n",
         "  output  logic           `CAT(a, b)                ;\n  input                   z                         ;\n"},
        {"output reg a = 1, b = {c, d};",
         "  output reg a = 1, b = {c, d};\n  input      z                ;\n",
         "  output  reg             a           = 1, b = {c, d};\n  input                   z                         ;\n"},
        {"output reg \\esc+a = 1;",
         "  output reg \\esc+a = 1;\n  input      z         ;\n",
         "  output  reg             \\esc+a      = 1           ;\n  input                   z                         ;\n"},
        {"output reg \\esc+b , \\c+ = {e, f}, d;",
         "  output reg \\esc+b , \\c+ = {e, f}, d;\n  input      z                       ;\n",
         "  output  reg             \\esc+b , \\c+ = {e, f}, d  ;\n  input                   z                         ;\n"},
        {"output reg v = \\esc+z ;",
         "  output reg v = \\esc+z ;\n  input      z          ;\n",
         "  output  reg             v           = \\esc+z      ;\n  input                   z                         ;\n"},
        {"output reg s [2] = '{0, 1}, t;",
         "  output reg s [2] = '{0, 1}, t;\n  input      z                 ;\n",
         "  output  reg             s [2]       = '{0, 1}, t  ;\n  input                   z                         ;\n"},
        {"output `T(a, b) l = 1;",
         "  output `T(a, b) l = 1;\n  input           z    ;\n",
         "  output  `T(a, b)        l           = 1           ;\n  input                   z                         ;\n"},
        {"output reg q /* c */ = 1 /* d */; // t",
         "  output reg q /* c */ = 1 /* d */; // t\n  input      z            ;\n",
         "  output  reg             q /* c */   = 1 /* d */   ; // t\n  input                   z                         ;\n"},
        {"output (* k = {a, b} *) reg w = 1;",
         "  output (* k = {a, b} *) reg w = 1;\n  input                       z    ;\n",
         "  output  (* k = {a, b} *) reg w      = 1           ;\n  input                   z                         ;\n"},
    };
    for (const Shape& shape : shapes) {
        for (const bool adaptive : {false, true}) {
            FormatOptions opts;
            opts.default_indent_level_inside_outmost_block = 1;
            opts.port_declaration.align = true;
            opts.port_declaration.align_adaptive = adaptive;
            opts.port_declaration.section1_min_width = adaptive ? 8 : 0;
            opts.port_declaration.section2_min_width = adaptive ? 8 : 0;
            opts.port_declaration.section3_min_width = adaptive ? 8 : 0;
            opts.port_declaration.section4_min_width = adaptive ? 12 : 0;
            opts.port_declaration.section5_min_width = adaptive ? 14 : 0;
            const std::string out =
                format_stable("module m(a);\n" + std::string(shape.port) + "\ninput z;\nendmodule\n", opts);
            CHECK(out == "module m(\n  a\n);\n" + std::string(adaptive ? shape.adaptive : shape.shared) + "endmodule\n");
        }
    }
}

TEST_CASE("align by item: names after a non-ANSI port's second dimension have their width",
          "[formatter][regression][align]") {
    // They stand after the text before them, all of it.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 6;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module m(\n  a\n);\n"
                              "  output reg a [2], z;\n"
                              "  output reg b [2][3], z;\n"
                              "  output reg c [2] /* c */, z;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: comments before a header port's name count as they render", "[formatter][regression][align]") {
    // Of a comment over lines only the last line is on the port's row, and one
    // after the type of a port with no direction is part of the type's width.
    const char* over_lines = "input logic [1:0] aaaa,\n"
                             "/* one\n"
                             "     two */ input bb,\n"
                             "/* one\n"
                             "     two */ my_t c,\n"
                             "/* one\n"
                             "two */ /* c */ output wire d [2] // last\n";
    const char* after_type = "input wire b,\n"
                             "my_t /* a long comment */ aaaa [2],\n"
                             "output c,\n"
                             "interface /* c */ d [3] // last\n";
    struct Case {
        const char* ports;
        bool adaptive;
        bool minimums;
        int limit;
        const char* expected;
    };
    const Case cases[] = {
        {over_lines, false, false, 0,
         "  input logic [1:0] aaaa,\n"
         "  /* one\n"
         "     two */ input   bb  ,\n"
         "  /* one\n"
         "     two */ my_t    c   ,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2] // last\n"
         ");\n"},
        {over_lines, true, false, 0,
         "  input logic [1:0] aaaa,\n"
         "  /* one\n"
         "     two */ input bb,\n"
         "  /* one\n"
         "     two */ my_t c,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2] // last\n"
         ");\n"},
        {over_lines, false, true, 0,
         "  input   logic [1:0] aaaa       ,\n"
         "  /* one\n"
         "     two */ input     bb         ,\n"
         "  /* one\n"
         "     two */ my_t      c          ,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2]   // last\n"
         ");\n"},
        {over_lines, true, true, 0,
         "  input   logic [1:0] aaaa       ,\n"
         "  /* one\n"
         "     two */ input     bb         ,\n"
         "  /* one\n"
         "     two */ my_t      c          ,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2]   // last\n"
         ");\n"},
        {over_lines, false, true, 36,
         "  input   logic [1:0] aaaa       ,\n"
         "  /* one\n"
         "     two */ input     bb         ,\n"
         "  /* one\n"
         "     two */ my_t      c          ,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2]   // last\n"
         ");\n"},
        {over_lines, true, true, 36,
         "  input   logic [1:0] aaaa       ,\n"
         "  /* one\n"
         "     two */ input     bb         ,\n"
         "  /* one\n"
         "     two */ my_t      c          ,\n"
         "  /* one\n"
         "two */ /* c */ output wire d [2]   // last\n"
         ");\n"},
        {after_type, false, false, 0,
         "  input  wire               b       ,\n"
         "  my_t /* a long comment */ aaaa [2],\n"
         "  output                    c       ,\n"
         "  interface /* c */         d    [3]  // last\n"
         ");\n"},
        {after_type, true, false, 0,
         "  input wire b,\n"
         "  my_t /* a long comment */ aaaa [2],\n"
         "  output c,\n"
         "  interface /* c */ d [3] // last\n"
         ");\n"},
        {after_type, false, true, 0,
         "  input   wire              b          ,\n"
         "  my_t /* a long comment */ aaaa  [2]  ,\n"
         "  output                    c          ,\n"
         "  interface /* c */         d     [3]    // last\n"
         ");\n"},
        {after_type, true, true, 0,
         "  input   wire        b          ,\n"
         "  my_t /* a long comment */ aaaa [2],\n"
         "  output              c          ,\n"
         "  interface /* c */   d     [3]    // last\n"
         ");\n"},
        {after_type, false, true, 36,
         "  input   wire        b          ,\n"
         "  my_t /* a long comment */ aaaa [2],\n"
         "  output              c          ,\n"
         "  interface /* c */   d     [3]    // last\n"
         ");\n"},
        {after_type, true, true, 36,
         "  input   wire        b          ,\n"
         "  my_t /* a long comment */ aaaa [2],\n"
         "  output              c          ,\n"
         "  interface /* c */   d     [3]    // last\n"
         ");\n"},
    };
    for (const Case& c : cases) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.column_limit = c.limit;
        opts.port_declaration.align = true;
        opts.port_declaration.align_adaptive = c.adaptive;
        opts.port_declaration.section1_min_width = c.minimums ? 8 : 0;
        opts.port_declaration.section2_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section3_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section4_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section5_min_width = c.minimums ? 5 : 0;
        CHECK(format_stable("module m (\n" + std::string(c.ports) + ");\nendmodule\n", opts) ==
              "module m(\n" + std::string(c.expected) + "endmodule\n");
    }
}

TEST_CASE("align by item: a header port's text starts at its own indent", "[formatter][regression][align]") {
    // The first port of the group stands deeper than the others.
    const char* ports = "`PORTS\n"
                        "`ifdef X\n"
                        "input wire a,\n"
                        "`endif\n"
                        "output reg [1:0] bb,\n"
                        "/* a comment */ output wire e,\n"
                        "my_t c [2],\n"
                        "my_long_type_t d // last\n";
    struct Case {
        const char* ports;
        bool adaptive;
        bool minimums;
        int limit;
        const char* expected;
    };
    const Case cases[] = {
        {ports, false, false, 0,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input  wire       a     ,\n"
         "`endif\n"
         "  output reg  [1:0] bb    ,\n"
         "  /* a comment */ output wire e,\n"
         "  my_t              c  [2],\n"
         "  my_long_type_t    d       // last\n"
         ");\n"},
        {ports, true, false, 0,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input wire a,\n"
         "`endif\n"
         "  output reg [1:0] bb,\n"
         "  /* a comment */ output wire e,\n"
         "  my_t c [2],\n"
         "  my_long_type_t d // last\n"
         ");\n"},
        {ports, false, true, 0,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input   wire        a          ,\n"
         "`endif\n"
         "  output  reg   [1:0] bb         ,\n"
         "  /* a comment */ output wire e  ,\n"
         "  my_t                c     [2]  ,\n"
         "  my_long_type_t      d            // last\n"
         ");\n"},
        {ports, true, true, 0,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input   wire        a          ,\n"
         "`endif\n"
         "  output  reg   [1:0] bb         ,\n"
         "  /* a comment */ output wire e  ,\n"
         "  my_t                c     [2]  ,\n"
         "  my_long_type_t      d            // last\n"
         ");\n"},
        {ports, false, true, 36,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input   wire        a          ,\n"
         "`endif\n"
         "  output  reg   [1:0] bb         ,\n"
         "  /* a comment */ output wire e  ,\n"
         "  my_t                c     [2]  ,\n"
         "  my_long_type_t      d            // last\n"
         ");\n"},
        {ports, true, true, 36,
         "  `PORTS\n"
         "`ifdef X\n"
         "  input   wire        a          ,\n"
         "`endif\n"
         "  output  reg   [1:0] bb         ,\n"
         "  /* a comment */ output wire e  ,\n"
         "  my_t                c     [2]  ,\n"
         "  my_long_type_t      d            // last\n"
         ");\n"},
    };
    for (const Case& c : cases) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.column_limit = c.limit;
        opts.port_declaration.align = true;
        opts.port_declaration.align_adaptive = c.adaptive;
        opts.port_declaration.section1_min_width = c.minimums ? 8 : 0;
        opts.port_declaration.section2_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section3_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section4_min_width = c.minimums ? 6 : 0;
        opts.port_declaration.section5_min_width = c.minimums ? 5 : 0;
        CHECK(format_stable("module m (\n" + std::string(c.ports) + ");\nendmodule\n", opts) ==
              "module m(\n" + std::string(c.expected) + "endmodule\n");
    }
}

TEST_CASE("align by item: a header port's name is its declarator's", "[formatter][regression][align]") {
    struct Case {
        const char* ports;
        bool adaptive;
        const char* expected;
    };
    // What stands right before a directive is a type, not a name.
    const char* directive = "input clk,\n"
                            "output p::cfg_t\n"
                            "`ifdef WIDE\n"
                            "[7:0]\n"
                            "`endif\n"
                            "cfg,\n"
                            "input my_bus_t\n"
                            "`ifdef WIDE\n"
                            "[7:0]\n"
                            "`endif\n"
                            "bus,\n"
                            "input logic [3:0] data\n";
    // A `[` inside a default or a macro call is no dimension.
    const char* brackets = "input logic a = f(x[1]),\n"
                           "output logic [7:0] bb,\n"
                           "input wire dd [2],\n"
                           "output logic `CAT(q[1], r) [2]\n";
    const Case cases[] = {
        {directive, false,
         "  input             clk ,\n"
         "  output p::cfg_t\n"
         "`ifdef WIDE\n"
         "  [7:0]\n"
         "`endif\n"
         "  cfg,\n"
         "  input my_bus_t\n"
         "`ifdef WIDE\n"
         "  [7:0]\n"
         "`endif\n"
         "  bus,\n"
         "  input logic [3:0] data\n"},
        {directive, true,
         "  input clk,\n"
         "  output p::cfg_t\n"
         "`ifdef WIDE\n"
         "  [7:0]\n"
         "`endif\n"
         "  cfg,\n"
         "  input my_bus_t\n"
         "`ifdef WIDE\n"
         "  [7:0]\n"
         "`endif\n"
         "  bus,\n"
         "  input logic [3:0] data\n"},
        {brackets, false,
         "  input  logic       a             = f(x[1]),\n"
         "  output logic [7:0] bb                     ,\n"
         "  input  wire        dd            [2]      ,\n"
         "  output logic       `CAT(q[1], r) [2]\n"},
        {brackets, true,
         "  input logic a = f(x[1]),\n"
         "  output logic [7:0] bb,\n"
         "  input wire dd [2],\n"
         "  output logic `CAT(q[1], r) [2]\n"},
    };
    for (const Case& c : cases) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.port_declaration.align = true;
        opts.port_declaration.align_adaptive = c.adaptive;
        opts.port_declaration.section1_min_width = 0;
        opts.port_declaration.section2_min_width = 0;
        opts.port_declaration.section3_min_width = 0;
        opts.port_declaration.section4_min_width = 0;
        opts.port_declaration.section5_min_width = 0;
        CHECK(format_stable("module m (\n" + std::string(c.ports) + ");\nendmodule\n", opts) ==
              "module m(\n" + std::string(c.expected) + ");\nendmodule\n");
    }
}

TEST_CASE("align by item: header ports with no direction have no column for it", "[formatter][regression][align]") {
    // The type fills section 3's minimum; there is nothing before it.
    FormatOptions opts;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 5;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module m(\n"
                              "  my_t x ,\n"
                              "  bb_t yy\n"
                              ");\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a connection with a format-off region inside has no width", "[formatter][regression][align]") {
    // Its `)` is on another line than its `(`.
    const std::string region = "// verilog_format: off\n// verilog_format: on\n";
    for (bool adaptive : {false, true}) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.instance.align = true;
        opts.instance.align_adaptive = adaptive;
        opts.instance.instance_port_name_width = 0;
        CHECK(format_stable("module m;\nsub u (\n.a(bbbbbb),\n.cc(\n" + region + "f),\n.g(h)\n);\nendmodule\n", opts) ==
              "module m;\n"
              "  sub u (\n"
              + std::string(adaptive ? "    .a (bbbbbb),\n" : "    .a  (bbbbbb),\n") +
              "    .cc (\n" + region +
              "  f),\n"
              + std::string(adaptive ? "    .g (h)\n" : "    .g  (h     )\n") +
              "  );\nendmodule\n");
    }
}

TEST_CASE("align by item: an attribute before a modport's direction moves no column", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.modport.align = true;
    opts.modport.direction_min_width = 0;
    opts.modport.signal_min_width = 0;
    opts.modport.align_adaptive = false;
    const std::string input = "interface i;\n"
                              "  modport m (\n"
                              "    (* k = 1 *) input a,\n"
                              "    output bbbb,\n"
                              "    inout  ccc\n"
                              "  );\n"
                              "endinterface\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: an attribute or a comment before a row moves that row only", "[formatter][regression][align]") {
    // It uses the columns it reaches; a field it pushes right of its column
    // counts for none.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.statement.align = opts.var_declaration.align = opts.instance.align = opts.enum_declaration.align =
        opts.modport.align = opts.port_declaration.align = true;
    opts.statement.align_adaptive = opts.var_declaration.align_adaptive = opts.instance.align_adaptive =
        opts.enum_declaration.align_adaptive = opts.modport.align_adaptive = opts.port_declaration.align_adaptive =
            false;
    opts.statement.lhs_min_width = 0;
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width =
        opts.var_declaration.section3_min_width = opts.var_declaration.section4_min_width = 0;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width =
        opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width =
            opts.port_declaration.section5_min_width = 0;
    opts.instance.instance_port_name_width = opts.instance.instance_port_between_paren_width = 0;
    opts.enum_declaration.enum_name_min_width = opts.enum_declaration.enum_value_min_width = 0;
    opts.modport.direction_min_width = opts.modport.signal_min_width = 0;
    const std::string input = "module m(\n"
                              "  input logic a ,\n"
                              "  (* k *) output logic bbbbbb,\n"
                              "  /* c */ output logic [3:0] cc,\n"
                              "  input my_t /* one\n"
                              "                       two */ dd [2],\n"
                              "  input logic ee\n"
                              ");\n"
                              "  sub u (\n"
                              "    .aa (x ),\n"
                              "    (* k *) .bbbb (yyyyyy),\n"
                              "    .c  (zz),\n"
                              "    .d  (e )\n"
                              "  );\n"
                              "  enum {\n"
                              "    AA = 1 ,\n"
                              "    /* c */ BBBBB = 200,\n"
                              "    CC = 33\n"
                              "  } e;\n"
                              "  initial begin\n"
                              "    l1: a = 1;\n"
                              "    (* k *) long_name = 3;\n"
                              "    dd    = 4;\n"
                              "  end\n"
                              "endmodule\n"
                              "interface i;\n"
                              "  modport p (\n"
                              "    input a ,\n"
                              "    /* c */ output bbbbbb,\n"
                              "    input cc\n"
                              "  );\n"
                              "endinterface\n";
    CHECK(format_stable(input, opts) == input);
    // Where every row has some, the columns start after the shortest.
    const std::string all = "module m;\n"
                            "  (* k *) logic       a       ;\n"
                            "  (* k *) logic [3:0] bb      ;\n"
                            "  (* kk *) my_t       cc = 100;\n"
                            "  initial begin\n"
                            "    (* k *) a         = 1;\n"
                            "    (* k *) long_name = 3;\n"
                            "  end\n"
                            "endmodule\n";
    CHECK(format_stable(all, opts) == all);
    // After a label it is no part of the statement either.
    const std::string label = "module m;\n"
                              "  initial begin\n"
                              "    long_name = 1;\n"
                              "    l1: c     = 2;\n"
                              "    l2: (* k *) c = 2;\n"
                              "    l2: (* keep_this_one *) d = 3;\n"
                              "  end\n"
                              "endmodule\n";
    CHECK(format_stable(label, opts) == label);
    const std::string wide = "module m;\n"
                             "  initial begin\n"
                             "    l1: /* c */ long_name = 1;\n"
                             "    zz    = 2;\n"
                             "    l1: a = 3;\n"
                             "  end\n"
                             "endmodule\n";
    CHECK(format_stable(wide, opts) == wide);
    // Where every line has one the lines share a column, after a label too.
    const std::string decoder = "module m;\n"
                                "  always_comb\n"
                                "    case (op)\n"
                                "      4'h0: /* NOP */ y     = 1;\n"
                                "      4'h1: /* ADD */ carry = 2;\n"
                                "      4'h2: /* SUB */ zz    = 3;\n"
                                "    endcase\n"
                                "endmodule\n";
    CHECK(format_stable(decoder, opts) == decoder);
}

TEST_CASE("align by item: columns after attributes count from the indent", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.var_declaration.align = opts.instance.align = true;
    opts.var_declaration.align_adaptive = opts.instance.align_adaptive = false;
    opts.var_declaration.section1_min_width = 12;
    opts.var_declaration.section2_min_width = 8;
    opts.var_declaration.section3_min_width = 8;
    opts.var_declaration.section4_min_width = 0;
    opts.instance.instance_port_name_width = opts.instance.instance_port_between_paren_width = 0;
    // The minimums already leave the room the attribute takes.
    const std::string minimums = "module m;\n"
                                 "  logic               a       ;\n"
                                 "  assign x = 1;\n"
                                 "  (* k *) logic       a       ;\n"
                                 "  (* k *) logic       bb      ;\n"
                                 "endmodule\n";
    CHECK(format_stable(minimums, opts) == minimums);
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width =
        opts.var_declaration.section3_min_width = 0;
    opts.tab_align = true;
    opts.indent_size = 4;
    const std::string grid = "module m;\n"
                             "    (* keep *) logic            a           ;\n"
                             "    (* keep *) logic    [3:0]   bbbbbb      ;\n"
                             "    (* keep *) my_ty_t          c       = 1 ;\n"
                             "    sub u (\n"
                             "        (* keep *) .a   (x  ),\n"
                             "        (* keep *) .bbb (yyy)\n"
                             "    );\n"
                             "endmodule\n";
    CHECK(format_stable(grid, opts) == grid);
}

TEST_CASE("align by item: a connection after a macro that ends with its own comma is aligned", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 0;
    opts.instance.instance_port_between_paren_width = 0;
    opts.instance.align_adaptive = false;
    const std::string input = "module m;\n"
                              "  sub u (\n"
                              "    .aaaa (a),\n"
                              "    `PORTS\n"
                              "`ifdef X\n"
                              "    .b    (y),\n"
                              "`endif\n"
                              "    .ccc  (d)\n"
                              "  );\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: a connection with no comma before it is aligned", "[formatter][regression][align]") {
    // The two chains exclude each other, which the list's text cannot say.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 10;
    opts.instance.instance_port_between_paren_width = 4;
    const std::string input = "module m;\n"
                              "  sub u (\n"
                              "`ifdef FPGA\n"
                              "    .clk\n"
                              "`endif\n"
                              "`ifdef ASIC\n"
                              "    .clkb     (c   )\n"
                              "`endif\n"
                              "  );\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align: declarations after an unclosed call keep their columns", "[formatter][regression][align]") {
    // While `f(x, y);` is being typed: the initializer without its `)` runs
    // on, and must not take the columns of the lines below it.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width =
        opts.var_declaration.section3_min_width = opts.var_declaration.section4_min_width = 0;
    const std::string out = format_stable("module m;\n"
                                          "  int h = f(x, // z\n"
                                          "  initial begin\n"
                                          "    int a;\n"
                                          "    longint bbb = 1;\n"
                                          "  end\n"
                                          "endmodule\n",
                                          opts);
    INFO("formatted:\n" << out);
    CHECK(out.find("    int     a      ;\n    longint bbb = 1;\n") != std::string::npos);
}

TEST_CASE("align by item: a connection whose `.` stands above its name gives way", "[formatter][regression][align]") {
    // The line past the limit is the name's, not the `.`'s.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 40;
    opts.instance.align = true;
    opts.instance.instance_port_name_width = 0;
    opts.instance.instance_port_between_paren_width = 0;
    opts.instance.align_adaptive = false;
    const std::string input = "module m;\n"
                              "  sub u (\n"
                              "    .// first\n"
                              "        aaaaaaaaaa(bbbbbbbbbbbbbbbbbb),\n"
                              "    .c (ddddddddddddddddddddddd)\n"
                              "  );\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

TEST_CASE("align by item: of a comment over lines inside a header port's type the last line counts",
          "[formatter][regression][align]") {
    // The port has no direction, so its type is what stands before the name.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    const std::string input = "module m (\ninput c,\n/* c */ my_t /* a\n    last line */ bb [2]\n);\nendmodule\n";
    opts.port_declaration.align_adaptive = false;
    CHECK(format_stable(input, opts) ==
          "module m(\n  input c,\n  /* c */ my_t /* a\n    last line */ bb [2]\n);\nendmodule\n");
    opts.port_declaration.align_adaptive = true;
    CHECK(format_stable(input, opts) ==
          "module m(\n  input c,\n  /* c */ my_t /* a\n    last line */ bb [2]\n);\nendmodule\n");
}

TEST_CASE("align by item: a format-off region inside an element is lines of its own", "[formatter][regression][align]") {
    const std::string region = "// verilog_format: off\n// verilog_format: on\n";
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 8;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    // The port's row ends at the region: its type has no width there, and widens
    // no column.
    CHECK(format_stable("module m (\ninput clk,\noutput my_long_t\n" + region + "x,\ninput b\n);\nendmodule\n", opts) ==
          "module m(\n"
          "  input   clk,\n"
          "  output  my_long_t\n" + region +
          "  x,\n"
          "  input   b\n"
          ");\nendmodule\n");
    // Neither has a connection with one: its `)` is on another line.
    opts.instance.align = true;
    opts.instance.align_adaptive = false;
    opts.instance.instance_port_name_width = 0;
    CHECK(format_stable("module m;\nsub u (\n.a(bbbbbb),\n.cc(\n" + region + "f),\n.g(h)\n);\nendmodule\n", opts) ==
          "module m;\n"
          "  sub u (\n"
          "    .a  (bbbbbb),\n"
          "    .cc (\n" + region +
          "  f),\n"
          "    .g  (h     )\n"
          "  );\nendmodule\n");
}

TEST_CASE("align by item: the comment after a header port without a comma is that port's",
          "[formatter][regression][align]") {
    // `a` ends at a directive, `b` at the `)`; `b` spans lines and has no `,` column.
    for (bool adaptive : {false, true}) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.port_declaration.align = true;
        opts.port_declaration.align_adaptive = adaptive;
        opts.port_declaration.section1_min_width = 0;
        opts.port_declaration.section2_min_width = 0;
        opts.port_declaration.section3_min_width = 0;
        opts.port_declaration.section4_min_width = 0;
        opts.port_declaration.section5_min_width = 20;
        CHECK(format_stable("module m (\ninput a // first\n`ifdef X\n, input struct packed {\nlogic x;\n} b // last\n"
                            "`endif\n);\nendmodule\n",
                            opts) ==
              "module m(\n"
              "  input a" + std::string(adaptive ? 15 : 22, ' ') + "// first\n"
              "`ifdef X\n"
              "  , input struct packed {\n"
              "    logic x;\n"
              "  } b // last\n"
              "`endif\n"
              ");\nendmodule\n");
    }
}

TEST_CASE("align by item: an enum value that goes on past its `=` line has no width",
          "[formatter][regression][align]") {
    const std::string region = "// verilog_format: off\n// verilog_format: on\n";
    for (bool adaptive : {false, true}) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = 1;
        opts.enum_declaration.align = true;
        opts.enum_declaration.align_adaptive = adaptive;
        opts.enum_declaration.enum_name_min_width = 0;
        opts.enum_declaration.enum_value_min_width = 0;
        const std::string a = adaptive ? "    A = 1234567,\n" : "    A  = 1234567,\n";
        // Its `,` is on another line than its `=`.
        CHECK(format_stable("module m;\ntypedef enum {\nA = 1234567,\nBB =\n" + region + "1,\nC\n} e_t;\nendmodule\n",
                            opts) ==
              "module m;\n  typedef enum {\n" + a + "    BB =\n" + region +
                  "  1,\n    C\n  } e_t;\nendmodule\n");
        // The comment stands before the value, not after the member.
        const std::string gap(adaptive ? 0 : 11, ' ');
        CHECK(format_stable("module m;\ntypedef enum {\nA = 1234567,\nBB = // c\n`ifdef X\n8,\n`else\n1,\n`endif\n"
                            "C\n} e_t;\nendmodule\n",
                            opts) ==
              "module m;\n  typedef enum {\n" + a + "    BB = // c\n`ifdef X\n    8" + gap + ",\n`else\n    1" +
                  gap + ",\n`endif\n    C\n  } e_t;\nendmodule\n");
    }
}

TEST_CASE("align by item: a comma before a format-off region is not on the connection's row",
          "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.instance.align = true;
    opts.instance.align_adaptive = false;
    opts.instance.instance_port_name_width = 0;
    CHECK(format_stable("module m;\nsub u (\n.a(b)\n`ifdef X\n,\n// verilog_format: off\n// verilog_format: on\n"
                        ".long_name(c)\n`endif\n);\nendmodule\n",
                        opts) ==
          "module m;\n"
          "  sub u (\n"
          "    .a         (b)\n"
          "`ifdef X\n"
          "    ,\n"
          "// verilog_format: off\n"
          "// verilog_format: on\n"
          "    .long_name (c)\n"
          "`endif\n"
          "  );\nendmodule\n");
}

TEST_CASE("align by item: a type ending in a comment over lines is measured from its port's indent",
          "[formatter][regression][align]") {
    // After a macro line the name's own indent is another than its port's.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    CHECK(format_stable("module m (\n`PORTS\ninterface /* one\n   two */ z [2]\n);\nendmodule\n", opts) ==
          "module m(\n"
          "  `PORTS\n"
          "  interface /* one\n"
          "   two */ z [2]\n"
          ");\nendmodule\n");
}

TEST_CASE("align by item: the widest port of the whole group gives way", "[formatter][regression][align]") {
    // What stands between the ports and ends no group: a comment line, a port
    // that spans lines.  The short ports after it leave no group.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 50;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 1;
    CHECK(format_stable("module m (\ninput logic aaaa,\n// own\ninput some_long_type_t b,\n"
                        "input logic [7:0] a_long_name_of_a_port,\n// own\ninput logic cc,\ninput logic dd\n);\nendmodule\n",
                        opts) ==
          "module m(\n"
          "  input logic            aaaa ,\n"
          "  // own\n"
          "  input some_long_type_t b    ,\n"
          "  input logic [7:0] a_long_name_of_a_port,\n"
          "  // own\n"
          "  input logic cc ,\n"
          "  input logic dd\n"
          ");\nendmodule\n");
    CHECK(format_stable("module m (\ninput some_long_type_t b,\ninput logic [7:0] a_long_name_of_a_port,\n"
                        "input struct packed {\nlogic x;\n} s,\ninput logic cc,\ninput logic dd\n);\nendmodule\n",
                        opts) ==
          "module m(\n"
          "  input some_long_type_t b ,\n"
          "  input logic [7:0] a_long_name_of_a_port,\n"
          "  input struct packed {\n"
          "    logic x;\n"
          "  } s,\n"
          "  input logic cc ,\n"
          "  input logic dd\n"
          ");\nendmodule\n");
}

TEST_CASE("align by item: a comma that starts a line holds up no port", "[formatter][regression][align]") {
    // The last line is too long, and its `,` is the port's above.  It has no
    // column there, or the ports of that group waited for it to give way.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 50;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 1;
    CHECK(format_stable("module m (\ninput some_long_type_t b,\ninput logic [7:0] a_long_name_of_a_port,\ninput logic cc // c\n"
                        ", input logic [7:0] another_and_much_longer_name_of_a_port\n);\nendmodule\n",
                        opts) ==
          "module m(\n"
          "  input some_long_type_t b ,\n"
          "  input logic [7:0] a_long_name_of_a_port,\n"
          "  input logic cc // c\n"
          "  , input logic [7:0] another_and_much_longer_name_of_a_port\n"
          ");\nendmodule\n");
}

TEST_CASE("align by item: a connection whose `(` stands on a line of its own gives way",
          "[formatter][regression][align]") {
    // The `)` is on the line that is too long, the name on the line above.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 40;
    opts.instance.align = true;
    opts.instance.align_adaptive = false;
    opts.instance.instance_port_name_width = 0;
    CHECK(format_stable("module m;\nsub u (\n.a(bb),\n.name // c\n(a_value_that_is_wide[7:0]),\n"
                        ".a_long_name_of_a_port(c),\n.d(e)\n);\nendmodule\n",
                        opts) ==
          "module m;\n"
          "  sub u (\n"
          "    .a (bb),\n"
          "    .name // c\n"
          "        (a_value_that_is_wide[7:0]),\n"
          "    .a_long_name_of_a_port (c),\n"
          "    .d                     (e)\n"
          "  );\nendmodule\n");
}

TEST_CASE("align by item: a long declaration list gives way line by line", "[formatter][regression][align]") {
    // Forty declarations leave the group one after the other; the short ones
    // stay in line with each other.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 60;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 0;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;
    std::string source = "module m;\n";
    for (int i = 0; i < 40; ++i)
        source += "t" + std::string(40 - i, 'x') + " s" + std::string(10 + i, 'y') + ";\n";
    source += "a_t a;\nbbbb_t bbb;\n";
    const std::string out = format_stable(source + "endmodule\n", opts);
    CHECK(out.find("\n  a_t    a " + std::string(47, ' ') + " ;\n  bbbb_t bbb") != std::string::npos);
}

TEST_CASE("align by item: a line that hangs under an aligned one counts for it", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 40;
    opts.statement.align = true;
    opts.statement.align_adaptive = false;
    opts.statement.lhs_min_width = 0;
    const std::string out = format_stable("module m;\ninitial begin\na_target_of_width = 1;\n"
                                          "b = f(aaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbb);\nend\nendmodule\n",
                                          opts);
    size_t from = 0;
    for (size_t nl; (nl = out.find('\n', from)) != std::string::npos; from = nl + 1)
        CHECK(nl - from <= 40);
}

TEST_CASE("align by item: a comment over lines does not cost its line the columns", "[formatter][regression][align]") {
    // The line the comment ends on is measured from its own start.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 36;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 0;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;
    CHECK(format_stable("module m;\nlogic z /* o\n     two words */;\npkg::a_long_type_t b;\n"
                        "logic a_name_that_is_long;\nendmodule\n",
                        opts) ==
          "module m;\n"
          "  logic              z /* o\n"
          "     two words */     ;\n"
          "  pkg::a_long_type_t b;\n"
          "  logic a_name_that_is_long;\n"
          "endmodule\n");
}

TEST_CASE("align by item: a header port's index in a default or an expression keeps to its name",
          "[formatter][regression][align]") {
    // The port's `[` columns are its own dimensions': no other `[` on the line
    // takes one.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    opts.port_declaration.align_adaptive = true;
    const std::string out = format_stable("module m(input int d = P[3] + f( // one\n1), input int bbbb);\nendmodule\n", opts);
    CHECK(out.find("  input int d = P[3] + f( // one\n") != std::string::npos);
}

TEST_CASE("align by item: a header port that spans lines shares its first line's columns",
          "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.port_declaration.align = true;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    // The dimension of `a` goes on past the line and widens nothing; its name
    // has no column.  The value of `p` does, its name and dimension have one.
    CHECK(format_stable("module m (\ninput logic [3:0] c,\noutput my_type_t [ // msb\n1:0] a,\n"
                        "input int p [2] = '{ // both\n1, 2},\noutput logic d\n);\nendmodule\n",
                        opts) ==
          "module m(\n"
          "  input  logic     [3:0] c ,\n"
          "  output my_type_t [// msb\n"
          "      1:0] a,\n"
          "  input  int             p [2] = '{// both\n"
          "    1,\n"
          "    2\n"
          "  },\n"
          "  output logic           d\n"
          ");\nendmodule\n");
}

TEST_CASE("align by item: the assignments of a loop's body align as in any block", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.statement.align = true;
    opts.statement.align_adaptive = false;
    opts.statement.lhs_min_width = 0;
    for (const std::string loop : {"for (int i = 0; i < 4; i++)", "foreach (q[i])", "while (busy)", "repeat (4)", "forever"}) {
        CAPTURE(loop);
        const std::string text = "module m;\n  initial begin\n    " + loop +
                                 " begin\n"
                                 "      a[i]    = 1;\n"
                                 "      data[i] = 2;\n"
                                 "      if (c) begin\n"
                                 "        x    <= 1;\n"
                                 "        long <= 2;\n"
                                 "      end\n"
                                 "    end\n  end\nendmodule\n";
        CHECK(format_stable(text, opts) == text);
    }
    const std::string generate = "module m;\n  for (genvar i = 0; i < 4; i++) begin: g\n"
                                 "    assign a[i]    = 1;\n"
                                 "    assign data[i] = 2;\n"
                                 "  end\nendmodule\n";
    CHECK(format_stable(generate, opts) == generate);
}

TEST_CASE("align by item: a table whose brace opens in a conditional branch has no columns", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    // Both first lines alike, as without the directives.
    const std::string text = "module m;\n"
                             "`ifdef X\n"
                             "  reg_t csr [] = {\n"
                             "`else\n"
                             "  const reg_t csr [] = {\n"
                             "`endif\n"
                             "    A,\n"
                             "    B\n"
                             "  };\n"
                             "endmodule\n";
    CHECK(format_stable(text, opts) == text);
}

TEST_CASE("align by item: what ends a group of statements, declarations and ports", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.statement.align = opts.var_declaration.align = opts.port_declaration.align = true;
    opts.statement.lhs_min_width = 0;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = 0;
    opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = 0;
    opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    opts.var_declaration.section1_min_width = 0;
    opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;
    // A comment line and a directive end statements.
    const std::string statements = "module m;\n"
                                   "  assign a  = 1;\n"
                                   "  assign bb = 2;\n"
                                   "  // own\n"
                                   "  assign cccc = 3;\n"
                                   "`ifdef X\n"
                                   "  assign dddddd = 4;\n"
                                   "`else\n"
                                   "  assign e = 5;\n"
                                   "`endif\n"
                                   "endmodule\n";
    CHECK(format_stable(statements, opts) == statements);
    // Neither ends declarations.
    const std::string declarations = "module m;\n"
                                     "  logic          a       ;\n"
                                     "  // own\n"
                                     "  int            bb   = 1;\n"
                                     "`ifdef X\n"
                                     "  my_long_type_t cccc    ;\n"
                                     "`else\n"
                                     "  bit            d       ;\n"
                                     "`endif\n"
                                     "  logic          e       ;\n"
                                     "endmodule\n";
    CHECK(format_stable(declarations, opts) == declarations);
    // Nor ports, in a header or in a body.
    const std::string header = "module m(\n"
                               "  input  a  ,\n"
                               "  // own\n"
                               "  output bb ,\n"
                               "`ifdef X\n"
                               "  input  ccc,\n"
                               "`endif\n"
                               "  input  d\n"
                               ");\nendmodule\n";
    CHECK(format_stable(header, opts) == header);
    const std::string body = "task t;\n"
                             "  input  a  ;\n"
                             "  // own\n"
                             "  output bb ;\n"
                             "`ifdef X\n"
                             "  input  ccc;\n"
                             "`endif\n"
                             "  input  d  ;\n"
                             "endtask\n";
    CHECK(format_stable(body, opts) == body);
}

TEST_CASE("align by item: a format-off region and a broken row's later lines end a group",
          "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.statement.align = opts.var_declaration.align = opts.port_declaration.align = true;
    opts.statement.lhs_min_width = 0;
    opts.port_declaration.align_adaptive = false;
    opts.port_declaration.section1_min_width = opts.port_declaration.section2_min_width = 0;
    opts.port_declaration.section3_min_width = opts.port_declaration.section4_min_width = 0;
    opts.port_declaration.section5_min_width = 0;
    opts.var_declaration.section1_min_width = opts.var_declaration.section2_min_width = 0;
    opts.var_declaration.section3_min_width = opts.var_declaration.section4_min_width = 0;
    // The region counts as a comment line, whatever is in it, and a `define
    // over several lines as the directive line it is: statements end there.
    const std::string region = "// verilog_format: off\nq   =    r;\n// verilog_format: on\n";
    const std::string define = "`define M(x) \\\n    x = 1;\n";
    for (const std::string& between : {region, define}) {
        CAPTURE(between);
        const std::string statements = "module m;\n  assign a  = 1;\n  assign bb = 2;\n" + between +
                                       "  assign cccc = 3;\n  assign d    = 4;\nendmodule\n";
        CHECK(format_stable(statements, opts) == statements);
        const std::string declarations = "module m;\n  logic a     ;\n" + between + "  int   bb = 1;\nendmodule\n";
        CHECK(format_stable(declarations, opts) == declarations);
        const std::string ports = "task t;\n  input  a ;\n" + between + "  output bb;\nendtask\n";
        CHECK(format_stable(ports, opts) == ports);
    }
    // The rows on either side of a broken one's later lines are no neighbours,
    // whatever starts those lines.
    for (const std::string later : {"              x;\n", "              // own\n              x;\n"}) {
        CAPTURE(later);
        const std::string op = later.find("//") == std::string::npos ? "f(a, b) + // why\n" : "f(a, b) +\n";
        const std::string broken = "module m;\n  logic a   ;\n  int   bbb = " + op + later +
                                   "  my_t dddddd    ;\n  int  e      = 1;\nendmodule\n";
        CHECK(format_stable(broken, opts) == broken);
    }
    // A comment over several lines breaks no row.
    const std::string comment = "module m;\n  logic a    = 1; /* a\n  b */\n  my_t  bbbb    ;\nendmodule\n";
    CHECK(format_stable(comment, opts) == comment);
}

TEST_CASE("align by item: lines that fit in no group leave before the widest one", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.column_limit = 30;
    opts.var_declaration.align = true;
    opts.var_declaration.align_adaptive = false;
    opts.var_declaration.section1_min_width = 16;
    opts.var_declaration.section2_min_width = opts.var_declaration.section3_min_width = 0;
    opts.var_declaration.section4_min_width = 0;
    // `a_longer_name` does not fit behind a type 16 wide.  While it stayed it
    // held the `;` so far right that the widest line left as well.
    const std::string expected = "module m;\n"
                                 "  logic a_longer_name;\n"
                                 "  bus_t              a;\n"
                                 "  much_longer_type_t a;\n"
                                 "endmodule\n";
    CHECK(format_stable("module m;\nlogic a_longer_name;\nbus_t a;\nmuch_longer_type_t a;\nendmodule\n", opts) ==
          expected);
}

TEST_CASE("align by item: the blank that ends an escaped name counts in every enum", "[formatter][regression][align]") {
    // It is the blank before what comes next, `=` or `,`, whether a member of
    // the enum has a value or not.
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.enum_declaration.align = true;
    opts.enum_declaration.align_adaptive = false;
    opts.enum_declaration.enum_name_min_width = 0;
    opts.enum_declaration.enum_value_min_width = 0;
    const std::string input = "module m;\n"
                              "  enum {\n"
                              "    \\escaped ,\n"
                              "    bb       ,\n"
                              "    c\n"
                              "  } e;\n"
                              "  enum {\n"
                              "    \\escaped       ,\n"
                              "    bb       = 1   ,\n"
                              "    ccc      = \\zz ,\n"
                              "    d\n"
                              "  } f;\n"
                              "endmodule\n";
    CHECK(format_stable(input, opts) == input);
}

// A macro on a line of its own is an element without a comma: the one after it
// starts at the elements' indent, whether the macro is the list's first element
// or a comment stands between the two.
TEST_CASE("formatter: the element after a macro line stands with the others", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    for (const char* text : {
             "module m(\n"
             "  `M(1)\n"
             "  input logic a,\n"
             "  `PORTS // t\n"
             "  // own\n"
             "  output logic bb, cc,\n"
             "  input d\n"
             ");\n"
             "  sub #(\n"
             "    `P\n"
             "    .W(1),\n"
             "    .D(2)\n"
             "  ) u(\n"
             "    `M(1)\n"
             "    .a(b),\n"
             "    .c(d)\n"
             "  );\n"
             "  typedef enum {\n"
             "    `E(1)\n"
             "    A = 1,\n"
             "    `MEMBERS(1, 2) // t\n"
             "    // own\n"
             "    D[2] = 4,\n"
             "    `E\n"
             "    /* c */\n"
             "    F\n"
             "  } e;\n"
             "endmodule\n",
             // The macro line breaks its list, one element per line.
             "function void f(\n"
             "  `F\n"
             "  int a,\n"
             "  int b\n"
             ");\n"
             "endfunction\n"
             "module m;\n"
             "  sub #(\n"
             "    `P\n"
             "    .X(1)\n"
             "  ) u(\n"
             "    .a(a)\n"
             "  );\n"
             "endmodule\n",
             // A gate's terminals are operands.
             "module m;\n"
             "  and #(3) (\n"
             "           `P(1)\n"
             "           x,\n"
             "           y\n"
             "         );\n"
             "endmodule\n",
             // An operand of an expression's list goes on after its macro.
             "module m;\n"
             "  assign x = {`A\n"
             "              b,\n"
             "              c};\n"
             "endmodule\n",
         }) {
        CHECK(format_source(text, opts) == text);
    }
    // It has no columns itself, and the element after it does.
    opts.modport.align = true;
    const std::string modport = "interface i;\n"
                                "  modport m (\n"
                                "    input  a ,\n"
                                "    `LONG_MACRO(xxxxxxxxxxx)\n"
                                "    output bb,\n"
                                "    input  c\n"
                                "  );\n"
                                "endinterface\n";
    CHECK(format_source(modport, opts) == modport);
    // One of non-ANSI ports keeps its line.
    opts.module.non_ansi_port_per_line_enabled = true;
    opts.module.non_ansi_port_per_line = 3;
    const std::string ports = "module m(\n"
                              "  a, b,\n"
                              "  `M\n"
                              "  c, d, e,\n"
                              "  f\n"
                              ");\n"
                              "endmodule\n";
    CHECK(format_source(ports, opts) == ports);
}

// `/* c */ .b(x)` on a line of its own describes `.b`, in a connection list
// as in every other; one between two connections on one line stays with the
// comma before it.
TEST_CASE("formatter: a comment that begins a connection's line stays with it", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    const std::string expected = "module m;\n"
                                 "  sub u(\n"
                                 "    .long_name(yy),\n"
                                 "    /* out */ /* two */ .bb(zzz),\n"
                                 "    .c(c), /* in */\n"
                                 "    .d(d)\n"
                                 "  );\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
    CHECK(format_source("module m;\nsub u(.long_name(yy),\n/* out */ /* two */ .bb(zzz), .c(c), /* in */ .d(d));\nendmodule\n",
                        opts) == expected);
}

// The element after a comment line stands with the others, a pattern's key too.
TEST_CASE("formatter: a pattern's element below a comment line keeps its column", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "module m;\n"
                                 "  assign x = '{b: 1,\n"
                                 "               // own\n"
                                 "               a: 3,\n"
                                 "               /* own */\n"
                                 "               /* x */ d: 5};\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

// A format-off region between a comment and the code after it: the comment
// has no code on its line.
TEST_CASE("formatter: a comment line above a format-off region keeps its line", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    const std::string input = "module mm(input a,\n"
                              "/* own */\n"
                              "// verilog_format: off\n"
                              "// verilog_format: on\n"
                              "\n"
                              "output b);\n"
                              "endmodule\n";
    const std::string once = format_source(input, opts);
    CHECK(once.find("  input a,\n  /* own */\n// verilog_format: off\n") != std::string::npos);
    CHECK(format_source(once, opts) == once);
}

// `@(e) ++i;` -- a timing control's `)` or name is no operand of the operator
// after it.
TEST_CASE("formatter: an operator after a timing control is a prefix", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    @(e) ++i;\n"
                                 "    #5 --i;\n"
                                 "    #`D ++i;\n"
                                 "    x = f(a) & b;\n"
                                 "    i++;\n"
                                 "  end\n"
                                 "  assert property (@(posedge clk) |gnt);\n"
                                 "  assert property (@(posedge clk) a ##1 &b ##[1:2] ~|c);\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

// What follows a `}` in the middle of its statement stays on its line.
TEST_CASE("formatter: a statement goes on past an inline constraint and a dist list", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    ok = r.randomize() with {\n"
                                 "      a < 1;\n"
                                 "    } && y;\n"
                                 "    if (c)\n"
                                 "      ok = r.randomize() with {\n"
                                 "        a < 1;\n"
                                 "      } ? 1 : 0;\n"
                                 "    else\n"
                                 "      ok = r.randomize() with {\n"
                                 "        a < 1;\n"
                                 "      } && s.randomize() with {\n"
                                 "        b < 1;\n"
                                 "      };\n"
                                 "    if (c)\n"
                                 "      ok = x ? r.randomize() with {\n"
                                 "        b < 1;\n"
                                 "      } : 0;\n"
                                 "    else\n"
                                 "      ok = 1;\n"
                                 "    x = 1;\n"
                                 "  end\n"
                                 "  assert property (@(posedge clk) a dist {\n"
                                 "    1 := 2\n"
                                 "  } |-> b);\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

// Every dimension of an instance's name belongs to it, and an inline comment
// before a connection keeps its space.
TEST_CASE("formatter: instance arrays of several dimensions and a comment before a parameter",
          "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "module m;\n"
                                 "  sub u[3:0][1:0](\n"
                                 "    .a(b),\n"
                                 "    .c(d)\n"
                                 "  );\n"
                                 "  sub #( /* a */ .W(1)) u2(\n"
                                 "    .a(b)\n"
                                 "  );\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

// The `{` after an operator is part of the sampled expression.
TEST_CASE("formatter: a coverpoint's expression may negate a concatenation", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "class c;\n"
                                 "  covergroup g;\n"
                                 "    cp: coverpoint ~{a, `B} {\n"
                                 "      bins x = {1};\n"
                                 "    }\n"
                                 "  endgroup\n"
                                 "endclass\n";
    CHECK(format_source(expected, opts) == expected);
}

// `input a, bb,` -- the names of one modport element are one field: the `,`
// after the last of them stands in the group's column.
TEST_CASE("formatter: a modport line of several names has the group's comma column", "[formatter][regression][align]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.modport.align = true;
    opts.modport.direction_min_width = 0;
    opts.modport.signal_min_width = 0;
    const std::string expected = "interface i;\n"
                                 "  modport m (\n"
                                 "    input  a, bb ,\n"
                                 "    output c     ,\n"
                                 "    inout  dddddd,\n"
                                 "    input  e\n"
                                 "  );\n"
                                 "endinterface\n";
    CHECK(format_source(expected, opts) == expected);
}

// An operator that starts a statement, a member or a property has no left
// operand, whatever closes before it.
TEST_CASE("formatter: an operator after a header is a prefix", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    if (a)\n"
                                 "      ++i;\n"
                                 "    for (;;)\n"
                                 "      --i;\n"
                                 "    wait(a) ++i;\n"
                                 "    assert (a) ++i;\n"
                                 "    x = (a) - 1;\n"
                                 "    x = q.sum() with (item) - 1;\n"
                                 "    x = {a} & z;\n"
                                 "  end\n"
                                 "  assert property (@(posedge clk) disable iff (r) |gnt);\n"
                                 "  assert property (@(posedge clk) if (r) &gnt else |gnt);\n"
                                 "  assert property (@(posedge clk) accept_on (r) |gnt);\n"
                                 "  assert property (@(posedge clk iff (a) & b) a iff (b) | c);\n"
                                 "endmodule\n"
                                 "class c;\n"
                                 "  constraint k {\n"
                                 "    foreach (a[i]) {\n"
                                 "      a[i] > 1;\n"
                                 "    }\n"
                                 "    &x == 1;\n"
                                 "    if (a)\n"
                                 "      -x < 1;\n"
                                 "  }\n"
                                 "endclass\n";
    CHECK(format_source(expected, opts) == expected);
}

// The label of `l1: /* a` / `b */ y = 1;` is not on the target's line.
TEST_CASE("formatter: a comment over lines after a label keeps the column", "[formatter][regression]") {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.statement.align = true;
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    l1: /* a\n"
                                 "b */ yy = 1;\n"
                                 "    long_label: /* a\n"
                                 "b */ y  = 1;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

namespace {
FormatOptions two_space_options() {
    FormatOptions opts;
    opts.indent_size = 2;
    opts.default_indent_level_inside_outmost_block = 1;
    return opts;
}
} // namespace

// The blank after an escaped macro name ends it: `` `\a+b(c) `` is another name.
TEST_CASE("formatter: an escaped macro name keeps the blank after it", "[formatter][regression]") {
    const std::string expected = "module m;\n"
                                 "  assign x = `\\a+b (a);\n"
                                 "  assign y = `\\a+b ;\n"
                                 "endmodule\n";
    CHECK(format_source(expected, two_space_options()) == expected);
}

TEST_CASE("formatter: an operator after a selected event, an attribute or a macro is a prefix",
          "[formatter][regression]") {
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    @a.b[3].c[2] ++i;\n"
                                 "    #x[3] ++i;\n"
                                 "    wait_order (a, b) ++i;\n"
                                 "    (* full *) ++i;\n"
                                 "    @(e) (* k *) ++i;\n"
                                 "    `M ++i;\n"
                                 "    `M(1) ++i;\n"
                                 "    `CNT++;\n"
                                 "    x = a (* k *) + b;\n"
                                 "    x = a + (* k = -1 *) -b;\n"
                                 "    x = b[3] - c;\n"
                                 "  end\n"
                                 "  assert property (@clk[1] |b);\n"
                                 "endmodule\n";
    CHECK(format_source(expected, two_space_options()) == expected);
}

// `with { ... }` is an operand inside a production's block, too.
TEST_CASE("formatter: a statement goes on after an inline constraint in a production", "[formatter][regression]") {
    const std::string expected = "module m;\n"
                                 "  initial\n"
                                 "    randsequence (main)\n"
                                 "      main: {\n"
                                 "        ok = r.randomize() with {\n"
                                 "          a < 1;\n"
                                 "        } ? 1 : 0;\n"
                                 "        ok = r.randomize() with {\n"
                                 "          a < 1;\n"
                                 "        };\n"
                                 "        z = 1;\n"
                                 "      };\n"
                                 "    endsequence\n"
                                 "endmodule\n";
    CHECK(format_source(expected, two_space_options()) == expected);
}

// No `;` inside says so: what follows the `}` does.
TEST_CASE("formatter: an implied set of macros alone is a block", "[formatter][regression]") {
    const std::string expected = "class c;\n"
                                 "  constraint k {\n"
                                 "    a -> {\n"
                                 "      `W\n"
                                 "    }\n"
                                 "    b < 3;\n"
                                 "    a -> {b, c};\n"
                                 "    a -> {`W} < 3;\n"
                                 "    a -> {\n"
                                 "      `W\n"
                                 "    }\n"
                                 "  }\n"
                                 "endclass\n";
    CHECK(format_source(expected, two_space_options()) == expected);
}

// The later line of a declaration is no statement of its own.
TEST_CASE("formatter: a declaration's later line has no statement column", "[formatter][regression]") {
    FormatOptions opts = two_space_options();
    opts.statement.align = true;
    opts.statement.lhs_min_width = 24;
    const std::string expected = "module m;\n"
                                 "  wire foo = aaa, // c\n"
                                 "      b = 3;\n"
                                 "  int a // c\n"
                                 "      , bbb = 2;\n"
                                 "  always_comb begin\n"
                                 "    x                        = 1;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
}

// Nor is the later line of a list of assignments, in front of or after its `,`.
TEST_CASE("formatter: a later assignment of a list has no statement column", "[formatter][regression]") {
    FormatOptions opts = two_space_options();
    opts.statement.align = true;
    const std::string expected = "module m;\n"
                                 "  defparam u.a = 1, // c\n"
                                 "      u.bbbbbb = 2;\n"
                                 "  defparam u.a = 1 // c\n"
                                 "      , u.bbbbbb = 2;\n"
                                 "  assign a = 1, // c\n"
                                 "         bbbbbb = 2;\n"
                                 "  specify\n"
                                 "    specparam a = 1, // c\n"
                                 "        bbbbbb = 2;\n"
                                 "  endspecify\n"
                                 "  assign x        = 1;\n"
                                 "  assign yyyyyyyy = 1;\n"
                                 "endmodule\n";
    CHECK(format_source(expected, opts) == expected);
    // The `,` of a case item's labels is not the statement's.
    const std::string labels = "module m;\n"
                               "  always_comb\n"
                               "    case (a)\n"
                               "      A, // c\n"
                               "      B: x   = 1;\n"
                               "      C: yyy = 1;\n"
                               "      D, // c\n"
                               "      (b <= c): x = 1;\n"
                               "      (d <= e): y = 1;\n"
                               "      a <= 1: x   = 1;\n"
                               "      a <= 2: yyy = 1;\n"
                               "    endcase\n"
                               "endmodule\n";
    CHECK(format_source(labels, opts) == labels);
    opts.statement.lhs_min_width = 12;
    CHECK(format_source("module m;\n  defparam u.a = 1, // c\n      u.bbbbbb = 2;\nendmodule\n", opts) ==
          "module m;\n  defparam u.a = 1, // c\n      u.bbbbbb = 2;\nendmodule\n");
}

TEST_CASE("formatter: a prefix operator after several attributes or a scoped event", "[formatter][regression]") {
    const std::string expected = "module m;\n"
                                 "  initial begin\n"
                                 "    (* a *) (* b *) ++i;\n"
                                 "    x = a (* k *) (* l *) + b;\n"
                                 "    @p::e ++i;\n"
                                 "    @p::c::e[3].f ++i;\n"
                                 "    #p::D ++i;\n"
                                 "    x = p::e[3] - c;\n"
                                 "  end\n"
                                 "endmodule\n";
    CHECK(format_source(expected, two_space_options()) == expected);
}

// A timing control's name may start with `$unit::`, `$root.`, `local::`,
// `this.`, `super.` or a macro, and hold a `#(...)` before a `::`; all of it is
// the control's, and the statement starts after it.
TEST_CASE("a timing control reaches to the end of its event's name", "[formatter][regression]") {
    for (const std::string name :
         {"ev", "a.b", "pkg::ev", "$unit::ev", "$root.top.u[2].ev", "local::ev", "this.ev", "super.a[1].ev",
          "C #(3)::ev", "pkg::C #(int)::D #(4)::ev", "`EV", "`P::ev", "`TB.ev", "a.`B"}) {
        INFO(name);
        const std::string text = "module m;\n"
                                 "  always @" + name + " begin\n"
                                 "    x = 1;\n"
                                 "  end\n"
                                 "  always_ff @" + name + "\n"
                                 "    if (a)\n"
                                 "      b <= 1;\n"
                                 "    else\n"
                                 "      b <= 2;\n"
                                 "  initial begin\n"
                                 "    @" + name + " ++count;\n"
                                 "    @" + name + " @" + name + " --count;\n"
                                 "    @" + name + " -> e2;\n"
                                 "    @" + name + " #(3) x = 1;\n"
                                 "    x = repeat (3) @" + name + " -y;\n"
                                 "    #" + name + " ++count;\n"
                                 "  end\n"
                                 "  assert property (@" + name + " -a |-> b);\n"
                                 "endmodule\n";
        CHECK(format_source(text, FormatOptions{}) == text);
    }
    // Half a name is none, and nothing is lost of it.
    for (const std::string text : {"module m;\n  initial @this;\nendmodule\n", "module m;\n  initial @C #(3) x = 1;\nendmodule\n"})
        CHECK(format_source(format_source(text, FormatOptions{}), FormatOptions{}) ==
              format_source(text, FormatOptions{}));
}

// A block of macros has no `;` to say it is one.  Among constraints the block
// around it says so, however deep, and that one is decided first.
TEST_CASE("a constraint block inside an implied set is a block", "[formatter][regression]") {
    const auto constraint = [](const std::string& body) {
        return format_source("class c;\nconstraint k { " + body + " }\nendclass\n", two_space_options());
    };
    const auto lines = [](const std::string& body) {
        return "class c;\n  constraint k {\n" + body + "  }\nendclass\n";
    };
    for (const std::string header : {"y ->", "if (y)", "foreach (q[i])", "if (y) {\n        `V\n      }\n      else"}) {
        INFO(header);
        const std::string block = lines("    x -> {\n"
                                        "      " + header + " {\n"
                                        "        `W\n"
                                        "      }\n"
                                        "    }\n");
        CHECK(constraint("x -> { " + header + " {`W} }") == block);
        CHECK(format_source(block, two_space_options()) == block);
    }
    CHECK(constraint("x -> { if (y) { z -> {`W} } } b < 3;") == lines("    x -> {\n"
                                                                      "      if (y) {\n"
                                                                      "        z -> {\n"
                                                                      "          `W\n"
                                                                      "        }\n"
                                                                      "      }\n"
                                                                      "    }\n"
                                                                      "    b < 3;\n"));
    // A `;` after it, not before it, tells what the outer set is.
    CHECK(constraint("x -> { if (y) {`W} z; }") == lines("    x -> {\n"
                                                         "      if (y) {\n"
                                                         "        `W\n"
                                                         "      }\n"
                                                         "      z;\n"
                                                         "    }\n"));
    CHECK(constraint("x -> { if (y) {`W}; } `V") == lines("    x -> {\n"
                                                          "      if (y) {\n"
                                                          "        `W\n"
                                                          "      }\n"
                                                          "      ;\n"
                                                          "    }\n"
                                                          "    `V\n"));
    // Concatenations stay on their line, a list without a `;` too.
    const std::string expressions = lines("    x -> {\n"
                                          "      y -> {b, c};\n"
                                          "      y -> {`A, `B};\n"
                                          "      y -> {`W} == 3;\n"
                                          "      if (y)\n"
                                          "        {b, c} == 3;\n"
                                          "      foreach (q[i])\n"
                                          "        {b, q[i]} inside {1, 2};\n"
                                          "    }\n"
                                          "    if (y)\n"
                                          "      {b} == 3;\n"
                                          "    else\n"
                                          "      {b} -> d;\n");
    CHECK(format_source(expressions, two_space_options()) == expressions);
}
