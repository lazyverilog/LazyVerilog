#include "design_units.hpp"
#include "analyzer.hpp"
#include "dynamic_file_index.hpp"
#include "features/autoarg.hpp"
#include "features/autofunc.hpp"
#include "features/autoinst.hpp"
#include "features/autowire.hpp"
#include "features/code_action.hpp"
#include "features/formatter.hpp"
#include "features/hover.hpp"
#include "features/lint.hpp"
#include "features/rtl_tree.hpp"
#include "features/signature_help.hpp"
#include "features/workspace_symbols.hpp"
#include "string_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>

TEST_CASE("autoinst: skips module parameters from project index", "[autoinst]") {
    const auto module_path = std::filesystem::temp_directory_path() /
                             "lazyverilog_autoinst_param_memory.sv";
    {
        std::ofstream out(module_path);
        out << R"SV(module memory #(
    parameter WIDTH = 8
)(
    i_clk, address, i_data,
    i_test, o_data, o_test,
    o_test2, o_test3
);
input logic i_clk;
input logic [WIDTH-1:0] address;
input logic [WIDTH-1:0] i_data;
input logic i_test;
output logic [WIDTH-1:0] o_data;
output logic o_test;
output logic o_test2;
output logic o_test3;
endmodule
)SV";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({module_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_autoinst_param_top.sv";
    const std::string top = R"SV(module top;
    memory u_mem2 ();
endmodule
)SV";
    analyzer.open(uri, top);
    auto state = analyzer.get_state(uri);
    REQUIRE(state);

    DesignUnits units(analyzer, state);
    auto result = autoinst_named(*state, 1, 12, units);
    REQUIRE(result.has_value());
    CHECK(result->refusal.empty());
    const auto& formatted = result->edit.text;
    CHECK(formatted.find(".WIDTH") == std::string::npos);
    CHECK(formatted.find(".i_clk") != std::string::npos);
}

TEST_CASE("hover: formats symbol info as markdown", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_fixture.sv";
    analyzer.open(uri, R"(
module top(input logic [3:0] a);
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(1, 29);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value.find("**a**") != std::string::npos);
    CHECK(hover->contents.second->value.find("input logic [3:0]") != std::string::npos);
}

TEST_CASE("hover: preprocessor directives get no hover", "[hover][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_hover_directives/top.sv";
    analyzer.open(uri, "`timescale 1ns/1ps\n"
                       "`default_nettype none\n"
                       "`include \"missing.svh\"\n"
                       "`define ON 1\n"
                       "`ifdef ON\n"
                       "module top;\n"
                       "  int l = `__LINE__;\n"
                       "  int m = `ON;\n"
                       "endmodule\n"
                       "`endif\n"
                       "`resetall\n");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    for (const auto& [line, col] : std::vector<std::pair<int, int>>{
             {0, 1}, {1, 1}, {2, 1}, {3, 1}, {4, 1}, {6, 11}, {9, 1}, {10, 1}}) {
        CAPTURE(line, col);
        params.position = lsPosition(line, col);
        CHECK_FALSE(provide_hover(analyzer, params).has_value());
    }

    // A macro this file defines still answers.
    params.position = lsPosition(7, 11);
    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value.find("ON") != std::string::npos);
}

TEST_CASE("hover: a module declared only in another open buffer is described", "[hover]") {
    Analyzer analyzer;
    const std::string sub_uri = "file:///tmp/lazyverilog_hover_open/sub.sv";
    const std::string top_uri = "file:///tmp/lazyverilog_hover_open/top.sv";
    analyzer.open(sub_uri, "module sub #(parameter int W = 4) (input logic clk);\nendmodule\n");
    analyzer.open(top_uri, "module top(input logic clk);\n  sub #(.W(8)) u_sub(.clk(clk));\nendmodule\n");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = top_uri;
    params.position = lsPosition(1, 3);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value.find("sub") != std::string::npos);
}

TEST_CASE("hover: includes unpacked dimensions on ports", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_port_dimensions.sv";
    const std::string text = R"(
`define WIDTH 8
`define DEPTH 4
module ansi_top(
    input logic [1:0] ansi_data [7:0],
    output wire [3:0] ansi_net [2],
    input logic [`WIDTH-1:0] ansi_macro_data [`DEPTH]
);
endmodule

module non_ansi_top(
    non_ansi_data,
    non_ansi_b,
    non_ansi_macro
);
input logic [1:0] non_ansi_data [7:0];
input logic [1:0] non_ansi_b [3:0];
input logic [`WIDTH-1:0] non_ansi_macro [`DEPTH];
endmodule
)";
    analyzer.open(uri, text);

    auto position_of = [&](std::string_view needle) {
        const auto offset = text.find(needle);
        REQUIRE(offset != std::string::npos);

        int line = 0;
        int col = 0;
        for (size_t i = 0; i < offset; ++i) {
            if (text[i] == '\n') {
                ++line;
                col = 0;
            } else {
                ++col;
            }
        }
        return lsPosition(line, col);
    };

    auto hover_on = [&](std::string_view needle) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = position_of(needle);
        return provide_hover(analyzer, params);
    };

    auto ansi_data_hover = hover_on("ansi_data");
    REQUIRE(ansi_data_hover.has_value());
    REQUIRE(ansi_data_hover->contents.second.has_value());
    CHECK(ansi_data_hover->contents.second->value ==
          "**ansi_data** — *port*\n\n---\n\n```\ninput logic [1:0] [7:0]\n```");

    auto ansi_net_hover = hover_on("ansi_net");
    REQUIRE(ansi_net_hover.has_value());
    REQUIRE(ansi_net_hover->contents.second.has_value());
    CHECK(ansi_net_hover->contents.second->value ==
          "**ansi_net** — *port*\n\n---\n\n```\noutput wire [3:0] [2]\n```");

    auto non_ansi_data_hover = hover_on("non_ansi_data [7:0]");
    REQUIRE(non_ansi_data_hover.has_value());
    REQUIRE(non_ansi_data_hover->contents.second.has_value());
    CHECK(non_ansi_data_hover->contents.second->value ==
          "**non_ansi_data** — *port*\n\n---\n\n```\ninput logic [1:0] [7:0]\n```");

    auto non_ansi_b_hover = hover_on("non_ansi_b [3:0]");
    REQUIRE(non_ansi_b_hover.has_value());
    REQUIRE(non_ansi_b_hover->contents.second.has_value());
    CHECK(non_ansi_b_hover->contents.second->value ==
          "**non_ansi_b** — *port*\n\n---\n\n```\ninput logic [1:0] [3:0]\n```");

    auto ansi_macro_hover = hover_on("ansi_macro_data");
    REQUIRE(ansi_macro_hover.has_value());
    REQUIRE(ansi_macro_hover->contents.second.has_value());
    CHECK(ansi_macro_hover->contents.second->value ==
          "**ansi_macro_data** — *port*\n\n---\n\n```\ninput logic [`WIDTH-1:0] [`DEPTH]\n```");

    auto non_ansi_macro_hover = hover_on("non_ansi_macro [`DEPTH]");
    REQUIRE(non_ansi_macro_hover.has_value());
    REQUIRE(non_ansi_macro_hover->contents.second.has_value());
    CHECK(non_ansi_macro_hover->contents.second->value ==
          "**non_ansi_macro** — *port*\n\n---\n\n```\ninput logic [`WIDTH-1:0] [`DEPTH]\n```");
}

// A declaration the macro *body* creates has every token mapped back to the
// invocation, so the spelling-preserving renderer reported the invocation as
// the variable's type.  The declaration's own tokens are the answer there; a
// hand-written declaration that merely uses a macro keeps its spelling (the
// port test above is the guard for that).
TEST_CASE("hover: a macro-generated declaration reports its real type", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_macro_generated_decl.sv";
    const std::string text = R"(
`define DECLARE_COUNTER(name, width) \
  logic [width-1:0] name``_cnt;

module macro_decl(input logic clk);
  `DECLARE_COUNTER(beat, 8)
endmodule
)";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    // Cursor on the macro invocation, which is where the generated declaration
    // is reported.
    params.position = lsPosition(5, 20);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    const auto& value = hover->contents.second->value;
    CHECK(value.find("**beat_cnt**") != std::string::npos);
    CHECK(value.find("logic") != std::string::npos);
    CHECK(value.find("DECLARE_COUNTER") == std::string::npos);
}

TEST_CASE("hover: memory_top style non-ANSI port declaration keeps full dimensions", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_memory_top_style_port.sv";
    const std::string text = R"(
module memory_top(
    i_data
);
input     logic      [1:0]       i_data            [7:0]         ; // input
endmodule
)";
    analyzer.open(uri, text);

    const auto offset = text.find("i_data            [7:0]");
    REQUIRE(offset != std::string::npos);

    int line = 0;
    int col = 0;
    for (size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());

    // Regression for the original demo/memory_top.sv report:
    //
    //     input logic [1:0] i_data [7:0];
    //
    // Hover used to show only the direction and packed range:
    //
    //     input logic [1:0]
    //
    // The unpacked [7:0] dimension is attached to the declarator, not the port
    // header, so the hover renderer and SyntaxIndex must both append it.
    CHECK(hover->contents.second->value ==
          "**i_data** — *port*\n\n---\n\n```\ninput logic [1:0] [7:0]\n```");
}

TEST_CASE("hover: expression lookup stays in current module scope", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_scope_duplicate_names.sv";
    const std::string text = R"(
typedef logic [7:0] fifo_entry_t;

module memory_top;
    logic [3:0] o_d;
    logic [3:0] sink;
    assign sink = o_d;
endmodule

module inv(
    i_a, o_d
);
input  fifo_entry_t [3:0] i_a;
output fifo_entry_t [3:0] o_d;
endmodule
)";
    analyzer.open(uri, text);

    const auto offset = text.find("o_d;\nendmodule");
    REQUIRE(offset != std::string::npos);

    int line = 0;
    int col = 0;
    for (size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());

    // Regression for demo/memory_top.sv:
    //
    //   memory_top declares a local signal named o_d.
    //   inv declares a port with the same name later in the same file.
    //
    // Hover used to take a SyntaxIndex fast path that searched ports by name
    // without checking the current module scope, so hovering memory_top.o_d
    // displayed inv.o_d.  Hover should resolve through definition_of() first so
    // the current module's declaration wins.
    CHECK(hover->contents.second->value ==
          "**o_d** — *variable*\n\n---\n\n```\nlogic [3:0]\n```");
}

TEST_CASE("hover: duplicate port names prefer current module declaration", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_scope_duplicate_ports.sv";
    const std::string text = R"(
module first(
    o_d
);
output logic [9:0] o_d;
endmodule

module second(
    o_d
);
output logic [3:0] o_d;
endmodule
)";
    analyzer.open(uri, text);

    const auto offset = text.find("o_d;\nendmodule");
    REQUIRE(offset != std::string::npos);

    int line = 0;
    int col = 0;
    for (size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());

    // This catches the broader version of the same scope bug: duplicate port
    // names in different modules must not be resolved by the first name-only
    // SyntaxIndex hit.
    CHECK(hover->contents.second->value ==
          "**o_d** — *port*\n\n---\n\n```\noutput logic [9:0]\n```");
}

TEST_CASE("hover: enriches typedefs defined by current-file includes", "[hover]") {
    const auto path = std::filesystem::temp_directory_path() /
                      "lazyverilog_hover_include_params.svh";
    {
        std::ofstream out(path);
        out << R"SV(typedef enum logic [1:0] {
    IDLE,
    RUN
} state_t;
)SV";
    }

    Analyzer analyzer;
    const std::string uri = uri_from_path(std::filesystem::temp_directory_path() /
                                          "lazyverilog_hover_include_user.sv");
    const std::string text = R"SV(`include "lazyverilog_hover_include_params.svh"

module top;
    state_t state;
endmodule
)SV";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(3, 5);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value.find("**state_t**") != std::string::npos);
    CHECK(hover->contents.second->value.find("*typedef*") != std::string::npos);
    CHECK(hover->contents.second->value.find("IDLE") != std::string::npos);

    std::filesystem::remove(path);
}

TEST_CASE("signature help: a constructor of an unknown type yields no signature", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_sig_new.sv";
    // Two classes, two `new`s, and `handle` is declared as neither: answering
    // with either would be a guess.  (Declared as one of them it is that one's,
    // see test_signature_help.cpp.)
    const std::string text = "class alpha_c;\n"
                             "    function new(string alpha_arg);\n"
                             "    endfunction\n"
                             "endclass\n"
                             "class beta_c;\n"
                             "    function new(string beta_arg);\n"
                             "    endfunction\n"
                             "endclass\n"
                             "module top;\n"
                             "    gamma_c handle;\n"
                             "    initial handle = new(\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(10, (int)std::string("    initial handle = new(").size());

    CHECK_FALSE(provide_signature_help(analyzer, params).has_value());
}

TEST_CASE("signature help: an unambiguous constructor still resolves", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_sig_new_single.sv";
    const std::string text = "class only_c;\n"
                             "    function new(string only_arg);\n"
                             "    endfunction\n"
                             "endclass\n"
                             "module top;\n"
                             "    only_c handle;\n"
                             "    initial handle = new(\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(6, (int)std::string("    initial handle = new(").size());

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(!help->signatures.empty());
    CHECK(help->signatures[0].label.find("only_arg") != std::string::npos);
}

// The formals of an extern method are on its prototype; the out-of-body
// definition is spelled `k::one`, which a bare `one(` never matches.
TEST_CASE("signature help: a bare call to an extern method shows its prototype", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_sig_extern.sv";
    const std::string text = "class k;\n"
                             "  extern task one(int x);\n"
                             "  extern function int two(int y);\n"
                             "  task t();\n"
                             "    one(2);\n"
                             "    void'(two(3));\n"
                             "  endtask\n"
                             "endclass\n"
                             "task k::one(int x);\n"
                             "endtask\n"
                             "function int k::two(int y);\n"
                             "  return y;\n"
                             "endfunction\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(4, (int)std::string("    one(").size());
    auto task_help = provide_signature_help(analyzer, params);
    REQUIRE(task_help.has_value());
    REQUIRE(!task_help->signatures.empty());
    CHECK(task_help->signatures[0].label == "task one(int x)");

    params.position = lsPosition(5, (int)std::string("    void'(two(").size());
    auto function_help = provide_signature_help(analyzer, params);
    REQUIRE(function_help.has_value());
    REQUIRE(!function_help->signatures.empty());
    CHECK(function_help->signatures[0].label == "function int two(int y)");
}

TEST_CASE("hover: a class method shows its arguments", "[hover]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_hover_method_args.sv";
    const std::string text = R"SV(class drv;
  int n;
  extern task run();
  extern protected task one(int x);
endclass
task drv::run();
  one(2);
endtask
task drv::one(int x);
  n = x;
endtask
)SV";
    {
        std::ofstream out(path, std::ios::binary);
        out << text;
    }
    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(path);
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(6, 2);
    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    INFO(hover->contents.second->value);
    CHECK(hover->contents.second->value.find("task one(int x)") != std::string::npos);
}

TEST_CASE("hover: a macro-declared member resolves to the named owner class", "[hover]") {
    const auto header = std::filesystem::temp_directory_path() / "lazyverilog_hover_utils.svh";
    {
        std::ofstream out(header);
        out << "`define HOVER_UTILS(T) \\\n"
               "    typedef registry_of #(T) type_id;\n";
    }

    // Both classes get a `type_id` from the same macro body, so both
    // declarations report that one location.  Only the qualifier says which
    // class the cursor meant.
    Analyzer analyzer;
    const std::string uri =
        uri_from_path(std::filesystem::temp_directory_path() / "lazyverilog_hover_utils_user.sv");
    const std::string text = "`include \"lazyverilog_hover_utils.svh\"\n"
                             "class alpha_c;\n"
                             "    `HOVER_UTILS(alpha_c)\n"
                             "endclass\n"
                             "class beta_c;\n"
                             "    `HOVER_UTILS(beta_c)\n"
                             "endclass\n"
                             "module top;\n"
                             "    initial handle = beta_c::type_id;\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    const auto col = std::string("    initial handle = beta_c::type_id;").find("type_id");
    params.position = lsPosition(8, (int)col);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    const auto& value = hover->contents.second->value;
    CHECK(value.find("beta_c") != std::string::npos);
    CHECK(value.find("alpha_c") == std::string::npos);

    std::filesystem::remove(header);
}

TEST_CASE("hover: resolves instance module names through extra files", "[hover]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_hover_child.sv";
    {
        std::ofstream out(path);
        out << "module child(input logic clk);\nendmodule\n";
    }

    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_top.sv";
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(uri, R"(
module top;
    child u_child();
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(2, 6);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value.find("**child**") != std::string::npos);
    CHECK(hover->contents.second->value.find("*module*") != std::string::npos);

    std::filesystem::remove(path);
}

TEST_CASE("hover: enriches closed-file index symbols beyond bare symbol", "[hover]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_hover_index_symbols.sv";
    {
        std::ofstream out(path);
        out << R"SV(
package hover_idx_pkg;
    parameter int PKT_W = 32;
    logic [3:0] pkg_var;

    typedef enum logic [1:0] {
        IDLE,
        RUN
    } state_e;

    typedef struct packed {
        logic [7:0] addr;
        logic       valid;
    } packet_s;

    class packet_c;
        int count;
        function int size();
            return count;
        endfunction
    endclass
endpackage

module hover_idx_defs #(
    parameter int WIDTH = 8
)();
endmodule
)SV";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/hover_index_user.sv";
    const std::string text = R"SV(
import hover_idx_pkg::*;

module top;
    packet_s pkt;
    packet_c obj;
    state_e st;
    logic [PKT_W-1:0] bus;

    initial begin
        st = RUN;
        bus = pkg_var;
        bus = pkt.addr;
        obj.count = obj.size();
    end

    hover_idx_defs #(.WIDTH(16)) u_defs();
endmodule
)SV";
    analyzer.open(uri, text);

    auto position_of = [&](std::string_view needle) {
        const auto offset = text.find(needle);
        REQUIRE(offset != std::string::npos);

        int line = 0;
        int col = 0;
        for (size_t i = 0; i < offset; ++i) {
            if (text[i] == '\n') {
                ++line;
                col = 0;
            } else {
                ++col;
            }
        }
        return lsPosition(line, col);
    };

    auto hover_value = [&](std::string_view needle) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = position_of(needle);
        auto hover = provide_hover(analyzer, params);
        REQUIRE(hover.has_value());
        REQUIRE(hover->contents.second.has_value());
        return hover->contents.second->value;
    };

    CHECK(hover_value("PKT_W").find("*parameter*") != std::string::npos);
    CHECK(hover_value("PKT_W").find("int") != std::string::npos);
    CHECK(hover_value("packet_s pkt").find("*typedef*") != std::string::npos);
    CHECK(hover_value("packet_s pkt").find("addr") != std::string::npos);
    CHECK(hover_value("RUN").find("*enum_member*") != std::string::npos);
    CHECK(hover_value("pkg_var").find("logic [3:0]") != std::string::npos);
    CHECK(hover_value("addr;").find("logic [7:0]") != std::string::npos);
    CHECK(hover_value("count =").find("int") != std::string::npos);
    CHECK(hover_value("WIDTH(16)").find("*parameter*") != std::string::npos);
    CHECK(hover_value("WIDTH(16)").find("= 8") != std::string::npos);

    std::filesystem::remove(path);
}

TEST_CASE("rtltree: builds forward hierarchy from open documents", "[rtltree]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/rtltree_top.sv";
    analyzer.open(uri, R"(
module top;
    mid u_mid();
endmodule

module leaf;
endmodule

module mid;
    leaf u_leaf();
endmodule
)");

    auto tree = provide_rtl_tree(analyzer, uri);
    REQUIRE(tree.has_value());
    CHECK(tree->name == "top");
    CHECK(tree->file == uri);
    REQUIRE(tree->children.size() == 1);
    CHECK(tree->children[0].name == "mid");
    CHECK(tree->children[0].inst == "u_mid");
    REQUIRE(tree->children[0].children.size() == 1);
    CHECK(tree->children[0].children[0].name == "leaf");
    CHECK(tree->children[0].children[0].inst == "u_leaf");
}

TEST_CASE(
    "rtltree: a file without a tree yet is still being read, one the parser gave up on is not",
    "[rtltree]") {
    const std::string uri = "file:///tmp/late.sv";
    Analyzer analyzer;
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, "module late;\nendmodule\n");
    CHECK_FALSE(provide_rtl_tree(analyzer, uri).has_value());
    CHECK(analyzer.parse_pending(uri));
    analyzer.set_parse_paused(false);
    REQUIRE(analyzer.wait_until_read());
    CHECK_FALSE(analyzer.parse_pending(uri));
    CHECK(provide_rtl_tree(analyzer, uri).has_value());

    const std::string deep = "file:///tmp/deep.sv";
    analyzer.enqueue_parse(deep, "module deep;\nassign a = " + std::string(20000, '(') +
                                     "b;\nendmodule\n");
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(analyzer.wait_until_read());
    // It ends with the failed parse, not at its limit of 30 s.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(15));
    CHECK_FALSE(provide_rtl_tree(analyzer, deep).has_value());
    CHECK_FALSE(analyzer.parse_pending(deep));
}

TEST_CASE("rtltree: only files never read yet make the tree incomplete", "[rtltree]") {
    const auto dir = normalize_filesystem_path(std::filesystem::temp_directory_path() /
                                               "lazyverilog_rtltree_unread");
    std::filesystem::create_directories(dir);
    const auto file = [&](const std::string& name, const std::string& text) {
        std::ofstream(dir / name) << text;
        return (dir / name).string();
    };
    const std::string top_text = "module top;\n  mid u_mid();\nendmodule\n";
    const auto top = file("top.sv", top_text);
    const std::string mid_text = "`include \"leaf.svh\"\nmodule mid;\n  leaf u_leaf();\n"
                                 "endmodule\n";
    const auto mid = file("mid.sv", mid_text);
    const auto leaf = file("leaf.svh", "module leaf;\n  inner u_inner();\nendmodule\n"
                                       "module inner;\n  last u_last();\nendmodule\n");
    const auto top_uri = uri_from_path(top);

    // Holds the index workers at mid.sv, and the publish, until told to go on.
    // A wait ends by itself, so that a failure is reported and does not hang.
    std::mutex mutex;
    std::condition_variable changed;
    bool file_held = true, publish_held = false, at_file = false;
    const auto wait_while = [&](const bool& held) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(30), [&] { return !held; });
    };
    const auto set = [&](bool& held, bool value) {
        std::lock_guard lock(mutex);
        held = value;
        changed.notify_all();
    };

    const auto hold = [&](Analyzer& analyzer) {
        analyzer.set_background_index_hook_for_testing([&](const std::string& path, bool) {
            if (path.ends_with("mid.sv")) {
                set(at_file, true);
                wait_while(file_held);
            }
        });
        analyzer.set_project_index_build_hook_for_testing([&] { wait_while(publish_held); });
    };
    const auto levels_of = [&](const Analyzer& analyzer) {
        size_t levels = 0;
        const auto tree = provide_rtl_tree(analyzer, top_uri);
        for (const auto* node = tree ? &*tree : nullptr; node;
             node = node->children.empty() ? nullptr : &node->children[0])
            ++levels;
        return levels;
    };
    Analyzer analyzer;
    hold(analyzer);
    const auto depth = [&] { return levels_of(analyzer); };
    analyzer.open(top_uri, top_text);
    analyzer.set_extra_files({top, mid});
    CHECK(analyzer.files_unpublished());
    CHECK(depth() == 2); // u_mid, not what is in it
    set(file_held, false);
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(analyzer.files_unpublished());
    CHECK(depth() == 5);

    // After an edit the tree is complete, though the index is not published.
    set(publish_held, true);
    analyzer.change(top_uri, "\n" + top_text);
    CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(0)));
    CHECK_FALSE(analyzer.files_unpublished());
    CHECK(depth() == 5);

    // A saved file is read again; until then it is served as it was.
    set(file_held, true);
    analyzer.refresh_changed_extra_files({uri_from_path(mid)});
    CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(0)));
    CHECK_FALSE(analyzer.files_unpublished());
    CHECK(depth() == 5);
    set(file_held, false);
    set(publish_held, false);
    analyzer.wait_for_background_index_idle();

    // So are the modules of a saved header: the shard of what includes it has them.
    set(file_held, true);
    analyzer.refresh_changed_extra_files({uri_from_path(leaf)});
    CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(0)));
    CHECK_FALSE(analyzer.files_unpublished());
    CHECK(depth() == 5);
    set(file_held, false);
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(analyzer.files_unpublished());
    CHECK(depth() == 5);

    // Opened while its first read runs, it is read by the parse of the buffer:
    // the shard of that read is dropped.
    set(file_held, true);
    set(at_file, false);
    Analyzer fresh;
    hold(fresh);
    fresh.open(top_uri, top_text);
    fresh.set_extra_files({top, mid});
    {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return at_file; }));
    }
    fresh.set_parse_paused(true);
    fresh.enqueue_parse(uri_from_path(mid), mid_text);
    set(file_held, false);
    fresh.wait_for_background_index_idle();
    CHECK(fresh.files_unpublished());
    CHECK(levels_of(fresh) == 2);
    fresh.set_parse_paused(false);
    REQUIRE(fresh.wait_until_read());
    CHECK_FALSE(fresh.files_unpublished());
    CHECK(levels_of(fresh) == 5);

    // One the parser gives up on is not waited for,
    Analyzer without;
    without.open(top_uri, top_text);
    without.enqueue_parse(uri_from_path(mid), "module mid;\nassign a = " +
                                                  std::string(20000, '(') + "b;\nendmodule\n");
    without.set_extra_files({top, mid});
    REQUIRE(without.wait_until_read());
    CHECK(without.parse_failed(uri_from_path(mid)));
    CHECK_FALSE(without.files_unpublished());
    CHECK(levels_of(without) == 2);

    // nor is a file that is not there.
    analyzer.set_extra_files({top, mid, (dir / "missing.sv").string()});
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(analyzer.files_unpublished());
    std::filesystem::remove_all(dir);
}

TEST_CASE("rtltree: includes instances nested in generate constructs", "[rtltree]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/rtltree_generate_top.sv";
    analyzer.open(uri, R"(
module top #(parameter int N = 2);
    for (genvar i = 0; i < N; i++) begin : gen_harts
        core u_core();
    end

    if (N > 1) begin : gen_wide
        wide u_wide();
    end
endmodule

module core;
endmodule

module wide;
endmodule
)");

    auto tree = provide_rtl_tree(analyzer, uri);
    REQUIRE(tree.has_value());
    CHECK(tree->name == "top");
    REQUIRE(tree->children.size() == 2);
    CHECK(tree->children[0].name == "core");
    CHECK(tree->children[0].inst == "u_core");
    CHECK(tree->children[1].name == "wide");
    CHECK(tree->children[1].inst == "u_wide");
}

TEST_CASE("rtltree: a module from an include is in the file that declares it", "[rtltree]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_rtltree_include";
    std::filesystem::create_directories(dir);
    const auto write = [&](const char* name, const char* text) {
        std::ofstream(dir / name) << text;
        return (dir / name).string();
    };
    write("hm.svh", "module hm;\nendmodule\n");
    const std::string text = "module top;\n  hm u_hm();\nendmodule\n`include \"hm.svh\"\n";
    const auto top = write("top.sv", text.c_str());

    Analyzer analyzer;
    const auto uri = uri_from_path(top);
    analyzer.open(uri, text);
    const auto tree = provide_rtl_tree(analyzer, uri);
    REQUIRE(tree.has_value());
    REQUIRE(tree->children.size() == 1);
    CHECK(tree->children[0].file.find("hm.svh") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("rtltree: builds reverse hierarchy through extra files", "[rtltree]") {
    const auto top_path = std::filesystem::temp_directory_path() / "lazyverilog_rtltree_top.sv";
    {
        std::ofstream out(top_path);
        out << "module top;\n"
               "    leaf u_leaf();\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string leaf_uri = "file:///tmp/lazyverilog_rtltree_leaf.sv";
    analyzer.open(leaf_uri, "module leaf;\nendmodule\n");

    auto tree = provide_rtl_tree_reverse(analyzer, leaf_uri);
    REQUIRE(tree.has_value());
    CHECK(tree->name == "leaf");
    REQUIRE(tree->children.size() == 1);
    CHECK(tree->children[0].name == "top");
    CHECK(tree->children[0].inst == "u_leaf");

    std::filesystem::remove(top_path);
}

TEST_CASE("hover: resolves variable and function/task call symbols", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_calls.sv";
    analyzer.open(uri, R"(
function int add(input int a, input int b);
    return a + b;
endfunction

task run(input int a);
endtask

module top;
    logic [2:0] value;
    initial begin
        value = add(value, 1);
        run(value);
    end
endmodule
)");

    auto hover_at = [&](int line, int col) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        return provide_hover(analyzer, params);
    };

    auto variable_hover = hover_at(11, 10);
    REQUIRE(variable_hover.has_value());
    REQUIRE(variable_hover->contents.second.has_value());
    CHECK(variable_hover->contents.second->value ==
          "**value** — *variable*\n\n---\n\n```\nlogic [2:0]\n```");

    auto function_hover = hover_at(11, 18);
    REQUIRE(function_hover.has_value());
    REQUIRE(function_hover->contents.second.has_value());
    CHECK(function_hover->contents.second->value ==
          "**add** — *function*\n\n---\n\n```\nfunction int add(\n    input int a,\n    input int "
          "b\n)\n```");

    auto task_hover = hover_at(12, 10);
    REQUIRE(task_hover.has_value());
    REQUIRE(task_hover->contents.second.has_value());
    CHECK(task_hover->contents.second->value ==
          "**run** — *task*\n\n---\n\n```\ntask run(input int a)\n```");
}

TEST_CASE("hover: shows data types for module and local variables", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_variable_types.sv";
    const std::string text = R"(
`define WIDTH 32
`define WIDTH123 7
module top;
    typedef struct {
        logic [7:0] struct_addr;
        logic       valid;
    } packet_wo_data_t;

    logic /* packed comment must not leak into hover */ [32-1:0] data;
    logic [`WIDTH123:0] macro_addr;
    logic [`WIDTH-1:0] macro_wdata;
    int queue [4];
    logic [8-1:0] wider;

    initial begin
        automatic bit flag;
        data = queue[0];
        flag = wider[0];
    end
endmodule
)";
    analyzer.open(uri, text);

    auto hover_at = [&](int line, int col) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        return provide_hover(analyzer, params);
    };

    auto position_of = [&](std::string_view needle) {
        const auto offset = text.find(needle);
        REQUIRE(offset != std::string::npos);

        int line = 0;
        int col = 0;
        for (size_t i = 0; i < offset; ++i) {
            if (text[i] == '\n') {
                ++line;
                col = 0;
            } else {
                ++col;
            }
        }
        return lsPosition(line, col);
    };

    auto hover_on = [&](std::string_view needle) {
        auto pos = position_of(needle);
        return hover_at(pos.line, pos.character);
    };

    auto struct_addr_hover = hover_on("struct_addr");
    REQUIRE(struct_addr_hover.has_value());
    REQUIRE(struct_addr_hover->contents.second.has_value());
    // A struct member is a field, not a free-standing variable.
    CHECK(struct_addr_hover->contents.second->value ==
          "**struct_addr** — *field*\n\n---\n\n```\nlogic [7:0]\n```");

    auto valid_hover = hover_on("valid");
    REQUIRE(valid_hover.has_value());
    REQUIRE(valid_hover->contents.second.has_value());
    CHECK(valid_hover->contents.second->value ==
          "**valid** — *field*\n\n---\n\n```\nlogic\n```");

    auto data_hover = hover_on("data;");
    REQUIRE(data_hover.has_value());
    REQUIRE(data_hover->contents.second.has_value());
    CHECK(data_hover->contents.second->value ==
          "**data** — *variable*\n\n---\n\n```\nlogic [32-1:0]\n```");

    auto macro_addr_hover = hover_on("macro_addr");
    REQUIRE(macro_addr_hover.has_value());
    REQUIRE(macro_addr_hover->contents.second.has_value());
    CHECK(macro_addr_hover->contents.second->value ==
          "**macro_addr** — *variable*\n\n---\n\n```\nlogic [`WIDTH123:0]\n```");

    auto macro_wdata_hover = hover_on("macro_wdata");
    REQUIRE(macro_wdata_hover.has_value());
    REQUIRE(macro_wdata_hover->contents.second.has_value());
    CHECK(macro_wdata_hover->contents.second->value ==
          "**macro_wdata** — *variable*\n\n---\n\n```\nlogic [`WIDTH-1:0]\n```");

    auto queue_hover = hover_on("queue");
    REQUIRE(queue_hover.has_value());
    REQUIRE(queue_hover->contents.second.has_value());
    CHECK(queue_hover->contents.second->value ==
          "**queue** — *variable*\n\n---\n\n```\nint [4]\n```");

    auto wider_hover = hover_on("wider");
    REQUIRE(wider_hover.has_value());
    REQUIRE(wider_hover->contents.second.has_value());
    CHECK(wider_hover->contents.second->value ==
          "**wider** — *variable*\n\n---\n\n```\nlogic [8-1:0]\n```");

    auto flag_hover = hover_on("flag");
    REQUIRE(flag_hover.has_value());
    REQUIRE(flag_hover->contents.second.has_value());
    CHECK(flag_hover->contents.second->value ==
          "**flag** — *variable*\n\n---\n\n```\nbit\n```");
}

TEST_CASE("hover: a based number is written as the source has it", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_based_number.sv";
    analyzer.open(uri, "module m;\n  parameter logic [7:0] P = 8'h6e /* x */ + 4 'b1x\n+1;\nendmodule\n");
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(1, 24);
    const auto hover = provide_hover(analyzer, params);
    REQUIRE(hover);
    REQUIRE(hover->contents.second);
    CHECK(hover->contents.second->value.find("8'h6e + 4 'b1x +1") != std::string::npos);
}

TEST_CASE("hover: shows parameter values and macro bodies", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_parameter_macro.sv";
    analyzer.open(uri, R"(
`define WIDTH 32
module top;
    parameter int DEPTH = 8;
    logic [`WIDTH-1:0] data;
    logic [DEPTH-1:0] addr;
endmodule
)");

    auto hover_at = [&](int line, int col) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        return provide_hover(analyzer, params);
    };

    auto macro_hover = hover_at(4, 13);
    REQUIRE(macro_hover.has_value());
    REQUIRE(macro_hover->contents.second.has_value());
    CHECK(macro_hover->contents.second->value == "**WIDTH** — *macro*\n\n---\n\n```\n32\n```");

    auto parameter_hover = hover_at(5, 12);
    REQUIRE(parameter_hover.has_value());
    REQUIRE(parameter_hover->contents.second.has_value());
    CHECK(parameter_hover->contents.second->value ==
          "**DEPTH** — *parameter*\n\n---\n\n```\nint = 8\n```");
}

TEST_CASE("signature help: module parameters come from another open buffer", "[signature]") {
    Analyzer analyzer;
    const std::string sub_uri = "file:///tmp/lazyverilog_sig_open/sub.sv";
    const std::string top_uri = "file:///tmp/lazyverilog_sig_open/top.sv";
    analyzer.open(sub_uri, "module sub #(parameter int W = 4) (input logic clk);\nendmodule\n");
    analyzer.open(top_uri, "module top;\n  sub #(\nendmodule\n");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = top_uri;
    params.position = lsPosition(1, 8);

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label.rfind("module sub #(", 0) == 0);
    CHECK(help->signatures[0].label.find("W") != std::string::npos);
}

TEST_CASE("signature help: returns function argument labels and active parameter", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/signature_fixture.sv";
    analyzer.open(uri, R"(
function int add(input int a, input int b);
    return a + b;
endfunction

module top;
    initial add(foo, );
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(6, 21);

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "function int add(input int a, input int b)");
    REQUIRE(help->activeParameter.has_value());
    CHECK(*help->activeParameter == 1);
}

// A call to a function imported from a package is normally a call into another
// file, and that file is usually closed.  Hover and go-to-definition already
// resolve these; signature help used to search only the current document's AST
// and returned nothing, so the popup was empty for exactly the calls a
// testbench makes most.
TEST_CASE("signature help: a function declared in a closed project file resolves",
          "[signature]") {
    const auto pkg_path =
        std::filesystem::temp_directory_path() / "lazyverilog_signature_closed_pkg.sv";
    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << "package sig_closed_pkg;\n"
               "  function automatic int add3(int a, int b, int c);\n"
               "    return a + b + c;\n"
               "  endfunction\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_signature_closed_use.sv";
    analyzer.open(uri, R"(
module top;
    import sig_closed_pkg::*;
    int r;
    initial r = add3(1, , 3);
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(4, 24); // between the first and second commas

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "function int add3(int a, int b, int c)");
    REQUIRE(help->signatures[0].parameters.size() == 3);
    CHECK(help->signatures[0].parameters[0].label == "int a");
    CHECK(help->signatures[0].parameters[2].label == "int c");
    REQUIRE(help->activeParameter.has_value());
    CHECK(*help->activeParameter == 1);

    std::filesystem::remove(pkg_path);
}

// The shard stores one rendered string per subroutine, so directions and packed
// dimensions have to survive being parsed back out of it.
TEST_CASE("signature help: a closed-file task keeps directions and packed dimensions",
          "[signature]") {
    const auto pkg_path =
        std::filesystem::temp_directory_path() / "lazyverilog_signature_closed_task.sv";
    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << "package sig_task_pkg;\n"
               "  task automatic do_xfer(input bit [7:0] addr, output bit ok);\n"
               "    ok = 1'b1;\n"
               "  endtask\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_signature_closed_task_use.sv";
    analyzer.open(uri, R"(
module top;
    import sig_task_pkg::*;
    bit good;
    initial do_xfer(8'h10, );
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(4, 27);

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "task do_xfer(input bit [7:0] addr, output bit ok)");
    REQUIRE(help->signatures[0].parameters.size() == 2);
    CHECK(help->signatures[0].parameters[0].label == "input bit [7:0] addr");
    CHECK(help->signatures[0].parameters[1].label == "output bit ok");

    std::filesystem::remove(pkg_path);
}

// The current document keeps priority: a local declaration is what the call
// means, even when a closed file declares the same name.
TEST_CASE("signature help: a same-file declaration wins over a closed-file one", "[signature]") {
    const auto pkg_path =
        std::filesystem::temp_directory_path() / "lazyverilog_signature_shadowed.sv";
    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << "package sig_shadow_pkg;\n"
               "  function automatic int shared_fn(int from_package);\n"
               "    return from_package;\n"
               "  endfunction\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_signature_shadowed_use.sv";
    analyzer.open(uri, R"(
function int shared_fn(int from_current_file);
    return from_current_file;
endfunction

module top;
    int r;
    initial r = shared_fn( );
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(7, 26);

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "function int shared_fn(int from_current_file)");

    std::filesystem::remove(pkg_path);
}

TEST_CASE("signature help: a ::-qualified callee is not matched by bare name",
          "[signature][scoped]") {
    // `thing::type_id::create(...)` names `registry_base::create`.  Matching the
    // bare name instead answered with `thing::create`, which is exactly the
    // collision UVM's factory macros create: the class the call is written on
    // always has its own `create`.
    Analyzer analyzer;
    const std::string uri = "file:///tmp/signature_scoped_fixture.sv";
    analyzer.open(uri, R"(
class registry_base;
    static function registry_base create(string name, int parent);
        return null;
    endfunction
endclass

class thing;
    typedef registry_base type_id;

    static function thing create(string name = "");
        return null;
    endfunction
endclass

module top;
    initial thing::type_id::create("x", );
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(16, 40);

    auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label ==
          "function registry_base create(string name, int parent)");
    REQUIRE(help->activeParameter.has_value());
    CHECK(*help->activeParameter == 1);
}

TEST_CASE("workspace symbols: indexes top-level symbols from extra files", "[workspace]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_workspace_symbols.sv";
    {
        std::ofstream out(path);
        out << R"(
module alpha;
endmodule

interface axi_if;
endinterface

package pkt_pkg;
endpackage

class packet_class;
endclass
)";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    WorkspaceSymbolParams params;
    params.query = "p";
    auto symbols = provide_workspace_symbols(analyzer, params);

    // Ranked, not in index order: a name starting with the query beats one that
    // merely contains it, and a package outranks a class on equal footing.
    REQUIRE(symbols.size() == 3);
    CHECK(symbols[0].name == "pkt_pkg");
    CHECK(symbols[0].kind == lsSymbolKind::Package);
    CHECK(symbols[1].name == "packet_class");
    CHECK(symbols[1].kind == lsSymbolKind::Class);
    CHECK(symbols[2].name == "alpha");
    CHECK(symbols[2].kind == lsSymbolKind::Module);

    std::filesystem::remove(path);
}

TEST_CASE("workspace symbols: a declaration reachable from several indexes is reported once",
          "[workspace]") {
    const auto lib = std::filesystem::temp_directory_path() / "lazyverilog_wssym_dedup_lib.svh";
    {
        std::ofstream out(lib);
        out << "class shared_cls;\nendclass\n";
    }

    // Both open buffers include the same header, and the header is a project
    // file too.  Every one of those indexes carries shared_cls, but they all
    // describe the same declaration at the same place.
    Analyzer analyzer;
    analyzer.set_extra_files({lib.string()});
    analyzer.wait_for_background_index_idle();

    const std::string include_line = "`include \"lazyverilog_wssym_dedup_lib.svh\"\n";
    const auto first = std::filesystem::temp_directory_path() / "lazyverilog_wssym_dedup_a.sv";
    const auto second = std::filesystem::temp_directory_path() / "lazyverilog_wssym_dedup_b.sv";
    for (const auto& p : {first, second}) {
        std::ofstream out(p);
        out << include_line << "module " << p.stem().string() << ";\nendmodule\n";
    }
    analyzer.open(uri_from_path(first), include_line + "module lazyverilog_wssym_dedup_a;\nendmodule\n");
    analyzer.open(uri_from_path(second), include_line + "module lazyverilog_wssym_dedup_b;\nendmodule\n");

    WorkspaceSymbolParams params;
    params.query = "shared_cls";
    auto symbols = provide_workspace_symbols(analyzer, params);

    CHECK(symbols.size() == 1);

    std::filesystem::remove(lib);
    std::filesystem::remove(first);
    std::filesystem::remove(second);
}

TEST_CASE("autofunc: preserves positional call arguments", "[autofunc]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/autofunc_positional.sv";
    analyzer.open(uri, R"(
function int sum(input int i_a, input int i_b);
    return i_a + i_b;
endfunction

module top;
    initial begin
        sum(1, 2);
    end
endmodule
)");

    AutoFuncOptions options;
    options.indent_size = 4;
    options.use_named_arguments = true;

    const auto call = autofunc(analyzer, analyzer.get_state(uri), 7, 9, options);
    REQUIRE(call.has_value());
    CHECK(call->text == "sum(\n            .i_a(1),\n            .i_b(2)\n        )");
}

TEST_CASE("autofunc: incomplete call is cursor-position independent", "[autofunc]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/autofunc_incomplete_call.sv";
    analyzer.open(uri, R"(task add_number(input int a, input int b, output int result);
    result = a + b;
endtask

module top;
    always_comb begin
    add_number(
    end
endmodule
)");

    AutoFuncOptions options;
    options.indent_size = 4;
    options.use_named_arguments = true;

    const std::string expected =
        "add_number(\n"
        "        .a(a),\n"
        "        .b(b),\n"
        "        .result(result)\n"
        "    );";

    const auto state = analyzer.get_state(uri);
    for (int col : {4, 5, 13}) {
        const auto call = autofunc(analyzer, state, 6, col, options);
        REQUIRE(call.has_value());
        CHECK(state->text.substr(call->begin, call->end - call->begin) == "add_number(");
        CHECK(call->text == expected);
    }
}

// The AutoFunc code action at (@p line, @p col) of @p before, an already
// formatted file: the file with its edit applied, after checking @p before is
// a fixed point of the formatter (so a fixed point after says the edit is one
// too).
static std::string autofunc_applied(const std::string& uri, const std::string& before, int line,
                                    int col, const Config& config) {
    REQUIRE(format_source(before, config.format) == before);

    Analyzer analyzer;
    analyzer.open(uri, before);
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(line, col);
    auto actions = provide_code_actions(analyzer, config, params);
    auto it = std::find_if(actions.begin(), actions.end(), [](const CodeAction& action) {
        return action.title == "AutoFunc: expand function call";
    });
    REQUIRE(it != actions.end());
    REQUIRE(it->edit.has_value());
    REQUIRE(it->edit->changes.has_value());
    auto change = it->edit->changes->find(uri);
    REQUIRE(change != it->edit->changes->end());
    REQUIRE(change->second.size() == 1);
    const lsTextEdit& edit = change->second[0];

    const auto offset = [&](const lsPosition& pos) {
        return lsp_position_to_byte_offset(before, pos.line, pos.character);
    };
    std::string after = before.substr(0, offset(edit.range.start)) + edit.newText +
                        before.substr(offset(edit.range.end));
    CHECK(format_source(after, config.format) == after);
    return after;
}

static Config autofunc_config(const std::string& layout, int column_limit = 0) {
    Config config;
    config.format.indent_size = 4;
    config.format.column_limit = column_limit;
    config.format.function_call.layout = layout;
    config.autofunc.indent_size = 4;
    config.autofunc.use_named_arguments = true;
    return config;
}

// `add_number(a3);` as a task statement.
static std::string autofunc_applied(const std::string& uri, const std::string& layout) {
    const std::string before = R"(task add_number(input int a, input int b, output int result);
    result = a + b;
endtask

module top;
    initial begin
        add_number(a3);
    end
endmodule
)";
    return autofunc_applied(uri, before, 6, 9, autofunc_config(layout));
}

TEST_CASE("autofunc code action under block layout breaks after the paren", "[autofunc]") {
    const std::string after =
        autofunc_applied("file:///tmp/autofunc_code_action_block.sv", "block");
    CHECK(after.find("        add_number(\n"
                     "            .a(a3),\n"
                     "            .b(b),\n"
                     "            .result(result)\n"
                     "        );\n") != std::string::npos);
}

TEST_CASE("autofunc code action under hanging layout keeps the first argument on the paren line",
          "[autofunc]") {
    // Since the cost line breaker keeps a written break after `(`, AutoFunc
    // must not write one under "hanging": the layout puts the first argument
    // on the `(` line and aligns the rest after the `(`.
    const std::string after =
        autofunc_applied("file:///tmp/autofunc_code_action_hanging.sv", "hanging");
    CHECK(after.find("        add_number(.a(a3),\n"
                     "                   .b(b),\n"
                     "                   .result(result));\n") != std::string::npos);
}

// A call deep in blocks with a long formal: formatted at column 0 and then
// shifted to its column, the call came out past the limit, and formatting the
// file again broke it.
static const std::string kAutofuncDeep = R"(task add_number(
    input int first_operand_value_for_the_addition,
    input int second_operand
);
endtask

module top;
    initial begin
        if (a) begin
            if (b) begin
                if (c) begin
                    if (d) begin
                        for (int i = 0; i < 4; i++) begin
                            add_number(a3);
                        end
                    end
                end
            end
        end
    end
endmodule
)";

TEST_CASE("autofunc code action under a column limit is formatted at its column", "[autofunc]") {
    for (const char* layout : {"block", "hanging"}) {
        INFO(layout);
        // Every argument fits at 80: no line passes the limit.
        const std::string after = autofunc_applied("file:///tmp/autofunc_code_action_deep.sv",
                                                   kAutofuncDeep, 13, 30,
                                                   autofunc_config(layout, 80));
        for (const auto& l : split_lines_view(after))
            CHECK(l.size() <= 80);
        // At 60 the long formal cannot fit at all; the text is still a fixed point.
        autofunc_applied("file:///tmp/autofunc_code_action_deep.sv", kAutofuncDeep, 13, 30,
                         autofunc_config(layout, 60));
    }
}

TEST_CASE("autofunc code action on a function call inside an expression", "[autofunc]") {
    const std::string before = R"(function int add_number(input int a, input int b);
    return a + b;
endfunction

module top;
    int sum;
    initial begin
        sum = add_number(a3);
    end
endmodule
)";
    const std::string block = autofunc_applied("file:///tmp/autofunc_expr_block.sv", before, 7,
                                               16, autofunc_config("block"));
    CHECK(block.find("        sum = add_number(\n") != std::string::npos);
    const std::string hanging = autofunc_applied("file:///tmp/autofunc_expr_hanging.sv", before,
                                                 7, 16, autofunc_config("hanging"));
    CHECK(hanging.find("        sum = add_number(.a(a3),\n"
                       "                         .b(b));\n") != std::string::npos);
}

// A call on an assignment's right-hand side whose arguments do not fit after
// the `=`: the formatter breaks after the `=` instead, which a snippet
// formatted on its own cannot do.
static std::string autofunc_rhs_file(const std::string& lhs) {
    return "function int add_number(input int first_operand, input int second_operand);\n"
           "    return first_operand + second_operand;\n"
           "endfunction\n\n"
           "module top;\n"
           "    initial begin\n"
           "        if (a) begin\n"
           "            " + lhs + " = add_number(a3);\n"
           "        end\n"
           "    end\n"
           "endmodule\n";
}

TEST_CASE("autofunc code action on an assignment under a column limit is formatted in place",
          "[autofunc]") {
    for (const char* layout : {"block", "hanging"}) {
        for (const auto& [limit, lhs] :
             {std::pair<int, std::string>{80, "destination_register_value_q"},
              std::pair<int, std::string>{60, "dest_value_q"}}) {
            INFO(layout << " at " << limit);
            const Config config = autofunc_config(layout, limit);
            // The file as the formatter writes it at this limit, cursor in the call name.
            const std::string before = format_source(autofunc_rhs_file(lhs), config.format);
            const size_t at = before.find("add_number(a3)");
            REQUIRE(at != std::string::npos);
            const size_t bol = before.rfind('\n', at) + 1;
            const int line = static_cast<int>(std::count(before.begin(),
                                                         before.begin() + static_cast<std::ptrdiff_t>(bol), '\n'));
            const std::string after = autofunc_applied("file:///tmp/autofunc_rhs.sv", before, line,
                                                       static_cast<int>(at - bol + 3), config);
            CHECK(after.find(".second_operand(second_operand)") != std::string::npos);
            CHECK(after.find(lhs + " =") != std::string::npos);
            if (limit == 80)
                for (const auto& l : split_lines_view(after))
                    CHECK(l.size() <= 80);
        }
    }
}

TEST_CASE("autofunc code action rewrites an existing multi-line call", "[autofunc]") {
    // The call as each layout writes it, missing its last argument.
    const auto file = [](const std::string& call) {
        return "task add_number(input int a, input int b, output int result);\n"
               "    result = a + b;\n"
               "endtask\n\n"
               "module top;\n"
               "    initial begin\n" +
               call +
               "    end\n"
               "endmodule\n";
    };
    const std::string hanging = autofunc_applied(
        "file:///tmp/autofunc_multiline_hanging.sv",
        file("        add_number(.a(a3),\n"
             "                   .b(b));\n"),
        6, 9, autofunc_config("hanging"));
    CHECK(hanging.find("        add_number(.a(a3),\n"
                       "                   .b(b),\n"
                       "                   .result(result));\n") != std::string::npos);
    const std::string block = autofunc_applied("file:///tmp/autofunc_multiline_block.sv",
                                               file("        add_number(\n"
                                                    "            .a(a3),\n"
                                                    "            .b(b)\n"
                                                    "        );\n"),
                                               6, 9, autofunc_config("block"));
    CHECK(block.find("        add_number(\n"
                     "            .a(a3),\n"
                     "            .b(b),\n"
                     "            .result(result)\n"
                     "        );\n") != std::string::npos);
}

TEST_CASE("autofunc code action on a complete call writes it out by name", "[autofunc]") {
    // docs/autofunc/index.md: a call with every argument is offered too.
    const std::string before = R"(task add_number(input int a, input int b, output int result);
    result = a + b;
endtask

module top;
    initial begin
        add_number(x, y, s);
    end
endmodule
)";
    const std::string after = autofunc_applied("file:///tmp/autofunc_complete.sv", before, 6, 9,
                                               autofunc_config("hanging"));
    CHECK(after.find("        add_number(.a(x),\n"
                     "                   .b(y),\n"
                     "                   .result(s));\n") != std::string::npos);
}

// The action at the `@@` of @p body, the formatted body of a module that has the
// function f(a, b) and the task t(a, b): that body after it, why it has no edit,
// or "" when there is no action.  A body without a syntax error must stay one.
static std::string autofunc_in_body(const std::string& body,
                                    Config config = autofunc_config("hanging"),
                                    const std::string& defines = {}) {
    const std::string head = defines + "module m;\n"
                                       "    function int f(int a, int b);\n"
                                       "        return a + b;\n"
                                       "    endfunction\n"
                                       "    task t(int a, int b);\n"
                                       "    endtask\n";
    std::string text = head + body + "endmodule\n";
    const size_t at = text.find("@@");
    REQUIRE(at != std::string::npos);
    text.erase(at, 2);
    const size_t bol = text.rfind('\n', at) + 1;
    const int line = static_cast<int>(
        std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
    const int col = lsp_column_from_byte_offset(text, bol, at);

    const std::string uri = "file:///tmp/autofunc_body.sv";
    Analyzer analyzer;
    analyzer.open(uri, text);
    const auto errors = [&] { return analyzer.get_state(uri)->parse_diagnostics.size(); };
    const auto errors_before = errors();
    const auto call = autofunc(analyzer, analyzer.get_state(uri), line, col, config.autofunc);
    if (!call || !call->refusal.empty())
        return call ? call->refusal : std::string{};
    const std::string after = autofunc_applied(uri, text, line, col, config);
    analyzer.open(uri, after);
    CHECK(errors() <= errors_before);
    REQUIRE(after.starts_with(head));
    return after.substr(head.size(),
                        after.size() - head.size() - std::string("endmodule\n").size());
}

TEST_CASE("autofunc: what follows the call stays", "[autofunc]") {
    // An argument of another call.
    CHECK(autofunc_in_body("    initial begin\n"
                           "        foo(x, @@f(1, 2));\n"
                           "    end\n") == "    initial begin\n"
                                           "        foo(x, f(.a(1),\n"
                                           "                 .b(2)));\n"
                                           "    end\n");
    // Inside an expression.
    CHECK(autofunc_in_body("    initial begin\n"
                           "        x = y + @@f(1) + 1;\n"
                           "    end\n") == "    initial begin\n"
                                           "        x = y + f(.a(1),\n"
                                           "                  .b(b)) +\n"
                                           "            1;\n"
                                           "    end\n");
    // One of two declarators.
    CHECK(autofunc_in_body("    int x = @@f(1), y = 2;\n") == "    int x = f(.a(1),\n"
                                                              "              .b(b)), y = 2;\n");
    // A task enabled without a list.
    CHECK(autofunc_in_body("    initial begin\n"
                           "        @@t;\n"
                           "    end\n") == "    initial begin\n"
                                           "        t(.a(a),\n"
                                           "          .b(b));\n"
                                           "    end\n");
}

TEST_CASE("autofunc: only the statement's own lines change", "[autofunc]") {
    CHECK(autofunc_in_body("    initial begin\n"
                           "        if (x)\n"
                           "            y = 1; // f(3)\n"
                           "        else if (@@f(1) > 2) begin\n"
                           "            y = 2;\n"
                           "        end\n"
                           "    end\n") == "    initial begin\n"
                                           "        if (x)\n"
                                           "            y = 1; // f(3)\n"
                                           "        else if (f(.a(1),\n"
                                           "                   .b(b)) > 2) begin\n"
                                           "            y = 2;\n"
                                           "        end\n"
                                           "    end\n");
    CHECK(autofunc_in_body("    always_comb begin\n"
                           "        case (s)\n"
                           "            1: x = 1;\n"
                           "            @@f(1): x = 2;\n"
                           "        endcase\n"
                           "    end\n") == "    always_comb begin\n"
                                           "        case (s)\n"
                                           "            1: x = 1;\n"
                                           "            f(.a(1),\n"
                                           "              .b(b)): x = 2;\n"
                                           "        endcase\n"
                                           "    end\n");
    // What is around it is not formatted, and stays: a comment that ends like an
    // open expression, and what the condition guards.
    const std::string text = "module m;\n"
                             "    function int f(int a, int b); return a; endfunction\n"
                             "    initial begin\n"
                             "          // a sum of =\n"
                             "        if (x\n"
                             "            + f(1)) begin\n"
                             "            y   = 2;\n"
                             "        end\n"
                             "    end\n"
                             "endmodule\n";
    Analyzer analyzer;
    const std::string uri = "file:///tmp/autofunc_lines.sv";
    analyzer.open(uri, text);
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(5, 14);
    for (const auto& action : provide_code_actions(analyzer, autofunc_config("hanging"), params))
        if (action.title.starts_with("AutoFunc")) {
            const auto& edit = action.edit->changes->at(uri).at(0);
            CHECK(edit.range.start.line == 4);
            CHECK(edit.range.end.line == 5);
        }
}

TEST_CASE("autofunc: columns are of the position encoding", "[autofunc]") {
    CHECK(autofunc_in_body("    initial begin\n"
                           "        x = \"\xed\x95\x9c\xea\xb8\x80\" + @@f(1);\n"
                           "    end\n") == "    initial begin\n"
                                           "        x = \"\xed\x95\x9c\xea\xb8\x80\" + f(.a(1),\n"
                                           "                       .b(b));\n"
                                           "    end\n");
}

TEST_CASE("autofunc: an argument is what the parser takes for one", "[autofunc]") {
    const auto statement = [](const std::string& call, const std::string& defines = {}) {
        return autofunc_in_body("    initial begin\n        " + call + "\n    end\n",
                                autofunc_config("hanging"), defines);
    };
    const auto written = [](const std::string& a, const std::string& b) {
        return "    initial begin\n        t(.a(" + a + "),\n          .b(" + b + "));\n    end\n";
    };
    CHECK(statement("@@t({p, q}, \"),(\");") == written("{p, q}", "\"),(\""));
    CHECK(statement("@@t(, 2);") == written("a", "2"));
    CHECK(statement("@@t(.b(2));") == written("a", "2"));
    CHECK(statement("@@t(.b(2), .a());") == written("a", "2"));
    CHECK(statement("@@t(`UNKNOWN);") == written("`UNKNOWN", "b"));
    CHECK(statement("@@t(`UNKNOWN(1, 2));") == written("`UNKNOWN(1, 2)", "b"));
    CHECK(statement("@@t(`SUM(1, `ONE));", "`define ONE 1\n`define SUM(x, y) x + y\n") ==
          written("`SUM(1, `ONE)", "b"));
    // The call is an argument of a macro.
    CHECK(statement("`DO(@@t(1);)", "`define DO(x) x\n").find("t(.a(1),") != std::string::npos);
    // Comments keep their argument, or follow the comma behind it.
    CHECK(statement("@@t(1, // one\n          2 // two\n          );") ==
          "    initial begin\n"
          "        t(.a(1), // one\n"
          "          .b(2) // two\n"
          "          );\n"
          "    end\n");
}

TEST_CASE("autofunc: no action where there is no call the parser knows", "[autofunc]") {
    const auto statement = [](const std::string& text, const std::string& defines = {}) {
        return autofunc_in_body("    initial begin\n        " + text + "\n    end\n",
                                autofunc_config("hanging"), defines);
    };
    CHECK(statement("x = 1; // @@f(1)") == "");
    CHECK(statement("x = \"@@f(1)\";") == "");
    CHECK(statement("x = @@new(1);") == "");
    // Without a list it can be a variable.
    CHECK(statement("x = @@f;") == "");
    CHECK(statement("foo(@@f, 1);") == "");
    CHECK(autofunc_in_body("    function int f2(int a);\n"
                           "        return a;\n"
                           "    endfunction : @@f2\n") == "");
}

TEST_CASE("autofunc: says why a call cannot be expanded", "[autofunc]") {
    const auto statement = [](const std::string& text, const std::string& defines = {}) {
        return autofunc_in_body("    initial begin\n        " + text + "\n    end\n",
                                autofunc_config("hanging"), defines);
    };
    CHECK(statement("x = @@f(1, 2, 3);") == "it has more arguments than 2");
    CHECK(statement("x = @@f(.other(1));") == "it has no parameter other");
    CHECK(statement("x = @@f(1, .a(2));") == "it has two arguments for a");
    CHECK(statement("@@t(`TWO);", "`define TWO 1, 2\n") == "a macro makes several arguments");
    CHECK(statement("x = @@f (* keep *) (1);") == "there is an attribute before its `(`");
    const std::string between = "there is a directive or a syntax error between its arguments";
    CHECK(statement("@@t(\n`ifdef X\n            1\n`endif\n        );") == between);
    CHECK(statement("x = @@f(1 2);") == between);
    // What an open list has in it can be the next statement.
    for (const char* text :
         {"@@t(1\n        x = f(2);", "@@t(\n        t(1, 2);", "@@t(1", "x = @@f(1, 2"})
        CHECK(statement(text) == "its `)` is missing");

    // The action has the reason as its title.
    const std::string uri = "file:///tmp/autofunc_refused.sv";
    Analyzer analyzer;
    analyzer.open(uri, "module m;\n"
                       "    task t(int a); endtask\n"
                       "    initial t(1, 2);\n"
                       "endmodule\n");
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(2, 12);
    const auto actions = provide_code_actions(analyzer, autofunc_config("hanging"), params);
    const auto refused = std::ranges::find_if(
        actions, [](const auto& action) { return action.title.starts_with("AutoFunc"); });
    REQUIRE(refused != actions.end());
    CHECK(refused->title == "AutoFunc: cannot expand the call of t: it has more arguments than 1");
    CHECK_FALSE(refused->edit);
    CHECK(refused->command);
}

TEST_CASE("autofunc: a comment in a call is never lost", "[autofunc]") {
    const auto statement = [](const std::string& call) {
        const auto after = autofunc_in_body("    initial begin\n        " + call + "\n    end\n");
        for (const char* comment : {"/* 1 */", "/* 2 */", "/* 3 */", "/* 4 */", "/* 5 */", "// 6"})
            if (call.find(comment) != std::string::npos) {
                INFO(call << "\n" << after);
                CHECK(after.find(comment) != std::string::npos);
                CHECK(after.find(comment) == after.rfind(comment));
            }
        return after;
    };
    // Where the formatter puts one behind the `(`.
    CHECK(statement("@@t(/* 1 */);") == "    initial begin\n"
                                        "        t( /* 1 */\n"
                                        "            .a(a),\n"
                                        "            .b(b)\n"
                                        "        );\n"
                                        "    end\n");
    statement("@@t /* 1 */ (1);");
    statement("@@t /* 1 */ ( /* 2 */\n            1 /* 3 */,\n            2\n        );");
    statement("@@t(.a /* 1 */ ( /* 2 */\n              1 /* 3 */\n          ) /* 4 */,\n"
              "          ./* 5 */ b(2));");
    statement("@@t( // 6\n            );");
    statement("@@t // 6\n            (1);");
    statement("@@t(1, /* 1 */ /* 2 */);");
    statement("@@t(.b(/* 1 */), /* 2 */ .a());");
}

TEST_CASE("autofunc: an escaped name keeps the blank that ends it", "[autofunc]") {
    const auto config = autofunc_config("hanging");
    CHECK(autofunc_in_body("    initial begin\n"
                           "        @@t(\\a );\n"
                           "    end\n") == "    initial begin\n"
                                           "        t(.a(\\a ),\n"
                                           "          .b(b));\n"
                                           "    end\n");
    CHECK(autofunc_in_body("    task \\my-task (int \\x+y , int \\c );\n"
                           "    endtask\n"
                           "    initial begin\n"
                           "        @@\\my-task (1);\n"
                           "    end\n") == "    task \\my-task (int \\x+y , int \\c );\n"
                                           "    endtask\n"
                                           "    initial begin\n"
                                           "        \\my-task (.\\x+y (1),\n"
                                           "                  .c(c));\n"
                                           "    end\n");
}

TEST_CASE("code actions wait for the parse of the edit they come with", "[autofunc][handle]") {
    const std::string uri = "file:///tmp/code_action_wait.sv";
    const std::string text = "module m;\n"
                             "    task t(int a); endtask\n"
                             "    initial t();\n"
                             "endmodule\n";
    Analyzer analyzer;
    analyzer.open(uri, "module m;\nendmodule\n");
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(2, 12);
    const auto offered = [&] {
        const auto actions = provide_code_actions(analyzer, autofunc_config("hanging"), params);
        return std::ranges::any_of(
            actions, [](const auto& action) { return action.title.starts_with("AutoFunc"); });
    };
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, text);
    // The parse does not come: the request waits for it, and then has no edit of
    // the text before.
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(offered());
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(100));
    analyzer.set_parse_paused(false);
    REQUIRE(analyzer.wait_until_read());
    CHECK(offered());
}

TEST_CASE("autofunc: a call under break_policy never", "[autofunc]") {
    for (const char* layout : {"block", "hanging"}) {
        auto config = autofunc_config(layout);
        config.format.function_call.break_policy = "never";
        INFO(layout);
        CHECK(autofunc_in_body("    initial begin\n"
                               "        @@t(1);\n"
                               "    end\n",
                               config) == "    initial begin\n"
                                          "        t(.a(1), .b(b));\n"
                                          "    end\n");
    }
}

TEST_CASE("autoarg code action formats full module header", "[autoarg]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/autoarg_code_action_header.sv";
    analyzer.open(uri, R"(
module memory_top();
input i_clk;
input i_rst_n;
input i_data;
input i_data2;
endmodule
)");

    Config config;
    config.format.indent_size = 4;
    config.format.module.non_ansi_port_per_line_enabled = true;
    config.format.module.non_ansi_port_per_line = 3;

    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(1, 7);

    auto actions = provide_code_actions(analyzer, config, params);
    auto it = std::find_if(actions.begin(), actions.end(), [](const CodeAction& action) {
        return action.title == "AutoArg: generate port list for memory_top";
    });
    REQUIRE(it != actions.end());
    REQUIRE(it->edit.has_value());
    REQUIRE(it->edit->changes.has_value());
    auto change = it->edit->changes->find(uri);
    REQUIRE(change != it->edit->changes->end());
    REQUIRE(change->second.size() == 1);
    CHECK(change->second[0].range.start == lsPosition(1, 0));
    CHECK(change->second[0].newText ==
          "module memory_top(\n"
          "    i_clk, i_rst_n, i_data,\n"
          "    i_data2\n"
          ");");
}

// The port list's column is in UTF-16 units; slicing the line with it as a byte
// count cut the second emoji in half and sent the client invalid UTF-8.
TEST_CASE("autoarg code action keeps non-ASCII text before the port list", "[autoarg]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/autoarg_code_action_utf16.sv";
    const std::string emoji = "\xF0\x9F\x98\x80";
    analyzer.open(uri, "\nmodule memory_top /*" + emoji + emoji + "*/ ();\n"
                       "input i_clk;\n"
                       "endmodule\n");

    Config config;
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(1, 7);

    auto actions = provide_code_actions(analyzer, config, params);
    auto it = std::find_if(actions.begin(), actions.end(), [](const CodeAction& action) {
        return action.title == "AutoArg: generate port list for memory_top";
    });
    REQUIRE(it != actions.end());
    REQUIRE(it->edit.has_value());
    REQUIRE(it->edit->changes.has_value());
    auto change = it->edit->changes->find(uri);
    REQUIRE(change != it->edit->changes->end());
    REQUIRE(change->second.size() == 1);
    const std::string& text = change->second[0].newText;
    CHECK(text.find("/*" + emoji + emoji + "*/") != std::string::npos);
    CHECK(text.find("i_clk") != std::string::npos);
}

// Cross-file go-to-def fixtures.
// kCrossDefLib is registered as a closed extra file (not opened as a document)
// so all three lookups go through the SyntaxIndex path, not the AST fallback.
static const std::string kCrossDefLib = R"(`define LIB_WIDTH 8

typedef logic [7:0] byte_t;

package util_pkg;
    typedef logic [15:0] word_t;

    function automatic int clamp(input int val, input int lo, input int hi);
        return val < lo ? lo : val > hi ? hi : val;
    endfunction

    task delay_n(input int n);
    endtask
endpackage

module adder #(
    parameter int WIDTH = 8
)(
    input  logic [WIDTH-1:0] i_a,
    input  logic [WIDTH-1:0] i_b,
    output logic [WIDTH-1:0] o_sum
);
    assign o_sum = i_a + i_b;
endmodule
)";

// module top; import util_pkg::*; then instantiate adder and call clamp/delay_n
static const std::string kCrossDefTop = R"(module top;
    import util_pkg::*;
    adder #(.WIDTH(8)) u_adder (.i_a(8'h0), .i_b(8'h0), .o_sum());
    initial begin
        clamp(0, 0, 255);
        delay_n(5);
    end
endmodule
)";

TEST_CASE("definition: module resolves to closed extra file via index", "[definition]") {
    const auto lib_path =
        std::filesystem::temp_directory_path() / "lazyverilog_xdef_lib_module.sv";
    {
        std::ofstream out(lib_path);
        out << kCrossDefLib;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_xdef_top_module.sv";
    analyzer.set_extra_files({lib_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kCrossDefTop);

    // cursor on "adder" at line 2, col 4
    auto loc = analyzer.definition_of(top_uri, 2, 4);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(lib_path));
    CHECK(loc->line == 15);
    CHECK(loc->col == 7);

    std::filesystem::remove(lib_path);
}

TEST_CASE("definition: package function resolves to closed extra file via index", "[definition]") {
    const auto lib_path =
        std::filesystem::temp_directory_path() / "lazyverilog_xdef_lib_func.sv";
    {
        std::ofstream out(lib_path);
        out << kCrossDefLib;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_xdef_top_func.sv";
    analyzer.set_extra_files({lib_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kCrossDefTop);

    // cursor on "clamp" at line 4, col 8
    auto loc = analyzer.definition_of(top_uri, 4, 8);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(lib_path));
    CHECK(loc->line == 7);
    CHECK(loc->col == 27);

    std::filesystem::remove(lib_path);
}

TEST_CASE("definition: package task resolves to closed extra file via index", "[definition]") {
    const auto lib_path =
        std::filesystem::temp_directory_path() / "lazyverilog_xdef_lib_task.sv";
    {
        std::ofstream out(lib_path);
        out << kCrossDefLib;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_xdef_top_task.sv";
    analyzer.set_extra_files({lib_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kCrossDefTop);

    // cursor on "delay_n" at line 5, col 8
    auto loc = analyzer.definition_of(top_uri, 5, 8);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(lib_path));
    CHECK(loc->line == 11);
    CHECK(loc->col == 9);

    std::filesystem::remove(lib_path);
}

// ── Package member hover (F2, F4, F5) ────────────────────────────────────────

static const std::string kHoverCpuPkg = R"(package cpu_pkg;
    parameter  int      WIDTH = 8;
    localparam int      DEPTH = WIDTH * 2;
    typedef logic [7:0] byte_t;
endpackage
)";

static const std::string kHoverTop = R"(module top;
logic [cpu_pkg::WIDTH-1:0] data;
cpu_pkg::byte_t b;
endmodule
)";

TEST_CASE("hover: qualified package parameter shows type and default value", "[hover]") {
    const auto path =
        std::filesystem::temp_directory_path() / "lazyverilog_hover_pkg_param.sv";
    {
        std::ofstream out(path);
        out << kHoverCpuPkg;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_hover_pkg_top.sv";
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kHoverTop);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = top_uri;
    params.position = lsPosition(1, 16); // WIDTH in cpu_pkg::WIDTH

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    // F2 -- exact format, including the fenced detail block.
    CHECK(hover->contents.second->value == "**WIDTH** — *parameter*\n\n---\n\n```\nint = 8\n```");

    std::filesystem::remove(path);
}

TEST_CASE("hover: qualified package typedef shows its resolved type", "[hover]") {
    const auto path =
        std::filesystem::temp_directory_path() / "lazyverilog_hover_pkg_typedef.sv";
    {
        std::ofstream out(path);
        out << kHoverCpuPkg;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_hover_pkg_td_top.sv";
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kHoverTop);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = top_uri;
    params.position = lsPosition(2, 12); // byte_t in cpu_pkg::byte_t

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    // F4
    CHECK(hover->contents.second->value ==
          "**byte_t** — *typedef*\n\n---\n\n```\nlogic [7:0]\n```");

    std::filesystem::remove(path);
}

TEST_CASE("hover: imported parameter shows its default value", "[hover]") {
    const auto path =
        std::filesystem::temp_directory_path() / "lazyverilog_hover_pkg_import.sv";
    {
        std::ofstream out(path);
        out << kHoverCpuPkg;
    }

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_hover_pkg_import_top.sv";
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, R"(module top;
import cpu_pkg::DEPTH;
logic [DEPTH-1:0] addr;
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = top_uri;
    params.position = lsPosition(2, 7); // unqualified DEPTH use

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    // F5 -- previously showed a bare `int` with no value.
    CHECK(hover->contents.second->value ==
          "**DEPTH** — *localparam*\n\n---\n\n```\nint = WIDTH * 2\n```");

    std::filesystem::remove(path);
}

TEST_CASE("hover: an interface is not reported as a module", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_hover_iface_kind.sv";
    const std::string text = "interface bus_if;\n"
                             "    logic valid;\n"
                             "endinterface\n"
                             "module top;\n"
                             "    bus_if the_bus();\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(0, (int)std::string("interface bu").size());

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    const auto& value = hover->contents.second->value;
    CHECK(value.find("*interface*") != std::string::npos);
    CHECK(value.find("*module*") == std::string::npos);
}

TEST_CASE("hover: resolves a declaration reached through a project file's include",
          "[hover]") {
    const auto dir = std::filesystem::temp_directory_path();
    const auto header = dir / "lazyverilog_hover_shard_inc.svh";
    {
        std::ofstream out(header);
        out << "class lib_base_c;\n"
               "endclass\n";
    }
    // Only the package is a filelist entry; the class lives in a header it
    // includes, which is how UVM ships (uvm_pkg.sv includes every uvm_*.svh).
    const auto pkg = dir / "lazyverilog_hover_shard_pkg.sv";
    {
        std::ofstream out(pkg);
        out << "package lib_pkg;\n"
               "`include \"lazyverilog_hover_shard_inc.svh\"\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({pkg.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = uri_from_path(dir / "lazyverilog_hover_shard_user.sv");
    const std::string text = "class user_c extends lib_base_c;\n"
                             "endclass\n";
    analyzer.open(uri, text);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(0, (int)std::string("class user_c extends lib_ba").size());

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    // Without shard-wide lookup this degrades to the bare "symbol" kind.
    CHECK(hover->contents.second->value.find("*class*") != std::string::npos);

    std::filesystem::remove(header);
    std::filesystem::remove(pkg);
}

TEST_CASE("code action: RTL generators are not offered inside a class body", "[codeAction]") {
    Analyzer analyzer;
    Config config;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_class_scope.sv";
    const std::string text = "class driver_c;\n"
                             "    int depth;\n"
                             "endclass\n"
                             "module top;\n"
                             "    logic clk;\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto titles_at = [&](int line) {
        lsCodeActionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.range.start = lsPosition(line, 0);
        params.range.end = lsPosition(line, 0);
        std::vector<std::string> titles;
        for (const auto& a : provide_code_actions(analyzer, config, params))
            titles.push_back(a.title);
        return titles;
    };

    auto has = [](const std::vector<std::string>& titles, const std::string& needle) {
        return std::any_of(titles.begin(), titles.end(), [&](const std::string& t) {
            return t.find(needle) != std::string::npos;
        });
    };

    // Line 1 is inside the class body: none of these are legal class items.
    const auto in_class = titles_at(1);
    CHECK_FALSE(has(in_class, "AutoWire"));
    CHECK_FALSE(has(in_class, "AutoFF All"));
    CHECK_FALSE(has(in_class, "always_ff"));
    CHECK_FALSE(has(in_class, "always_comb"));

    // Line 4 is module scope, where they belong.
    const auto in_module = titles_at(4);
    CHECK(has(in_module, "AutoWire"));
    CHECK(has(in_module, "AutoFF All"));
    CHECK(has(in_module, "always_ff"));
    CHECK(has(in_module, "always_comb"));
}

// The diagnostic the server would publish for `message` on `line`, taken from the
// real lint run so its position matches what a client sends back.
static lsDiagnostic published_lint_diag(const Analyzer& analyzer, const Config& config,
                                        const std::string& uri, int line,
                                        const std::string& message) {
    lsDiagnostic diag;
    diag.range.start = lsPosition(line, 0);
    diag.message = message;
    for (const auto& d : run_lint(*analyzer.get_state(uri), config.lint))
        if (d.line == line && d.message == message) {
            diag.range.start = lsPosition(d.line, d.col);
            break;
        }
    diag.range.end = diag.range.start;
    return diag;
}

TEST_CASE("code action: lifetime quick fix replaces an existing 'static'", "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;
    config.lint.function.enable = true;
    config.lint.function.functions_automatic = true;
    config.lint.function.explicit_task_lifetime = true;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_lifetime.sv";
    const std::vector<std::string> lines = {
        "module top;",
        "  function static int f(); return 0; endfunction",
        "  function int g(); return 0; endfunction",
        "  (* keep *) function static int h(); return 0; endfunction",
        "  task t(); endtask",
        "endmodule",
    };
    std::string text;
    for (const auto& l : lines)
        text += l + "\n";
    analyzer.open(uri, text);

    // Apply the quick fix offered for `message` on `line`; return the edited line.
    auto fixed = [&](int line, const std::string& message) -> std::string {
        lsDiagnostic diag = published_lint_diag(analyzer, config, uri, line, message);
        lsCodeActionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.range.start = lsPosition(line, 0);
        params.range.end = lsPosition(line, 0);
        params.context.diagnostics = {diag};
        for (const auto& a : provide_code_actions(analyzer, config, params)) {
            if (a.title.find("'automatic' lifetime") == std::string::npos)
                continue;
            REQUIRE(a.edit.has_value());
            REQUIRE(a.edit->changes.has_value());
            const auto& edits = a.edit->changes->at(uri);
            REQUIRE(edits.size() == 1);
            const auto& e = edits[0];
            REQUIRE(e.range.start.line == line);
            REQUIRE(e.range.end.line == line);
            std::string out = lines[line];
            out.replace(e.range.start.character, e.range.end.character - e.range.start.character,
                        e.newText);
            return out;
        }
        return "<no quick fix>";
    };

    const std::string fn_msg = "[function] function declaration should use 'automatic' lifetime";
    CHECK(fixed(1, fn_msg) == "  function automatic int f(); return 0; endfunction");
    CHECK(fixed(2, fn_msg) == "  function automatic int g(); return 0; endfunction");
    CHECK(fixed(3, fn_msg) == "  (* keep *) function automatic int h(); return 0; endfunction");
    CHECK(fixed(4, "[task] task declaration missing explicit lifetime (automatic/static)") ==
          "  task automatic t(); endtask");
}

TEST_CASE("code action: default case lands before an endcase that shares its line",
          "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;
    config.lint.statement.enable = true;
    config.lint.statement.case_missing_default = true;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_default_case.sv";
    const std::string text = "module top(input logic [1:0] x, output logic y);\n"
                             "  always_comb case (x) 0: y = 1; endcase\n"
                             "  always_comb begin\n"
                             "    case (x)\n"
                             "      0: begin y = 1; end endcase\n"
                             "  end\n"
                             "  always_comb begin\n"
                             "    case (x)\n"
                             "      0: y = 1;\n"
                             "    endcase\n"
                             "  end\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    // Apply the "Add default case" fix requested on `line`; return the whole edited text.
    auto fixed = [&](int line) -> std::string {
        lsDiagnostic diag = published_lint_diag(
            analyzer, config, uri, line, "[statement] case statement missing default item");
        lsCodeActionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.range.start = lsPosition(line, 0);
        params.range.end = lsPosition(line, 0);
        params.context.diagnostics = {diag};
        for (const auto& a : provide_code_actions(analyzer, config, params)) {
            if (a.title != "Add default case")
                continue;
            REQUIRE(a.edit.has_value());
            REQUIRE(a.edit->changes.has_value());
            const auto& edits = a.edit->changes->at(uri);
            REQUIRE(edits.size() == 1);
            const auto& e = edits[0];
            REQUIRE(e.range.start == e.range.end);
            size_t off = 0;
            for (int l = 0; l < e.range.start.line; ++l)
                off = text.find('\n', off) + 1;
            std::string out = text;
            out.insert(off + e.range.start.character, e.newText);
            return out;
        }
        return "<no quick fix>";
    };

    auto with_line = [&](int line, const std::string& replacement) {
        std::string out = text;
        size_t off = 0;
        for (int l = 0; l < line; ++l)
            off = out.find('\n', off) + 1;
        out.replace(off, out.find('\n', off) - off, replacement);
        return out;
    };

    CHECK(fixed(1) == with_line(1, "  always_comb case (x) 0: y = 1; default: ; endcase"));
    CHECK(fixed(3) == with_line(4, "      0: begin y = 1; end default: ; endcase"));
    // endcase on its own line keeps the indented line before it.
    CHECK(fixed(7) == with_line(9, "      default: ;\n    endcase"));
}

TEST_CASE("code action: semantic diagnostic fix is offered, and not once the buffer moved on",
          "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_semantic_fix.sv";
    analyzer.open(uri, "module top; logic [7:0] a; logic [15:0] b; assign a = b; endmodule\n");
    ParseDiagInfo d;
    d.line = 0;
    d.col = 61;
    d.message = "implicit conversion truncates from 16 to 8 bits";
    d.code = "width-trunc";
    d.fixes.push_back(FixInfo{"Cast to 8 bits", true, {FixEdit{0, 61, 0, 62, "8'(b)"}}});
    analyzer.set_semantic_diagnostics({{uri, {d}}}, {});

    lsDiagnostic diag;
    diag.range.start = lsPosition(0, 61);
    diag.range.end = diag.range.start;
    diag.message = d.message;
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = diag.range.start;
    params.range.end = diag.range.start;
    params.context.diagnostics = {diag};

    auto find_cast = [&] {
        auto actions = provide_code_actions(analyzer, config, params);
        return std::find_if(actions.begin(), actions.end(),
                            [](const CodeAction& a) { return a.title == "Cast to 8 bits"; }) !=
               actions.end();
    };
    auto actions = provide_code_actions(analyzer, config, params);
    auto it = std::find_if(actions.begin(), actions.end(),
                           [](const CodeAction& a) { return a.title == "Cast to 8 bits"; });
    REQUIRE(it != actions.end());
    REQUIRE(it->kind.has_value());
    CHECK(*it->kind == "quickfix");
    const auto& edits = it->edit->changes->at(uri);
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].newText == "8'(b)");
    CHECK(edits[0].range.start.character == 61);
    CHECK(edits[0].range.end.character == 62);

    // A different message at the same spot does not match.
    params.context.diagnostics[0].message = "something else";
    CHECK_FALSE(find_cast());
    params.context.diagnostics[0].message = d.message;
    CHECK(find_cast());

    analyzer.enqueue_parse(uri, "module top; logic [7:0] a; logic [15:0] b;  assign a = b; endmodule\n");
    CHECK_FALSE(find_cast());
}

TEST_CASE("code action: the published lint diagnostics are used instead of linting",
          "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;  // lint off: a lint run would not produce "published"
    const std::string uri = "file:///tmp/lazyverilog_codeaction_published_lint.sv";
    analyzer.open(uri, "module top; endmodule\n");
    ParseDiagInfo d;
    d.message = "published";
    d.fixes.push_back(FixInfo{"From publish", true, {FixEdit{0, 0, 0, 0, "x"}}});
    const std::vector<ParseDiagInfo> published{d};

    lsDiagnostic diag;
    diag.message = "published";
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.context.diagnostics = {diag};
    auto has_fix = [&](const std::vector<ParseDiagInfo>* lint) {
        for (const auto& a : provide_code_actions(analyzer, config, params, lint))
            if (a.title == "From publish")
                return true;
        return false;
    };
    CHECK(has_fix(&published));
    // nullptr falls back to linting the buffer, which has no such diagnostic.
    CHECK_FALSE(has_fix(nullptr));
}

TEST_CASE("code action: unsafe fixes carry a suffix and sort after safe ones",
          "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_unsafe_order.sv";
    analyzer.open(uri, "module top; endmodule\n");
    ParseDiagInfo d;
    d.message = "both";
    d.fixes.push_back(FixInfo{"Risky", false, {FixEdit{0, 0, 0, 0, "x"}}});
    d.fixes.push_back(FixInfo{"Plain", true, {FixEdit{0, 0, 0, 0, "y"}}});
    analyzer.set_semantic_diagnostics({{uri, {d}}}, {});

    lsDiagnostic diag;
    diag.message = "both";
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.context.diagnostics = {diag};
    std::vector<std::string> fixes;
    for (const auto& a : provide_code_actions(analyzer, config, params))
        if (a.kind && *a.kind == "quickfix")
            fixes.push_back(a.title);
    REQUIRE(fixes.size() == 2);
    CHECK(fixes[0] == "Plain");
    CHECK(fixes[1] == "Risky (may change behavior)");
}

TEST_CASE("code action: identical request diagnostics give one action per fix",
          "[codeAction][lint]") {
    Analyzer analyzer;
    Config config;
    const std::string uri = "file:///tmp/lazyverilog_codeaction_dedup.sv";
    analyzer.open(uri, "module top; endmodule\n");
    ParseDiagInfo d;
    d.message = "dup";
    d.fixes.push_back(FixInfo{"Plain", true, {FixEdit{0, 0, 0, 0, "y"}}});
    analyzer.set_semantic_diagnostics({{uri, {d, d}}}, {});

    lsDiagnostic diag;
    diag.message = "dup";
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.context.diagnostics = {diag, diag};
    int n = 0;
    for (const auto& a : provide_code_actions(analyzer, config, params))
        if (a.kind && *a.kind == "quickfix")
            ++n;
    CHECK(n == 1);

    // No request diagnostics: no quick fixes, other actions still offered.
    params.context.diagnostics.clear();
    n = 0;
    for (const auto& a : provide_code_actions(analyzer, config, params))
        if (a.kind && *a.kind == "quickfix")
            ++n;
    CHECK(n == 0);
}

TEST_CASE("hover: a typedef expanded from a nested macro keeps its full type", "[hover][macro]") {
    // UVM's `uvm_component_utils(T) reaches the typedef through a second macro:
    //
    //   `define m_uvm_component_registry_internal(T,S) \
    //      typedef uvm_component_registry #(T,`"S`") type_id;
    //
    // Tokens produced inside that nested expansion share one expansion range
    // that has no readable source text, so the "render a macro invocation once"
    // rule used to drop all but the first of them and hover reported the
    // truncated `uvm_component_registry lv_full_driver,`.
    Analyzer analyzer;
    const std::string uri = "file:///nested_macro_typedef.sv";
    const std::string text = R"(`define mk_internal(T,S) \
  typedef registry #(T,`"S`") type_id; \
  static function type_id get_type(); \
    return type_id::get(); \
  endfunction
`define mk(T) `mk_internal(T,T)
class c;
  `mk(c)
  function void f();
    c::type_id::create("x");
  endfunction
endclass
)";
    analyzer.open(uri, text);

    const auto offset = text.find("type_id::create");
    REQUIRE(offset != std::string::npos);
    int line = 0;
    int col = 0;
    for (size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    CHECK(hover->contents.second->value ==
          "**type_id** — *typedef*\n\n---\n\n```\nregistry #(c, \"c\")\n```");
}

// AutoInst regenerated the instance header from module + instance name alone,
// so an existing `#(...)` override was deleted and the module silently fell back
// to its default parameter values.
TEST_CASE("autoinst: preserves an existing parameter override", "[autoinst]") {
    const auto module_path =
        std::filesystem::temp_directory_path() / "lazyverilog_autoinst_keep_param_mem.sv";
    {
        std::ofstream out(module_path);
        out << R"SV(module memory #(parameter int WIDTH = 8) (
    input  logic             i_clk,
    input  logic [WIDTH-1:0] i_data,
    output logic [WIDTH-1:0] o_data
);
endmodule
)SV";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({module_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_autoinst_keep_param_top.sv";

    SECTION("single line") {
        const std::string top = R"SV(module top;
    memory #(.WIDTH(16)) u_mem (.i_clk(i_clk));
endmodule
)SV";
        analyzer.open(uri, top);
        auto state = analyzer.get_state(uri);
        REQUIRE(state);
        DesignUnits units(analyzer, state);
        auto result = autoinst_named(*state, 1, 12, units);
        REQUIRE(result.has_value());
        const auto& formatted = result->edit.text;
        CHECK(formatted.find("#(.WIDTH(16))") != std::string::npos);
        CHECK(formatted.find("u_mem") != std::string::npos);
        CHECK(formatted.find(".i_clk") != std::string::npos);
    }

    SECTION("positional") {
        const std::string top = R"SV(module top;
    memory #(16) u_mem (.i_clk(i_clk));
endmodule
)SV";
        analyzer.open(uri, top);
        auto state = analyzer.get_state(uri);
        REQUIRE(state);
        DesignUnits units(analyzer, state);
        auto result = autoinst_named(*state, 1, 12, units);
        REQUIRE(result.has_value());
        const auto& formatted = result->edit.text;
        CHECK(formatted.find("#(16)") != std::string::npos);
    }

    SECTION("multi line") {
        const std::string top = R"SV(module top;
    memory #(
        .WIDTH(16)
    ) u_mem (.i_clk(i_clk));
endmodule
)SV";
        analyzer.open(uri, top);
        auto state = analyzer.get_state(uri);
        REQUIRE(state);
        DesignUnits units(analyzer, state);
        auto result = autoinst_named(*state, 1, 12, units);
        REQUIRE(result.has_value());
        const auto& formatted = result->edit.text;
        CHECK(formatted.find(".WIDTH(16)") != std::string::npos);
    }

    std::filesystem::remove(module_path);
}

TEST_CASE("workspace symbols: class methods are searchable", "[workspace]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_wssym_methods.sv";
    {
        std::ofstream out(path);
        out << "package p;\n"
               "    class base_c;\n"
               "        extern function void bump(int amount);\n"
               "        task drive();\n"
               "        endtask\n"
               "    endclass\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    WorkspaceSymbolParams params;
    params.query = "bump";
    auto symbols = provide_workspace_symbols(analyzer, params);

    REQUIRE(symbols.size() == 1);
    CHECK(symbols[0].name == "bump");
    CHECK(symbols[0].kind == lsSymbolKind::Function);
    REQUIRE(symbols[0].containerName.has_value());
    CHECK(*symbols[0].containerName == "base_c");

    params.query = "drive";
    symbols = provide_workspace_symbols(analyzer, params);
    REQUIRE(symbols.size() == 1);
    CHECK(symbols[0].kind == lsSymbolKind::Method);

    std::filesystem::remove(path);
}

// `handle.method(` — the form that dominates UVM code — was mistaken for a named
// port connection (`.port(sig)`) by the backwards text scan, so the callee was
// never resolved and the popup stayed empty.
TEST_CASE("signature help: a method called through an object handle", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/signature_handle_method.sv";
    analyzer.open(uri, R"(package p;
    class base_c;
        int unsigned tag;
        extern function void bump(int amount, int scale);
        function void drive(int lane);
        endfunction
    endclass
    function void base_c::bump(int amount, int scale);
    endfunction
endpackage

module top;
    initial begin
        p::base_c obj = new();
        obj.drive();
        obj.bump();
    end
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;

    // Inside `obj.drive(`.
    params.position = lsPosition(14, 18);
    auto drive = provide_signature_help(analyzer, params);
    REQUIRE(drive.has_value());
    REQUIRE(drive->signatures.size() == 1);
    CHECK(drive->signatures[0].label == "drive(int lane)");

    // Inside `obj.bump(` — declared as an extern prototype.
    params.position = lsPosition(15, 17);
    auto bump = provide_signature_help(analyzer, params);
    REQUIRE(bump.has_value());
    REQUIRE(bump->signatures.size() == 1);
    CHECK(bump->signatures[0].label == "bump(int amount, int scale)");
}

// A project-wide query can match thousands of declarations; the response has to
// be both bounded and ordered, or the client renders whichever shard happened to
// be walked first and the exact hit is nowhere near the top.
TEST_CASE("workspace symbols: the response is ranked and capped", "[workspace]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_wssym_cap.sv";
    {
        std::ofstream out(path);
        for (int i = 0; i < 150; ++i)
            out << "module lane_unit_" << i << ";\nendmodule\n";
        out << "module lane;\nendmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    WorkspaceSymbolParams params;
    params.query = "lane";
    auto symbols = provide_workspace_symbols(analyzer, params);

    CHECK(symbols.size() == 100);
    // The exact match leads, ahead of the 150 names that merely start with it.
    CHECK(symbols[0].name == "lane");

    std::filesystem::remove(path);
}

// `base_c::bump` names one method of one class.  Without the scope half of the
// query, every same-named member of every other class comes back too.
TEST_CASE("workspace symbols: a qualified query filters by container", "[workspace]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_wssym_scope.sv";
    {
        std::ofstream out(path);
        out << "package p;\n"
               "    class base_c;\n"
               "        function void bump(int amount);\n"
               "        endfunction\n"
               "    endclass\n"
               "    class other_c;\n"
               "        function void bump(int amount);\n"
               "        endfunction\n"
               "    endclass\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    WorkspaceSymbolParams params;
    params.query = "bump";
    CHECK(provide_workspace_symbols(analyzer, params).size() == 2);

    params.query = "base_c::bump";
    auto scoped = provide_workspace_symbols(analyzer, params);
    REQUIRE(scoped.size() == 1);
    REQUIRE(scoped[0].containerName.has_value());
    CHECK(*scoped[0].containerName == "base_c");

    std::filesystem::remove(path);
}

// A method declared in a file the editor never opened has no AST anywhere, so
// its formals have to come from the shard that indexed it.
TEST_CASE("signature help: a method declared in a closed project file", "[signature]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_sighelp_closed.sv";
    {
        std::ofstream out(path);
        out << "package sig_pkg;\n"
               "    class base_c;\n"
               "        extern function void bump(int amount, int scale);\n"
               "    endclass\n"
               "    function void base_c::bump(int amount, int scale);\n"
               "    endfunction\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/signature_closed_caller.sv";
    analyzer.open(uri, R"(module top;
    initial begin
        sig_pkg::base_c obj = new();
        obj.bump();
    end
endmodule
)");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(3, 17);
    auto help = provide_signature_help(analyzer, params);

    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "bump(int amount, int scale)");

    std::filesystem::remove(path);
}


// AutoWire inserts module-level declarations, so its insertion anchor must be a
// module-level declaration.  It used to take the last declaration found anywhere
// in the module, so a subroutine local placed the new nets inside the function
// body -- where they are function locals and the instance ports stay undeclared.
TEST_CASE("autowire: insertion anchor ignores declarations nested in a subroutine",
          "[autowire]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autowire_nested_anchor.sv";
    const std::string text = "module top;\n"
                             "  logic [7:0] count;\n"
                             "  function automatic logic [7:0] f(input logic [7:0] a);\n"
                             "    logic [7:0] tmp;\n"
                             "    tmp = a + 8'd1;\n"
                             "    return tmp;\n"
                             "  endfunction\n"
                             "  assign count = f(8'h0);\n"
                             "  sub u_sub (.o_data(net_y));\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto state = analyzer.get_state(uri);
    REQUIRE(state);
    AutowireOptions options;
    DesignUnits units(analyzer, state);
    const auto edit = autowire(*state, units, options, 8);
    REQUIRE(edit);
    const auto applied = syntax_edit::apply(state->text, {edit->edit});

    const auto decl = applied.find("net_y;");
    REQUIRE(decl != std::string::npos);
    const auto function_start = applied.find("function automatic");
    REQUIRE(function_start != std::string::npos);
    // The declaration must land above the subroutine, not inside its body.
    CHECK(decl < function_start);
}

// The type of a port is kept in its parts, which are columns here; none is read off the text.
TEST_CASE("autowire: each part of a port's type is a column", "[autowire]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_autowire_type_parts.sv";
    analyzer.open(uri, R"(`define W 8
`define BYTE logic [7:0]
`define T logic
package p; typedef logic [3:0] n_t; endpackage
module sub (output logic [`W-1:0] a, output p::n_t [1:0][2:0] b, output reg signed [3:0] c,
            output wire p::n_t d, output signed [4:0] e, output `BYTE f, output `T [1:0] g,
            output logic [7:0] h [4], output int i, inout [5:0] j, output reg k,
            output struct packed { logic [1:0] x; } [1:0] l);
endmodule
module top;
  sub u (.a(a), .b(b), .c(c), .d(d), .e(e), .f(f), .g(g), .h(h), .i(i), .j(j), .k(k), .l(l));
endmodule
)");
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    DesignUnits units(analyzer, state);
    AutowireOptions options;
    const auto edit = autowire(*state, units, options, 11);
    REQUIRE(edit);
    std::string squeezed = "\n";
    for (const char c : edit->edit.text)
        if (c != ' ' || (squeezed.back() != ' ' && squeezed.back() != '\n'))
            squeezed += c;
    for (const char* line :
         {"logic [`W-1:0] a;", "p::n_t [1:0][2:0] b;", "logic signed [3:0] c;", "p::n_t d;",
          "logic signed [4:0] e;", "logic [7:0] f;", "logic [1:0] g;", "logic [7:0] h [4];",
          "int i;", "wire [5:0] j;", "logic k;", "struct packed { logic [1:0] x; } [1:0] l;"}) {
        INFO(edit->edit.text);
        CHECK(squeezed.find("\n" + std::string(line) + "\n") != std::string::npos);
    }

    for (const auto& module : get_structural_index(*state).modules)
        for (const auto& port : module.ports)
            if (port.name == "b") {
                CHECK(port.signal_type == TypeText{"p::n_t", "[1:0][2:0]"});
                CHECK(port.type == "p::n_t [1:0][2:0]");
            }
}

// The scoped-call path looks a declaration up by location, then read it back
// through MethodEntry -- which only class methods have.  A package free function
// in a closed file therefore produced no signatures at all, while the very same
// function called unqualified through an import worked.
TEST_CASE("signature help: package-qualified call to a closed-file function", "[signature]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_sig_pkg_scoped.sv";
    {
        std::ofstream out(path);
        out << "package math_pkg;\n"
               "    function automatic int add2(input int a, input int b);\n"
               "        return a + b;\n"
               "    endfunction\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_sig_pkg_scoped_caller.sv";
    analyzer.open(uri, "module top;\n"
                       "    int r;\n"
                       "    initial r = math_pkg::add2(1, 2);\n"
                       "endmodule\n");

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(2, 31);
    auto help = provide_signature_help(analyzer, params);

    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label == "function int add2(input int a, input int b)");

    std::filesystem::remove(path);
}

// Project-wide symbol search indexed modules, classes and class methods only, so
// a package helper function or a typedef could not be found at all -- while a
// UVM method right next to it could.
TEST_CASE("workspace symbols: package subroutines and typedefs are searchable",
          "[workspace_symbols]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_ws_pkg_symbols.sv";
    {
        std::ofstream out(path);
        out << "package shape_pkg;\n"
               "    typedef struct packed { logic v; } outer_t;\n"
               "    typedef enum logic { MODE_IDLE } mode_e;\n"
               "    function automatic int clog2_ceil(input int v);\n"
               "        return v;\n"
               "    endfunction\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const auto query = [&](const std::string& text) {
        WorkspaceSymbolParams params;
        params.query = text;
        return provide_workspace_symbols(analyzer, params);
    };

    SECTION("a package function is found") {
        const auto symbols = query("clog2_ceil");
        REQUIRE(symbols.size() == 1);
        CHECK(symbols[0].name == "clog2_ceil");
    }

    SECTION("a struct typedef is found") {
        const auto symbols = query("outer_t");
        REQUIRE(symbols.size() == 1);
        CHECK(symbols[0].name == "outer_t");
    }

    SECTION("an empty query still lists only the navigation-level declarations") {
        const auto symbols = query("");
        for (const auto& symbol : symbols)
            CHECK(symbol.name == "shape_pkg");
    }

    std::filesystem::remove(path);
}

// Hover reported facts it had but rendered wrongly: a struct member declared
// inside a shared header's macro body showed the whole macro invocation as its
// "type", and an enum member showed nothing but the word "enum member".
TEST_CASE("hover: macro-generated field type and enum member type", "[hover]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_hover_macro_field";
    std::filesystem::create_directories(dir);
    const auto header = dir / "defs.svh";
    {
        std::ofstream out(header);
        out << "`define declare_cfg_bus_s(pfx)   \\\n"
               "    typedef struct packed {      \\\n"
               "        mode_e     pfx``_mode;   \\\n"
               "        logic [1:0] pfx``_id;    \\\n"
               "    } cfg_bus_s\n";
    }
    const std::string text = "`include \"defs.svh\"\n"
                             "module top;\n"
                             "    typedef enum logic [1:0] { MODE_IDLE, MODE_RUN } mode_e;\n"
                             "    `declare_cfg_bus_s(icache);\n"
                             "    cfg_bus_s bus;\n"
                             "    logic hit;\n"
                             "    assign hit = (bus.icache_mode == MODE_RUN);\n"
                             "endmodule\n";
    const auto source = dir / "top.sv";
    {
        std::ofstream out(source);
        out << text;
    }

    Analyzer analyzer;
    const std::string uri = uri_from_path(source);
    analyzer.open(uri, text);

    const auto hover_at = [&](int line, int character) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, character);
        return provide_hover(analyzer, params);
    };

    SECTION("a macro-generated field shows its own type, not the macro call") {
        auto hover = hover_at(6, 26);
        REQUIRE(hover.has_value());
        REQUIRE(hover->contents.second.has_value());
        const auto& value = hover->contents.second->value;
        CHECK(value.find("mode_e") != std::string::npos);
        CHECK(value.find("`declare_cfg_bus_s") == std::string::npos);
        CHECK(value.find("*field*") != std::string::npos);
    }

    SECTION("an enum member names the enum it belongs to") {
        auto hover = hover_at(6, 42);
        REQUIRE(hover.has_value());
        REQUIRE(hover->contents.second.has_value());
        CHECK(hover->contents.second->value.find("mode_e") != std::string::npos);
    }

    std::filesystem::remove_all(dir);
}

// The emitted instance is formatted as an isolated snippet, so the formatter
// re-indented it from column 0 and the instantiation came out flush left no
// matter how the original was indented.
TEST_CASE("autoinst: expansion keeps the original indentation", "[autoinst]") {
    const auto path = std::filesystem::temp_directory_path() / "lazyverilog_autoinst_indent_leaf.sv";
    {
        std::ofstream out(path);
        out << "module indent_leaf (\n"
               "    input  logic clk_i,\n"
               "    output logic d_o\n"
               ");\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_autoinst_indent_top.sv";
    analyzer.open(uri, "module top;\n"
                       "    indent_leaf u_leaf ();\n"
                       "endmodule\n");

    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(1, 0);
    params.range.end = lsPosition(1, 0);
    const auto actions = provide_code_actions(analyzer, Config{}, params);

    const CodeAction* autoinst = nullptr;
    for (const auto& action : actions)
        if (action.title.rfind("AutoInst", 0) == 0)
            autoinst = &action;
    REQUIRE(autoinst != nullptr);
    REQUIRE(autoinst->edit.has_value());
    REQUIRE(autoinst->edit->changes.has_value());
    const auto& edits = autoinst->edit->changes->begin()->second;
    REQUIRE(edits.size() == 1);
    // From the instance on: the indentation before it stays.
    CHECK(edits[0].range.start.character == 4);
    CHECK(edits[0].newText.rfind("indent_leaf", 0) == 0);
    CHECK(edits[0].newText.ends_with("\n    );"));

    std::filesystem::remove(path);
}

/// The statement AutoInst makes of the first `sub` in @p body, before the code
/// action formats it, or its refusal.
static std::string named_instance(const std::string& body, const std::string& cursor = "sub",
                                  const std::string& more_ports = "") {
    const std::string head = "`define K 1\nmodule top;\n";
    const std::string text = head + body +
                             "endmodule\n"
                             "module sub #(parameter W = 1) (input a, b, output \\c+d , e" +
                             more_ports + ");\nendmodule\n";
    const std::string uri = "file:///tmp/lazyverilog_autoinst_named.sv";
    Analyzer analyzer;
    analyzer.open(uri, text);
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    const auto at = text.find(cursor);
    REQUIRE(at != std::string::npos);
    const int line = (int)std::count(text.begin(), text.begin() + (long)at, '\n');
    const int col = (int)(at - text.rfind('\n', at) - 1);
    DesignUnits units(analyzer, state);
    const auto result = autoinst_named(*state, line, col, units);
    REQUIRE(result);
    if (!result->refusal.empty())
        return result->refusal;
    const auto after = syntax_edit::apply(text, {result->edit});
    return after.substr(head.size(), after.find("endmodule\nmodule sub") - head.size());
}

TEST_CASE("autoinst: what is connected stays as written", "[autoinst]") {
    CHECK(named_instance("  sub #(.W(2)) u [1:0] (\n    .a (f(x[1:0], {y, z})), // ); the a\n"
                         "    .b (),\n    .e (`K)\n  ); wire after;\n") ==
          "  sub #(.W(2)) u [1:0] (\n"
          ".a     (f(x[1:0], {y, z})), // ); the a\n"
          ".b     (),\n"
          ".\\c+d  (\\c+d ),\n"
          ".e     (`K)\n"
          "); wire after;\n");
}

TEST_CASE("autoinst: `.b`, `.*` and positional connections become named", "[autoinst]") {
    const auto expected = [](const std::string& a, const std::string& b) {
        return "  sub u (\n.a     (" + a + "),\n.b     (" + b +
               "),\n.\\c+d  (\\c+d ),\n.e     (e)\n);\n";
    };
    CHECK(named_instance("  sub u (.b, .a(1'b0));\n") == expected("1'b0", "b"));
    CHECK(named_instance("  sub u (.b(q), .*);\n") == expected("a", "q"));
    CHECK(named_instance("  sub u (x, y[0]);\n") == expected("x", "y[0]"));
    CHECK(named_instance("  sub u ();\n") == expected("a", "b"));
}

TEST_CASE("autoinst: the instance at the cursor, and nothing else", "[autoinst]") {
    const auto text = named_instance("  sub u (.a(x)), v (.a(y));\n", "v (");
    CHECK(text.find("  sub u (.a(x)), v (\n.a     (y),") == 0);
    CHECK(named_instance("  sub u (.a(x)\n`ifdef E\n   , .e(e)\n`endif\n  );\n").find("`ifdef between") !=
          std::string::npos);
    CHECK(named_instance("  sub u (.a(x), .a(y));\n").find("connected twice") !=
          std::string::npos);
    CHECK(named_instance("  sub u (x, .b(y));\n").find("mixes named and positional") !=
          std::string::npos);
}

TEST_CASE("autoinst: a connection goes only with a port that is gone in every build",
          "[autoinst]") {
    const std::string body = "  sub u (.a(x), .gone(y));\n";
    CHECK(named_instance(body).find("gone") == std::string::npos);
    CHECK(named_instance(body, "sub", "\n`ifdef X\n  , input gone\n`endif\n")
              .find("the module has no port 'gone' in this build") != std::string::npos);
}

TEST_CASE("a subroutine that declares its arguments in the body has them", "[signature][hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_body_formals.sv";
    analyzer.open(uri, "module t;\n"
                       "  function int old; input [3:0] p; input q, r; old = p; endfunction\n"
                       "  int x;\n"
                       "  initial x = old();\n"
                       "endmodule\n");
    lsTextDocumentPositionParams hover_at;
    hover_at.textDocument.uri.raw_uri_ = uri;
    hover_at.position = lsPosition(3, 15);
    const auto hover = provide_hover(analyzer, hover_at);
    REQUIRE(hover);
    REQUIRE(hover->contents.second);
    CHECK(hover->contents.second->value.find("input [3:0] p,\n    input q,\n    input r\n") !=
          std::string::npos);

    const auto state = analyzer.get_state(uri);
    const auto call = autofunc(analyzer, state, 3, 15, AutoFuncOptions{}, FunctionOptions{});
    REQUIRE(call);
    for (const std::string name : {".p(p)", ".q(q)", ".r(r)"})
        CHECK(call->text.find(name) != std::string::npos);
}

// ── AutoArg ──────────────────────────────────────────────────────────────────

/// @p text after AutoArg at @p line and @p col, or why it has none; "" when it is not offered.
static std::string autoarg_applied(const std::string& text, int line, int col) {
    const std::string uri = "file:///tmp/autoarg_applied.sv";
    Analyzer analyzer;
    analyzer.open(uri, text);
    Config config;
    config.format.indent_size = 2;
    const auto result = autoarg_at(*analyzer.get_state(uri), line, col, config.format);
    if (!result)
        return "";
    return result->refusal.empty() ? syntax_edit::apply(text, {result->edit}) : result->refusal;
}

TEST_CASE("autoarg: only the header of the module at the cursor changes", "[autoarg]") {
    const std::string one = "module a(); input x; endmodule ";
    const std::string two = "module b(); input y; output z; endmodule\n";
    CHECK(autoarg_applied(one + two, 0, 3) ==
          "module a(\n  x\n); input x; endmodule " + two);
    CHECK(autoarg_applied(one + two, 0, int(one.size()) + 3) ==
          one + "module b(\n  y,\n  z\n); input y; output z; endmodule\n");

    // The inner one, at its indent.
    CHECK(autoarg_applied("module out();\n  input p;\n  module in();\n    input q;\n  endmodule\n"
                          "endmodule\n", 3, 6) ==
          "module out();\n  input p;\n  module in(\n    q\n  );\n    input q;\n  endmodule\n"
          "endmodule\n");

    const std::string uri = "file:///tmp/autoarg_all.sv";
    Analyzer analyzer;
    analyzer.open(uri, one + two);
    CHECK(syntax_edit::apply(one + two, autoarg_all_modules(*analyzer.get_state(uri), {})) ==
          "module a(\n  x\n); input x; endmodule module b(\n  y,\n  z\n); "
          "input y; output z; endmodule\n");
}

TEST_CASE("autoarg: the comments and the names stay as written", "[autoarg]") {
    const std::string body = "  input clk;\n  input \\d[0] ;\n  output q;\nendmodule\n";
    const auto after = autoarg_applied("module m ( // the ports\n  clk, // the clock\n"
                                       "  gone, // no more\n  /* out */ q\n);\n" + body, 1, 2);
    for (const std::string kept : {"// the ports", "clk, // the clock", "// no more", "/* out */ q",
                                   "\\d[0] ,"})
        CHECK(after.find(kept) != std::string::npos);
    CHECK(after.ends_with(body));
    CHECK(after.find("gone") == std::string::npos);
    // It is as it should be: nothing to offer.
    CHECK(autoarg_applied(after, 1, 2).empty());
}

TEST_CASE("autoarg: what it cannot write exactly it refuses", "[autoarg]") {
    const std::string conditional = "an `ifdef selects some of its ports";
    const auto with = [](const std::string& list, const std::string& body) {
        return autoarg_applied("module m(" + list + ");\n" + body + "endmodule\n", 0, 3);
    };
    CHECK(with("a\n`ifdef X\n, b\n`endif\n", "input a;\ninput b;\n") == conditional);
    CHECK(with("", "input a;\n`ifdef X\ninput b;\n`endif\n") == conditional);
    CHECK(with("", "input a;\n`ifndef X\ninput b;\n`endif\n") == conditional);
    CHECK(with("a, .b(c)", "input a;\ninput c;\ninput d;\n") == "its port list has more than names");
    CHECK(with("a[1:0]", "input [3:0] a;\n") == "its port list has more than names");
    CHECK(with("a, b", "input a;\ninput b c d;\n").find("syntax error") != std::string::npos);
    // A subroutine's argument is no port.
    CHECK(with("", "input a;\n`ifdef X\ntask t;\n input b;\nendtask\nfunction int f(input int c);\n"
                   "endfunction\n`endif\n")
              .starts_with("module m(\n  a\n);"));
    // ANSI, and nothing to list.
    CHECK(with("input a", "").empty());
    CHECK(with("", "logic a;\n").empty());
}

TEST_CASE("autofunc: a call takes the arguments of the subroutine it calls", "[autofunc]") {
    const std::string packages = "package p1;\n  function int f(int a, int b); return a + b; endfunction\n"
                                 "endpackage\npackage p2;\n  function int f(int x); return x; endfunction\n"
                                 "  function int \\begin (int y); return y; endfunction\nendpackage\n";
    const std::string uses = "module m;\n  int r;\n  initial begin\n    r = p1::f();\n    r = p2::f();\n"
                             "    r = p2::\\begin ();\n  end\nendmodule\n";
    const auto at = [](const Analyzer& analyzer, const std::string& uri, int line, int col) {
        AutoFuncOptions options;
        options.use_named_arguments = true;
        const auto call = autofunc(analyzer, analyzer.get_state(uri), line, col, options);
        REQUIRE(call.has_value());
        return call->text;
    };
    const bool one_file = GENERATE(true, false);
    const std::string uri = "file:///tmp/autofunc_two.sv";
    Analyzer analyzer;
    if (!one_file)
        analyzer.open("file:///tmp/autofunc_two_pkg.sv", packages);
    analyzer.open(uri, one_file ? packages + uses : uses);
    const int first = one_file ? 7 : 0;
    const auto of_p1 = at(analyzer, uri, first + 3, 12), of_p2 = at(analyzer, uri, first + 4, 12);
    CHECK(of_p1.find(".b(b)") != std::string::npos);
    CHECK(of_p1.find(".x(") == std::string::npos);
    CHECK(of_p2.find(".x(x)") != std::string::npos);
    CHECK(of_p2.find(".b(") == std::string::npos);
    CHECK(at(analyzer, uri, first + 5, 14).find(".y(y)") != std::string::npos);
}
