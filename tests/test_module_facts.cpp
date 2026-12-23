// What a module's statements prove about clocks, resets, FIFOs and chains of
// flops.  Half of these are things that look like one and must not be claimed.

#include "analyzer.hpp"
#include "module_facts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

using namespace slang::syntax;

namespace {

struct Parsed {
    slang::SourceManager sm;
    std::shared_ptr<SyntaxTree> tree;
    explicit Parsed(const std::string& text) : tree(SyntaxTree::fromText(text, sm, "t.sv", "t.sv")) {}
    const ModuleDeclarationSyntax& module() const {
        if (const auto* unit = tree->root().as_if<CompilationUnitSyntax>())
            return unit->members[0]->as<ModuleDeclarationSyntax>();
        return tree->root().as<ModuleDeclarationSyntax>();
    }
};

ModuleFacts facts(const std::string& text) {
    const Parsed parsed(text);
    return read_module_facts(parsed.module());
}

std::map<std::string, int> edges(const std::string& body,
                                 const std::string& ports = "input clk, rst_n, rst, d, output reg q") {
    std::map<std::string, int> out;
    for (const auto& edge : facts("module m (" + ports + ");\n" + body + "\nendmodule\n").edges)
        out[edge.port] = edge.roles;
    return out;
}

using Roles = std::map<std::string, int>;

std::string fifo(const std::string& write_step, const std::string& read_step,
                 const std::string& read_clock = "clk",
                 const std::string& level = "assign empty = wp == rp;") {
    return "module f (input clk, rclk, push, pop, input [7:0] d, output [7:0] q, output empty);\n"
           "  reg [7:0] mem [0:7]; reg [2:0] wp, rp;\n"
           "  always @(posedge clk) begin " + write_step + " if (push) mem[wp] <= d; end\n"
           "  always @(posedge " + read_clock + ") begin " + read_step + " end\n"
           "  assign q = mem[rp];\n  " + level + "\nendmodule\n";
}

} // namespace

TEST_CASE("module facts: the clock and the resets of an always block", "[module-facts]") {
    CHECK(edges("always @(posedge clk) q <= d;") == Roles{{"clk", kClockPosedge}});
    CHECK(edges("always_ff @(negedge clk) q <= d;") == Roles{{"clk", kClockNegedge}});
    CHECK(edges("always @(posedge clk or negedge rst_n) if (!rst_n) q <= 0; else q <= d;") ==
          Roles{{"clk", kClockPosedge}, {"rst_n", kResetLow}});
    CHECK(edges("always @(posedge clk, posedge rst) begin if (rst) q <= 0; else q <= d; end") ==
          Roles{{"clk", kClockPosedge}, {"rst", kResetHigh}});
    CHECK(edges("always @(posedge clk, posedge rst, negedge rst_n)\n"
                "  if (rst) q <= 0; else if (~rst_n) q <= 1; else q <= d;") ==
          Roles{{"clk", kClockPosedge}, {"rst", kResetHigh}, {"rst_n", kResetLow}});
    // Whatever they are called.
    CHECK(edges("always @(posedge d or negedge clk) if (!clk) q <= 0; else q <= rst;") ==
          Roles{{"d", kClockPosedge}, {"clk", kResetLow}});
}

TEST_CASE("module facts: edges that do not say which is the clock", "[module-facts]") {
    CHECK(edges("always @(posedge clk or posedge rst) q <= d;").empty());
    CHECK(edges("always @(posedge clk or negedge rst_n) if (d) q <= 0; else q <= 1;").empty());
    CHECK(edges("always @(clk or rst) q = d;").empty());
    CHECK(edges("always @* q = clk;").empty());
    CHECK(edges("initial @(posedge clk) q = 1;").empty());
}

TEST_CASE("module facts: a clock in a generate block, and one of an own wire", "[module-facts]") {
    CHECK(edges("if (1) begin always @(posedge clk) q <= d; end") == Roles{{"clk", kClockPosedge}});
    CHECK(edges("wire gated = clk & d; always @(posedge gated) q <= d;").empty());
}

TEST_CASE("module facts: chains of flops", "[module-facts]") {
    const auto chain = [](const std::string& body) {
        return facts("module s (input clk, input d, output q);\n" + body + "\nendmodule\n");
    };
    for (const std::string body :
         {"reg a, b; always @(posedge clk) begin a <= d; b <= a; end assign q = b;",
          "reg a, b; always @(posedge clk) a <= d; always @(posedge clk) b <= a; assign q = b;",
          "reg [1:0] r; always @(posedge clk) r <= {r[0], d}; assign q = r[1];",
          "reg a, b; always @(posedge clk) {b, a} <= {a, d}; assign q = b;"}) {
        INFO(body);
        const auto found = chain(body);
        CHECK(found.pattern == ModulePattern::FlopChain);
        CHECK(found.depth == "2");
        CHECK(found.chain_in == "d");
        CHECK(found.chain_out == "q");
        CHECK(found.chain_clock == "clk");
    }
}

TEST_CASE("module facts: what is no chain of flops", "[module-facts]") {
    const auto pattern = [](const std::string& body) {
        return facts("module s (input clk, c2, input d, output q);\n" + body + "\nendmodule\n").pattern;
    };
    for (const std::string body :
         {"reg a; always @(posedge clk) a <= d; assign q = a;", // one flop
          "reg a, b; always @(posedge clk) begin a <= d; b <= a & d; end assign q = b;",
          "reg a, b; always @(posedge clk) begin a <= d; if (d) b <= a; end assign q = b;",
          "reg a, b; always @(posedge clk) a <= d; always @(posedge c2) b <= a; assign q = b;",
          "reg a, b; always @(posedge clk) begin a = d; b = a; end assign q = b;", // blocking: one
          "reg a, b; always @(posedge clk) begin a <= d; b <= a; end assign q = b & d;"}) {
        INFO(body);
        CHECK(pattern(body) == ModulePattern::Other);
    }
}

TEST_CASE("module facts: FIFOs", "[module-facts]") {
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (pop) rp <= rp + 1;")).pattern ==
          ModulePattern::Fifo);
    CHECK(facts(fifo("if (push) wp <= wp + 1'b1;", "if (pop) rp <= rp + 1;", "rclk")).pattern ==
          ModulePattern::AsyncFifo);
    // The fill level as a count.
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (pop) rp <= rp + 1;", "clk",
                     "reg [3:0] n; always @(posedge clk) if (push && !pop) n <= n + 1; "
                     "else if (pop && !push) n <= n - 1;"))
              .pattern == ModulePattern::Fifo);
    // Pointers that meet behind synchronizers.
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (pop) rp <= rp + 1;", "rclk",
                     "wire [2:0] wg = wp ^ (wp >> 1), rg = rp ^ (rp >> 1), wgs;\n"
                     "  sync2 u (.clk(rclk), .d(wg), .q(wgs));\n  assign empty = rg == wgs;"))
              .pattern == ModulePattern::AsyncFifo);
    // Another name for the clock is no other clock.
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (pop) rp <= rp + 1;", "ck",
                     "wire ck = clk; assign empty = wp == rp;"))
              .pattern == ModulePattern::Fifo);
}

TEST_CASE("module facts: a FIFO beside other things", "[module-facts]") {
    const std::string push = "if (push) wp <= wp + 1;", pop = "if (pop) rp <= rp + 1;";
    const std::string other = "assign empty = wp == rp;\n  reg [7:0] a, b, c, e;\n"
                              "  always @(posedge clk) begin a <= d; b <= a; c <= b ^ a; e <= c; end";
    CHECK(facts(fifo(push, pop, "clk", other)).pattern == ModulePattern::HasFifo);
    CHECK(facts(fifo(push, pop, "rclk", other)).pattern == ModulePattern::HasAsyncFifo);
    CHECK(facts(fifo(push, pop, "clk", "assign empty = wp == rp;\n  other u (.x(d));")).pattern ==
          ModulePattern::HasFifo);
    // What a FIFO has: flags, a register behind the memory, the logic that says when to step.
    CHECK(facts("module f (input clk, push, pop, input [7:0] d, output reg [7:0] q, output full,\n"
                "          empty, output reg almost);\n"
                "  reg [7:0] mem [0:7]; reg [3:0] wp, rp;\n  wire wr = push & ~full, rd = pop & ~empty;\n"
                "  wire [3:0] n = wp - rp;\n"
                "  always @(posedge clk) begin if (wr) begin mem[wp[2:0]] <= d; wp <= wp + 1; end\n"
                "    if (rd) begin rp <= rp + 1; q <= mem[rp[2:0]]; end almost <= n > 6; end\n"
                "  assign full = n == 8; assign empty = n == 0;\nendmodule\n")
              .pattern == ModulePattern::Fifo);
}

TEST_CASE("module facts: memories that are no FIFO", "[module-facts]") {
    // A delay line: both pointers always step together.
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (push) rp <= rp + 1;")).pattern ==
          ModulePattern::Other);
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "rp <= push ? rp + 1 : rp;")).pattern ==
          ModulePattern::Other);
    // Filled once, then scanned: nothing asks how far the pointers are apart.
    CHECK(facts(fifo("if (push) wp <= wp + 1;", "if (pop) rp <= rp + 1;", "clk",
                     "assign empty = rp == 7;"))
              .pattern == ModulePattern::Other);
    // A pointer that is loaded.
    CHECK(facts(fifo("if (push) wp <= d[2:0];", "if (pop) rp <= rp + 1;")).pattern ==
          ModulePattern::Other);
    // A register file.
    CHECK(facts("module rf (input clk, we, input [2:0] wa, ra, input [7:0] d, output [7:0] q);\n"
                "  reg [7:0] mem [0:7]; always @(posedge clk) if (we) mem[wa] <= d;\n"
                "  assign q = mem[ra];\nendmodule\n").pattern == ModulePattern::Other);
}

TEST_CASE("module facts: half-typed code claims nothing", "[module-facts]") {
    for (const std::string body : {"always @(posedge", "always_ff @(posedge clk or", "always @(posedge clk) if (",
                                   "reg [1:0] r; always @(posedge clk) r <= {", "always_ff"}) {
        INFO(body);
        const auto found = facts("module m (input clk, d, output q);\n" + body);
        CHECK(found.pattern == ModulePattern::Other);
    }
}

TEST_CASE("module facts: text of a node", "[module-facts]") {
    const Parsed parsed("module m;\n  assign a = b [ 3 : 0 ] /* x */ +\n  c;\nendmodule\n");
    CHECK(compact_text(*parsed.module().members[0]).find('\n') == std::string::npos);
    CHECK(compact_text(*parsed.module().members[0]).find("/*") == std::string::npos);
    CHECK(compact_text(*parsed.module().members[0]).find("b[3:0]") != std::string::npos);
}

TEST_CASE("module facts: a chain of operators is not walked by recursion", "[module-facts]") {
    // It is nested as deep as it is long, and the parser does not limit it.  By
    // recursion this overflows the stack of a worker (512 KB on macOS).
    const auto chain = [](const std::string& op, int terms) {
        std::string out = "a0";
        for (int i = 1; i < terms; ++i)
            out += " " + op + " a" + std::to_string(i % 50);
        return out;
    };
    const auto text = [&](const std::string& op) {
        return "module m (input clk, output reg q, output e);\n  reg [7:0] mem [0:3]; reg [1:0] wp, rp;\n"
               "  always @(posedge clk) begin mem[wp] <= " + chain(op, 100000) +
               "; if (" + chain(op, 1000) + ") wp <= wp + 1; end\n  assign e = " + chain(op, 100000) +
               ";\nendmodule\n";
    };
    for (const std::string op : {"^", "+", "-", "=="}) {
        const Parsed parsed(text(op));
        const auto found = read_module_facts(parsed.module());
        REQUIRE(found.edges.size() == 1);
        CHECK(found.edges[0].port == "clk");
    }
}

TEST_CASE("module facts: pointers in longer sums and comparisons", "[module-facts]") {
    const auto fifo = [](const std::string& step, const std::string& empty) {
        return facts("module m (input clk, push, pop, x, input [7:0] d, output [7:0] o, output e);\n"
                     "  reg [7:0] mem [0:3]; reg [1:0] wp, rp;\n"
                     "  always @(posedge clk) begin if (push) begin mem[wp] <= d; wp <= " + step +
                     "; end if (pop) rp <= rp + 1; end\n  assign o = mem[rp]; assign e = " + empty +
                     ";\nendmodule\n").pattern == ModulePattern::Fifo;
    };
    CHECK(fifo("wp + 1", "x && wp == rp"));
    CHECK(fifo("wp + 1", "x + wp - rp == 0"));
    CHECK(fifo("wp + 1 + 0", "rp == wp"));
    CHECK_FALSE(fifo("wp + 1", "x && wp == 0"));
    CHECK_FALSE(fifo("wp ^ 1", "wp == rp"));
}
