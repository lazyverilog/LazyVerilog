// AutoInst with [autoinst].use_named_arguments = false.
//
// A positional list that connects the wrong port still compiles, so every
// accepted case is also elaborated by slang before and after the edit, and each
// port must keep what it was connected to (keeps_connections()).

#include "analyzer.hpp"
#include "config.hpp"
#include "dynamic_file_index.hpp"
#include "features/code_action.hpp"
#include "features/lint.hpp"
#include "port_order.hpp"
#include "project_root.hpp"
#include "string_utils.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>

#include <slang/ast/Compilation.h>
#include <slang/ast/Expression.h>
#include <slang/ast/expressions/AssignmentExpressions.h>
#include <slang/ast/symbols/CompilationUnitSymbols.h>
#include <slang/ast/symbols/InstanceSymbols.h>
#include <slang/ast/symbols/PortSymbols.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

namespace fs = std::filesystem;

namespace {

const std::string kUri = "file:///tmp/lazyverilog_autoinst_positional_top.sv";

/// What the code action made of a document.
struct Outcome {
    bool offered{false};
    std::string title;
    std::string refusal; // the argument of lazyverilog.autoinstRefused
    std::string text;    // the document after the edit
};

Outcome run(const Analyzer& analyzer, const std::string& uri, int line, int col,
            Config config = {}) {
    config.autoinst.use_named_arguments = false;
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(line, col);
    params.range.end = params.range.start;

    Outcome out;
    for (auto& action : provide_code_actions(analyzer, config, params)) {
        if (action.title.rfind("AutoInst", 0) != 0)
            continue;
        CHECK_FALSE(out.offered); // one action, whatever happens
        out.offered = true;
        out.title = action.title;
        // Either an edit or a reason, never both and never neither.
        REQUIRE(action.edit.has_value() != action.command.has_value());
        if (action.command) {
            CHECK(action.command->command == "lazyverilog.autoinstRefused");
            REQUIRE(action.command->arguments.has_value());
            REQUIRE(action.command->arguments->size() == 1);
            action.command->arguments->front().Get(out.refusal);
            CHECK(out.refusal == out.title);
            continue;
        }
        const auto& edits = action.edit->changes->at(uri);
        REQUIRE(edits.size() == 1);
        out.text = analyzer.get_state(uri)->text;
        const auto& range = edits[0].range;
        const auto begin =
            lsp_position_to_byte_offset(out.text, range.start.line, range.start.character);
        const auto end = lsp_position_to_byte_offset(out.text, range.end.line, range.end.character);
        out.text.replace(begin, end - begin, edits[0].newText);
    }
    return out;
}

/// @p text with the cursor at its first `@@`, which is removed.
Outcome run_text(std::string text, Config config = {}) {
    const auto cursor = text.find("@@");
    REQUIRE(cursor != std::string::npos);
    text.erase(cursor, 2);
    const auto head = std::string_view(text).substr(0, cursor);
    const int line = (int)std::count(head.begin(), head.end(), '\n');
    const auto start = head.rfind('\n');
    Analyzer analyzer;
    analyzer.open(kUri, text);
    return run(analyzer, kUri, line,
               (int)utf16_length(head.substr(start == std::string_view::npos ? 0 : start + 1)),
               std::move(config));
}

/// Port name -> connected expression, for the instance `u` of the top module.
std::map<std::string, std::string> connections(const std::string& text) {
    using namespace slang::ast;
    slang::SourceManager sm;
    auto tree = slang::syntax::SyntaxTree::fromText(text, sm, "t.sv", "t.sv");
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    std::map<std::string, std::string> out;
    for (const auto* top : compilation.getRoot().topInstances) {
        const auto* symbol = top->body.find("u");
        if (!symbol || symbol->kind != SymbolKind::Instance)
            continue;
        for (const auto* conn : symbol->as<InstanceSymbol>().getPortConnections()) {
            auto& value = out[std::string(conn->port.name)];
            if (conn->port.kind == SymbolKind::InterfacePort) {
                if (const auto* target = conn->getIfaceConn().first)
                    value = target->name;
                continue;
            }
            const auto* expr = conn->getExpression();
            if (expr && expr->kind == ExpressionKind::Assignment)
                expr = &expr->as<AssignmentExpression>().left();
            if (!expr)
                continue;
            if (const auto* reference = expr->getSymbolReference();
                reference && expr->kind == ExpressionKind::NamedValue) {
                value = reference->name;
            } else if (expr->syntax) {
                const auto range = expr->syntax->sourceRange();
                const auto from = sm.getFullyExpandedLoc(range.start());
                const auto to = sm.getFullyExpandedLoc(range.end());
                value = text.substr(from.offset(), to.offset() - from.offset());
            }
        }
    }
    return out;
}

/// What was connected still is, to the same port; the rest is open or connected
/// to the signal of the port's name.
void keeps_connections(const std::string& before, const std::string& after) {
    const auto old_map = connections(before);
    const auto new_map = connections(after);
    REQUIRE_FALSE(old_map.empty());
    REQUIRE(old_map.size() == new_map.size());
    for (const auto& [port, value] : old_map) {
        INFO("port " << port << "\n" << after);
        REQUIRE(new_map.contains(port));
        const auto& now = new_map.at(port);
        if (!value.empty())
            CHECK(now == value);
        else
            CHECK((now.empty() || now == port));
    }
}

const std::string kSub = "module sub (\n"
                         "    input  logic       clk,\n"
                         "    input  logic       rst_n,\n"
                         "    input  logic [7:0] d,\n"
                         "    output logic [7:0] q\n"
                         ");\n"
                         "endmodule\n";
const std::string kSignals = "    logic clk, rst_n, x, y;\n    logic [7:0] d, q, dd, qq;\n";

std::string top_with(const std::string& instance) {
    return "module top;\n" + kSignals + "    " + instance + "\nendmodule\n";
}

/// The instance @p instance becomes, with the module declared by @p module.
void expands(const std::string& module, const std::string& instance, const std::string& expected) {
    INFO("instance: " << instance);
    const auto before = module + top_with(instance);
    const auto cursor = before.find("@@");
    REQUIRE(cursor != std::string::npos);
    auto clean = before;
    clean.erase(cursor, 2);
    const auto out = run_text(before);
    INFO(out.refusal << out.text);
    REQUIRE(out.offered);
    CHECK(out.refusal.empty());
    CHECK(out.text == module + top_with(expected));
    if (instance.find(" u ") != std::string::npos)
        keeps_connections(clean, out.text);
}

void refuses(const std::string& module, const std::string& instance, const std::string& why) {
    INFO("instance: " << instance);
    const auto out = run_text(module + top_with(instance));
    INFO(out.title << out.text);
    REQUIRE(out.offered);
    CHECK(out.refusal.find(why) != std::string::npos);
    CHECK(out.text.empty());
}

const std::string kFilled = "sub u(\n      clk,\n      rst_n,\n      d,\n      q\n    );";

struct TempTree {
    fs::path root;
    explicit TempTree(const std::string& name) {
        root = fs::temp_directory_path() / ("lazyverilog-autoinst-positional-" + name);
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::canonical(root);
    }
    ~TempTree() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    std::string write(const std::string& relative, const std::string& text) const {
        const auto path = root / relative;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        return path.string();
    }
};

/// The action on `sub @@u ();` in top.sv with @p files as the filelist.
Outcome run_project(const TempTree& tree, const std::vector<std::string>& files,
                    const std::string& top_dir = "", bool resolver = false,
                    const std::vector<std::string>& opened = {}) {
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    if (resolver)
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files(files);
    analyzer.wait_for_background_index_idle();
    for (size_t i = 0; i + 1 < opened.size(); i += 2)
        analyzer.open(uri_from_path(opened[i]), opened[i + 1]);
    const auto uri = uri_from_path(tree.root / top_dir / "top.sv");
    analyzer.open(uri, "module top;\n  sub u ();\nendmodule\n");
    return run(analyzer, uri, 1, 6);
}

const std::string kFilledShort = "module top;\n  sub u(\n    b,\n    a\n  );\nendmodule\n";

} // namespace

// ── The option ───────────────────────────────────────────────────────────────

TEST_CASE("autoinst: named connections stay the default", "[autoinst][autoinst-positional]") {
    CHECK(Config{}.autoinst.use_named_arguments);

    Analyzer analyzer;
    analyzer.open(kUri, kSub + top_with("sub u (dd, .q(qq));"));
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = kUri;
    params.range.start = lsPosition(10, 8);
    std::string text;
    for (const auto& action : provide_code_actions(analyzer, Config{}, params))
        if (action.title == "AutoInst: expand sub")
            text = action.edit->changes->at(kUri)[0].newText;
    // As before the option existed, whole lines and all.
    CHECK(text == "    sub u(\n"
                  "      .clk(clk),\n"
                  "      .rst_n(rst_n),\n"
                  "      .d(d),\n"
                  "      .q(qq)\n"
                  "    );\n");
}

// ── What it writes ───────────────────────────────────────────────────────────

TEST_CASE("autoinst positional: fills an empty instance in header order",
          "[autoinst][autoinst-positional]") {
    expands(kSub, "sub @@u ();", kFilled);
    expands(kSub, "sub u (@@);", kFilled);
    expands(kSub, "@@sub u (\n    );", kFilled);
}

TEST_CASE("autoinst positional: the line is enough to find the instance",
          "[autoinst][autoinst-positional]") {
    // The cursor in the indentation, as `^` or a lightbulb leaves it.
    auto text = kSub + top_with("sub u ();");
    text.insert(text.find("    sub u"), "@@");
    const auto out = run_text(text);
    CHECK(out.text == kSub + top_with(kFilled));
}

TEST_CASE("autoinst positional: named connections move to their port's position",
          "[autoinst][autoinst-positional]") {
    expands(kSub, "sub @@u (.q(qq[7:0]), .clk(x & y), .d({dd[3:0], d[3:0]}));",
            "sub u(\n      x & y,\n      rst_n,\n      {dd[3:0], d[3:0]},\n      qq[7:0]\n    );");
    // `.clk` alone, an open `.q()`, a trailing comma.
    expands(kSub, "sub @@u (.q(), .clk, .rst_n(x),);",
            "sub u(\n      clk,\n      x,\n      d,\n    );");
}

TEST_CASE("autoinst positional: positional connections stay and the rest is added",
          "[autoinst][autoinst-positional]") {
    expands(kSub, "sub @@u (x, y);", "sub u(\n      x,\n      y,\n      d,\n      q\n    );");
    // Being typed: the blank after the last comma is not a choice.
    expands(kSub, "sub @@u (x, );", "sub u(\n      x,\n      rst_n,\n      d,\n      q\n    );");
    // A blank in the middle is, and so is the last one of a full list.
    expands(kSub, "sub @@u (x, , dd);", "sub u(\n      x,\n      ,\n      dd,\n      q\n    );");
    expands(kSub, "sub @@u (x, y, dd, );", "sub u(\n      x,\n      y,\n      dd,\n    );");
    expands(kSub, "sub @@u (x, y, dd, qq);",
            "sub u(\n      x,\n      y,\n      dd,\n      qq\n    );");
    expands(kSub, "sub @@u (x, y, dd, qq, );",
            "sub u(\n      x,\n      y,\n      dd,\n      qq\n    );");
}

TEST_CASE("autoinst positional: .* becomes the signals of the ports' names",
          "[autoinst][autoinst-positional]") {
    expands(kSub, "sub @@u (.*);", kFilled);
    expands(kSub, "sub @@u (.*, .q(qq));",
            "sub u(\n      clk,\n      rst_n,\n      d,\n      qq\n    );");
}

TEST_CASE("autoinst positional: twice is the same as once", "[autoinst][autoinst-positional]") {
    const auto once = run_text(kSub + top_with("sub @@u (.q(), .d(dd), .* /* rest */);"));
    REQUIRE_FALSE(once.text.empty());
    auto again = once.text;
    again.insert(again.find("sub u(") + 4, "@@");
    CHECK(run_text(again).text == once.text);
}

TEST_CASE("autoinst positional: comments go with their connection",
          "[autoinst][autoinst-positional]") {
    expands(kSub,
            "sub @@u (\n"
            "      // data first\n"
            "      .d(dd), // data\n"
            "      /* clock */ .clk(x),\n"
            "      .q(qq) // out\n"
            "      // end\n"
            "    );",
            "sub u(\n"
            "      /* clock */\n"
            "      x,\n"
            "      rst_n,\n"
            "      // data first\n"
            "      dd, // data\n"
            "      qq // out\n"
            "      // end\n"
            "    );");
    const auto marker = run_text(kSub + top_with("sub @@u (/*AUTOINST*/);"));
    CHECK(marker.text.find("/*AUTOINST*/") != std::string::npos);
    keeps_connections(kSub + top_with("sub u ();"), marker.text);
    // A line comment inside the parentheses must not swallow the comma.
    const auto inner = run_text(kSub + top_with("sub @@u (.clk(x // why\n), .rst_n /*a*/ (y));"));
    CHECK(inner.text.find("// why\n") != std::string::npos);
    CHECK(inner.text.find("/*a*/") != std::string::npos);
    keeps_connections(kSub + top_with("sub u (.clk(x), .rst_n(y));"), inner.text);
    // One on its own line between a connection and its comma.
    expands(kSub, "sub @@u (x\n      // about x\n      , y);",
            "sub u(\n      x,\n      // about x\n      y,\n      d,\n      q\n    );");
    // Leading commas, a comment after the parenthesis, one on a blank.
    const auto leading = run_text(kSub + top_with("sub @@u ( // ports\n"
                                                  "      x // clock\n"
                                                  "      , /* open */\n"
                                                  "      , dd // data\n"
                                                  "    );"));
    CHECK(leading.text.find("( // ports\n") != std::string::npos);
    keeps_connections(kSub + top_with("sub u (x, , dd);"), leading.text);
}

TEST_CASE("autoinst positional: the rest of the statement stays as written",
          "[autoinst][autoinst-positional]") {
    const std::string param = "module sub #(parameter int W = 8, parameter int N = 2) (\n"
                              "    input logic clk, input logic [W-1:0] d [N]);\nendmodule\n";
    const auto out = run_text(param + top_with("(* keep *) sub #(.W(4), .N(3)) @@u_a [1:0] ();"));
    CHECK(out.text.find("(* keep *) sub #(") != std::string::npos);
    CHECK(out.text.find(".W(4)") != std::string::npos);
    CHECK(out.text.find("[1:0](\n      clk,\n      d\n    );") != std::string::npos);

    // Two instances in one statement: only the one under the cursor changes.
    const auto two = run_text(kSub + top_with("sub u_a (x), @@u_b (y);"));
    CHECK(two.text.find("u_a(") != std::string::npos);
    CHECK(two.text.find("y,\n      rst_n") != std::string::npos);
    CHECK(two.text.find("x,\n      rst_n") == std::string::npos);

    // Neighbours on the line, and columns past a non-ASCII comment.
    const auto line = run_text(kSub + top_with("/* 시계 */ assign x = y; sub @@u (); assign y = x;"));
    CHECK(line.text.find("/* 시계 */ assign x = y; sub u(\n") != std::string::npos);
    CHECK(line.text.find("\n    ); assign y = x;\n") != std::string::npos);
}

TEST_CASE("autoinst positional: CRLF documents", "[autoinst][autoinst-positional]") {
    std::string text;
    for (const char c : kSub + top_with("sub @@u (\n      .q(qq), // out\n      .clk(x)\n    );"))
        text += c == '\n' ? std::string("\r\n") : std::string(1, c);
    const auto out = run_text(text);
    CHECK(out.text.find("sub u(\n      x,\n      rst_n,\n      d,\n      qq // out\n    );\r\n") !=
          std::string::npos);
}

TEST_CASE("autoinst positional: macros in a connection are kept as written",
          "[autoinst][autoinst-positional]") {
    const std::string defines = "`define ONE x\n`define ID(a) a\n`define PAIR x, y\n`define NONE\n";
    expands(defines + kSub, "sub @@u (.d(`ID(dd)), .clk(`ONE), .rst_n(`ID(x) & `ONE));",
            "sub u(\n      `ONE,\n      `ID(x) & `ONE,\n      `ID(dd),\n      q\n    );");
    refuses(defines + kSub, "sub @@u (`PAIR);", "a macro or include file writes part");
    refuses(defines + kSub, "sub @@u (x, `NONE y);", "macro or directive between");
    refuses("`define CONN .clk(x)\n" + kSub, "sub @@u (`CONN);", "a macro or include file");
    refuses("`define SUB sub u\n" + kSub, "`SUB @@();", "a macro or include file");
}

TEST_CASE("autoinst positional: escaped names keep the space that ends them",
          "[autoinst][autoinst-positional]") {
    const std::string module =
        "module sub (input logic \\a.b , input logic \\input , input logic c);\nendmodule\n";
    const auto text = "module top;\n  logic \\a.b , \\input , \\x+y , c;\n"
                      "  sub @@u (.c(\\x+y ), .\\a.b );\nendmodule\n";
    const auto out = run_text(module + text);
    CHECK(out.text.find("\\a.b ,\n") != std::string::npos);
    auto clean = module + text;
    clean.erase(clean.find("@@"), 2);
    keeps_connections(clean, out.text);
}

// ── Port lists ───────────────────────────────────────────────────────────────

TEST_CASE("autoinst positional: a non-ANSI module's order is its header's",
          "[autoinst][autoinst-positional]") {
    // The body declares them the other way round, which is the order the index
    // lists the ports in.
    const std::string module = "module sub (q, clk, d, rst_n);\n"
                               "    input rst_n; input [7:0] d;\n"
                               "    input clk; output [7:0] q;\n"
                               "endmodule\n";
    expands(module, "sub @@u (.clk(x));", "sub u(\n      q,\n      x,\n      d,\n      rst_n\n    );");
}

TEST_CASE("autoinst positional: explicit ports go by their outer name",
          "[autoinst][autoinst-positional]") {
    expands("module sub (.clk(inner), .d({hi, lo}));\n"
            "    input inner; input [3:0] hi, lo;\nendmodule\n",
            "sub @@u (.d(dd));", "sub u(\n      clk,\n      dd\n    );");
    expands("module sub (input logic rst_n, input .clk(1'b1));\nendmodule\n", "sub @@u ();",
            "sub u(\n      rst_n,\n      clk\n    );");
}

TEST_CASE("autoinst positional: interface and modport ports", "[autoinst][autoinst-positional]") {
    const std::string design = "interface bus_if (input logic clk);\n    logic v;\n"
                               "    modport m (output v);\nendinterface\n"
                               "module sub (bus_if.m bus, interface any, input logic clk);\n"
                               "endmodule\n"
                               "module top;\n    logic clk;\n    bus_if b (clk);\n"
                               "    bus_if any (clk);\n"
                               "    sub @@u (.clk(clk), .bus(b));\nendmodule\n";
    const auto out = run_text(design);
    CHECK(out.text.find("sub u(\n      b,\n      any,\n      clk\n    );") != std::string::npos);
    auto clean = design;
    clean.erase(clean.find("@@"), 2);
    keeps_connections(clean, out.text);
    // An interface is instantiated the same way.
    const auto bus = run_text("interface bus_if (input logic clk, input logic rst_n);\n"
                              "endinterface\nmodule top;\n  bus_if @@b (.rst_n(r));\nendmodule\n");
    CHECK(bus.text.find("bus_if b(\n    clk,\n    r\n  );") != std::string::npos);
}

TEST_CASE("autoinst positional: comments and macros in the port list",
          "[autoinst][autoinst-positional]") {
    expands("`define CLOCKS input logic clk, input logic rst_n\n"
            "module sub (\n    // clocks, input x,\n    `CLOCKS, /* data , */ input logic d);\n"
            "endmodule\n",
            "sub @@u (.d(x));", "sub u(\n      clk,\n      rst_n,\n      x\n    );");
}

TEST_CASE("autoinst positional: a module nested in the file", "[autoinst][autoinst-positional]") {
    const auto out = run_text("module top;\n  module sub (input logic b, input logic a);\n"
                              "  endmodule\n  sub @@u ();\nendmodule\n");
    CHECK(out.text.find("sub u(\n    b,\n    a\n  );") != std::string::npos);
}

// ── Refusals ─────────────────────────────────────────────────────────────────

TEST_CASE("autoinst positional: refuses a port list that is not one list",
          "[autoinst][autoinst-positional]") {
    const std::string body = "input a; input b; input c;\nendmodule\n";
    refuses("module sub (input a,\n`ifdef DFT\n input b,\n`endif\n input c);\nendmodule\n",
            "sub @@u ();", "depends on an `ifdef");
    // The branch that is taken.
    refuses("module sub (input a\n`ifndef DFT\n , input b\n`endif\n);\nendmodule\n", "sub @@u ();",
            "depends on an `ifdef");
    refuses("module sub\n`ifdef DFT\n (a, b)\n`else\n (b, a)\n`endif\n;\n input a, b;\nendmodule\n",
            "sub @@u ();", "depends on an `ifdef");
    // Whole declarations, the other one before, after and as a header only.
    const std::string ab = "module sub (input a, input b);\nendmodule\n";
    const std::string ba = "module automatic sub (input b, input a);\nendmodule\n";
    refuses("`ifdef FPGA\n" + ba + "`else\n" + ab + "`endif\n", "sub @@u ();",
            "an `ifdef selects between");
    refuses("`ifndef FPGA\n" + ab + "`else\n" + ba + "`endif\n", "sub @@u ();",
            "an `ifdef selects between");
    refuses("`ifndef FPGA\nmodule sub (a, b);\n`elsif ASIC\nmodule sub (b, a);\n`endif\n"
            "input a, b;\nendmodule\n",
            "sub @@u ();", "an `ifdef selects between");
    refuses("`ifndef FPGA\nmodule sub (input a, input b);\n`else\nmodule sub (input b, input a);\n"
            "`endif\nendmodule\n",
            "sub @@u ();", "an `ifdef selects between");
    // The same inside another module, before a member and at the end.
    const auto nested = [&](const std::string& body) {
        return run_text("module top;\n" + body + "endmodule\n").refusal;
    };
    CHECK(nested("`ifdef FPGA\n" + ba + "`else\n" + ab + "`endif\nsub @@u ();\n")
              .find("an `ifdef selects between") != std::string::npos);
    CHECK(nested(ab + "sub @@u ();\n`ifdef FPGA\n" + ba + "`endif\n")
              .find("an `ifdef selects between") != std::string::npos);
    // Unknown macros and syntax errors leave ports out of the tree.
    refuses("module sub (input a, `EXTRA_PORTS input b);\nendmodule\n", "sub @@u ();",
            "syntax error or an unknown macro");
    refuses("module sub (input a, input , input b)\nendmodule\n", "sub @@u ();",
            "syntax error or an unknown macro");
    refuses("module sub ();\n" + body, "sub @@u ();", "does not list every port");
    refuses("module sub;\n" + body, "sub @@u ();", "does not list every port");
    refuses("module sub (a, b);\n" + body, "sub @@u ();", "does not list every port");
    refuses("module sub (.*);\n" + body, "sub @@u ();", "does not list every port");
    expands("module sub (.a(), b);\n input b;\nendmodule\n", "sub @@u (.a(), .b(x));",
            "sub u(\n      ,\n      x\n    );");
    refuses("module sub (a, a);\n input a;\nendmodule\n", "sub @@u ();", "lists a port twice");
}

TEST_CASE("autoinst positional: an include guard is not a choice between modules",
          "[autoinst][autoinst-positional]") {
    expands("`ifndef SUB_SV\n`define SUB_SV\n" + kSub + "`endif\n`ifdef OTHER\nmodule other;\n"
            "endmodule\nvirtual interface sub vif;\n`endif\n",
            "sub @@u ();", kFilled);
}

TEST_CASE("autoinst positional: a port with no name can be kept, not filled",
          "[autoinst][autoinst-positional]") {
    const std::string module = "module sub (a[3:0], {b, c}, clk);\n"
                               "    input [7:0] a; input b, c, clk;\nendmodule\n";
    refuses(module, "sub @@u ();", "port 1 of the module has no name");
    refuses(module, "sub @@u (d[3:0]);", "port 2 of the module has no name");
    const auto out = run_text(module + top_with("sub @@u (d[3:0], {x, y});"));
    CHECK(out.text.find("d[3:0],\n      {x, y},\n      clk\n") != std::string::npos);
    refuses("module sub (clk, , rst_n);\n input clk, rst_n;\nendmodule\n", "sub @@u ();",
            "port 2 of the module has no name");
}

TEST_CASE("autoinst positional: refuses connections it cannot place",
          "[autoinst][autoinst-positional]") {
    refuses(kSub, "sub @@u (x, .q(qq));", "mixes named and positional");
    refuses(kSub, "sub @@u (.*, x);", "mixes named and positional");
    refuses(kSub, "sub @@u (.old(x));", "the module has no port 'old'");
    refuses(kSub, "sub @@u (.clk(x), .clk(y));", "port 'clk' is connected twice");
    refuses(kSub, "sub @@u (x, y, dd, qq, d);", "has 5 connections, the module has 4 ports");
    refuses(kSub, "sub @@u (x,\n`ifdef A\n y\n`else\n x\n`endif\n);", "`ifdef between the");
    refuses(kSub, "sub @@u (x\n`ifdef A\n , y\n`endif\n);", "`ifdef between the");
    refuses(kSub, "sub @@u (.clk(x), (* mark *) .rst_n(y));", "macro or directive between");
}

TEST_CASE("autoinst positional: a default a blank or .* would change is refused",
          "[autoinst][autoinst-positional]") {
    const std::string module =
        "module sub (input logic clk, input logic en = 1'b1);\nendmodule\n";
    refuses(module, "sub @@u (.clk(x), .en());", "a blank position would give it its default");
    refuses(module, "sub @@u (.clk(x), .*);", "'.*' may leave port 'en' at its default");
    expands(module, "sub @@u (.en(y), .*);", "sub u(\n      clk,\n      y\n    );");
}

TEST_CASE("autoinst positional: refuses half-typed and broken instances",
          "[autoinst][autoinst-positional]") {
    refuses(kSub, "sub @@u (x, y", "the instance is not complete");
    refuses(kSub, "sub @@u (x, y)", "the instance is not complete");
    refuses(kSub, "sub @@u (x\n    assign x = y;", "the instance is not complete");
    refuses(kSub, "sub @@u (x y);", "syntax error or an unknown macro");
    refuses(kSub, "sub @@u (x, `NOPE);", "syntax error or an unknown macro");
    refuses(kSub, "sub @@u (.clk(x), .);", "syntax error or an unknown macro");
    // Not an instance yet, or nothing to connect: no action, as with names.
    CHECK_FALSE(run_text(kSub + top_with("sub @@u")).offered);
    CHECK_FALSE(run_text(kSub + top_with("assign @@x = y;")).offered);
    CHECK_FALSE(run_text(top_with("unknown @@u ();")).offered);
    CHECK_FALSE(run_text("module sub ();\nendmodule\n" + top_with("sub @@u ();")).offered);
}

TEST_CASE("autoinst positional: asks for the cursor when a line has several instances",
          "[autoinst][autoinst-positional]") {
    auto text = kSub + top_with("sub u_a (); sub u_b ();");
    text.insert(text.find("    sub u_a"), "@@");
    CHECK(run_text(text).refusal.find("put the cursor on one") != std::string::npos);
    const auto picked = run_text(kSub + top_with("sub u_a (); sub @@u_b ();"));
    CHECK(picked.text.find("sub u_a (); sub u_b(\n      clk,") != std::string::npos);
}

// ── Other files ──────────────────────────────────────────────────────────────

TEST_CASE("autoinst positional: closed files answer from the index",
          "[autoinst][autoinst-positional]") {
    TempTree tree("closed");
    const auto sub = tree.write("sub.sv", "module sub (b, a);\ninput a;\ninput b;\nendmodule\n");
    CHECK(run_project(tree, {sub}).text == kFilledShort);

    const auto cond = tree.write(
        "cond.sv", "module sub (input b\n`ifdef X\n, input a\n`endif\n);\nendmodule\n");
    CHECK(run_project(tree, {cond}).refusal.find("`ifdef (cond.sv)") != std::string::npos);

    // A file of one module: slang's root is the module, not a file around it.
    for (const std::string directive : {"`ifdef", "`ifndef"}) {
        const auto twins = tree.write(
            "twins.sv", directive + " FPGA\nmodule sub (input a, input b);\nendmodule\n`else\n"
                                    "module sub (input b, input a);\nendmodule\n`endif\n");
        CHECK(run_project(tree, {twins}).refusal.find("selects between declarations of it "
                                                      "(twins.sv)") != std::string::npos);
    }

    tree.write("ports.svh", "input b, input a\n");
    const auto inc = tree.write("inc.sv", "module sub (\n`include \"ports.svh\"\n);\nendmodule\n");
    CHECK(run_project(tree, {inc}).refusal.find("includes another file (inc.sv)") !=
          std::string::npos);
}

TEST_CASE("autoinst positional: refuses connections an include file writes",
          "[autoinst][autoinst-positional]") {
    TempTree tree("include");
    tree.write("list.svh", "x, y");
    tree.write("one.svh", "x");
    tree.write("open.svh", "(x");
    const auto refused = [&](const std::string& instance) {
        const auto uri = uri_from_path(tree.root / "top.sv");
        Analyzer analyzer;
        analyzer.open(uri, kSub + top_with(instance));
        const auto out = run(analyzer, uri, 10, 8);
        CHECK(out.text.empty());
        return out.refusal;
    };
    CHECK(refused("sub u (\n`include \"list.svh\"\n);").find("include file writes part") !=
          std::string::npos);
    CHECK(refused("sub u (.clk(\n`include \"one.svh\"\n), .q(q));")
              .find("include file writes part") != std::string::npos);
    CHECK(refused("sub u \n`include \"open.svh\"\n);").find("include file writes part") !=
          std::string::npos);
}

TEST_CASE("autoinst positional: errors of an include elsewhere do not matter",
          "[autoinst][autoinst-positional]") {
    TempTree tree("broken-include");
    tree.write("broken.svh", "wire w = ;\n");
    const auto uri = uri_from_path(tree.root / "top.sv");
    Analyzer analyzer;
    analyzer.open(uri, "`include \"broken.svh\"\n" + kSub + top_with("sub u ();"));
    CHECK(run(analyzer, uri, 11, 8).text.find(kFilled) != std::string::npos);
}

TEST_CASE("autoinst positional: refuses modules declared with different ports",
          "[autoinst][autoinst-positional]") {
    TempTree tree("duplicate");
    const auto ba = tree.write("asic.sv", "module sub (input b, input a);\nendmodule\n");
    const auto ab = tree.write("fpga.sv", "module sub (input a, input b);\nendmodule\n");
    const auto same = tree.write("sim/asic.sv", "module sub (input b, input a);\nendmodule\n");
    const auto other = tree.write("syn/asic.sv", "module sub (input a, input b);\nendmodule\n");

    const auto refused = run_project(tree, {ba, ab});
    CHECK(refused.refusal.find("declared with different ports in asic.sv and fpga.sv") !=
          std::string::npos);
    // Files of one name are told apart by their path, in the platform's spelling.
    CHECK(run_project(tree, {ba, other}).refusal.find("syn") != std::string::npos);
    // The same list twice is no conflict.
    CHECK(run_project(tree, {ba, same}).text == kFilledShort);
}

TEST_CASE("autoinst positional: an open buffer replaces its file",
          "[autoinst][autoinst-positional]") {
    TempTree tree("open");
    const auto sub = tree.write("sub.sv", "module sub (input a, input b);\nendmodule\n");
    // Unsaved: the order on disk no longer holds.
    CHECK(run_project(tree, {sub}, "", false,
                      {sub, "module sub (input b, input a);\nendmodule\n"})
              .text == kFilledShort);
}

TEST_CASE("autoinst positional: another project's module does not count",
          "[autoinst][autoinst-positional][project-root]") {
    TempTree tree("projects");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    const auto a = tree.write("chip_a/sub.sv", "module sub (input a, input b);\nendmodule\n");
    const auto b = tree.write("chip_b/sub.sv", "module sub (input b, input a);\nendmodule\n");
    CHECK(run_project(tree, {a, b}, "chip_b", true).text == kFilledShort);
    CHECK(run_project(tree, {a, b}, "chip_a", true).text ==
          "module top;\n  sub u(\n    a,\n    b\n  );\nendmodule\n");
    // Only the other project has it: it is what the instance means.
    CHECK(run_project(tree, {b}, "chip_a", true).text == kFilledShort);
    // From no project, either may be meant.
    CHECK(run_project(tree, {a, b}, "", true).refusal.find("different ports") !=
          std::string::npos);
}

// ── Around it ────────────────────────────────────────────────────────────────

TEST_CASE("port order: the open buffer's index and the shard agree",
          "[autoinst-positional][index]") {
    const std::string text = "package p;\nendpackage\n"
                             "interface i (input logic c = 1'b0);\nendinterface\n"
                             "module m (b, a[1:0], .x(c));\ninput [1:0] a; input b, c;\nendmodule\n"
                             "module n (input a\n`ifdef Q\n, input b\n`endif\n);\nendmodule\n";
    Analyzer analyzer;
    analyzer.open(kUri, text);
    const auto state = analyzer.get_state(kUri);
    const auto& open = get_dynamic_index(*state);
    const auto shard = SyntaxIndex::build(*state->tree, state->text);
    REQUIRE(open.modules.size() == 4);
    REQUIRE(shard.modules.size() == 4);
    for (size_t i = 0; i < 4; ++i)
        CHECK(open.modules[i].port_order == shard.modules[i].port_order);
    CHECK(shard.modules[0].port_order == PortOrder{});
    CHECK(shard.modules[1].port_order == PortOrder{PortOrderStatus::Known, {{"c", true}}});
    CHECK(shard.modules[2].port_order ==
          PortOrder{PortOrderStatus::Known, {{"b", false}, {"", false}, {"x", false}}});
    CHECK(shard.modules[3].port_order == PortOrder{PortOrderStatus::ConditionalPorts, {}});
}

TEST_CASE("port order: a missing include outside the port list does not matter",
          "[autoinst][autoinst-positional]") {
    expands("`include \"no_such_file.svh\"\n" + kSub, "sub @@u ();", kFilled);
}

TEST_CASE("lint: a full positional instance misses no port", "[lint][autoinst-positional]") {
    LintConfig cfg;
    cfg.instance.enable = true;
    cfg.instance.stale_instance_diagnostic = true;
    const auto count = [&](const std::string& instance) {
        Analyzer analyzer;
        analyzer.open(kUri, kSub + top_with(instance));
        return run_lint(*analyzer.get_state(kUri), cfg).size();
    };
    CHECK(count("sub u (x, y, dd, qq);") == 0);
    CHECK(count("sub u (x, y, dd, );") == 0);
    // Too short: reported as it was.
    CHECK(count("sub u (x, y);") == 4);
    CHECK(count("sub u ();") == 4);
}
