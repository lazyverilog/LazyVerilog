#include "design_units.hpp"
#include "analyzer.hpp"
#include "dynamic_file_index.hpp"
#include "features/autoff.hpp"
#include "features/autowire.hpp"
#include "syntax_index.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <type_traits>
#include <filesystem>
#include <fstream>
#include <algorithm>


TEST_CASE("autoff accepts unambiguous register-pattern pairs in either declaration order", "[autoff]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autoff_pair_order.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "logic b, r_a;\n"
                  "logic r_c, d;\n"
                  "always_ff @(posedge user_clk or negedge user_reset_n) begin\n"
                  "    if (!user_reset_n) begin\n"
                  "    end else begin\n"
                  "    end\n"
                  "end\n"
                  "endmodule\n");

    auto state = analyzer.get_state(uri);
    REQUIRE(state);
    REQUIRE(state->tree);

    // Clock/reset names are intentionally arbitrary here. AutoFF should unwrap
    // the event-control syntax and pair only by register_pattern, not by signal
    // order or hard-coded clock/reset names.
    auto first = autoff(*state, 1, "^r_");
    REQUIRE_FALSE(first.has_error);
    REQUIRE_FALSE(first.warn);
    REQUIRE(first.pairs.size() == 1);
    CHECK(first.pairs[0].src == "b");
    CHECK(first.pairs[0].dst == "r_a");

    auto second = autoff(*state, 2, "^r_");
    REQUIRE_FALSE(second.has_error);
    REQUIRE_FALSE(second.warn);
    REQUIRE(second.pairs.size() == 1);
    CHECK(second.pairs[0].src == "d");
    CHECK(second.pairs[0].dst == "r_c");
}

TEST_CASE("autoff skips ambiguous two-signal declarations", "[autoff]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autoff_ambiguous.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "logic a, b;\n"
                  "logic r_a, r_b;\n"
                  "always_ff @(posedge clk or negedge rst_n) begin\n"
                  "    if (!rst_n) begin\n"
                  "    end else begin\n"
                  "    end\n"
                  "end\n"
                  "endmodule\n");

    auto state = analyzer.get_state(uri);
    REQUIRE(state);
    REQUIRE(state->tree);

    auto no_match = autoff(*state, 1, "^r_");
    CHECK_FALSE(no_match.has_error);
    CHECK(no_match.warn);
    CHECK(no_match.edits.empty());
    CHECK(no_match.error.find("exactly one signal matching register_pattern") != std::string::npos);

    auto both_match = autoff(*state, 2, "^r_");
    CHECK_FALSE(both_match.has_error);
    CHECK(both_match.warn);
    CHECK(both_match.pairs.empty());
    CHECK(both_match.error.find("exactly one signal matching register_pattern") != std::string::npos);
}

TEST_CASE("autowire uses cached extra-file modules", "[autowire]") {
    const auto extra_path =
        std::filesystem::temp_directory_path() / "lazyverilog_autowire_child.sv";
    {
        std::ofstream out(extra_path);
        REQUIRE(out.good());
        out << "module child(output logic [7:0] dout);\nendmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = "file:///tmp/lazyverilog_autowire_top.sv";
    analyzer.open(uri, "module top;\n"
                       "    child u_child(.dout(child_dout));\n"
                       "endmodule\n");

    auto state = analyzer.get_state(uri);
    REQUIRE(state);
    REQUIRE(state->tree);
    DesignUnits units(analyzer, state);
    const auto edit = autowire(*state, units, AutowireOptions{});
    REQUIRE(edit);
    CHECK(edit->edit.text.find("logic [7:0] child_dout;") != std::string::npos);

    std::filesystem::remove(extra_path);
}

TEST_CASE("autowire ignores missing signals in later modules", "[autowire]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autowire_two_modules.sv";
    analyzer.open(uri, "module top;\n"
                       "endmodule\n"
                       "\n"
                       "module inv(input logic i_a);\n"
                       "assign i_d = ~i_a;\n"
                       "endmodule\n");

    auto state = analyzer.get_state(uri);
    REQUIRE(state);
    REQUIRE(state->tree);

    DesignUnits units(analyzer, state);
    CHECK_FALSE(autowire(*state, units, AutowireOptions{}));

    const auto edit = autowire(*state, units, AutowireOptions{}, 4);
    REQUIRE(edit);
    const auto updated = syntax_edit::apply(state->text, {edit->edit});
    CHECK(updated.find("module inv(input logic i_a);\nlogic i_d;\n") != std::string::npos);
}

static bool has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

// ── Edits made from the syntax tree ───────────────────────────────────────────

/// @p text with AutoFF for every declaration, or the reason there is no edit.
static std::string with_autoff(const std::string& text) {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autoff_edit.sv";
    analyzer.open(uri, text);
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    const auto result = autoff_all(*state, "^r_");
    CHECK(result.edits.empty() == result.pairs.empty());
    return result.edits.empty() ? result.error : syntax_edit::apply(text, result.edits);
}

TEST_CASE("autoff: the preview and the edits are one plan", "[autoff]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autoff_plan.sv";
    const std::string text = "module top;\n"
                             "logic d, r_q;\n"
                             "always_ff @(posedge clk or negedge rst_n) begin\n"
                             "    if (!rst_n) begin\n"
                             "    end else begin\n"
                             "    end\n"
                             "end\n"
                             "endmodule\n";
    analyzer.open(uri, text);
    const auto result = autoff(*analyzer.get_state(uri), 1, "^r_");
    REQUIRE(result.pairs.size() == 1);
    CHECK(result.pairs[0].dst == "r_q");
    CHECK(result.pairs[0].src == "d");
    CHECK(result.pairs[0].missing_if);
    CHECK(result.pairs[0].missing_else);
    CHECK(syntax_edit::apply(text, result.edits) ==
          "module top;\n"
          "logic d, r_q;\n"
          "always_ff @(posedge clk or negedge rst_n) begin\n"
          "    if (!rst_n) begin\n"
          "        r_q <= '0;\n"
          "    end else begin\n"
          "        r_q <= d;\n"
          "    end\n"
          "end\n"
          "endmodule\n");
}

TEST_CASE("autoff: a register is assigned in the module that declares it", "[autoff]") {
    const std::string block = "  always_ff @(posedge clk) begin\n"
                              "    if (rst) begin\n"
                              "      r_x <= '0;\n"
                              "    end else begin\n"
                              "      r_x <= x;\n"
                              "    end\n"
                              "  end\n"
                              "endmodule\n";
    CHECK(with_autoff("module a;\n  logic x, r_x;\n" + block +
                      "module b;\n  logic y, r_y;\n  always_ff @(posedge clk) begin\n"
                      "    if (rst) begin\n    end else begin\n    end\n  end\nendmodule\n") ==
          "module a;\n  logic x, r_x;\n" + block +
              "module b;\n  logic y, r_y;\n  always_ff @(posedge clk) begin\n"
              "    if (rst) begin\n      r_y <= '0;\n    end else begin\n      r_y <= y;\n"
              "    end\n  end\nendmodule\n");
    // No block of its own: the one of `a` is none for it.
    CHECK(has(with_autoff("module a;\n  logic x, r_x;\n" + block +
                          "module b;\n  logic y, r_y;\nendmodule\n"),
              "no always_ff block"));
}

TEST_CASE("autoff: branches on one line, and an unpacked register", "[autoff]") {
    CHECK(with_autoff("module m;\n"
                      "  logic a, r_a;\n"
                      "  logic [7:0] m[4], r_m[4];\n"
                      "  always_ff @(posedge clk) begin\n"
                      "    if (rst) begin r_a <= 1'b1; end\n"
                      "    else begin end\n"
                      "  end\n"
                      "endmodule\n") == "module m;\n"
                                        "  logic a, r_a;\n"
                                        "  logic [7:0] m[4], r_m[4];\n"
                                        "  always_ff @(posedge clk) begin\n"
                                        "    if (rst) begin r_a <= 1'b1;\n"
                                        "      r_m <= '{default: '0};\n"
                                        "    end\n"
                                        "    else begin\n"
                                        "      r_a <= a;\n"
                                        "      r_m <= m;\n"
                                        "    end\n"
                                        "  end\n"
                                        "endmodule\n");
}

TEST_CASE("autoff: no second driver for a register", "[autoff]") {
    const std::string first = "  always_ff @(posedge clk) begin\n"
                              "    if (rst) begin\n    end else begin\n    end\n  end\n";
    const auto module = [&](const std::string& driver) {
        return "module m;\n  logic [3:0] a, r_a;\n" + first + driver + "endmodule\n";
    };
    for (const std::string driver : {
             "  always_ff @(posedge clk) r_a <= a;\n",
             "  always_ff @(posedge clk) begin\n    if (en) r_a[1:0] <= a[1:0];\n  end\n",
             "  always @(posedge clk) {r_a, x} <= {a, y};\n",
             "  always_comb r_a = a;\n",
             "  assign r_a = a;\n",
         }) {
        INFO(driver);
        CHECK(has(with_autoff(module(driver)), "already assigned"));
    }
    // One that lacks a branch is completed where it is.
    CHECK(with_autoff(module("  always_ff @(posedge clk) begin\n"
                             "    if (rst) begin\n    end else begin\n      r_a <= a;\n"
                             "    end\n  end\n")) ==
          module("  always_ff @(posedge clk) begin\n"
                 "    if (rst) begin\n      r_a <= '0;\n    end else begin\n      r_a <= a;\n"
                 "    end\n  end\n"));
}

TEST_CASE("autoff: locals are no registers", "[autoff]") {
    CHECK(has(with_autoff("module m;\n"
                      "  function void f();\n    logic t, r_t;\n  endfunction\n"
                      "  always_ff @(posedge clk) begin\n"
                      "    logic u, r_u;\n"
                      "    if (rst) begin\n    end else begin\n    end\n  end\nendmodule\n"),
              "no two-signal declarations"));
}

/// @p text with AutoWire for the first module; `sub` drives `q` and `z`.
static std::string with_autowire(const std::string& text) {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autowire_edit.sv";
    analyzer.open(uri, text + "module sub(input logic d, output logic [3:0] q,\n"
                              "           output pkg::st_t z [2], output wire signed [1:0] s);\n"
                              "endmodule\n");
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    DesignUnits units(analyzer, state);
    const auto edit = autowire(*state, units, AutowireOptions{});
    return edit ? syntax_edit::apply(text, {edit->edit}) : text;
}

// The `;` of a header that is being typed is missing, and the declarations go behind it.
// The refusal took the server down: nothing on the way caught it.
TEST_CASE("autowire: refuses in a module whose header is not complete", "[autowire]") {
    static_assert(std::is_base_of_v<std::exception, syntax_edit::Refusal>,
                  "the handlers of the server catch what a feature does not");
    CHECK_THROWS_WITH(with_autowire("module m(input logic a)\n"
                                    "  sub u(.q(w));\n"
                                    "endmodule\n"),
                      "cannot declare signals in module 'm': it is not complete");
}

TEST_CASE("autowire: declares above the first use, below the declarations", "[autowire]") {
    CHECK(with_autowire("module m\n"
                        "  import pkg::*;\n"
                        "  (input logic a);\n"
                        "  localparam int W = 4;\n"
                        "  logic [3:0] x, // one\n"
                        "              y; // two\n"
                        "  sub u (.d(a), .q(q));\n"
                        "  logic later;\n"
                        "endmodule\n") == "module m\n"
                                          "  import pkg::*;\n"
                                          "  (input logic a);\n"
                                          "  localparam int W = 4;\n"
                                          "  logic [3:0] x, // one\n"
                                          "              y; // two\n"
                                          "  logic [3:0] q;\n"
                                          "\n"
                                          "  sub u (.d(a), .q(q));\n"
                                          "  logic later;\n"
                                          "endmodule\n");
}

TEST_CASE("autowire: types, `.q`, and a module on one line", "[autowire]") {
    CHECK(with_autowire("module m; sub u (.d(1'b0), .q, .z(z), .s(s)); endmodule\n") ==
          "module m;\n"
          "logic        [3:0] q;\n"
          "pkg::st_t          z [2];\n"
          "logic signed [1:0] s;\n"
          "\n"
          "sub u (.d(1'b0), .q, .z(z), .s(s)); endmodule\n");
}

TEST_CASE("autowire: a port that is only a name is as the one before it", "[autowire]") {
    const std::string sub = "module sub(output logic [1:0] a, b, output [2:0] c, d, input i, j);\n"
                            "endmodule\n";
    CHECK(with_autowire("module m;\n  sub u (.a, .b, .c, .d, .i, .j);\nendmodule\n" + sub) ==
          "module m;\n"
          "  logic [1:0] a;\n  logic [1:0] b;\n  logic [2:0] c;\n  logic [2:0] d;\n\n"
          "  sub u (.a, .b, .c, .d, .i, .j);\nendmodule\n" + sub);
}

TEST_CASE("autowire: a name that is declared where it cannot be used is missing", "[autowire]") {
    const std::string head = "module m;\n"
                             "  typedef struct packed { logic parity; logic [3:0] d; } s_t;\n"
                             "  s_t data;\n";
    const std::string body = "  function automatic int f(int x); int y; return x; endfunction\n"
                             "  assign parity = ^data;\n"
                             "  assign y = 1'b0;\n"
                             "  always_comb begin logic own; own = 1'b0; end\n"
                             "  if (1) begin : g\n    logic w;\n    assign w = 1'b0;\n  end\n"
                             "  assign m = 1'b0;\n"
                             "endmodule\n";
    CHECK(with_autowire(head + body) ==
          head + "  logic parity;\n  logic y;\n  logic m;\n\n" + body);
}

// An `include file's text stands in the module, next to what that file declares.
TEST_CASE("autowire: a name that an include file drives", "[autowire]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_autowire_include";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "drives.svh") << "logic there;\n"
                                         "assign there = 1'b0;\n"
                                         "assign above = 1'b0;\n"
                                         "assign nowhere = 1'b0;\n"
                                         "`define DRIVE(n) assign n = 1'b1; assign fixed = n;\n"
                                         "if (1) begin : g logic in_g; assign in_g = 1'b0; end\n";
    const std::string uri = uri_from_path(dir / "m.sv");
    const std::string head = "module m;\n  logic above;\n  logic given;\n";
    const std::string text = head + "  `include \"drives.svh\"\n"
                                    "  `DRIVE(given)\n"
                                    "  assign there = 1'b1;\n"
                                    "endmodule\n";
    Analyzer analyzer;
    analyzer.open(uri, text);
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    DesignUnits units(analyzer, state);
    const auto edit = autowire(*state, units, AutowireOptions{});
    REQUIRE(edit);
    CHECK(syntax_edit::apply(text, {edit->edit}) ==
          head + "  logic nowhere;\n  logic fixed;\n\n" + text.substr(head.size()));
    std::filesystem::remove_all(dir);
}

TEST_CASE("autowire: a type that the parameters of the module give", "[autowire]") {
    const std::string child =
        "module child #(parameter int W = 8, parameter type T = logic [W-1:0], int N = W + 1,\n"
        "               localparam type L = logic signed [1:0][p::W:0], parameter type U)\n"
        "  (output T t, output T [3:0] ts, output L l, output logic [N-1:0] n, output U u,\n"
        "   output logic v [W], inout wire T io);\nendmodule\n";
    const auto ports = [](const std::string& given, const std::string& suffix) {
        std::string text = "  child " + given + "inst (";
        for (const char* port : {"t", "ts", "l", "n", "u", "v", "io"})
            text += std::string(port == std::string("t") ? "" : ", ") + "." + port + "(" + port +
                    suffix + ")";
        return text + ");\n";
    };
    const auto check = [&](const std::string& given, const std::string& declared) {
        INFO(given);
        const auto body = ports(given, "_s") + "endmodule\n";
        CHECK(with_autowire("module m;\n" + body + child) ==
              "module m;\n" + declared + "\n" + body + child);
    };
    check("", "  logic        [8-1:0]       t_s;\n"
              "  logic        [3:0][8-1:0]  ts_s;\n"
              "  logic signed [1:0][p::W:0] l_s;\n"
              "  logic        [(8 + 1)-1:0] n_s;\n"
              "  logic                      u_s;\n"
              "  logic                      v_s [8];\n"
              "  wire logic   [8-1:0]       io_s;\n");
    check("#(.W(2*Q), .T(req_t), .U(logic [Q-1:0])) ",
          "  req_t                          t_s;\n"
          "  req_t        [3:0]             ts_s;\n"
          "  logic signed [1:0][p::W:0]     l_s;\n"
          "  logic        [((2*Q) + 1)-1:0] n_s;\n"
          "  logic        [Q-1:0]           u_s;\n"
          "  logic                          v_s [(2*Q)];\n"
          "  wire req_t                     io_s;\n");
    check("#(16, pkg::t, 3) ", "  pkg::t                     t_s;\n"
                               "  pkg::t       [3:0]         ts_s;\n"
                               "  logic signed [1:0][p::W:0] l_s;\n"
                               "  logic        [3-1:0]       n_s;\n"
                               "  logic                      u_s;\n"
                               "  logic                      v_s [16];\n"
                               "  wire pkg::t                io_s;\n");
}

TEST_CASE("autowire: a net for an `inout`", "[autowire]") {
    const std::string pads = "module pads(inout wire [1:0] a, b, inout logic c, inout pkg::t d,\n"
                             "            output wire e);\nendmodule\n";
    CHECK(with_autowire("module m;\n  pads u (.a, .b, .c, .d, .e);\nendmodule\n" + pads) ==
          "module m;\n"
          "  wire        [1:0] a;\n  wire        [1:0] b;\n  wire logic        c;\n"
          "  wire pkg::t       d;\n  logic             e;\n\n"
          "  pads u (.a, .b, .c, .d, .e);\nendmodule\n" + pads);
}

TEST_CASE("autowire: not inside an `ifdef", "[autowire]") {
    CHECK(with_autowire("module m;\n"
                        "`ifdef A\n"
                        "  logic p;\n"
                        "`else\n"
                        "  logic r;\n"
                        "`endif\n"
                        "  assign w = 1'b0;\n"
                        "endmodule\n") == "module m;\n"
                                          "`ifdef A\n"
                                          "  logic p;\n"
                                          "`else\n"
                                          "  logic r;\n"
                                          "`endif\n"
                                          "  logic w;\n"
                                          "\n"
                                          "  assign w = 1'b0;\n"
                                          "endmodule\n");
}
