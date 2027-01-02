#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "analyzer.hpp"
#include "features/hover.hpp"
#include "features/signature_help.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace {

/// `defs` in a file of its own, asked about from another one.
struct Declared {
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "lazyverilog-declaration-text";
    std::filesystem::path path = dir / "defs.sv";
    std::string defs;
    Analyzer analyzer;

    Declared(std::string text, bool open) : defs(std::move(text)) {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(path, std::ios::binary) << defs;
        analyzer.set_extra_files({path.string()});
        analyzer.wait_for_background_index_idle();
        if (open)
            analyzer.open(uri_from_path(path), defs);
    }
    ~Declared() { std::filesystem::remove_all(dir); }

    lsTextDocumentPositionParams at_mark(const std::string& name, std::string text) {
        const auto mark = text.find('@');
        REQUIRE(mark != std::string::npos);
        text.erase(mark, 1);
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri_from_path(dir / (name + ".sv"));
        analyzer.open(params.textDocument.uri.raw_uri_, text);
        const auto before = std::string_view(text).substr(0, mark);
        const auto line = before.rfind('\n') + 1; // 0 when there is none
        params.position = lsPosition((int)std::ranges::count(before, '\n'), (int)(mark - line));
        return params;
    }
    std::string hover(const std::string& text) {
        const auto result = provide_hover(analyzer, at_mark("user", text));
        if (!result || !result->contents.second)
            return "nothing";
        auto value = result->contents.second->value;
        value.erase(0, value.find("*", value.find("** ") + 3) + 1); // `**name** — *`
        for (const std::string_view fence : {"*\n\n---\n\n```\n", "\n```"})
            if (const auto at = value.find(fence); at != std::string::npos)
                value.replace(at, fence.size(), at + fence.size() == value.size() ? "" : ": ");
        return value;
    }
    std::string signature(const std::string& text) {
        const auto result = provide_signature_help(analyzer, at_mark("caller", text));
        if (!result || result->signatures.empty())
            return "nothing";
        std::string all = result->signatures[0].label;
        for (const auto& each : result->signatures[0].parameters)
            all += " | " + each.label;
        return all;
    }
};

const std::string kDefs = R"SV(`define W 8
`define MAKE(T, n) T [`W-1:0] n``_made;
package pk;
  localparam int unsigned A = `W + 1, B = 2;
  parameter C = 3;
  typedef enum logic [1:0] {IDLE, RUN} st_t;
  typedef struct packed {
    logic [`W-1:0] /* no */ data, // nor this
                   more;
  } rec_t;
  logic [7:0] first = 8'h1,
              second [2], third;
  bit
    [3:0]
      split;
  `MAKE(logic, x)
  class box #(type T = int);
    rand logic [3:0] field [4];
    extern function int get(input string s = "x,y)", int n = 2);
    task run; endtask
    function void old; input [3:0] p, q; output r; endfunction
  endclass
  function automatic logic [3:0] two(input logic a, b, ref int c[$], input int d = f(1, 2));
  endfunction
endpackage
module dut #(parameter int P = 4, localparam int L = P * 2) (
  input wire [P-1:0] clk, rst, output logic [1:0] q [3]);
  wire [1:0] net_a, net_b;
  generate if (1) begin : g
    logic [7:0] a = 8'h1, b;
  end endgenerate
  genvar gi;
endmodule
interface bus (input logic ck);
endinterface
)SV";

} // namespace

TEST_CASE("declaration text: hover is the same for an open and a closed file",
          "[hover][declaration-text]") {
    for (const bool open : {false, true}) {
        CAPTURE(open);
        Declared f(kDefs, open);
        const auto in_pk = [&](const std::string& name) {
            return f.hover("module u; import pk::*; initial $display(@" + name + "); endmodule\n");
        };
        CHECK(in_pk("A") == "localparam: int unsigned = `W + 1");
        CHECK(in_pk("B") == "localparam: int unsigned = 2");
        CHECK(in_pk("C") == "parameter: = 3");
        CHECK(in_pk("RUN") == "enum_member: st_t");
        CHECK(in_pk("first") == "variable: logic [7:0]");
        CHECK(in_pk("second") == "variable: logic [7:0] [2]");
        CHECK(in_pk("third") == "variable: logic [7:0]");
        CHECK(in_pk("split") == "variable: bit [3:0]");
        CHECK(in_pk("x_made") == "variable: logic [8-1:0]");
        CHECK(f.hover("module u; pk::@st_t s; endmodule\n") ==
              "typedef: enum logic [1:0] {IDLE, RUN}");
        CHECK(f.hover("module u; pk::rec_t r; assign r.@more = 0; endmodule\n") ==
              "field: logic [`W-1:0]");
        CHECK(f.hover("module u; pk::box b; initial b.@field = 0; endmodule\n") ==
              "variable: logic [3:0] [4]");
        CHECK(f.hover("module u; pk::box #(.@T(bit)) b; endmodule\n") == "parameter: type = int");
        CHECK(f.hover("module u; dut #(.@P(1)) d(); endmodule\n") == "parameter: int = 4");
        CHECK(f.hover("module u; dut d(.@clk()); endmodule\n") == "port: input wire [P-1:0]");
        CHECK(f.hover("module u; dut d(.@rst()); endmodule\n") == "port: input wire [P-1:0]");
        CHECK(f.hover("module u; dut d(.@q()); endmodule\n") == "port: output logic [1:0] [3]");
        CHECK(f.hover("module u; dut d(); assign x = d.@net_b; endmodule\n") == "net: wire [1:0]");
        CHECK(f.hover("module u; dut d(); assign x = d.g.@b; endmodule\n") ==
              "variable: logic [7:0]");
        CHECK(f.hover("module u;\n  logic /* c */ [3:0] own [2];\n  `UNKNOWN(@own[0], own[1], '0)\n"
                      "endmodule\n") == "variable: logic [3:0] [2]");
        CHECK(f.hover("module u; import @pk::*; endmodule\n") == "package*");
        CHECK(f.hover("module u; initial pk::@two(); endmodule\n") ==
              "function: function logic [3:0] two(\n    input logic a,\n    input logic b,\n"
              "    ref int c[$],\n    input int d = f(1, 2)\n)");
        CHECK(f.hover("module u; @bus b(); endmodule\n") ==
              "interface: interface bus\n  input  logic  ck");
    }
}

TEST_CASE("declaration text: signature help is the same for an open and a closed file",
          "[signature][declaration-text]") {
    for (const bool open : {false, true}) {
        CAPTURE(open);
        Declared f(kDefs, open);
        CHECK(f.signature("module u; pk::box b; initial b.get(@); endmodule\n") ==
              "function int get(input string s = \"x,y)\", int n = 2)"
              " | input string s = \"x,y)\" | int n = 2");
        CHECK(f.signature("module u; pk::box b; initial b.old(@); endmodule\n") ==
              "old(input [3:0] p, input [3:0] q, output r)"
              " | input [3:0] p | input [3:0] q | output r");
        CHECK(f.signature("module u; pk::box b; initial b.run(@); endmodule\n") == "task run()");
    }
}

TEST_CASE("declaration text: a file that changed since it was indexed says nothing",
          "[hover][declaration-text]") {
    Declared f("package pk;\n  logic [7:0] wide;\nendpackage\n", false);
    const std::string user = "module u; initial pk::@wide = 0; endmodule\n";
    CHECK(f.hover(user) == "variable: logic [7:0]");
    std::ofstream(f.path, std::ios::binary) << "// one line more\npackage pk;\n  bit wide;\n";
    CHECK(f.hover(user) == "variable*");
}

TEST_CASE("declaration text: a header the client converted is read from the disk again once closed",
          "[hover][declaration-text][encoding]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog-declaration-text-converted";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto header = [](const std::string& comment) {
        return "typedef logic [1:0] two_t; // " + comment + "\nstruct {\n  logic a; // " + comment +
               "\n  logic [7:0] b; // " + comment + "\n} both;\n";
    };
    const std::string top = "module top;\n`include \"types.svh\"\n  assign both.a = 0;\nendmodule\n";
    // EUC-KR on the disk, UTF-8 from the editor: two bytes a syllable, and three.
    std::ofstream(dir / "types.svh", std::ios::binary) << header("\xC7\xD1\xB1\xDB");
    std::ofstream(dir / "top.sv", std::ios::binary) << top;

    Analyzer analyzer;
    analyzer.set_extra_files({(dir / "top.sv").string()});
    analyzer.wait_for_background_index_idle();
    const auto header_uri = uri_from_path(dir / "types.svh");
    const auto top_uri = uri_from_path(dir / "top.sv");
    const auto hover = [&] {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = top_uri;
        params.position = lsPosition(2, 10);
        const auto result = provide_hover(analyzer, params);
        return result && result->contents.second ? result->contents.second->value : "nothing";
    };
    const auto open = [&](const std::string& uri, const std::string& text) {
        analyzer.enqueue_parse(uri, text);
        analyzer.get_parsed_state(uri);
        analyzer.wait_for_background_index_idle();
    };
    const std::string type = "\nstruct { logic a; logic [7:0] b; }\n";
    const bool includer_first = GENERATE(false, true);
    CAPTURE(includer_first);
    if (includer_first)
        open(top_uri, top);
    open(header_uri, header("\xED\x95\x9C\xEA\xB8\x80")); // read with what includes it
    if (includer_first)
        CHECK(hover().find(type) != std::string::npos);
    analyzer.close(header_uri); // not edited
    analyzer.wait_for_background_index_idle();
    if (!includer_first)
        open(top_uri, top);
    CHECK(hover().find(type) != std::string::npos);
    fs::remove_all(dir);
}
