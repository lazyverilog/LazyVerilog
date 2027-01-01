// `:Diagram`: the picture of the current buffer.
//
// Most tests read the wires back out of the drawn characters
// (diagram_trace.hpp) rather than out of the model, so that a wire that is
// known but drawn wrong fails too.  tools/diagram_check.cpp does the same
// against slang's elaboration of whole designs.

#include "analyzer.hpp"
#include "diagram_trace.hpp"
#include "features/diagram.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"

#include <catch2/catch_test_macros.hpp>

#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <slang/syntax/SyntaxTree.h>

namespace fs = std::filesystem;

namespace {

const std::string kUri = "file:///tmp/lazyverilog_diagram.sv";

using Set = std::set<std::string>;

std::vector<diagram::Module> model(const std::string& text, Analyzer& analyzer) {
    analyzer.open(kUri, text);
    return diagram::read_modules(analyzer, analyzer.get_state(kUri));
}

std::vector<diagram::Module> model(const std::string& text) {
    Analyzer analyzer;
    return model(text, analyzer);
}

diagram::Picture draw(const std::string& text, diagram::RenderOptions options = {.width = 120,
                                                                                 .full = true}) {
    return diagram::render(model(text), options);
}

std::string joined(const diagram::Picture& picture) {
    std::string out;
    for (const auto& line : picture.lines)
        out += line + "\n";
    return out;
}

bool has(const diagram::Picture& picture, const std::string& text) {
    return joined(picture).find(text) != std::string::npos;
}

/// `u_a.q o data`: pin, direction seen from the block, wire as labelled.
Set wires(const diagram_trace::Module& module) {
    Set out;
    for (const auto& block : module.blocks) {
        for (const auto& wire : block.wires)
            out.insert(block.name + (wire.pin.empty() ? "" : "." + wire.pin) + " " + wire.dir +
                       " " + wire.name + (wire.exit.empty() ? "" : " => " + wire.exit));
        for (const auto& [pin, net] : block.clocks)
            out.insert(block.name + "." + pin + " clk " + net);
    }
    for (const auto& [input, output] : module.passes)
        out.insert(input + " => " + output);
    return out;
}

/// The wires of module @p index of @p text, which must be readable.
Set wires(const std::string& text, size_t index = 0) {
    const auto picture = draw(text);
    INFO(joined(picture));
    REQUIRE(index < picture.modules.size());
    const auto traced = diagram_trace::trace(picture, index);
    CHECK(traced.errors == std::vector<std::string>{});
    return wires(traced);
}

#define CHECK_WIRES(text, ...)                                                                     \
    do {                                                                                           \
        INFO(joined(draw(text)));                                                                  \
        CHECK(wires(text) == Set __VA_ARGS__);                                                     \
    } while (false)

/// The picture says what the model says: every pin once, at its block, with
/// its direction and net, and rails join exactly the pins of one net.
void matches_model(const std::vector<diagram::Module>& modules) {
    const auto picture = diagram::render(modules, {.width = 120, .full = true});
    INFO(joined(picture));
    REQUIRE(picture.modules.size() == modules.size());
    for (size_t i = 0; i < modules.size(); ++i) {
        const auto& module = modules[i];
        const auto traced = diagram_trace::trace(picture, i);
        CHECK(traced.errors == std::vector<std::string>{});
        REQUIRE(traced.blocks.size() == module.blocks.size());

        std::multiset<std::string> want, have;
        std::map<int, std::set<int>> drivers;
        for (const auto& pin : module.pins)
            if (pin.dir != diagram::PinDir::In)
                drivers[module.root(pin.net)].insert(pin.block);
        const auto outside = [&](int net) {
            const auto port = module.nets[size_t(net)].port;
            return port != diagram::PortDir::None && port != diagram::PortDir::Out;
        };
        const auto is_logic = [&](int block) {
            const auto kind = module.blocks[size_t(block)].kind;
            return kind != diagram::BlockKind::Instance && kind != diagram::BlockKind::Interface;
        };
        for (const auto& pin : module.pins) {
            if (pin.roles && is_logic(pin.block))
                continue; // in the title of the block
            if (pin.dir == diagram::PinDir::In && is_logic(pin.block) &&
                !outside(module.root(pin.net)) &&
                drivers[module.root(pin.net)] == std::set<int>{pin.block})
                continue; // a register that reads itself
            const auto dir = pin.dir == diagram::PinDir::In      ? 'i'
                             : pin.dir == diagram::PinDir::Out   ? 'o'
                             : pin.dir == diagram::PinDir::InOut ? 'b'
                                                                 : '?';
            want.insert(std::to_string(pin.block) + "." + pin.name + " " +
                        (pin.roles ? 'c' : dir) + " " +
                        module.nets[size_t(module.root(pin.net))].name);
        }
        std::set<std::string> names;
        for (const auto& net : module.nets)
            names.insert(net.name);
        const auto root = [&](const std::string& label) {
            const auto name = diagram_trace::net_name(label, names);
            for (size_t n = 0; n < module.nets.size(); ++n)
                if (module.nets[n].name == name)
                    return module.nets[size_t(module.root(int(n)))].name;
            return "?" + label;
        };
        std::map<int, std::set<std::string>> on_rail;
        std::map<std::string, std::set<int>> rails;
        std::map<std::string, size_t> rows;
        for (size_t b = 0; b < traced.blocks.size(); ++b) {
            const auto& block = traced.blocks[b];
            CHECK(block.name == module.blocks[b].name);
            for (const auto& wire : block.wires) {
                const auto name = root(wire.name);
                have.insert(std::to_string(b) + "." + wire.pin + " " + wire.dir + " " + name);
                if (wire.left)
                    continue;
                ++rows[name];
                rails[name].insert(wire.rail);
                if (wire.rail >= 0)
                    on_rail[wire.rail].insert(name);
            }
            for (const auto& [pin, net] : block.clocks)
                have.insert(std::to_string(b) + "." + pin + " c " + root(net));
            for (const auto& name : block.internal)
                have.insert(std::to_string(b) + ". o " + root(name));
        }
        CHECK(have == want);
        CHECK(diagram_trace::wrong_ends(traced, root) == std::vector<std::string>{});
        for (const auto& [rail, on] : on_rail)
            CHECK(on.size() == 1);
        for (const auto& [name, on] : rails) {
            INFO(name);
            CHECK(on.size() == 1); // one rail, or named at every end
        }
        for (const auto& line : picture.lines)
            CHECK(std::all_of(line.begin(), line.end(),
                              [](char c) { return c >= 0x20 && c < 0x7f; }));
    }
}

/// Overviews: inside the window, and no text or wire over another.
void overviews_fit(const std::string& text) {
    const auto modules = model(text);
    for (const int width : {0, 80, 90, 100, 120, 200}) {
        const auto picture = diagram::render(modules, {.width = width});
        INFO(width << "\n" << joined(picture));
        for (const auto& line : picture.lines)
            CHECK(line.size() <= size_t(std::max(width, diagram::kMinWidth)));
        for (size_t i = 0; i < picture.modules.size(); ++i)
            CHECK(diagram_trace::trace(picture, i).errors == std::vector<std::string>{});
    }
}

const std::string kLeaf = "module leaf (input logic clk, input logic rst_n, input logic [7:0] d,\n"
                          "             output logic [7:0] q);\n"
                          "  always_ff @(posedge clk or negedge rst_n)\n"
                          "    if (!rst_n) q <= '0; else q <= d;\n"
                          "endmodule\n";
const std::string kGate = "module gate (input a, input b, output y);\n"
                          "  assign y = a & b;\nendmodule\n";

} // namespace

// ── The picture ──────────────────────────────────────────────────────────────

TEST_CASE("diagram: the example of the issue", "[diagram]") {
    const auto picture = draw("module cpu_top (input i_clk, input [31:0] i_instr, output [31:0] o_data);\n"
                              "  wire [3:0] op; wire [31:0] a, y;\n"
                              "  decoder u_dec (.instr(i_instr), .op(op), .a(a));\n"
                              "  alu u_alu (.op(op), .a(a), .y(y));\n"
                              "  regfile u_rf (.clk(i_clk), .d(y), .q(o_data));\n"
                              "endmodule\n"
                              "module decoder (input [31:0] instr, output [3:0] op, output [31:0] a);\n"
                              "  assign op = instr[3:0]; assign a = instr;\nendmodule\n"
                              "module alu (input [3:0] op, input [31:0] a, output [31:0] y);\n"
                              "  assign y = a + op;\nendmodule\n"
                              "module regfile (input clk, input [31:0] d, output reg [31:0] q);\n"
                              "  always @(posedge clk) q <= d;\nendmodule\n",
                              {.width = 120});
    const std::vector<std::string> expected = {
        "- one bit   = bus or type   + joined   -|- crosses, not joined",
    };
    INFO(joined(picture));
    CHECK(picture.lines[0] == expected[0]);
    const auto traced = diagram_trace::trace(picture, 0);
    CHECK(wires(traced) == Set{"u_dec.instr i i_instr[31:0]", "u_dec.op o op[3:0]",
                               "u_dec.a o a[31:0]", "u_alu.op i op[3:0]", "u_alu.a i a[31:0]",
                               "u_alu.y o y[31:0]", "u_rf.clk clk i_clk", "u_rf.d i y[31:0]",
                               "u_rf.q o o_data[31:0] => o_data[31:0]"});
    CHECK(has(picture, "clock, rising edge -> u_rf"));
}

TEST_CASE("diagram: a wire crosses others without joining them", "[diagram]") {
    // x goes over y: u1 -> u3, u2 -> u4.
    const std::string text = kGate + "module top (input i, output o);\n"
                                     "  wire x, y;\n"
                                     "  gate u1 (.a(i), .b(i), .y(x));\n"
                                     "  gate u2 (.a(i), .b(i), .y(y));\n"
                                     "  gate u3 (.a(x), .b(i), .y());\n"
                                     "  gate u4 (.a(y), .b(i), .y(o));\n"
                                     "endmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(has(picture, "-|-"));
    CHECK(wires(text, 1) == Set{"u1.a i i", "u1.b i i", "u1.y o x", "u2.a i i", "u2.b i i",
                                "u2.y o y", "u3.a i x", "u3.b i i", "u4.a i y", "u4.b i i",
                                "u4.y o o => o"});
    matches_model(model(text));
}

TEST_CASE("diagram: the same buffer gives the same picture", "[diagram]") {
    const std::string text = kLeaf + kGate + "module top (input clk, r, input [7:0] a, output [7:0] z);\n"
                                             "  logic [7:0] m; leaf u0 (clk, r, a, m);\n"
                                             "  leaf u1 (clk, r, m, z);\nendmodule\n";
    CHECK(draw(text).lines == draw(text).lines);
    CHECK(draw(text, {.width = 90}).lines == draw(text, {.width = 90}).lines);
}

TEST_CASE("diagram: a small edit moves little", "[diagram]") {
    std::string text = kLeaf + "module top (input clk, input r, input [7:0] a, output [7:0] z);\n";
    for (int i = 0; i < 12; ++i)
        text += "  logic [7:0] n" + std::to_string(i) + ";\n";
    for (int i = 0; i < 11; ++i)
        text += "  leaf u" + std::to_string(i) + " (clk, r, n" + std::to_string(i) + ", n" +
                std::to_string(i + 1) + ");\n";
    text += "  assign n0 = a;\n  assign z = n11;\nendmodule\n";
    auto edited = text;
    edited.replace(edited.find("  leaf u5"), 0, "  leaf extra (clk, r, a, );\n");
    const auto before = draw(text, {.width = 120}).lines;
    const auto after = draw(edited, {.width = 120}).lines;
    // The lines of the picture are those of before with the new block between.
    std::multiset<std::string> left(before.begin(), before.end());
    size_t added = 0;
    for (const auto& line : after)
        if (const auto it = left.find(line); it != left.end())
            left.erase(it);
        else
            ++added;
    INFO(joined(draw(edited, {.width = 120})));
    // Its own 9 lines, and those its neighbours' rails pass.
    CHECK(added <= 36);
    CHECK(left.size() <= 26);
}

TEST_CASE("diagram: every module of the file is drawn, in order", "[diagram]") {
    const auto picture = draw("package p; endpackage\n" + kLeaf +
                              "interface bus; logic v; endinterface\n" + kGate +
                              "program t; endprogram\n");
    REQUIRE(picture.modules.size() == 4);
    CHECK(picture.modules[0].name == "leaf");
    CHECK(picture.modules[0].line == 2);
    CHECK(picture.modules[0].end_line == 6);
    CHECK(picture.modules[1].name == "bus");
    CHECK(has(picture, "interface bus"));
    CHECK(picture.modules[2].name == "gate");
    CHECK(has(picture, "program t"));
    for (const auto& module : picture.modules)
        CHECK(picture.lines[size_t(module.row)].find("+--") != std::string::npos);
}

TEST_CASE("diagram: nothing to draw is said", "[diagram]") {
    CHECK(has(draw(""), "No module"));
    CHECK(has(draw("package p; int x; endpackage\n"), "No module"));
    CHECK(has(draw("module m; endmodule\n"), "no instances or logic"));
}

TEST_CASE("diagram: blocks point to the source and to their module", "[diagram]") {
    const auto picture = draw(kGate + "module top;\n  wire a, b, y;\n  gate u (a, b, y);\nendmodule\n");
    REQUIRE(picture.blocks.size() == 2); // `assign` of gate, and u
    CHECK(picture.blocks[0].line == 2);
    CHECK(picture.blocks[1].name == "u");
    CHECK(picture.blocks[1].line == 6);
    CHECK(picture.blocks[1].def_uri == kUri);
    CHECK(picture.blocks[1].def_line == 1);
    CHECK(picture.blocks[1].def_col == 7);
    CHECK(picture.blocks[1].end_row > picture.blocks[1].row);
}

// ── Headers ──────────────────────────────────────────────────────────────────

TEST_CASE("diagram: ports of an ANSI header inherit direction and type", "[diagram]") {
    CHECK_WIRES("module m (input logic [3:0] a, b, input c, output logic x, y);\n"
                "  assign x = a[0] | b[1]; assign y = c;\nendmodule\n",
                {"comb i a[3:0]", "comb i b[3:0]", "comb o x => x", "c => y"});
}

TEST_CASE("diagram: non-ANSI headers", "[diagram]") {
    const std::string text = "module m (a, b, q);\n  input [3:0] a;\n  input b;\n  output [3:0] q;\n"
                             "  reg [3:0] q;\n  always @(posedge b) q <= a;\nendmodule\n";
    CHECK_WIRES(text, {"regs i a[3:0]", "regs o q[3:0] => q[3:0]"});
    CHECK(has(draw(text), "@(posedge b)"));
}

TEST_CASE("diagram: ports named apart from their signal", "[diagram]") {
    CHECK_WIRES("module m (.in(a), .out(y));\n  input a; output y;\n  assign y = !a;\nendmodule\n",
                {"comb i a", "comb o y => out"});
    CHECK_WIRES("module m (input .in(a), output .out(y));\n  wire a, y;\n"
                "  assign y = !a;\nendmodule\n",
                {"comb i in", "comb o y => out"});
}

// ── Instances ────────────────────────────────────────────────────────────────

TEST_CASE("diagram: the ways to connect a port", "[diagram]") {
    const Set expected{"u.a i a", "u.b i b", "u.y o y => y"};
    for (const std::string connection :
         {"(.a(a), .b(b), .y(y))", "(a, b, y)", "(.a, .b, .y)", "(.*)", "(.a(a), .*)"}) {
        INFO(connection);
        const auto text = "module top (input a, b, output y);\n  gate u " + connection +
                          ";\nendmodule\n" + kGate;
        CHECK(wires(text) == expected);
    }
}

TEST_CASE("diagram: open, tied and missing connections", "[diagram]") {
    const std::string text = "module top (output y);\n  parameter P = 1;\n"
                             "  gate u (.a(1'b0), .b(), .y(y));\n  gate v (.a(P));\n"
                             "  gate w (y, , );\nendmodule\n" + kGate;
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(has(picture, "tied: a=1'b0"));
    CHECK(has(picture, "open inputs: b"));
    CHECK(has(picture, "tied: a=P"));
    CHECK(has(picture, "open: y"));
    CHECK(wires(text) == Set{"u.y o y => y", "w.a i y"});
}

TEST_CASE("diagram: parts of buses and expressions", "[diagram]") {
    const std::string text = kGate + "module top (input [3:0] a, input [1:0] i, output [3:0] y);\n"
                                     "  wire [3:0] n;\n"
                                     "  gate u (.a(a[0] & a[1]), .b(a[2]), .y(n[i]));\n"
                                     "  gate v (.a(n[1]), .b(!n[0]), .y({y[0]}));\n"
                                     "endmodule\n";
    CHECK(wires(text, 1) == Set{"u.a i a*", "u.b i a[2]", "u.y o n[i]", "comb i i[1:0]",
                                "v.a i n[1]", "v.b i n*", "v.y o y* => y[3:0]"});
    CHECK(has(draw(text), "name*: part of an expression"));
}

TEST_CASE("diagram: a module that is not found keeps its wires", "[diagram]") {
    const std::string text = "module top (input a, output y);\n  wire n;\n"
                             "  ghost #(.W(3)) u (.x(a), .z(n));\n  ghost v (n, y);\n"
                             "  ghost w (.*);\nendmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(wires(text) == Set{"u.x ? a", "u.z ? n", "v.#1 ? n", "v.#2 ? y => y"});
    CHECK(has(picture, "(module not found)"));
    CHECK(has(picture, "module not found: ghost"));
    CHECK(has(picture, "what .* connects is not known"));
    CHECK_FALSE(has(picture, "no driver"));
    CHECK_FALSE(has(picture, "without a driver"));
}

TEST_CASE("diagram: a port the module does not have is reported", "[diagram]") {
    CHECK(has(draw(kGate + "module top (input a);\n  gate u (.nope(a));\nendmodule\n"),
              "module gate has no port nope"));
    CHECK(has(draw(kGate + "module top (input a);\n  gate u (a, a, , a);\nendmodule\n"),
              "more connections than module gate has ports"));
}

TEST_CASE("diagram: instance arrays and generate", "[diagram]") {
    const std::string text = kGate + "module top #(parameter N = 4, parameter T = 0)\n"
                                     "  (input [N-1:0] a, b, output [N-1:0] y, output z);\n"
                                     "  gate u_arr [N-1:0] (.a(a), .b(b), .y(y));\n"
                                     "  for (genvar i = 0; i < N; i++) begin : g_l\n"
                                     "    wire n;\n"
                                     "    gate u (.a(a[i]), .b(b[i]), .y(n));\n"
                                     "  end\n"
                                     "  if (T == 1) begin : g_t\n    assign z = a[0] ^ b[0];\n"
                                     "  end else begin : g_f\n    assign z = g_l[0].n & a[1];\n  end\n"
                                     "  case (N) 1: gate c1 (a[0], b[0], ); 2, 3: gate c2 (a[0], b[0], );\n"
                                     "    default: gate c3 (a[0], b[0], ); endcase\n"
                                     "endmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    const auto all = wires(text, 1);
    CHECK(all.contains("u_arr[N-1:0].a i a[N-1:0]"));
    CHECK(all.contains("g_l.u.a i a[i]"));
    CHECK(all.contains("g_l.u.y o g_l.n"));
    CHECK(all.contains("comb i g_l.n"));
    CHECK(all.contains("comb o z => z"));
    CHECK(has(picture, "for i=0; i<N; i++"));
    CHECK(has(picture, "case (N) 1"));
    CHECK(has(picture, "case (N) 2.."));
    CHECK(has(picture, "case (N) default"));
    matches_model(model(text));
}

TEST_CASE("diagram: interfaces", "[diagram]") {
    const std::string bus = "interface bus_if (input clk);\n  logic valid; logic [7:0] data;\n"
                            "  modport m (output valid, data); modport s (input valid, data);\n"
                            "endinterface\n"
                            "module src (bus_if.m b); assign b.valid = 1'b1; endmodule\n"
                            "module dst (bus_if b, output v); assign v = b.valid; endmodule\n";
    const std::string text = "module top (input clk, output v, bus_if.s ext);\n"
                             "  bus_if b (.clk(clk));\n  src u_s (.b(b.m));\n"
                             "  dst u_d (.b(b), .v(v));\n  dst u_e (.b(ext), .v());\nendmodule\n" + bus;
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(wires(text) == Set{"b.clk i clk", "b.(all) b b", "u_s.b b b.m", "u_d.b b b", "u_d.v o v => v",
                             "u_e.b b ext:bus_if.s"});
    CHECK(has(picture, "[interface]"));
}

// ── Logic ────────────────────────────────────────────────────────────────────

TEST_CASE("diagram: logic is one block per kind and clock", "[diagram]") {
    const std::string text =
        "module m (input clk, clk2, rst_n, input [3:0] a, b, output reg [3:0] q, r, s, output reg l);\n"
        "  reg [3:0] c, n;\n"
        "  always @(posedge clk or negedge rst_n) if (!rst_n) q <= 0; else q <= n;\n"
        "  always @(posedge clk or negedge rst_n) if (!rst_n) c <= 0; else c <= c + 1;\n"
        "  always @(posedge clk2) r <= a;\n"
        "  always @* n = a + b;\n  always_comb s = c;\n"
        "  always_latch if (a[0]) l = b[0];\n"
        "endmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(wires(text) == Set{"regs i n[3:0]", "regs o q[3:0] => q[3:0]", "regs o c[3:0]",
                             "regs2 i a[3:0]", "regs2 o r[3:0] => r[3:0]", "comb i a[3:0]",
                             "comb i b[3:0]", "comb o n[3:0]", "comb i c[3:0]",
                             "comb o s[3:0] => s[3:0]", "latches i a[3:0]", "latches i b[3:0]",
                             "latches o l => l"});
    CHECK(has(picture, "@(posedge clk,"));
    CHECK(has(picture, "  negedge rst_n)"));
    CHECK(has(picture, "regs2 @(posedge clk2)"));
    CHECK(has(picture, "async reset, active low -> regs"));
    CHECK(has(picture, "clock, rising edge -> regs2"));
}

TEST_CASE("diagram: what only a block itself uses is listed in it", "[diagram]") {
    const std::string text = "module m (input clk, input a, output reg q);\n  reg [1:0] s;\n"
                             "  always @(posedge clk) begin s <= s + a; q <= s[1]; end\nendmodule\n";
    CHECK_WIRES(text, {"regs i a", "regs o q => q"});
    CHECK(has(draw(text), "internal: s"));
}

TEST_CASE("diagram: subroutines, loops and local variables", "[diagram]") {
    const std::string text =
        "module m (input [7:0] a, b, output logic [7:0] y, z, output logic p);\n"
        "  logic [7:0] g;\n"
        "  function automatic logic [7:0] f(input logic [7:0] x); logic t; t = x[0]; return x ^ g ^ t; endfunction\n"
        "  task automatic put(output logic [7:0] o, input logic [7:0] i); o = i; endtask\n"
        "  always_comb begin int k; k = 0; y = f(a); for (int i = 0; i < 8; i++) p = a[i]; end\n"
        "  always_comb put(z, b);\n  assign g = 8'h1;\nendmodule\n";
    CHECK_WIRES(text, {"comb i a[7:0]", "comb i b[7:0]", "comb o y[7:0] => y[7:0]",
                       "comb o z[7:0] => z[7:0]", "comb o p => p"});
    CHECK(has(draw(text), "internal: g"));
}

TEST_CASE("diagram: an assign of a whole signal is one wire with two names", "[diagram]") {
    const std::string text = kGate + "module top (input a, b, output y);\n  wire n, k;\n"
                                     "  gate u (.a(k), .b(b), .y(n));\n  assign k = a;\n"
                                     "  assign y = n;\nendmodule\n";
    CHECK(wires(text, 1) == Set{"u.a i a", "u.b i b", "u.y o n => y"});
    CHECK(has(draw(text), "one wire, two names: y = n, k = a"));
    // Not when the widths may differ, or something else drives it too.
    CHECK_WIRES("module m (input [3:0] a, output y);\n  assign y = a;\nendmodule\n",
                {"comb i a[3:0]", "comb o y => y"});
    CHECK_WIRES("module m (input a, b, output y);\n  assign y = a;\n  assign y = b;\nendmodule\n",
                {"comb i a", "comb i b", "comb o y => y"});
    // Nor in a loop.
    const auto loop = draw("module m;\n  wire a, b;\n  assign a = b;\n  assign b = a;\nendmodule\n");
    CHECK(has(loop, "two names: a = b"));
    CHECK(has(loop, "internal: b"));
}

TEST_CASE("diagram: wires without a driver or a reader say so", "[diagram]") {
    const std::string text = kGate + "module top (input a, spare, output y, z);\n  wire n, m;\n"
                                     "  reg k = 1'b1;\n"
                                     "  gate u (.a(n), .b(k), .y(m));\n  assign y = a & a;\nendmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(has(picture, "n (no driver)"));
    CHECK(has(picture, "k (initial value)"));
    CHECK(has(picture, "m (not read)"));
    CHECK(has(picture, "outputs without a driver: z"));
    CHECK(has(picture, "ports no block uses: spare"));
}

TEST_CASE("diagram: names that are not signals are no wires", "[diagram]") {
    CHECK_WIRES("package p; localparam W = 3; typedef enum {IDLE, RUN} st_t; endpackage\n"
                "module m import p::*; #(parameter P = 1) (input [1:0] a, output logic y);\n"
                "  localparam L = 2; typedef enum logic {A, B} e_t; genvar g;\n"
                "  always_comb y = (a == L) & P & A & W & IDLE & p::RUN & $bits(a);\nendmodule\n",
                {"comb i a[1:0]", "comb o y => y"});
    CHECK(has(draw("module m (output y);\n  assign y = WHO_KNOWS;\nendmodule\n"),
              "not declared in this file or an indexed package: WHO_KNOWS"));
}

TEST_CASE("diagram: gates and implicit nets", "[diagram]") {
    CHECK_WIRES("module m (input a, b, output y);\n  and g1 (n, a, b);\n  not (y, n);\nendmodule\n",
                {"comb i a", "comb i b", "comb o y => y"});
    const std::string text = "module top (input a, output y);\n  gate u (a, a, n);\n"
                             "  gate v (n, a, y);\nendmodule\n" + kGate;
    CHECK(wires(text) == Set{"u.a i a", "u.b i a", "u.y o n", "v.a i n", "v.b i a", "v.y o y => y"});
}

TEST_CASE("diagram: inout ports", "[diagram]") {
    const std::string text = "module pad (inout p, input o, output i); assign i = p; assign p = o; endmodule\n"
                             "module top (inout io, input o, output i);\n  pad u (.p(io), .o(o), .i(i));\n"
                             "endmodule\n";
    CHECK(wires(text, 1) == Set{"u.p b io", "u.o i o", "u.i o i => i"});
}

// ── Clocks, FIFOs, synchronizers ─────────────────────────────────────────────

TEST_CASE("diagram: a clock is one because a register uses it", "[diagram]") {
    const std::string text = "module pll (input ref_i, output fast); assign fast = ref_i; endmodule\n" +
                             kLeaf +
                             "module wrap (input ck, input rn, input [7:0] i, output [7:0] o);\n"
                             "  leaf u (.clk(ck), .rst_n(rn), .d(i), .q(o));\nendmodule\n"
                             "module top (input osc, clk_not_really, rn, input [7:0] d, output [7:0] q, output e);\n"
                             "  wire fast;\n  pll u_pll (.ref_i(osc), .fast(fast));\n"
                             "  wrap u_w (.ck(fast), .rn(rn), .i(d), .o(q));\n"
                             "  assign e = clk_not_really & fast;\nendmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    const auto top = wires(text, 3);
    CHECK(top.contains("u_w.ck clk fast"));
    CHECK(top.contains("u_w.rn clk rn"));
    CHECK(top.contains("comb i clk_not_really")); // a name proves nothing
    CHECK(top.contains("comb i fast"));
    CHECK(has(picture, "fast: clock, rising edge, from u_pll -> u_w"));
    CHECK(has(picture, "async reset, active low -> u_w"));
}

namespace {
const std::string kSync2 = "module sync2 (input ck, input d, output q);\n  reg [1:0] s;\n"
                           "  always @(posedge ck) s <= {s[0], d};\n  assign q = s[1];\nendmodule\n";
}

TEST_CASE("diagram: a synchronizer needs two clocks", "[diagram]") {
    const std::string head = kSync2 + "module top (input a, b, input d, output q);\n  reg r;\n"
                                      "  sync2 u (.ck(b), .d(r), .q(q));\n";
    CHECK(has(draw(head + "  always @(posedge a) r <= d;\nendmodule\n"),
              "[synchronizer?]"));
    // Same clock, or a source nobody can place: only what it is.
    for (const std::string body : {"  always @(posedge b) r <= d;\n", "  always @* r = d;\n"}) {
        const auto picture = draw(head + body + "endmodule\n");
        INFO(joined(picture));
        CHECK(has(picture, "[2 flops in a row]"));
        CHECK_FALSE(has(picture, "synchronizer"));
    }
}

TEST_CASE("diagram: a FIFO is a memory with two pointers", "[diagram]") {
    const std::string fifo =
        "module q1 (input clk, rst_n, push, pop, input [7:0] di, output [7:0] dout, output empty);\n"
        "  reg [7:0] mem [0:3]; reg [1:0] wp, rp;\n"
        "  always @(posedge clk or negedge rst_n)\n"
        "    if (!rst_n) begin wp <= 0; rp <= 0; end\n"
        "    else begin if (push) wp <= wp + 1; if (pop) rp <= rp + 1; end\n"
        "  always @(posedge clk) if (push) mem[wp] <= di;\n"
        "  assign dout = mem[rp];\n  assign empty = wp == rp;\nendmodule\n";
    const std::string top = "module top (input c, r, a, b, input [7:0] d, output [7:0] q);\n"
                            "  q1 u (c, r, a, b, d, q);\n  not_a_fifo v (c, d);\nendmodule\n";
    const auto picture = draw(top + fifo + "module not_a_fifo (input clk, input [7:0] d);\n"
                                           "  reg [7:0] mem [0:3]; always @(posedge clk) mem[0] <= d;\nendmodule\n");
    INFO(joined(picture));
    CHECK(has(picture, "[FIFO]"));
    CHECK(has(picture, "module q1 [FIFO]"));
    CHECK_FALSE(has(picture, "not_a_fifo [FIFO]"));
}

// ── Buffers as they are while typing ─────────────────────────────────────────

TEST_CASE("diagram: broken code still draws and says where", "[diagram]") {
    const auto picture = draw(kGate + "module top (input a, output y);\n  wire n;\n"
                                      "  gate u (.a(a), .b(a), .y(n));\n  assign y = n &;\n"
                                      "  gate v (.a(n), .b(\nendmodule\n");
    INFO(joined(picture));
    CHECK(has(picture, "syntax error at line"));
    CHECK(has(picture, "u : gate"));
}

TEST_CASE("diagram: any prefix of a file can be drawn", "[diagram]") {
    const std::string text = kLeaf + "module top (input clk, r, input [7:0] a, output [7:0] z);\n"
                                     "  if (1) begin : g leaf u (.clk, .rst_n(r), .d(a), .q(z)); end\n"
                                     "  function f(input x); return x & a[0]; endfunction\n"
                                     "  always_comb for (int i = 0; i < 2; i++) if (f(1)) ;\nendmodule\n";
    for (size_t length = 0; length < text.size(); length += 3) {
        INFO(text.substr(0, length));
        const auto picture = draw(text.substr(0, length));
        CHECK_FALSE(picture.lines.empty());
    }
}

TEST_CASE("diagram: ifdefs and macros", "[diagram]") {
    const std::string text = "`define NET n\n`define MAKE(i, o) gate u_m (.a(i), .b(i), .y(o));\n" + kGate +
                             "module top (input a, output y);\n  wire n;\n  `MAKE(a, `NET)\n"
                             "`ifdef FAST\n  assign y = a;\n`else\n  assign y = !n;\n`endif\nendmodule\n";
    CHECK(wires(text, 1) == Set{"u_m.a i a", "u_m.b i a", "u_m.y o n", "comb i n", "comb o y => y"});
    CHECK(has(draw(text), "code an `ifdef leaves out is not drawn: line 9"));
}

TEST_CASE("diagram: CRLF draws the same", "[diagram]") {
    const std::string text = kLeaf + "module top (input clk, r, input [7:0] a, output [7:0] z);\n"
                                     "  leaf u (.clk, .rst_n(r), .d(a), .q(z));\nendmodule\n";
    std::string crlf;
    for (const char c : text)
        crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
    CHECK(draw(text).lines == draw(crlf).lines);
}

TEST_CASE("diagram: bind and alias are named as not drawn", "[diagram]") {
    const auto picture = draw(kGate + "module top (input a);\n  wire n, m;\n  alias n = m;\n"
                                      "  bind gate gate u_b (.a(a), .b(a), .y());\nendmodule\n");
    CHECK(has(picture, "alias is not drawn: line 6"));
    CHECK(has(picture, "bind is not drawn: line 7"));
}

// ── Large modules ────────────────────────────────────────────────────────────

namespace {

std::string wide_module(int ports) {
    std::string text = "module wide (input clk";
    for (int i = 0; i < ports; ++i)
        text += ", input [7:0] in_" + std::to_string(i);
    text += ", output reg [7:0] q);\n  always @(posedge clk) q <= in_0";
    for (int i = 1; i < ports; ++i)
        text += " ^ in_" + std::to_string(i);
    return text + ";\nendmodule\n";
}

} // namespace

TEST_CASE("diagram: many ports are summed up, and full shows them", "[diagram]") {
    const auto text = wide_module(40);
    const auto overview = draw(text, {.width = 100});
    INFO(joined(overview));
    CHECK(has(overview, "in_10[7:0]"));
    CHECK(has(overview, "+29 more"));
    CHECK(has(overview, "full shows all"));
    CHECK(overview.lines.size() < 30);
    CHECK(has(draw(text), "in_39[7:0]"));
    CHECK_FALSE(has(draw(text), "full shows all"));
}

TEST_CASE("diagram: wires with the same ends are one bus in the overview", "[diagram]") {
    std::string ports, connect;
    for (int i = 0; i < 6; ++i) {
        ports += (i ? ", " : "") + std::string("s") + std::to_string(i);
        connect += (i ? ", " : "") + std::string(".s") + std::to_string(i) + "(w" + std::to_string(i) + ")";
    }
    const std::string text = "module a (output " + ports + "); endmodule\nmodule b (input " + ports +
                             "); endmodule\nmodule top;\n  wire w0, w1, w2, w3, w4, w5;\n  a u_a (" +
                             connect + ");\n  b u_b (" + connect + ");\nendmodule\n";
    const auto overview = draw(text, {.width = 120});
    INFO(joined(overview));
    CHECK(has(overview, "w0 +5"));
    CHECK(has(overview, "5 more") == false);
    CHECK(has(overview, "+N on a wire"));
    CHECK_FALSE(has(overview, "w3"));
    CHECK(has(draw(text), "w3"));
    matches_model(model(text));
}

TEST_CASE("diagram: the overview fits the window", "[diagram]") {
    std::string text = kLeaf + "module top (input clk_with_a_long_name_i, input rst_with_a_long_name_ni,\n"
                               "  input [7:0] data_with_a_very_long_name_from_somewhere_i, output [7:0] result_with_a_long_name_o);\n";
    for (int i = 0; i < 30; ++i)
        text += "  logic [7:0] a_long_internal_wire_name_" + std::to_string(i) + ";\n";
    for (int i = 0; i < 30; ++i)
        text += "  leaf u_instance_with_a_long_name_" + std::to_string(i) +
                " (clk_with_a_long_name_i, rst_with_a_long_name_ni, " +
                (i ? "a_long_internal_wire_name_" + std::to_string(i * 7 % i)
                   : "data_with_a_very_long_name_from_somewhere_i") +
                ", a_long_internal_wire_name_" + std::to_string(i) + ");\n";
    text += "  assign result_with_a_long_name_o = a_long_internal_wire_name_29;\nendmodule\n";
    for (const int width : {0, 80, 100, 160}) {
        const auto picture = draw(text, {.width = width});
        INFO(width << "\n" << joined(picture));
        for (const auto& line : picture.lines)
            CHECK(line.size() <= size_t(std::max(width, diagram::kMinWidth)));
    }
    matches_model(model(text));
}

TEST_CASE("diagram: blocks beyond the limit are named, with their wires", "[diagram]") {
    std::string text = kGate + "module top (input a, output y);\n";
    for (int i = 0; i < 80; ++i)
        text += "  wire n" + std::to_string(i) + ";\n  gate u" + std::to_string(i) + " (" +
                (i ? "n" + std::to_string(i - 1) : "a") + ", a, n" + std::to_string(i) + ");\n";
    text += "  gate last (n0, a, y);\nendmodule\n";
    const auto picture = draw(text, {.width = 120});
    INFO(joined(picture));
    CHECK(has(picture, "21 more blocks are not drawn: u60, u61"));
    CHECK(has(picture, "n0 >u1 >last"));
    CHECK(has(picture, "n59 >u60"));
    CHECK(has(picture, "outputs of blocks that are not drawn: y from last"));
    CHECK_FALSE(has(draw(text), "not drawn"));
}

TEST_CASE("diagram: random netlists are drawn as they are", "[diagram]") {
    std::mt19937 random(20);
    const auto pick = [&](int below) { return int(random() % unsigned(below)); };
    for (int round = 0; round < 60; ++round) {
        const int nets = 2 + pick(40);
        const int blocks = 1 + pick(25);
        std::string text = "module cell3 (input [3:0] a, input b, inout c, output d, output [1:0] e);\nendmodule\n"
                           "module top (input i0, i1, inout x0, output o0, o1);\n";
        const auto net = [&] {
            const int n = pick(nets + 5);
            const char* ports[] = {"i0", "i1", "x0", "o0", "o1"};
            return n < 5 ? std::string(ports[n]) : "n" + std::to_string(n - 5);
        };
        for (int i = 0; i < nets; ++i)
            text += "  wire " + std::string(pick(2) ? "[3:0] " : "") + "n" + std::to_string(i) + ";\n";
        for (int i = 0; i < blocks; ++i) {
            text += "  cell3 u" + std::to_string(i) + " (.a(" + net() + "), .b(" + net() + "[1]), .c(" +
                    net() + "), .d(" + net() + "), .e({" + net() + ", " + net() + "}));\n";
            if (!pick(4))
                text += "  assign " + net() + " = " + net() + (pick(2) ? "" : " ^ " + net()) + ";\n";
            if (!pick(6))
                text += "  always @(posedge " + net() + ") " + net() + " <= " + net() + ";\n";
        }
        text += "endmodule\n";
        INFO(text);
        matches_model(model(text));
    }
}

// ── The command ──────────────────────────────────────────────────────────────

TEST_CASE("diagram: the answer of the command", "[diagram]") {
    Analyzer analyzer;
    CHECK(diagram::provide_diagram(analyzer, kUri, {}) == "null");
    analyzer.open(kUri, kGate);
    const auto json = diagram::provide_diagram(analyzer, kUri, {});
    CHECK(json.starts_with("{\"lines\":[\"- one bit"));
    CHECK(json.find("\"modules\":[{\"name\":\"gate\",\"row\":3,") != std::string::npos);
    CHECK(json.find("\"blocks\":[{\"name\":\"comb\"") != std::string::npos);
}

TEST_CASE("diagram: modules of other files come from the index", "[diagram]") {
    const auto root = fs::temp_directory_path() / "lazyverilog-diagram-project";
    fs::remove_all(root);
    fs::create_directories(root);
    const auto write = [&](const std::string& name, const std::string& text) {
        std::ofstream(root / name, std::ios::binary) << text;
        return (root / name).string();
    };
    const auto leaf = write("leaf.sv", kLeaf);
    const auto wrap = write("wrap.sv", "module wrap (input ck, rn, input [7:0] i, output [7:0] o);\n"
                                       "  leaf u (.clk(ck), .rst_n(rn), .d(i), .q(o));\nendmodule\n");
    const auto sync = write("sync2.sv", kSync2);
    const auto pkg = write("pkg.sv", "package cfg; typedef enum {ON, OFF} sw_t; localparam Z = 1; endpackage\n");
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({leaf, wrap, sync, pkg});
    analyzer.wait_for_background_index_idle();
    const auto modules = model("module top import cfg::*; (input c, c2, r, input [7:0] d, output [7:0] q, output s, t);\n"
                               "  reg f;\n  wrap u (c, r, d, q);\n  always @(posedge c) f <= d[0];\n"
                               "  sync2 v (.ck(c2), .d(f), .q(s));\n  assign t = f & ON & Z;\nendmodule\n",
                               analyzer);
    const auto picture = diagram::render(modules, {.width = 120, .full = true});
    INFO(joined(picture));
    CHECK(wires(diagram_trace::trace(picture, 0)) ==
          Set{"u.ck clk c", "u.rn clk r", "u.i i d[7:0]", "u.o o q[7:0] => q[7:0]", "regs i d[7:0]",
              "regs o f", "v.ck clk c2", "v.d i f", "v.q o s => s", "comb i f", "comb o t => t"});
    CHECK(has(picture, "[2 flops in a row: c -> c2]"));
    CHECK(has(picture, "[synchronizer?]"));
    REQUIRE(picture.blocks.size() == 4);
    CHECK(picture.blocks[0].def_uri == uri_from_path(wrap));
    matches_model(modules);
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST_CASE("diagram: drawing scales with the size of the module", "[diagram][scaling]") {
    // A ratio to a quarter of the same input, never a time.
    const auto text_of = [](int blocks) {
        std::string text = kGate + "module top (input a, output y);\n";
        for (int i = 0; i < blocks; ++i)
            text += "  wire n" + std::to_string(i) + ";\n  gate u" + std::to_string(i) + " (" +
                    (i ? "n" + std::to_string(i / 2) : "a") + ", a, n" + std::to_string(i) +
                    ");\n  assign m" + std::to_string(i) + " = n" + std::to_string(i) + " & a;\n";
        return text + "endmodule\n";
    };
    const auto drawing = [&](Analyzer& analyzer, int blocks) {
        analyzer.open(kUri, text_of(blocks));
        return [&analyzer, state = analyzer.get_state(kUri)] {
            return scaling::cost([&] {
                diagram::render(diagram::read_modules(analyzer, state),
                                {.width = 120, .full = true});
            });
        };
    };
    Analyzer small, large;
    scaling::check("diagram", 2.0, 4, drawing(small, 500), drawing(large, 2000));
}

// ── Found in review: each was drawn wrong, or left out without a word ────────

TEST_CASE("diagram: a block that drives a part of a net still reads the rest", "[diagram]") {
    CHECK_WIRES("module m (input clk, a, output reg q);\n  logic [1:0] s;\n  assign s[0] = a;\n"
                "  always_ff @(posedge clk) begin s[1] <= s[0]; q <= s[1]; end\nendmodule\n",
                ({"comb i a", "comb o s[1:0]", "regs i s[1:0]", "regs o s[1:0]", "regs o q => q"}));
    CHECK(wires("module m (inout pad, input d, oe, output i);\n  assign pad = oe ? d : 1'bz;\n"
                "  assign i = pad & oe;\nendmodule\n")
              .contains("comb i pad"));
    CHECK(wires("interface b_if; logic d, r; endinterface\n"
                "module m (b_if b, input a, output y);\n  assign b.d = a;\n  assign y = !b.r;\n"
                "endmodule\n", 1)
              .contains("comb i b:b_if"));
}

TEST_CASE("diagram: a clock handed down in parentheses is one in any file", "[diagram]") {
    const std::string mid = "module mid (input c, d, output q);\n"
                            "  leaf u (.ck((c)), .d(d), .q(q));\nendmodule\n"
                            "module leaf (input ck, d, output reg q);\n"
                            "  always @(posedge ck) q <= d;\nendmodule\n";
    const std::string top = "module top (input k, a, output z);\n"
                            "  mid m (.c(k), .d(a), .q(z));\nendmodule\n";
    const auto path = fs::temp_directory_path() / "lazyverilog-diagram-paren.sv";
    std::ofstream(path, std::ios::binary) << mid;
    const auto drawn = [](const std::vector<diagram::Module>& modules) {
        const auto picture = diagram::render(modules, {.width = 120, .full = true});
        INFO(joined(picture));
        return wires(diagram_trace::trace(picture, 0));
    };
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    const Set expected{"m.c clk k", "m.d i a", "m.q o z => z"};
    CHECK(drawn(model(top, analyzer)) == expected);
    CHECK(drawn(model(top + mid)) == expected);
    fs::remove(path);
}

TEST_CASE("diagram: data beside a clock of the same net", "[diagram]") {
    const std::string text = "interface b_if; logic clk, rst_n, data; endinterface\n"
                             "module m (b_if b, output reg q);\n"
                             "  always_ff @(posedge b.clk or negedge b.rst_n)\n"
                             "    if (!b.rst_n) q <= 0; else q <= b.data;\nendmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(has(picture, "b.clk: clock, rising edge -> regs"));
    CHECK(has(picture, "b.rst_n: async reset, active low -> regs"));
    CHECK(wires(text, 1).contains("regs i b:b_if"));
    // The reset alone is no use of the interface as data.
    CHECK_FALSE(wires("interface b_if; logic clk, rst_n; endinterface\n"
                      "module m (b_if b, input d, output reg q);\n"
                      "  always_ff @(posedge b.clk or negedge b.rst_n)\n"
                      "    if (!b.rst_n) q <= 0; else q <= d;\nendmodule\n", 1)
                    .contains("regs i b:b_if"));
    CHECK(wires("module m (input [1:0] v, output reg q);\n"
                "  always @(posedge v[0]) q <= v[1];\nendmodule\n")
              .contains("regs i v[1:0]"));
}

TEST_CASE("diagram: arguments go the way the subroutine declares", "[diagram]") {
    const std::string package =
        "package p;\n  task split(input [7:0] a, output [3:0] hi, lo); endtask\n"
        "  function automatic logic f(logic x); return x; endfunction\nendpackage\n";
    for (const std::string call : {"p::split(a, hi, lo);", "split(a, hi, lo);",
                                   "split(.lo(lo), .a(a), .hi(hi));"}) {
        INFO(call);
        CHECK_WIRES(package + "module m import p::*; (input [7:0] a, output logic [3:0] hi, lo);\n"
                              "  always_comb " + call + "\nendmodule\n",
                    ({"comb i a[7:0]", "comb o hi[3:0] => hi[3:0]", "comb o lo[3:0] => lo[3:0]"}));
    }
    CHECK_WIRES("module m (input a, output logic y);\n"
                "  import \"DPI-C\" function void c_fn(input bit a, output bit y);\n"
                "  always_comb c_fn(a, y);\nendmodule\n",
                ({"comb i a", "comb o y => y"}));

    // Not known is said, never guessed.
    const auto unknown = draw("module m (input a, output logic y);\n"
                              "  always_comb nowhere::go(a, y);\nendmodule\n");
    INFO(joined(unknown));
    CHECK(has(unknown, "what these do with their arguments is not known (-?-): nowhere::go"));
    CHECK_FALSE(has(unknown, "outputs without a driver"));
    CHECK(wires("interface b_if; logic d; task wr(input x); d = x; endtask endinterface\n"
                "module m (b_if b, input v);\n  always_comb b.wr(v);\nendmodule\n", 1)
              .contains("comb ? b:b_if"));
    CHECK(wires("module m (input clk, input [7:0] d);\n  logic [7:0] q[$];\n"
                "  always @(posedge clk) q.push_back(d);\nendmodule\n")
              .contains("regs i d[7:0]"));
}

TEST_CASE("diagram: generate branches with one label", "[diagram]") {
    const std::string leaf = "module leaf (input a, output y); assign y = a; endmodule\n";
    const std::string text =
        "module m #(A = 1) (input x, y, output o);\n"
        "  if (A) begin : g logic t; leaf u(.a(x), .y(t)); end\n"
        "  else begin : g logic t; leaf u(.a(y), .y(t)); end\n"
        "  leaf v(.a(g.t), .y(o));\nendmodule\n" + leaf;
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK_FALSE(has(picture, "not read"));
    size_t reads = 0;
    const auto traced = diagram_trace::trace(picture, 0);
    for (const auto& block : traced.blocks)
        if (block.name == "v")
            reads = size_t(std::count_if(block.wires.begin(), block.wires.end(),
                                         [](const auto& wire) { return wire.pin == "a"; }));
    CHECK(reads == 2);
}

TEST_CASE("diagram: event controls with iff and edge", "[diagram]") {
    const auto gated = draw("module m (input clk, en, d, output reg q);\n"
                            "  always_ff @(posedge clk iff en) q <= d;\nendmodule\n");
    INFO(joined(gated));
    CHECK(has(gated, "iff en"));
    CHECK_FALSE(has(gated, "ports no block uses"));
    CHECK(wires("module m (input clk, en, d, output reg q);\n"
                "  always_ff @(posedge clk iff en) q <= d;\nendmodule\n")
              .contains("regs i en"));
    const auto both = draw("module m (input clk, d, output reg q);\n"
                           "  always @(edge clk) q <= d;\nendmodule\n");
    INFO(joined(both));
    CHECK(has(both, "clock, both edges -> regs"));
}

TEST_CASE("diagram: an output connected to an assignment pattern", "[diagram]") {
    CHECK_WIRES("module m (input clk, output a, b);\n  two u (.clk(clk), .q('{a, b}));\nendmodule\n"
                "module two (input clk, output logic q [2]);\n"
                "  always_ff @(posedge clk) q <= q;\nendmodule\n",
                ({"u.clk clk clk", "u.q o a* => a", "u.q o b* => b"}));
}

TEST_CASE("diagram: the synchronizer is where its last flop is", "[diagram]") {
    const std::string text =
        "module m (input clk, clkb, rst_n, d, n, output q, output reg k);\n  reg src, s1, s2;\n"
        "  always @(posedge clk) k <= n;\n  always @(posedge clkb) src <= d;\n"
        "  always @(posedge clk or negedge rst_n)\n"
        "    if (!rst_n) {s2, s1} <= 0; else begin s1 <= src; s2 <= s1; end\n"
        "  assign q = s2;\nendmodule\n";
    const auto modules = model(text);
    INFO(joined(draw(text)));
    REQUIRE(modules[0].blocks.size() >= 3);
    CHECK(modules[0].blocks[0].marks.empty());
    CHECK(modules[0].blocks[2].marks ==
          std::vector<std::string>{"2 flops in a row: clkb -> clk (src to s2)",
                                   "synchronizer? (src to s2)"});

    // One clock under two names, or one made of the other, is no crossing.
    for (const std::string made : {"wire ck = clk;", "wire ck; assign ck = ~clk;",
                                   "wire ck; buf (ck, clk);", "wire ck; pll u (clk, ck);"}) {
        const auto picture =
            draw("module m (input clk, d, output reg s2);\n  " + made + "\n  reg src, s1;\n"
                 "  always @(posedge clk) src <= d;\n"
                 "  always @(posedge ck) begin s1 <= src; s2 <= s1; end\nendmodule\n");
        INFO(joined(picture));
        CHECK_FALSE(has(picture, "synchronizer"));
    }
}

TEST_CASE("diagram: signals from outside the module are named", "[diagram]") {
    const auto picture =
        draw("logic glob;\npackage p; logic v; parameter K = 1; endpackage\n"
             "module m (input a, output [5:0] y);\n  assign y[0] = a & glob;\n"
             "  assign y[1] = $root.tb.sig;\n  assign y[2] = $unit::glob;\n"
             "  assign y[3] = cfg::en;\n  assign y[4] = p::v;\n  assign y[5] = p::K;\nendmodule\n");
    INFO(joined(picture));
    CHECK(has(picture, "signals from outside the module, not drawn:"));
    for (const auto* name : {"glob", "$root.tb.sig", "$unit::glob", "cfg::en (package not found)", "p::v"})
        CHECK(has(picture, name));
    CHECK_FALSE(has(picture, "p::K"));
    CHECK(wires("module m (input a, en, output y);\n  let f(x) = x & en;\n  assign y = f(a);\n"
                "endmodule\n") == Set{"comb i a", "comb i en", "comb o y => y"});
    CHECK(has(draw("module m (input clk, a);\n  clocking c @(posedge clk); input a; endclocking\n"
                   "endmodule\n"),
              "clocking block is not drawn: line 2"));
    const auto nested = draw("module m (output t);\n  module inner; assign t = 1; endmodule\n"
                             "  inner u();\nendmodule\n");
    INFO(joined(nested));
    CHECK(has(nested, "what a nested module shares with this one is not drawn: line 2"));
    CHECK(has(nested, "nested: names of the module around it are not resolved"));
}

TEST_CASE("diagram: outside names of ports, and clocks through positional lists", "[diagram]") {
    CHECK_WIRES("module m (input x, output y);\n  oldp u (.p(x), .o(y));\nendmodule\n"
                "module oldp (.p(a), .o(b)); input a; output b; assign b = a; endmodule\n",
                ({"u.p i x", "u.o o y => y"}));
    CHECK_WIRES("module m (input clk, d, output q);\n  mid u (.clk(clk), .d(d), .q(q));\nendmodule\n"
                "module mid (input clk, d, output q); leaf l (clk, d, q); endmodule\n"
                "module leaf (input ck, d, output reg q); always @(posedge ck) q <= d; endmodule\n",
                ({"u.clk clk clk", "u.d i d", "u.q o q => q"}));
}

TEST_CASE("diagram: subroutines that call each other", "[diagram]") {
    CHECK_WIRES("module m (input a, b, input [1:0] n, output logic x, z);\n"
                "  function automatic logic f(int k); return k ? g(k - 1) : a; endfunction\n"
                "  function automatic logic g(int k); return k ? f(k - 1) : b; endfunction\n"
                "  always_comb x = f(n);\n  always_latch z = g(n);\nendmodule\n",
                ({"comb i a", "comb i b", "comb i n[1:0]", "comb o x => x", "latches i a",
                  "latches i b", "latches i n[1:0]", "latches o z => z"}));
}

TEST_CASE("diagram: a signal inside an instance has a dot before its name", "[diagram]") {
    CHECK(wires("module m (input x, output y, z);\n  leaf u (.a(x), .y(y));\n  assign z = u.a;\n"
                "endmodule\nmodule leaf (input a, output y); assign y = a; endmodule\n")
              .contains("u..a o u.a"));
}

// ── Found in review: the overview and full ───────────────────────────────────

TEST_CASE("diagram: remarks on a wire have room in every window", "[diagram]") {
    std::string text = "module src (output a_rather_long_pin_name_o); endmodule\n"
                       "module dst (input a_rather_long_pin_name_i); endmodule\n"
                       "module a_module_with_quite_a_long_name_for_a_narrow_window (input clk_i, d, output q);\n"
                       "  logic a_signal_that_nothing_reads, a_signal_that_nothing_drives;\n"
                       "  logic a_signal_with_a_value = 1'b1;\n"
                       "  src u_source_1 (a_signal_that_nothing_reads);\n"
                       "  dst u_sink_1 (a_signal_that_nothing_drives), u_sink_2 (a_signal_that_nothing_drives);\n"
                       "  dst u_sink_3 (a_signal_with_a_value);\n  assign q = d;\n";
    for (int i = 0; i < 8; ++i)
        text += "  logic net_" + std::to_string(i) + ";\n  gate g" + std::to_string(i) + " (net_" +
                std::to_string((i * 5 + 3) % 8) + ", d, net_" + std::to_string(i) + ");\n";
    text += "endmodule\n" + kGate;
    overviews_fit(text);
    const auto picture = draw(text, {.width = 80});
    INFO(joined(picture));
    CHECK((has(picture, "(not read)") || has(picture, "(unread)")));
    CHECK((has(picture, "(no driver)") || has(picture, "(undriven)")));
    CHECK((has(picture, "(initial value)") || has(picture, "(init)")));
}

TEST_CASE("diagram: a wire without a driver says so with many readers", "[diagram]") {
    // More shared wires than rails: some are named at their ends instead.
    std::string text = "module rd (input a); endmodule\nmodule top;\n";
    for (int i = 0; i < 40; ++i)
        text += "  wire w" + std::to_string(i) + ";\n";
    for (int k = 0; k < 2; ++k)
        for (int i = 0; i < 40; ++i)
            text += "  rd u" + std::to_string(k) + "_" + std::to_string(i) + " (w" + std::to_string(i) + ");\n";
    text += "endmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    size_t said = 0;
    for (const auto& line : picture.lines)
        said += line.find("(no driver)") != std::string::npos;
    CHECK(said == 80);
    matches_model(model(text));
}

TEST_CASE("diagram: constants drawn as one wire keep their remark", "[diagram]") {
    std::string text = "module k (input a, b, c, d, e, f); endmodule\nmodule top;\n";
    for (const char c : std::string("abcdef"))
        text += std::string("  logic v") + c + " = 1'b0;\n";
    text += "  k u (va, vb, vc, vd, ve, vf);\nendmodule\n";
    const auto picture = draw(text, {.width = 120});
    INFO(joined(picture));
    CHECK(has(picture, "(initial value)"));
    CHECK_FALSE(has(picture, "(no driver)"));
}

TEST_CASE("diagram: ports of blocks that are not drawn are all named", "[diagram]") {
    std::string text = "module six (input i, output a, b, c, d, e, f); endmodule\n"
                       "module top (input x, only_hidden, output oa, ob, oc, od, oe, of);\n";
    for (int i = 0; i < 100; ++i)
        text += "  six u" + std::to_string(i) + " (.i(x));\n";
    text += "  six last (only_hidden, oa, ob, oc, od, oe, of);\nendmodule\n";
    const auto picture = draw(text, {.width = 120});
    INFO(joined(picture));
    const auto notes = diagram_trace::trace(picture, 1).notes; // unwrapped
    for (const std::string name : {"oa", "ob", "oc", "od", "oe", "of"})
        CHECK(notes.find(name + " from last") != std::string::npos);
    CHECK(has(picture, "ports only those blocks use: only_hidden"));
}

TEST_CASE("diagram: full stays readable with nets that go everywhere", "[diagram]") {
    // Growth with the blocks, not with their square.
    const auto size_of = [](int blocks) {
        std::string text = "module rd (input ";
        for (int i = 0; i < 30; ++i)
            text += (i ? ", p" : "p") + std::to_string(i);
        text += "); endmodule\nmodule top;\n";
        for (int i = 0; i < 30; ++i)
            text += "  wire w" + std::to_string(i) + ";\n";
        for (int b = 0; b < blocks; ++b) {
            text += "  rd u" + std::to_string(b) + " (";
            for (int i = 0; i < 30; ++i)
                text += (i ? ", w" : "w") + std::to_string(i);
            text += ");\n";
        }
        return joined(draw(text + "endmodule\n")).size();
    };
    CHECK(double(size_of(80)) / double(size_of(20)) < 6);
    // A title is never cut in full.
    const std::string name(150, 'n');
    CHECK(has(draw("module " + name + "; endmodule\n"), "module " + name));
}

TEST_CASE("diagram: a file the parser gives up on says so", "[diagram]") {
    Analyzer analyzer;
    analyzer.open(kUri, "module m; endmodule\n");
    CHECK_FALSE(analyzer.parse_failed(kUri));
    analyzer.enqueue_parse(kUri, "module m (output y); assign y = " + std::string(20000, '(') + "1" +
                              std::string(20000, ')') + "; endmodule\n");
    std::string json;
    for (int i = 0; i < 100; ++i) {
        json = diagram::provide_diagram(analyzer, kUri, {});
        if (json != "{\"pending\":true}")
            break;
    }
    CHECK(json.find("could not be parsed") != std::string::npos);
    analyzer.enqueue_parse(kUri, "module m2; endmodule\n"); // and draws again afterwards
    for (int i = 0; i < 100; ++i) {
        json = diagram::provide_diagram(analyzer, kUri, {});
        if (json != "{\"pending\":true}")
            break;
    }
    CHECK(json.find("module m2") != std::string::npos);
}

TEST_CASE("diagram: an output that is a clock inside its module drives the wire", "[diagram]") {
    // Found on OpenTitan: the pin was listed as one more user of the clock.
    const std::string text = "module osc (input en, output clk_o); reg q; assign clk_o = en;\n"
                             "  always @(posedge clk_o) q <= !q;\nendmodule\n"
                             "module use_clk (input c, output reg q); always @(posedge c) q <= !q; endmodule\n"
                             "module top (input en, output clk_out, q);\n"
                             "  wire inner;\n  osc u_a (.en(en), .clk_o(clk_out));\n"
                             "  osc u_b (.en(en), .clk_o(inner));\n  use_clk u_c (.c(inner), .q(q));\nendmodule\n";
    const auto picture = draw(text);
    INFO(joined(picture));
    CHECK(wires(text, 2) == Set{"u_a.en clk en", "u_a.clk_o o clk_out => clk_out", "u_b.en clk en",
                                "u_b.clk_o o inner", "u_c.c clk inner", "u_c.q o q => q"});
    CHECK(has(picture, "inner: clock, rising edge, from u_b -> u_c"));
}

// ── Constructs that need no block or wire of their own kind ─────────────────

TEST_CASE("diagram: every way to write a value", "[diagram]") {
    const auto comb = [](const std::string& body, const std::string& decls = {}) {
        return "module m (input a, b, input [7:0] d, output logic [7:0] y, z);\n" + decls +
               "  always_comb begin " + body + " end\nendmodule\n";
    };
    const Set both = {"comb i a", "comb i d[7:0]", "comb o y[7:0] => y[7:0]", "comb o z[7:0] => z[7:0]"};
    CHECK(wires(comb("(y[3:0]) = d; y[7:4] = {4{a}}; z = 8'(d);")) == both);
    CHECK(wires(comb("{<<{y}} = d; z = a ? d : '0;")) == both);
    CHECK(wires(comb("'{0: y, 1: z} = '{0: d, 1: {8{a}}};")) == both);
    CHECK(wires(comb("y = d; y += a; z = d; z++;")) == both);
    CHECK(wires(comb("y = '0; foreach (d[i]) y[i] = d[i]; z = {8{a}};")) == both);
    CHECK(wires(comb("logic [7:0] t; automatic logic u = a; t = d; y = t; z = {8{u}};")) == both);
    CHECK(wires(comb("case (a) 1'b1: y = d; default: y = '0; endcase z = y;")) == both);
    CHECK(wires(comb("y = d; z = {8{a}}; assert (b);")) == both); // no wire to an assertion
    CHECK(wires(comb("y = d; z = {8{a}}; $display(\"%b\", b);"))
          == Set{"comb i a", "comb i b", "comb i d[7:0]", "comb o y[7:0] => y[7:0]",
                 "comb o z[7:0] => z[7:0]"});
    CHECK(wires(comb("y = q.or with (item & a); z = d;", "  logic [7:0] q [2] = '{0, 0};\n"))
              .contains("comb i a"));
}

TEST_CASE("diagram: system tasks that write their arguments", "[diagram]") {
    const auto found = wires("module m (input a);\n  logic [7:0] mem [4]; int n, r;\n"
                             "  initial begin $readmemh(\"f.hex\", mem); r = $sscanf(\"1\", \"%d\", n); end\n"
                             "  sink u (.m(mem[0]), .n(n), .r(r));\nendmodule\n"
                             "module sink (input [7:0] m, input int n, r); endmodule\n");
    CHECK(found.contains("u.m i mem[0]"));
    CHECK(std::count_if(found.begin(), found.end(), [](const auto& wire) {
              return wire.starts_with("initial o ");
          }) == 3);
}

TEST_CASE("diagram: generate regions, plain blocks and labels", "[diagram]") {
    const std::string sub = "module sub (input i, output o); assign o = i; endmodule\n";
    CHECK(wires("module m (input a, output y, z);\n  generate\n    if (1) begin : g\n      wire n;\n"
                "      sub u (.i(a), .o(n));\n      assign y = !n;\n    end\n  endgenerate\n"
                "  begin : h\n    sub v (.i(a), .o(z));\n  end\nendmodule\n" + sub) ==
          Set{"g.u.i i a", "g.u.o o g.n", "comb i g.n", "comb o y => y", "h.v.i i a", "h.v.o o z => z"});
}

TEST_CASE("diagram: what the file declares outside its modules", "[diagram]") {
    const std::string unit = "localparam W = 8;\ntypedef enum logic {IDLE, BUSY} st_t;\n"
                             "function automatic logic inv(input logic x); return !x; endfunction\n"
                             "const int LIMIT = 3;\nlogic shared;\n"
                             "package p; localparam K = 1; typedef logic [3:0] n_t; endpackage\nimport p::*;\n";
    const auto picture = draw(unit + "module m (input a, input n_t d, output y, z);\n"
                                     "  assign y = inv(a) & (W > LIMIT) & (K == IDLE);\n"
                                     "  assign z = shared & d[0];\nendmodule\n");
    INFO(joined(picture));
    const auto found = wires(diagram_trace::trace(picture, 0));
    CHECK(found == Set{"comb i a", "comb i d:n_t", "comb o y => y", "comb o z => z"});
    CHECK(has(picture, "shared")); // named below: it is not of this module
}

TEST_CASE("diagram: declarations of every kind", "[diagram]") {
    CHECK_WIRES("module m #(parameter type T = logic) (input wire logic a, input signed [3:0] s, output T y,\n"
                "    output struct packed {logic x; logic w;} r);\n"
                "  import p::*;\n  class c; int v; endclass\n  nettype real rn;\n  rn level = a;\n"
                "  wire w = !a, v = s[0];\n  assign y = w ^ v;\n  assign r = '{x: a, w: level};\nendmodule\n"
                "package p; endpackage\n",
                ({"comb i a", "comb i s[3:0]", "comb o y:T => y:T", "comb o r:struct => r:struct"}));
}

TEST_CASE("diagram: old headers with tasks and types", "[diagram]") {
    CHECK_WIRES("module m (a, d, y);\n  input wire a; input [3:0] d; output y; reg y;\n"
                "  task put; input v; output r; r = v; endtask\n"
                "  always @(a or d) put(a & d[0], y);\nendmodule\n",
                ({"comb i a", "comb i d[3:0]", "comb o y => y"}));
}

TEST_CASE("diagram: active-high and both-edge clocks and resets are told", "[diagram]") {
    const auto of = [](const std::string& events, const std::string& test) {
        return draw("module m (input c, r, d, output reg q);\n  always @(" + events + ") if (" + test +
                    ") q <= 0; else q <= d;\nendmodule\n");
    };
    CHECK(has(of("posedge c or posedge r", "r"), "async reset, active high -> regs"));
    CHECK(has(of("negedge c or negedge r", "!r"), "clock, falling edge -> regs"));
    CHECK(has(of("edge c", "d"), "clock, both edges -> regs"));
}

TEST_CASE("diagram: a FIFO with two clocks", "[diagram]") {
    const std::string sync = "module sync (input c, input [2:0] d, output reg [2:0] q);\n  reg [2:0] m;\n"
                             "  always @(posedge c) begin m <= d; q <= m; end\nendmodule\n";
    const auto picture = draw("module top (input wc, rc, w, r, input [7:0] d, output [7:0] q, output e);\n"
                              "  af u (wc, rc, w, r, d, q, e);\nendmodule\n"
                              "module af (input wc, rc, w, r, input [7:0] d, output [7:0] q, output e);\n"
                              "  reg [7:0] mem [0:3]; reg [2:0] wp, rp; wire [2:0] wg, ws;\n"
                              "  always @(posedge wc) if (w) begin mem[wp[1:0]] <= d; wp <= wp + 1; end\n"
                              "  always @(posedge rc) if (r) rp <= rp + 1;\n"
                              "  assign wg = wp ^ (wp >> 1);\n  sync s (.c(rc), .d(wg), .q(ws));\n"
                              "  assign e = ws == (rp ^ (rp >> 1));\n  assign q = mem[rp[1:0]];\nendmodule\n" + sync);
    INFO(joined(picture));
    CHECK(has(picture, "[FIFO, two clocks]"));
}

TEST_CASE("diagram: long lists and expressions are cut and said to be", "[diagram]") {
    std::string condition = "a";
    for (int i = 0; i < 40; ++i)
        condition += " && a";
    const auto cut = draw("module m (input a, output y);\n  if (" + condition +
                          ") begin : g sub u (.i(a), .o(y)); end\nendmodule\n"
                          "module sub (input i, output o); assign o = i; endmodule\n");
    INFO(joined(cut));
    CHECK(has(cut, "expressions over 60 characters are cut"));

    std::string many = "module m;\n";
    for (int i = 0; i < 20; ++i)
        many += "  nowhere" + std::to_string(i) + " u" + std::to_string(i) + " (.a(missing" +
                std::to_string(i) + "));\n";
    const auto picture = draw(many + "endmodule\n");
    CHECK(has(picture, "(module not found)"));
    CHECK(has(picture, "u19"));
}

// ── What the independent review found ────────────────────────────────────────

namespace {

const std::string kBus =
    "interface bus_if (input logic clk); logic [7:0] data; logic v;\n"
    "  modport m (output data, v, input clk); modport s (input data, v, clk);\nendinterface\n"
    "module drv (bus_if.m b, input go); assign b.v = go; endmodule\n"
    "module mon (bus_if.s b, output logic seen); assign seen = b.v; endmodule\n";

/// The rails each label is on.
std::map<std::string, std::set<int>> rails(const std::string& text, size_t index) {
    const auto picture = draw(text);
    std::map<std::string, std::set<int>> out;
    for (const auto& block : diagram_trace::trace(picture, index).blocks)
        for (const auto& wire : block.wires)
            if (wire.rail >= 0)
                out[wire.name].insert(wire.rail);
    return out;
}

/// The lines of @p picture on top of a module that list a clock or a reset.
std::vector<std::string> clock_rows(const diagram::Picture& picture) {
    std::vector<std::string> out;
    for (const auto& line : picture.lines)
        for (const std::string word : {"clock, ", "async reset"})
            if (const auto at = line.find(word);
                at != std::string::npos && line.find(" -> ", at) != std::string::npos) {
                out.push_back(line.substr(at, line.find_last_not_of(" |") + 1 - at));
                break;
            }
    return out;
}

size_t widest(const diagram::Picture& picture) {
    size_t out = 0;
    for (const auto& line : picture.lines)
        out = std::max(out, line.size());
    return out;
}

} // namespace

TEST_CASE("diagram: each interface of an array is a wire of its own", "[diagram]") {
    const std::string text =
        kBus + "module r1 (input logic clk, go0, go1, output logic s0, s1);\n"
               "  bus_if arr [2] (.clk(clk));\n"
               "  drv d0 (.b(arr[0]), .go(go0));\n  drv d1 (.b(arr[1]), .go(go1));\n"
               "  mon m0 (.b(arr[0]), .seen(s0));\n  mon m1 (.b(arr[1].s), .seen(s1));\nendmodule\n";
    INFO(joined(draw(text)));
    CHECK(wires(text, 3) == Set{"arr[2].clk i clk", "arr[2].[0] b arr[0]", "arr[2].[1] b arr[1]",
                                "d0.b b arr[0]", "d0.go i go0", "d1.b b arr[1]", "d1.go i go1",
                                "m0.b b arr[0]", "m0.seen o s0 => s0", "m1.b b arr[1].s",
                                "m1.seen o s1 => s1"});
    auto on = rails(text, 3);
    CHECK(on["arr[0]"].size() == 1);
    CHECK(on["arr[1]"].size() == 1);
    CHECK(on["arr[1]"] == on["arr[1].s"]);
    CHECK(on["arr[0]"] != on["arr[1]"]);
    matches_model(model(text));
}

TEST_CASE("diagram: elements of an array named by a loop, a member or a scope", "[diagram]") {
    // Two loops may run over different elements: `arr[i]` of one is not that of the other.
    const std::string loops =
        kBus + "module m (input clk, input [3:0] go, output [3:0] s);\n  genvar i;\n"
               "  bus_if arr [4] (.clk(clk));\n"
               "  for (i = 0; i < 2; i++) begin : g_a drv d (.b(arr[i]), .go(go[i]));\n"
               "    mon n (.b(arr[i]), .seen(s[i])); end\n"
               "  for (i = 2; i < 4; i++) begin : g_b mon n (.b(arr[i]), .seen(s[i])); end\nendmodule\n";
    INFO(joined(draw(loops)));
    CHECK(rails(loops, 3)["arr[i]"].size() == 2);

    const std::string scopes =
        kBus + "module m (input clk, a, b, output x, y, z);\n"
               "  for (genvar i = 0; i < 2; i++) begin : g bus_if bi (.clk(clk)); end\n"
               "  drv d0 (.b(g[0].bi), .go(a));\n  drv d1 (.b(g[1].bi), .go(b));\n"
               "  assign x = g[0].bi.v;\n  assign y = g[1].bi.v;\nendmodule\n";
    INFO(joined(draw(scopes)));
    auto on = rails(scopes, 3);
    CHECK(on["g[0].bi"].size() == 1);
    CHECK(on["g[1].bi"].size() == 1);
    CHECK(on["g[0].bi"] != on["g[1].bi"]);
    CHECK(wires(scopes, 3).contains("comb i g[1].bi"));

    const std::string inside = "module leaf (input a, output y); wire n = ~a; assign y = n; endmodule\n"
                               "module m (input a, output x, y);\n  leaf u [2] (.a(a), .y());\n"
                               "  assign x = u[0].n;\n  assign y = u[1].n;\nendmodule\n";
    INFO(joined(draw(inside)));
    const auto drawn = wires(inside, 1);
    CHECK(drawn.contains("u[2].[0].n o u[0].n"));
    CHECK(drawn.contains("u[2].[1].n o u[1].n"));
}

TEST_CASE("diagram: a select of a signal in a generate block is shown as written", "[diagram]") {
    const std::string text = "module leaf (input a, output y); assign y = a; endmodule\n"
                             "module m (input [1:0] a, output y);\n"
                             "  for (genvar i = 0; i < 2; i++) begin : g\n    wire [1:0] w;\n"
                             "    leaf u (.a(a[i]), .y(w[0])); leaf v (.a(a[i]), .y(w[1])); end\n"
                             "  leaf z (.a(g[1].w[0]), .y(y));\nendmodule\n";
    INFO(joined(draw(text)));
    const auto drawn = wires(text, 1);
    CHECK(drawn.contains("g.u.y o g.w[0]"));
    CHECK(drawn.contains("z.a i g[1].w[0]"));
}

TEST_CASE("diagram: flops in a row are a fact, a synchronizer is a guess", "[diagram]") {
    const auto of = [](const std::string& width, const std::string& clock) {
        return draw("module m (input ca, cb, input " + width + " a, output reg " + width + " y);\n"
                    "  reg " + width + " op, st;\n  always @(posedge ca) op <= a;\n"
                    "  always @(posedge " + clock + ") begin st <= op; y <= st; end\nendmodule\n");
    };
    const auto bus = of("[31:0]", "cb");
    INFO(joined(bus));
    CHECK(has(bus, "[2 flops in a row: ca -> cb (op to y)]"));
    CHECK_FALSE(has(bus, "synchronizer"));
    CHECK_FALSE(has(of("data_t", "cb"), "synchronizer")); // a type of unknown width
    CHECK_FALSE(has(of("int", "cb"), "synchronizer"));
    CHECK_FALSE(has(of("", "ca"), "synchronizer"));
    const auto bit = of("", "cb");
    INFO(joined(bit));
    CHECK(has(bit, "[2 flops in a row: ca -> cb (op to y)]"));
    CHECK(has(bit, "[synchronizer? (op to y)]"));
    // Whole in the narrowest window too.
    const auto narrow = diagram::render(
        model("module m (input clk_core, clk_core2x, a, output reg y);\n  reg op, st;\n"
              "  always @(posedge clk_core) op <= a;\n"
              "  always @(posedge clk_core2x) begin st <= op; y <= st; end\nendmodule\n"),
        {.width = 80});
    INFO(joined(narrow));
    CHECK(has(narrow, "| [2 flops in a row: "));
    CHECK(has(narrow, "clk_core -> clk_core2x"));
    CHECK(has(narrow, "(op to y)]"));
}

TEST_CASE("diagram: a delay or a member of the flop's name keeps the chain", "[diagram]") {
    const auto of = [](const std::string& delay, const std::string& more) {
        return draw("module m (input clk, d, output reg q, output o);\n  reg s1;\n"
                    "  struct packed { logic s1; } cfg;\n"
                    "  always @(posedge clk) begin s1 <= " + delay + "d; q <= " + delay +
                    "s1; end\n" + more + "endmodule\n");
    };
    CHECK(has(of("", ""), "2 flops in a row"));
    CHECK(has(of("#1 ", ""), "2 flops in a row"));
    CHECK(has(of("", "  assign o = cfg.s1;\n"), "2 flops in a row"));
    CHECK_FALSE(has(of("", "  assign o = s1;\n"), "2 flops in a row"));
}

TEST_CASE("diagram: a FIFO counts with ++ and += too", "[diagram]") {
    const auto of = [](const std::string& w, const std::string& r, const std::string& n,
                       const std::string& empty) {
        return draw("module q1 (input clk, rst_n, push, pop, input [7:0] di,\n"
                    "           output [7:0] dout, output empty);\n"
                    "  reg [7:0] mem [0:3]; reg [1:0] w, r; reg [2:0] n;\n"
                    "  always @(posedge clk or negedge rst_n)\n"
                    "    if (!rst_n) begin w <= 0; r <= 0; end\n"
                    "    else begin if (push) " + w + "; if (pop) " + r + "; " + n + " end\n"
                    "  always @(posedge clk) if (push) mem[w] <= di;\n"
                    "  assign dout = mem[r];\n  assign empty = " + empty + ";\nendmodule\n");
    };
    CHECK(has(of("w <= w + 1", "r <= r + 1", "", "w == r"), "[FIFO]"));
    CHECK(has(of("w++", "r++", "", "w == r"), "[FIFO]"));
    CHECK(has(of("w += 1", "r += 1'b1", "", "w == r"), "[FIFO]"));
    CHECK_FALSE(has(of("w--", "r++", "", "w == r"), "FIFO]"));
    // How full it is, in a counter of its own.
    for (const std::string count : {"n <= n + 1; else if (pop && !push) n <= n - 1;",
                                    "n++; else if (pop && !push) n--;",
                                    "n += 1; else if (pop && !push) n -= 1;"})
        CHECK(has(of("w++", "r++", "if (push && !pop) " + count, "n == 0"), "[has a FIFO]"));
}

TEST_CASE("diagram: only what names a net is labelled as a part of it", "[diagram]") {
    const auto of = [](const std::string& actual) {
        return draw("module c (input a, output y); assign y = a; endmodule\n"
                    "module m (input [7:0] d, bus, input [2:0] i, output y);\n"
                    "  c u (.a(" + actual + "), .y(y));\nendmodule\n");
    };
    CHECK(has(of("d[1]"), "d[1]"));
    CHECK(has(of("d[i+1]"), "d[i+1]"));
    CHECK(has(of("(d[i+1])"), "d[i+1]"));
    const auto sum = of("d[1]-bus[2]");
    INFO(joined(sum));
    CHECK(has(sum, "d*"));
    CHECK_FALSE(has(sum, "d[1]-bus[2]"));
}

TEST_CASE("diagram: a reset that asks only for a type's bounds loads nothing", "[diagram]") {
    for (const std::string value : {"$bits(d)", "$high(d)", "$left(d)"}) {
        const auto picture = draw("module m (input clk, rst_n, input [7:0] d, output reg [7:0] q);\n"
                                  "  always @(posedge clk or negedge rst_n)\n    if (!rst_n) q <= " +
                                  value + "; else q <= d;\nendmodule\n");
        INFO(joined(picture));
        CHECK(has(picture, "async reset, active low"));
        CHECK_FALSE(has(picture, "or load"));
    }
}

TEST_CASE("diagram: a flop that something else reads ends the chain", "[diagram]") {
    const auto of = [](const std::string& tap) {
        return draw("module m (input ca, cb, d, output reg s2, output leak);\n  reg r, s1;\n"
                    "  always @(posedge ca) r <= d;\n"
                    "  always @(posedge cb) begin s1 <= r; s2 <= s1; end\n" + tap + "endmodule\n");
    };
    CHECK(has(of(""), "2 flops in a row"));
    const auto tapped = of("  assign leak = s1;\n");
    INFO(joined(tapped));
    CHECK_FALSE(has(tapped, "flops in a row"));
    CHECK_FALSE(has(tapped, "synchronizer"));
}

TEST_CASE("diagram: a module with a FIFO in it is not called one", "[diagram]") {
    const std::string uart =
        "module uart (input clk, rx, wr, rd, input [7:0] d, output reg tx, output [7:0] q, output irq);\n"
        "  reg [7:0] m [0:7]; reg [3:0] w, r; reg [7:0] baud, sh; reg [3:0] st;\n"
        "  always @(posedge clk) begin baud <= baud + 1;\n"
        "    if (baud == 0) begin sh <= {rx, sh[7:1]}; st <= st + 1; tx <= sh[0]; end\n"
        "    if (wr) begin m[w[2:0]] <= d; w <= w + 1; end if (rd) r <= r + 1; end\n"
        "  assign q = m[r[2:0]]; assign irq = w == r;\nendmodule\n";
    const auto picture =
        draw(uart + "module soc (input clk, rx, wr, rd, input [7:0] d, output tx, output [7:0] q,\n"
                    "            output irq);\n  uart u_uart (.*);\nendmodule\n");
    INFO(joined(picture));
    CHECK(has(picture, "module uart [has a FIFO]"));
    CHECK(has(picture, "| [has a FIFO]"));
    CHECK_FALSE(has(picture, "[FIFO]"));
}

TEST_CASE("diagram: a clock has a row for each edge", "[diagram]") {
    const std::string flops =
        "module neg (input ck, d, output reg q); always @(negedge ck) q <= d; endmodule\n"
        "module pos (input ck, d, output reg q); always @(posedge ck) q <= d; endmodule\n"
        "module two (input ck, d, output reg q, p); always @(posedge ck) q <= d;\n"
        "  always @(negedge ck) p <= d; endmodule\n";
    const auto rows = clock_rows(
        draw(flops + "module m (input clk, a, output x, y, z, v, w);\n"
                     "  neg n1 (.ck(clk), .d(a), .q(x));\n  pos p1 (.ck(clk), .d(x), .q(y));\n"
                     "  two t1 (.ck(clk), .d(a), .q(v), .p(w));\n"
                     "  pos p2 (.ck(clk), .d(y), .q(z));\nendmodule\n"));
    const std::vector<std::string> tail(rows.end() - 3, rows.end());
    CHECK(tail == std::vector<std::string>{"clock, rising edge -> p1, p2",
                                           "clock, falling edge -> n1", "clock, both edges -> t1"});
}

TEST_CASE("diagram: an asynchronous load is not called a reset", "[diagram]") {
    const auto of = [](const std::string& events, const std::string& body) {
        const auto picture = draw("module m (input clk, r, d, e, output reg q);\n  localparam K = 1;\n"
                                  "  always @(" + events + ") " + body + "\nendmodule\n");
        return clock_rows(picture);
    };
    using Rows = std::vector<std::string>;
    const std::string clk = "clock, rising edge -> regs";
    CHECK(of("posedge clk or posedge r", "if (r) q <= d; else q <= e;") ==
          Rows{clk, "async reset or load, active high -> regs"});
    CHECK(of("posedge clk or posedge r", "if (r) q <= K; else q <= e;") ==
          Rows{clk, "async reset, active high -> regs"});
    CHECK(of("posedge clk or negedge r", "if (r) q <= 0; else q <= d;") ==
          Rows{clk, "async reset, edge and test contradict -> regs"});
    CHECK(of("posedge clk or posedge r", "if (!r) q <= 0; else q <= d;") ==
          Rows{clk, "async reset, edge and test contradict -> regs"});
    CHECK(of("posedge clk or negedge r", "if (r == 1'b0) q <= 0; else q <= d;") ==
          Rows{clk, "async reset, active low -> regs"});
}

TEST_CASE("diagram: the reset branch may be the else", "[diagram]") {
    using Rows = std::vector<std::string>;
    const auto of = [](const std::string& edge, const std::string& body) {
        const auto picture = draw("module m #(parameter bit ONE = 1'b1) (input clk, r, s, d, e, output reg q);\n"
                                  "  localparam ZERO = LOW, LOW = 1'b0;\n"
                                  "  always @(posedge clk or " + edge + ") " + body + "\nendmodule\n");
        auto rows = clock_rows(picture);
        REQUIRE_FALSE(rows.empty());
        CHECK(rows[0] == "clock, rising edge -> regs");
        rows.erase(rows.begin());
        return rows;
    };
    const Rows low{"async reset, active low -> regs"}, high{"async reset, active high -> regs"};
    CHECK(of("negedge r", "if (r) q <= d; else q <= 0;") == low);
    CHECK(of("negedge r", "if (r == 1'b1) begin if (e) q <= d; end else q <= 0;") == low);
    CHECK(of("negedge r", "if (1'b1 == r) q <= d; else q <= 0;") == low);
    for (const std::string one : {"1'h1", "1'd1", "1'o1", "'b1", "1 'B 1", "32'h0000_0001"})
        CHECK(of("negedge r", "if (r == " + one + ") q <= d; else q <= 0;") == low);
    for (const std::string zero : {"1'h0", "1'd0", "'h0"})
        CHECK(of("posedge r", "if (r == " + zero + ") q <= d; else q <= 0;") == high);
    CHECK(of("negedge r", "if (r != 1'b0) q <= d; else q <= 0;") == low);
    CHECK(of("negedge r", "if (r && e) q <= d; else q <= 0;") == low);
    CHECK(of("posedge r", "if (!r) q <= d; else q <= 0;") == high);
    CHECK(of("posedge r", "begin if (~r) begin q <= d; end else begin q <= 0; end end") == high);
    CHECK(of("posedge r", "if (r == 1'b0) q <= d; else q <= 0;") == high);
    // Against a parameter: its value tells, and without one nothing does.
    const Rows load{"async reset or load, active low -> regs"};
    CHECK(of("negedge r", "if (r == ON) q <= 0; else q <= d;") == low);
    CHECK(of("negedge r", "if (r != ON) q <= d; else q <= 0;") == load);
    CHECK(of("negedge r", "if (r != ZERO) q <= d; else q <= 0;") == low);
    CHECK(of("posedge r", "if (r != ONE) q <= d; else q <= 0;") == high);
    CHECK(of("posedge r", "if (r == ONE) q <= d; else q <= 0;") ==
          Rows{"async reset or load, active high -> regs"});
    CHECK(of("negedge r", "if (r == ZERO) q <= d; else q <= 0;") == load);
    // Several statements, each with a reset of its own.
    CHECK(of("negedge r", "begin if (r) q <= d; else q <= 0; if (!r) q <= 1; else q <= e; end") == low);
    // The next reset is in the branch that runs.
    CHECK(of("negedge r or negedge s", "if (r) begin if (s) q <= d; else q <= 1; end else q <= 0;") ==
          Rows{"async reset, active low -> regs", "async reset, active low -> regs"});

    // A load in the else is a load.
    CHECK(of("negedge r", "if (r) q <= d; else q <= e;") ==
          Rows{"async reset or load, active low -> regs"});
    // The constant is where the signal is inactive, or there is no else: a contradiction.
    CHECK(of("negedge r", "if (r) q <= 0; else q <= d;") ==
          Rows{"async reset, edge and test contradict -> regs"});
    CHECK(of("posedge r", "if (!r) q <= 0; else q <= d;") ==
          Rows{"async reset, edge and test contradict -> regs"});
    CHECK(of("negedge r", "if (r) q <= 0;") ==
          Rows{"async reset, edge and test contradict -> regs"});

    // A block with such an instance, and the flops it makes.
    const std::string sync = "module s (input ck, rn, d, output reg q);\n  reg m;\n"
                             "  always @(posedge ck or negedge rn)\n"
                             "    if (rn) begin m <= d; q <= m; end else begin m <= 0; q <= 0; end\n"
                             "endmodule\n";
    const auto top = draw("module top (input c, rst_n, x, output y);\n"
                          "  s u (.ck(c), .rn(rst_n), .d(x), .q(y));\nendmodule\n" + sync);
    INFO(joined(top));
    CHECK(has(top, "async reset, active low -> u"));
    CHECK(has(top, "2 flops in a row"));
}

TEST_CASE("diagram: a reset is compared with the parameter its scope has", "[diagram]") {
    const auto of = [](const std::string& body) {
        const auto rows = clock_rows(
            draw("module m (input clk, r, d, output reg q);\n  localparam ACT = 1'b1, i = 1'b1;\n" +
                 body + "\nendmodule\n"));
        REQUIRE(rows.size() == 2);
        return rows[1];
    };
    const std::string on = "always @(posedge clk or negedge r) ";
    const std::string test = "if (r == ACT) q <= 0; else q <= d;";
    const std::string low = "async reset, active low -> regs";
    CHECK(of(on + test) == "async reset, edge and test contradict -> regs");
    CHECK(of("if (1) begin : g localparam ACT = 1'b0; " + on + test + " end") == low);
    CHECK(of("if (1) begin : g logic ACT; " + on + test + " end") == low);
    CHECK(of(on + "begin : b localparam ACT = 1'b0; " + test + " end") == low);
    CHECK(of("for (genvar i = 0; i < 1; i++) begin : g " + on +
             "if (r == i) q <= 0; else q <= d; end") == low);
    // One given by another, and by itself.
    std::string chain = "localparam A0 = 1'b0";
    for (int i = 1; i <= 12; ++i)
        chain += ", A" + std::to_string(i) + " = A" + std::to_string(i - 1);
    CHECK(of(chain + ";\n" + on + "if (r != A12) q <= d; else q <= 0;") == low);
    CHECK(of("localparam X = Y, Y = X;\n" + on + "if (r != X) q <= d; else q <= 0;") ==
          "async reset or load, active low -> regs");
}

TEST_CASE("diagram: the facts of a module are read in linear time", "[diagram][scaling]") {
    // Each flop used to look through all assignments of the module, and each
    // reset compared with a parameter through all of its members.
    const auto indexing = [](const std::string& text) {
        const auto tree = slang::syntax::SyntaxTree::fromText(text);
        return [text, tree] {
            return scaling::cost(
                [&] { CHECK(SyntaxIndex::build(*tree).modules.size() == 1); });
        };
    };
    const auto with = [](std::string text, const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size())
            text.replace(at, from.size(), to);
        return text;
    };
    // `#` in @p items is the number of the copy.
    const auto module = [&](int count, const std::vector<std::string>& items) {
        std::string text = "module m (input clk, rst_n, d);\n  localparam A0 = 1'b0";
        for (int i = 1; i < 8; ++i)
            text += ", A" + std::to_string(i) + " = A" + std::to_string(i - 1);
        text += ";\n";
        for (const auto& item : items)
            for (int i = 0; i < count; ++i)
                text += with(item, "#", std::to_string(i));
        return text + "endmodule\n";
    };
    const std::string flop = "  reg q#; always @(posedge clk or negedge rst_n) "
                             "if (rst_n != 1'b0) q# <= d; else q# <= 1'b0;\n";
    const std::string shift = "  reg [3:0] r#; wire o#; always @(posedge clk) "
                              "r# <= {r#[2:0], d};\n  assign o# = r#[3];\n";
    const auto linear = [&](const char* what, const std::vector<std::string>& items) {
        scaling::check(what, 3, 16, indexing(module(500, items)), indexing(module(8000, items)));
    };
    linear("flops", {flop});
    linear("flops of a clock each", {"  wire c#; reg q#; always @(posedge c#) q# <= d;\n"});
    linear("shift registers", {shift});
    scaling::check("resets against a parameter", 2, 1, indexing(module(8000, {flop})),
                   indexing(module(8000, {with(flop, "1'b0)", "A7)")})));
}

TEST_CASE("diagram: elements of an array that may be the same are named", "[diagram]") {
    // The line below the module, without its first words; empty: no line.
    const auto line_of = [](const std::string& text, const std::string& start) {
        const auto picture = draw(text);
        for (const auto& line : picture.lines)
            if (const auto at = line.find(start); at != std::string::npos)
                return line.substr(at + start.size());
        return std::string{};
    };
    const auto of = [&](const std::string& body) {
        return line_of(kBus + "module m #(parameter N = 4, Z = 0) (input clk, go, output [9:0] s);\n"
                              "  bus_if arr [N] (.clk(clk));\n" + body + "endmodule\n",
                       "these lines may be one element: ");
    };
    int count = 0;
    const auto drive = [&](const std::string& index) {
        return "drv d" + std::to_string(++count) + " (.b(arr[" + index + "]), .go(go)); ";
    };
    const auto loop = [&](const std::string& var, const std::string& stop, const std::string& body) {
        return "  for (genvar " + var + " = 0; " + var + " < " + stop + "; " + var + "++) begin : g" +
               std::to_string(++count) + " " + body + "end\n";
    };

    CHECK(of(loop("i", "4", drive("i")) + loop("j", "4", drive("j"))) == "arr[i] and arr[j]");
    CHECK(of(loop("i", "N", drive("i")) + loop("j", "N", drive("j")) + drive("0")) ==
          "arr[i], arr[j] and arr[0]");
    // One name in several loops is said once.
    CHECK(of(loop("i", "4", drive("i")) + loop("i", "4", drive("i"))) == "arr[i] in 2 generate blocks");
    CHECK(of(loop("i", "4", drive("i")) + loop("i", "4", drive("i")) + loop("i", "2", drive("i")) +
             loop("k", "4", drive("k"))) == "arr[i] in 3 generate blocks and arr[k]");
    // A chain, from its first element to its last.
    CHECK(of(drive("0") + loop("i", "N-1", drive("i") + drive("i+1")) + drive("N-1")) ==
          "arr[0] and arr[i]; arr[i] and arr[i+1]; arr[i+1] and arr[N-1]");
    CHECK(of(drive("0") + drive("1-1")) == "arr[0] and arr[1-1]");

    // Two blocks without a loop.
    const auto block = [&](const std::string& body) {
        return "  if (N > 1) begin : g" + std::to_string(++count) + " localparam P = 1; " + body + "end\n";
    };
    CHECK(of(block(drive("P")) + block(drive("P"))) == "arr[P] in 2 generate blocks");

    // Two that cannot be the same are never in one group.
    CHECK(of(drive("0") + drive("1") + loop("p", "2", drive("p"))) ==
          "arr[0] and arr[p]; arr[1] and arr[p]");
    CHECK(of("  localparam OFF = 2;\n" + drive("0") + drive("1") + loop("p", "2", drive("OFF+p"))) == "");
    CHECK(of("  localparam OFF = Z ? 1 : 0;\n" + drive("0") + drive("3") +
             loop("p", "2", drive("OFF+p"))) == "arr[0] and arr[OFF+p]");
    CHECK(of(loop("i", "2", drive("2*i") + drive("2*i+1"))) == "");
    CHECK(of(loop("i", "2", drive("2*i")) + loop("i", "2", drive("2*i+1"))) == "");
    CHECK(of(loop("i", "2", drive("i")) + drive("2") + drive("2'd3")) == "");
    CHECK(of("  localparam LAST = N;\n" + loop("i", "N", drive("i")) + drive("LAST")) == "");
    CHECK(of(drive("0:1") + drive("2:3")) == "");
    CHECK(of(drive("0:1") + drive("2+:2") + loop("i", "2", drive("i"))) == "arr[0:1] and arr[i]");
    CHECK(of("  for (genvar i = 3; i >= 2; i--) begin : d " + drive("i") + "end\n" + drive("1")) == "");
    // What the branches say.
    CHECK(of(loop("i", "4", "if (i == 0) begin " + drive("0") + "end else begin " + drive("i") + "end ")) ==
          "");
    CHECK(of(loop("i", "4", "if (i > 0 && Z) begin " + drive("i-1") + "end ") + drive("3")) == "");
    CHECK(of("  if (Z) begin " + loop("i", "4", drive("i")) + "end else begin " +
             loop("i", "4", drive("i")) + "end\n") == "");
    CHECK(of("  localparam OFF = Z ? 1 : 0;\n  if (Z) begin " + drive("0") + "end\n" +
             loop("p", "2", drive("OFF+p"))) == "");
    CHECK(of("  localparam OFF = !Z ? 0 : 1;\n  if (!Z || N > 9) begin end else begin " + drive("0") +
             "end\n" + loop("p", "2", drive("OFF+p"))) == "");
    CHECK(of("  localparam OFF = Z ? 1 : 0;\n  if (N > 2) begin " + drive("0") + "end\n" +
             loop("p", "2", drive("OFF+p"))) == "arr[0] and arr[OFF+p]");
    CHECK(of("  if (Z) begin " + loop("i", "4", drive("i")) + "end\n  if (!Z) begin " +
             loop("j", "4", drive("j")) + "end\n") == "");
    CHECK(of("  case (Z) 0: begin " + loop("i", "4", drive("i")) + "end\n  default: begin " +
             loop("j", "4", drive("j")) + "end endcase\n") == "");
    CHECK(of("  if (Z) begin " + loop("i", "4", drive("i")) + "end else begin " +
             loop("i", "4", drive("i")) + "end\n" + drive("0")) == "arr[i] and arr[0]");
    // Steps and branches together, and a loop without a round.
    CHECK(of(loop("i", "3", "if (i != 0) begin " + drive("i+2'd2") + "end else begin " +
                                drive("2*i+1") + "end ")) == "");
    CHECK(of("  for (genvar j = 1; j < 4; j += 2) begin : e if (!(j < 2)) begin " + drive("j:j+1") +
             "end end\n" + drive("2")) == "");
    CHECK(of("  for (genvar j = 2; j < 2; j++) begin : e " + drive("j") + "end\n" +
             loop("i", "4", drive("i"))) == "");
    // A condition without a value: neither way lets these two meet.
    CHECK(of("  localparam OFF = Z ? 1 : 3;\n" + drive("2") + loop("i", "1", drive("OFF+i"))) == "");
    CHECK(of("  localparam OFF = Z ? 3 : 2;\n" + drive("OFF+0") +
             loop("j", "2", "if (j == 1 || Z) begin " + drive("j+1") + "end ")) ==
          "arr[OFF+0] and arr[j+1]");
    CHECK(of("  localparam OFF = Z ? 2 : 3;\n" + drive("OFF+1") +
             loop("j", "2", "if (j == 0 || Z) begin " + drive("j+1") + "end ")) == "");
    CHECK(of("  localparam OFF = Z ? 4 : 3;\n" + loop("j", "4", "if (j == 0 || Z) begin " + drive("j+2") +
             "end ") + loop("i", "1", drive("i+2+OFF"))) == "");
    // The values are not known here, or there is nothing to tell.
    CHECK(of(drive("0") + drive("Z")) == "");
    CHECK(of(loop("i", "4", drive("i")) + drive("Z")) == "");
    CHECK(of(loop("i", "4", drive("i") + drive("i"))) == "");
    // An array in the loop that numbers it: one of its own for each round.
    CHECK(line_of(kBus + "module m (input clk, go);\n  for (genvar i = 0; i < 2; i++) begin : g\n"
                         "    bus_if a [4] (.clk(clk));\n    drv d (.b(a[i]), .go(go));\n"
                         "    drv e (.b(a[i+1]), .go(go));\n  end\nendmodule\n",
                  "may be one") == "");
    // Used in always blocks, whose own names are gone when the line is written.
    std::string blocks = "module m #(parameter N = 4) (input clk, output logic [3:0] s);\n"
                         "  bus_if a [N+1] (.clk(clk));\n  for (genvar n = 0; n < N; n = n + 1) begin : g\n";
    for (int k = 0; k < 20; ++k)
        blocks += "    always_ff @(posedge clk) begin : b" + std::to_string(k) +
                  "\n      logic x, y, z;\n      x = a[n].v;\n      if (x) begin logic w; w = a[n+1].v; "
                  "s[n] <= w; end\n    end\n";
    CHECK(line_of(kBus + blocks + "  end\n  if (N > 0) begin : last\n"
                                  "    always_comb begin logic q; q = a[N].v; end\n  end\nendmodule\n",
                  "these lines may be one element: ") == "a[n] and a[n+1]; a[n+1] and a[N]");
    // A generated sum as a subscript, a condition and the end of a loop.
    std::string sum;
    for (int k = 0; k < 30000; ++k)
        sum += "+Z";
    CHECK(of(drive("0" + sum) + drive("1" + sum) + loop("i", "N" + sum, drive("i")) + "if (N" + sum +
             ") begin " + drive("2") + "end\n") == "arr[i] and arr[2]");
    // However long it gets: it goes on in the next line.
    const std::string longer = "a_rather_long_name_of_an_offset_that_goes_on";
    CHECK(of("  localparam " + longer + " = 0;\n" + loop("i", "4", drive("i+" + longer)) +
             loop("j", "4", drive("j+" + longer)) + loop("k", "4", drive("k+" + longer))) ==
          "arr[i+" + longer + "],");

    // Two signals of one element are two signals.
    const std::string pair = "module pair (output y, q);\n  assign y = 1; assign q = 0;\nendmodule\n"
                             "module n (output [4:0] o);\n  pair u [2] ();\n"
                             "  assign o[2:0] = {u[0].y, u[0].q, u[1].y};\n";
    CHECK(line_of(pair + "endmodule\n", "may be one") == "");
    CHECK(line_of(pair + "  for (genvar i = 0; i < 1; i++) assign o[3+i] = u[i].y;\nendmodule\n",
                  "these lines may be one signal: ") == "u[0].y and u[i].y");
}

TEST_CASE("diagram: an expression is never driven, whatever the module is", "[diagram]") {
    CHECK_WIRES("module top (input a, b, output y);\n  nowhere u (.p(a & b), .q(y));\nendmodule\n",
                ({"u.p i a*", "u.p i b*", "u.q ? y => y"}));
}

TEST_CASE("diagram: an undeclared name on one pin is no wire", "[diagram]") {
    const auto one = draw(kGate + "module top (input a, output y);\n"
                                  "  gate u (.a(a), .b(typo), .y(y));\nendmodule\n");
    INFO(joined(one));
    CHECK(has(one, "tied: b=typo?"));
    CHECK(has(one, "not declared in this file or an indexed package: typo"));
    CHECK_FALSE(has(one, "(no driver)"));
}

TEST_CASE("diagram: no line of an overview is wider than the window", "[diagram]") {
    // Long names on every side, short remarks, clocks and a long title.
    const std::string leaf = "module a_leaf_of_some_length (input clk_core_i, rst_core_ni, "
                             "input [7:0] some_long_input_name, output [7:0] some_long_output_name);\n"
                             "  always @(posedge clk_core_i) ; endmodule\n";
    for (int blocks = 1; blocks < 9; ++blocks) {
        std::string body;
        for (int i = 0; i < blocks; ++i) {
            const auto n = std::to_string(i);
            body += "  wire [7:0] quite_a_long_wire_" + n + ", undriven_wire_of_block_" + n + ";\n"
                    "  a_leaf_of_some_length u_instance_number_" + n + " (.clk_core_i, .rst_core_ni,\n"
                    "    .some_long_input_name(" + (i % 2 ? "undriven_wire_of_block_" + n
                                                          : "quite_a_long_wire_" +
                                                                std::to_string(blocks - 1 - i)) +
                    "), .some_long_output_name(quite_a_long_wire_" + n + "));\n";
        }
        const auto modules =
            model(leaf + "module top_with_a_name (input clk_core_i, rst_core_ni, input [7:0] "
                         "first_long_port_name, output [7:0] second_long_port_name);\n" + body +
                  "  assign second_long_port_name = first_long_port_name & quite_a_long_wire_0;\nendmodule\n");
        for (int width = 80; width < 132; ++width) {
            const auto picture = diagram::render(modules, {.width = width});
            if (widest(picture) > size_t(width)) {
                INFO(width << "\n" << joined(picture));
                CHECK(widest(picture) <= size_t(width));
                break;
            }
        }
    }
}

TEST_CASE("diagram: many undriven wires in the narrowest window", "[diagram]") {
    std::string ports, wires, pins;
    for (int i = 0; i < 120; ++i) {
        const auto n = std::to_string(i);
        ports += ", input pin_with_a_name_" + n;
        wires += "  wire undriven_wire_" + n + ";\n";
        pins += ", .pin_with_a_name_" + n + "(undriven_wire_" + n + ")";
    }
    const auto modules = model(
        "module leaf (input clk, input first_long_input_name, output [7:0] a, b, c" + ports +
        "); endmodule\nmodule m (input clk, input first_long_input_name, output [7:0] a_long_output);\n" +
        wires + "  wire [7:0] n0, n1, n2, n3;\n"
        "  leaf u (.clk, .first_long_input_name, .a(n0), .b(n1), .c(a_long_output)" + pins + ");\n"
        "  leaf v (.clk, .first_long_input_name, .a(n2), .b(n3), .c()" + pins + ");\n"
        "  assign a_long_output = n0 & n1 & n2 & n3;\nendmodule\n");
    const auto picture = diagram::render(modules, {.width = 80});
    INFO(joined(picture));
    CHECK(has(picture, "+119 (undriven)"));
    CHECK(widest(picture) <= 80);
}

TEST_CASE("diagram: a cut port name fits one port only", "[diagram]") {
    const auto picture = diagram::render(
        model("module m (output m_eth_hdr_valid, input m_eth_hdr_ready, output m_eth_payload_axis_tvalid,\n"
              "          input m_eth_payload_axis_tready);\n"
              "  assign m_eth_hdr_valid = m_eth_payload_axis_tready;\n"
              "  assign m_eth_payload_axis_tvalid = ~m_eth_hdr_ready;\nendmodule\n"),
        {.width = 80});
    INFO(joined(picture));
    std::multiset<std::string> gutter;
    for (const auto& line : picture.lines)
        if (line.starts_with("m_"))
            gutter.insert(line.substr(0, line.find(' ')));
    REQUIRE(gutter.size() == 2);
    CHECK(std::set<std::string>(gutter.begin(), gutter.end()).size() == 2);

    // In an expression too, where the name has a star behind it.
    const auto starred = diagram::render(
        model("module skid (input [3:0] a_quite_long_pin_name, output [3:0] another_long_pin_name);\n"
              "  assign another_long_pin_name = a_quite_long_pin_name;\nendmodule\n"
              "module m (input [1:0] S_AXI_AWBURSTS, S_AXI_ARBURSTS, output [3:0] a_long_output_name,\n"
              "          other_long_output_name);\n"
              "  skid u (.a_quite_long_pin_name({2'b0, S_AXI_AWBURSTS}), .another_long_pin_name(a_long_output_name));\n"
              "  skid v (.a_quite_long_pin_name({2'b0, S_AXI_ARBURSTS}), .another_long_pin_name(other_long_output_name));\n"
              "endmodule\n"),
        {.width = 92});
    INFO(joined(starred));
    std::set<std::string> names;
    for (const auto& line : starred.lines)
        if (line.starts_with("S"))
            names.insert(line.substr(0, line.find(' ')));
    CHECK(names.size() == 2);
    for (const auto& name : names)
        CHECK(name.ends_with("*"));
}

TEST_CASE("diagram: says that modules are missing only while some can still arrive", "[diagram]") {
    const auto dir = fs::temp_directory_path() / "lazyverilog_diagram_missing";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto file = [&](const std::string& name, const std::string& text) {
        std::ofstream(dir / name) << text;
        return (dir / name).string();
    };
    const std::string top_text = "module top;\n  absent u_absent();\n  mid u_mid();\nendmodule\n";
    const auto top = file("top.sv", top_text);
    const auto mid = file("mid.sv", "module mid;\nendmodule\n");
    const auto late = file("late.sv", "module late;\nendmodule\n");
    const auto uri = uri_from_path(top);

    // Holds the publish before it is installed until told to go on.  A wait ends
    // by itself, so that a failure is reported and does not hang.
    std::mutex mutex;
    std::condition_variable changed;
    bool held = true;
    int reached = 0;
    const auto hold = [&](bool value) {
        std::lock_guard lock(mutex);
        held = value;
        reached = 0;
        changed.notify_all();
    };
    const auto wait_for_publish = [&] {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return reached > 0; }));
    };
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_index_build_hook_for_testing([&] {
        std::unique_lock lock(mutex);
        ++reached;
        changed.notify_all();
        changed.wait_for(lock, std::chrono::seconds(30), [&] { return !held; });
    });
    const auto note = [&] {
        return diagram::provide_diagram(analyzer, uri, {}).find("still being indexed") !=
               std::string::npos;
    };
    analyzer.open(uri, top_text);

    // The file is read, but the index that has it is not published.
    analyzer.set_extra_files({mid});
    wait_for_publish();
    CHECK(analyzer.files_unpublished());
    CHECK(note());

    // That one is dropped: the list changed while it was built.
    analyzer.set_extra_files({top, mid, late});
    CHECK(note());
    hold(false);
    REQUIRE(analyzer.wait_until_read());
    CHECK(analyzer.project_index_snapshot()->shards.size() == 3);
    CHECK_FALSE(note());

    // After an edit nothing new can arrive, though the publish is still to come:
    // at once, and once it has begun.
    hold(true);
    analyzer.enqueue_parse(uri, "\n" + top_text);
    REQUIRE(analyzer.get_parsed_state(uri, std::chrono::seconds(30)));
    CHECK_FALSE(note());
    wait_for_publish();
    CHECK_FALSE(note());
    hold(false);
    REQUIRE(analyzer.wait_until_read());

    // Nor from a closed file that is read again.
    hold(true);
    analyzer.refresh_changed_extra_files({uri_from_path(mid)});
    CHECK_FALSE(note());
    wait_for_publish();
    CHECK_FALSE(note());
    hold(false);
    REQUIRE(analyzer.wait_until_read());

    // A listed file that is not there ends the load like any other.
    analyzer.set_extra_files({top, mid, (dir / "missing.sv").string()});
    REQUIRE(analyzer.wait_until_read());
    CHECK(analyzer.project_index_snapshot()->shards.size() == 2);
    CHECK_FALSE(note());

    // A list with nothing in it brings nothing.
    analyzer.set_extra_files({top, mid});
    analyzer.set_extra_files({});
    REQUIRE(analyzer.wait_until_read());
    CHECK_FALSE(note());

    // Not even when files were read for the list before, and not published.
    hold(true);
    analyzer.set_extra_files({mid});
    wait_for_publish();
    CHECK(note());
    analyzer.set_extra_files({});
    hold(false);
    REQUIRE(analyzer.wait_until_read());
    CHECK_FALSE(note());
    fs::remove_all(dir);
}

TEST_CASE("diagram: full of one bus on many blocks grows with its size", "[diagram][scaling]") {
    const auto drawing = [](int cells) {
        std::string text = "module c (input a, output y); assign y = a; endmodule\n"
                           "module m (input a);\n  wire [" + std::to_string(cells) + ":0] n;\n";
        for (int i = 0; i < cells; ++i)
            text += "  c u" + std::to_string(i) + " (.a(a), .y(n[" + std::to_string(i) + "]));\n";
        // The blocks past the limit are ends too, only not drawn.
        return [modules = model(text + "endmodule\n")] {
            return scaling::cost([&] { diagram::render(modules, {.width = 120, .full = true}); });
        };
    };
    scaling::check("diagram, one bus", 3.0, 8, drawing(400), drawing(3200));
}
