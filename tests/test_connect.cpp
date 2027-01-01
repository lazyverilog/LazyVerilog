#include "analyzer.hpp"
#include "features/connect.hpp"
#include "lsp_position.hpp"
#include "string_utils.hpp"
#include "scaling.hpp"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <rapidjson/document.h>
#include <set>
#include <string>
#include <vector>

/// The text of @p uri, of a buffer or on disk, after the WorkspaceEdit @p json;
/// the error where there is none.  Every edit of a file is of its old text.
static std::string edited(const Analyzer& analyzer, const std::string& json,
                          const std::string& uri) {
    rapidjson::Document result;
    REQUIRE_FALSE(result.Parse(json.c_str()).HasParseError());
    REQUIRE(result.IsObject());
    if (result.HasMember("error"))
        return result["error"].GetString();
    std::string text;
    if (const auto state = analyzer.get_state(uri)) {
        text = state->text;
    } else {
        std::ifstream in(path_from_file_uri(uri), std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto& changes = result["changes"];
    if (!changes.HasMember(uri.c_str()))
        return text;
    struct Edit {
        size_t begin, end;
        std::string text;
    };
    std::vector<Edit> edits;
    for (const auto& edit : changes[uri.c_str()].GetArray()) {
        const auto offset = [&](const char* side) {
            const auto& at = edit["range"][side];
            return lsp_position_to_byte_offset(text, at["line"].GetInt(), at["character"].GetInt());
        };
        edits.push_back({offset("start"), offset("end"), edit["newText"].GetString()});
    }
    std::stable_sort(edits.begin(), edits.end(),
                     [](const Edit& a, const Edit& b) { return a.begin < b.begin; });
    std::string out;
    size_t at = 0;
    for (const auto& edit : edits) {
        REQUIRE(edit.begin >= at); // no two overlap
        out += text.substr(at, edit.begin - at) + edit.text;
        at = edit.end;
    }
    return out + text.substr(at);
}

TEST_CASE("connect: reports modules, ports, and hierarchical instances", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_fixture.sv";
    analyzer.open(uri, R"(
module producer(output logic [7:0] data);
endmodule
module consumer(input logic [7:0] data);
endmodule
module top;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto producer = connect_module_json(analyzer, uri, "producer");
    CHECK(producer.find("\"name\":\"data\"") != std::string::npos);
    CHECK(producer.find("top.u_prod") != std::string::npos);
    CHECK(producer.find("top.u_cons") == std::string::npos);
    CHECK(connect_module_json(analyzer, uri, "nowhere") ==
          "{\"error\":\"module 'nowhere' not found\"}");
    CHECK(connect_module_json(analyzer, uri, "top") ==
          "{\"error\":\"no instances of 'top' found\"}");
}

TEST_CASE("connect: info over a recursive module stops at the repeat", "[connect]") {
    // Recursion ends on a generate condition the index cannot evaluate, so by
    // name alone `tree` instantiates itself forever.  The eager hierarchy used
    // to expand it until the process ran out of memory.
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_recursive_fixture.sv";
    analyzer.open(uri, R"(
module tree #(parameter int N = 4);
    if (N > 1) begin : g
        tree #(.N(N / 2)) u_sub ();
    end
endmodule
module top;
    tree u_tree ();
endmodule
)");

    const auto info = connect_module_json(analyzer, uri, "tree");
    CHECK(info.find("\"top.u_tree\"") != std::string::npos);
    CHECK(info.find("\"top.u_tree.u_sub\"") != std::string::npos);
    CHECK(info.find("u_sub.u_sub") == std::string::npos);
}

TEST_CASE("connect: the route names each boundary from the ends up", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_route_fixture.sv";
    // An escaped name has a dot of its own, which is not one of the path.
    analyzer.open(uri, R"(
module leaf(output logic data);
endmodule
module mid(output logic up);
    leaf \u.leaf (.data());
endmodule
module sink(input logic in);
endmodule
module top;
    mid \u.mid ();
    sink u_sink (.in());
endmodule
)");
    const std::string leaf = "top.\\u.mid .\\u.leaf ", sink = "top.u_sink";
    CHECK(connect_module_json(analyzer, uri, "leaf").find(json_quoted(leaf)) !=
          std::string::npos);

    const auto route = connect_route_json(analyzer, uri, leaf, sink);
    CAPTURE(route);
    CHECK(route.find("{\"source\":[{\"module_name\":\"mid\",\"hierarchical_path\":" +
                     json_quoted("top.\\u.mid ")) == 0);
    CHECK(route.find("\"name\":\"up\"") != std::string::npos);
    CHECK(route.ends_with("\"dest\":[]}"));

    const auto edit = connect_apply_edit_json(analyzer, uri, leaf, "data", sink, "in", "w", {"up"});
    CAPTURE(edit);
    CHECK(edit.find("\"changes\"") != std::string::npos);
    CHECK(connect_route_json(analyzer, uri, "top", sink).find("\"error\"") != std::string::npos);
}

TEST_CASE("connect: preview and apply produce wiring edits", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_apply_fixture.sv";
    analyzer.open(uri, R"(
module producer(output logic [7:0] data);
endmodule
module consumer(input logic [7:0] data);
endmodule
module top;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto preview = connect_apply_preview_json(analyzer, uri, "top.u_prod", "data",
                                                    "top.u_cons", "data", "data_w");
    CHECK(preview.find("connect top.u_prod.data(data_w)") != std::string::npos);
    CHECK(preview.find("declare logic [7:0] data_w in top") != std::string::npos);

    const auto edit = connect_apply_edit_json(analyzer, uri, "top.u_prod", "data",
                                              "top.u_cons", "data", "data_w");
    const auto text = edited(analyzer, edit, uri);
    CHECK(text.find(".data(data_w)") != std::string::npos);
    CHECK(text.find("logic [7:0] data_w;") != std::string::npos);
}

TEST_CASE("connect: wire declaration fallback is scoped to common ancestor module", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_wire_insert_scope.sv";
    analyzer.open(uri, R"(
module helper(input logic x);
endmodule
module producer(output logic data);
endmodule
module consumer(input logic data);
endmodule
module top;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri, "top.u_prod", "data",
                                              "top.u_cons", "data", "data_w");
    CHECK(edit.find("logic data_w;") != std::string::npos);
    CHECK(edit.find("\"start\":{\"line\":8,\"character\":0},\"end\":{\"line\":8,\"character\":0}},\"newText\":\"    logic data_w;\\n\"") != std::string::npos);
}

TEST_CASE("connect: root wire is not inserted into ANSI port list", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_wire_insert_ansi_root.sv";
    analyzer.open(uri, R"(
module producer(output logic data);
endmodule
module consumer(input logic data);
endmodule
module top (
    input logic clk
);
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri, "top.u_prod", "data",
                                              "top.u_cons", "data", "data_w");
    CHECK(edit.find("logic data_w;") != std::string::npos);
    CHECK(edit.find("\"start\":{\"line\":8,\"character\":0},\"end\":{\"line\":8,\"character\":0}},\"newText\":\"    logic data_w;\\n\"") != std::string::npos);
}

TEST_CASE("interface: returns shared signal rows and connect edits", "[connect][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/interface_fixture.sv";
    analyzer.open(uri, R"(
module producer(output logic ready);
endmodule
module consumer(input logic ready);
endmodule
module top;
    logic ready_w;
    producer u_prod (.ready(ready_w));
    consumer u_cons (.ready(ready_w));
endmodule
)");

    const auto iface = interface_json(analyzer, uri, "u_prod", "u_cons");
    CHECK(iface.find("\"inst1_port\":\"ready\"") != std::string::npos);
    CHECK(iface.find("\"inst2_port\":\"ready\"") != std::string::npos);
    CHECK(iface.find("ready_w") != std::string::npos);

    const auto single = single_interface_json(analyzer, uri, "u_prod");
    CHECK(single.find("\"other_inst\":\"u_cons\"") != std::string::npos);

    const auto edit = interface_connect_edit_json(analyzer, uri, "u_prod", "u_cons",
                                                  "ready", "ready", "ready2_w", "logic");
    const auto text = edited(analyzer, edit, uri);
    CHECK(text.find(".ready(ready2_w)") != std::string::npos);
    CHECK(text.find("logic ready2_w;") != std::string::npos);
}

TEST_CASE("interface: declares complete net port types and preserves symbolic dimensions", "[connect][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/interface_type_fixture.sv";
    analyzer.open(uri, R"(
`define BUS_W 6
typedef struct packed { logic valid; } payload_t;
module memory(input wire [5:0] i_data, output wire [5:0] o_data);
endmodule
module typed_source(output payload_t [`BUS_W-1:0] payload);
endmodule
module typed_sink(input payload_t [DEPTH-1:0] payload);
endmodule
module top;
    memory u_mem2 (.i_data(), .o_data());
    memory u_mem3 (.i_data(), .o_data());
    typed_source u_src (.payload());
    typed_sink u_dst (.payload());
endmodule
)");

    const auto iface = interface_json(analyzer, uri, "u_mem2", "u_mem3");
    CHECK(iface.find("\"type\":\"wire [5:0]\"") != std::string::npos);

    const auto net_edit = interface_connect_edit_json(analyzer, uri, "u_mem2", "u_mem3",
                                                      "o_data", "i_data", "data32", "wire [5:0]");
    CHECK(net_edit.find("logic [5:0] data32;") != std::string::npos);

    const auto reverse_order_edit = interface_connect_edit_json(analyzer, uri, "u_mem3", "u_mem2",
                                                               "i_data", "o_data", "data33", "wire [5:0]");
    CHECK(reverse_order_edit.find("logic [5:0] data33;") != std::string::npos);

    const auto typed = interface_json(analyzer, uri, "u_src", "u_dst");
    CHECK(typed.find("payload_t [`BUS_W-1:0]") != std::string::npos);
    CHECK(typed.find("payload_t [DEPTH-1:0]") != std::string::npos);

    const auto typed_edit = interface_connect_edit_json(analyzer, uri, "u_src", "u_dst",
                                                        "payload", "payload", "payload_w",
                                                        "payload_t [`BUS_W-1:0]");
    CHECK(typed_edit.find("payload_t [`BUS_W-1:0] payload_w;") != std::string::npos);
}

TEST_CASE("interface: falls back when UI supplies only packed dimensions", "[connect][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/interface_dimension_only_fixture.sv";
    analyzer.open(uri, R"(
module producer(output wire [WIDTH-1:0] data);
endmodule
module consumer(input wire [WIDTH-1:0] data);
endmodule
module top;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto edit = interface_connect_edit_json(analyzer, uri, "u_prod", "u_cons",
                                                  "data", "data", "data_w", "[WIDTH-1:0]");
    CHECK(edit.find("logic [WIDTH-1:0] data_w;") != std::string::npos);
}

TEST_CASE("connect: AST declaration lookup handles multiline and dollar identifiers", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_ast_decl_fixture.sv";
    analyzer.open(uri, R"(
module producer(output logic [7:0] data);
endmodule
module consumer(input logic [7:0] data);
endmodule
module top;
    logic [7:0]
        data$w;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri, "top.u_prod", "data",
                                              "top.u_cons", "data", "data$w");
    const auto text = edited(analyzer, edit, uri);
    CHECK(text.find("logic [7:0] data$w;") == std::string::npos);
    CHECK(text.find(".data(data$w)") != std::string::npos);
}

TEST_CASE("interface: AST signal type lookup handles multiline declarations", "[connect][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/interface_ast_type_fixture.sv";
    analyzer.open(uri, R"(
module producer(output logic [7:0] data);
endmodule
module consumer(input logic [7:0] data);
endmodule
module top;
    logic [7:0]
        data_w;
    producer u_prod (.data(data_w));
    consumer u_cons (.data(data_w));
endmodule
)");

    const auto iface = interface_json(analyzer, uri, "u_prod", "u_cons");
    CHECK(iface.find("\"signal_type\":\"logic [7:0]\"") != std::string::npos);
}

TEST_CASE("interface: a signal has its type as its port has it", "[connect][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/interface_macro_type_fixture.sv";
    analyzer.open(uri, R"(`define W 8
module producer(output logic [`W-1:0] data, output wire [3:0] n, output logic m [`W]);
endmodule
module consumer(input logic [`W-1:0] data, input wire [3:0] n, input logic m [`W]);
endmodule
module top;
    logic [`W-1:0] data_w;
    wire [3:0] n_w;
    logic m_w [`W];
    producer u_prod (.data(data_w), .n(n_w), .m(m_w));
    consumer u_cons (.data(data_w), .n(n_w), .m(m_w));
endmodule
)");

    const auto iface = interface_json(analyzer, uri, "u_prod", "u_cons");
    for (const char* type : {"logic [`W-1:0]", "wire [3:0]", "logic [`W]"}) {
        INFO(iface);
        CHECK(iface.find("\"signal_type\":\"" + std::string(type) + "\"") != std::string::npos);
    }
}

TEST_CASE("connect: cross-hierarchy route uses chosen boundary ports", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_hierarchy_route_fixture.sv";
    analyzer.open(uri, R"(
module A(output logic [3:0] o_a);
endmodule
module B(input logic [3:0] i_b);
endmodule
module A2;
    A u_a (
        .o_a()
    );
endmodule
module B2;
    B u_b (
        .i_b()
    );
endmodule
module top;
    A2 u_a2 (
    );
    B2 u_b2 (
    );
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "top.u_a2.u_a", "o_a",
                                              "top.u_b2.u_b", "i_b",
                                              "a_to_b_w",
                                              {"o_a2"}, {"i_b2"});
    const auto text = edited(analyzer, edit, uri);
    CHECK(text.find(".o_a(o_a2)") != std::string::npos);
    CHECK(text.find(".i_b(i_b2)") != std::string::npos);
    CHECK(text.find("output logic [3:0] o_a2") != std::string::npos);
    CHECK(text.find("input logic [3:0] i_b2") != std::string::npos);
    CHECK(text.find("logic [3:0] a_to_b_w;") != std::string::npos);
    CHECK(text.find(".o_a2(a_to_b_w)") != std::string::npos);
    CHECK(text.find(".i_b2(a_to_b_w)") != std::string::npos);
}

TEST_CASE("connect: a type is said with what each module on the way knows", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_outward_type_fixture.sv";
    analyzer.open(uri, R"(
module A #(parameter int W = 4, parameter type T = logic)(output T [W-1:0] o_a, output T q);
endmodule
module B(input logic [3:0] i_b);
endmodule
module A2 #(parameter int N = 2);
    A #(.W(N)) u_a (.o_a());
endmodule
module top;
    A2 #(.N(7)) u_a2 ();
    B u_b (.i_b());
    A #(.T(req_t)) u_c (.q());
endmodule
)");
    const auto routed = edited(analyzer,
                               connect_apply_edit_json(analyzer, uri, "top.u_a2.u_a", "o_a",
                                                       "top.u_b", "i_b", "w", {"o_a2"}, {}),
                               uri);
    CHECK(routed.find("output logic [N-1:0] o_a2") != std::string::npos);
    CHECK(routed.find("logic [7-1:0] w;") != std::string::npos);
    const auto wired = edited(
        analyzer,
        interface_connect_edit_json(analyzer, uri, "u_c", "u_b", "q", "i_b", "w", "T"), uri);
    CHECK(wired.find("  req_t w;") != std::string::npos);
}

TEST_CASE("connect: same child module under two parents routes through existing boundary ports", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_same_child_existing_ports.sv";
    analyzer.open(uri, R"(
module inv(input logic i, output logic o);
endmodule
module memory(input logic [3:0] i_data, output logic [3:0] o_data);
    inv u_inv (
        .i(old_i),
        .o(old_o)
    );
endmodule
module memory_top;
    memory u_mem2 (
        .i_data(),
        .o_data()
    );
    memory u_mem3 (
        .i_data(),
        .o_data()
    );
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "memory_top.u_mem3.u_inv", "o",
                                              "memory_top.u_mem2.u_inv", "i",
                                              "data_w",
                                              {"o_data"}, {"i_data"});
    const auto text = edited(analyzer, edit, uri);
    CHECK(text.find(".o(o_data)") != std::string::npos);
    CHECK(text.find(".i(i_data)") != std::string::npos);
    CHECK(text.find(".o_data(data_w)") != std::string::npos);
    CHECK(text.find(".i_data(data_w)") != std::string::npos);
    CHECK(text.find("logic [3:0] data_w;") != std::string::npos);
}


TEST_CASE("connect: edits closed filelist child module text", "[connect]") {
    const std::string inv_path =
        (std::filesystem::temp_directory_path() / "lv_connect_closed_inv.sv").string();
    const std::string mem_path =
        (std::filesystem::temp_directory_path() / "lv_connect_closed_memory.sv").string();
    {
        std::ofstream inv(inv_path);
        inv << R"(module inv(input logic i, output logic o);
endmodule
)";
    }
    {
        std::ofstream mem(mem_path);
        mem << R"(module memory(input logic [3:0] i_data, output logic [3:0] o_data);
    inv u_inv (
        .i(old_i),
        .o(old_o)
    );
endmodule
)";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({inv_path, mem_path});
    analyzer.wait_for_background_index_idle();
    const std::string uri = "file:///tmp/lv_connect_closed_top.sv";
    analyzer.open(uri, R"(module memory_top;
    memory u_mem2 (
        .i_data(),
        .o_data()
    );
    memory u_mem3 (
        .i_data(),
        .o_data()
    );
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "memory_top.u_mem3.u_inv", "o",
                                              "memory_top.u_mem2.u_inv", "i",
                                              "data_w",
                                              {"o_data"}, {"i_data"});
    CHECK(edit.find("lv_connect_closed_memory.sv") != std::string::npos);
    const auto memory = edited(analyzer, edit, uri_from_path(mem_path));
    CHECK(memory.find(".o(o_data)") != std::string::npos);
    CHECK(memory.find(".i(i_data)") != std::string::npos);
    const auto top = edited(analyzer, edit, uri);
    CHECK(top.find(".o_data(data_w)") != std::string::npos);
    CHECK(top.find(".i_data(data_w)") != std::string::npos);
    CHECK(top.find("logic [3:0] data_w;") != std::string::npos);
}

TEST_CASE("connect: empty instance receives merged missing port edit", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_empty_instance_merge.sv";
    analyzer.open(uri, R"(
module inv(input logic i, output logic o);
endmodule
module memory(input logic [3:0] i_data, output logic [3:0] o_data);
    inv u_inv ();
endmodule
module memory_top;
    memory u_mem2 (
        .i_data(),
        .o_data()
    );
    memory u_mem3 (
        .i_data(),
        .o_data()
    );
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "memory_top.u_mem3.u_inv", "o",
                                              "memory_top.u_mem2.u_inv", "i",
                                              "data_w",
                                              {"o_data"}, {"i_data"});
    CHECK(edited(analyzer, edit, uri)
              .find("    inv u_inv (\n        .o(o_data),\n        .i(i_data)\n    );\n") !=
          std::string::npos);
}

TEST_CASE("connect: typed missing leaf ports are added before instance wiring", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_missing_leaf_ports.sv";
    analyzer.open(uri, R"(
module inv(input logic i);
endmodule
module memory(input logic [3:0] i_data, output logic [3:0] o_data);
    inv u_inv ();
endmodule
module memory_top;
    memory u_mem2 (
        .i_data(),
        .o_data()
    );
    memory u_mem3 (
        .i_data(),
        .o_data()
    );
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "memory_top.u_mem3.u_inv", "new_o",
                                              "memory_top.u_mem2.u_inv", "new_i",
                                              "data_w",
                                              {"o_data"}, {"i_data"});
    CHECK(edit.find("output logic [3:0] new_o") != std::string::npos);
    CHECK(edit.find("input logic [3:0] new_i") != std::string::npos);
    CHECK(edit.find(".new_o(o_data)") != std::string::npos);
    CHECK(edit.find(".new_i(i_data)") != std::string::npos);
    CHECK(edit.find("logic [3:0] data_w;") != std::string::npos);
}

TEST_CASE("connect: missing intermediate port follows non-ANSI module style", "[connect]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_non_ansi_boundary.sv";
    analyzer.open(uri, R"(
module leaf(input logic i, output logic o);
endmodule
module mid(a);
    output logic a;
    leaf u_leaf (
        .i(),
        .o()
    );
endmodule
module top;
    mid u_src(.a());
    mid u_dst(.a());
endmodule
)");

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "top.u_src.u_leaf", "o",
                                              "top.u_dst.u_leaf", "i",
                                              "w",
                                              {"new_out"}, {"new_in"});
    CHECK(edit.find("new_out") != std::string::npos);
    CHECK(edit.find("output logic new_out;") != std::string::npos);
    CHECK(edit.find("input logic new_in;") != std::string::npos);
    CHECK(edit.find("output logic new_out") != std::string::npos);
    CHECK(edit.find(".new_out(w)") != std::string::npos);
    CHECK(edit.find(".new_in(w)") != std::string::npos);
}

TEST_CASE("connect: header edits survive a non-ASCII comment in the port list",
          "[connect]") {
    // The edits are LSP positions, which count UTF-16 code units, made from
    // byte offsets.  The two agree only while the line stays ASCII.  The bytes
    // are escapes so this file stays ASCII for compilers that do not default to
    // UTF-8 source encoding.
    const std::string wide = "\xed\x81\xb4\xeb\x9f\xad"; // two 3-byte characters
    const std::string source = "\n"
                               "module leaf(input logic i, output logic o);\n"
                               "endmodule\n"
                               "module mid (input logic clk, /* " + wide +
                               " */ output logic done);\n"
                               "    leaf u_leaf (\n"
                               "        .i(),\n"
                               "        .o()\n"
                               "    );\n"
                               "endmodule\n"
                               "module top;\n"
                               "    mid u_src (.clk(), .done());\n"
                               "    mid u_dst (.clk(), .done());\n"
                               "endmodule\n";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_non_ascii_header.sv";
    analyzer.open(uri, source);

    const auto edit = connect_apply_edit_json(analyzer, uri,
                                              "top.u_src.u_leaf", "o",
                                              "top.u_dst.u_leaf", "i",
                                              "w",
                                              {"new_out"}, {"new_in"});

    CHECK(edited(analyzer, edit, uri)
              .find("module mid (input logic clk, /* " + wide +
                    " */ output logic done, output logic new_out, input logic new_in);\n") !=
          std::string::npos);
}

// ── Declaration-walk cost model ──────────────────────────────────────────────
//
// Preparing a connect edit derives the edited module's declarations from the
// live AST.  That walk visits each declaration once, which is fine; what must
// not happen is per-declaration work proportional to the *file*, because the
// two grow together and the product is quadratic.
//
// Two ways in used to do exactly that: each declaration copied the whole source
// buffer into a std::string to find its line and column (twice, once per end of
// the range), and the line itself was found by counting newlines from byte zero.
// On a 111 KB module with 4000 declarations one preview took 862 ms.
namespace {

std::string filler_module_source(int declarations) {
    std::string text = "\nmodule leaf(input logic i, output logic o);\nendmodule\n"
                       "module src_m(output logic y);\nendmodule\n"
                       "module top;\n";
    for (int i = 0; i < declarations; ++i)
        text += "    logic [31:0] filler_" + std::to_string(i) + ";\n";
    text += "    leaf u_leaf (.i(), .o());\n"
            "    src_m u_src (.y());\n"
            "endmodule\n";
    return text;
}

/// A module with @p declarations declarations, open in its own analyzer.
struct PreviewFile {
    Analyzer analyzer;
    std::string uri;
    int previews = 0;

    explicit PreviewFile(int declarations)
        : uri("file:///tmp/connect_scaling_" + std::to_string(declarations) + ".sv") {
        analyzer.open(uri, filler_module_source(declarations));
    }

    double preview_cost() {
        const std::string wire = "w_" + std::to_string(previews++);
        std::string preview;
        const double cost = scaling::cost([&] {
            preview = connect_apply_preview_json(analyzer, uri, "top.u_src", "y", "top.u_leaf", "i",
                                                 wire);
        });
        REQUIRE(preview.find("\"error\"") == std::string::npos);
        return cost;
    }
};

} // namespace

TEST_CASE("connect: preview cost is linear in declaration count", "[connect][scaling]") {
    PreviewFile small(250);
    PreviewFile large(1000);
    // The quadratic form this guards against was ~16 for four times the
    // declarations: 4 here.
    scaling::check(
        "connect preview", 2.0, 4, [&] { return small.preview_cost(); },
        [&] { return large.preview_cost(); });
}

TEST_CASE("connect: a hierarchy path with stray dots resolves like its canonical spelling",
          "[connect]") {
    // resolve_instance_route() splits on '.' and drops empty segments, so these
    // spellings all name the same instance.  build_connect() used to keep the
    // caller's text and look the hierarchy map up with it, which missed, threw
    // std::out_of_range, and left the command answered with a bare null -- no
    // edits and no error to show the user.
    Analyzer analyzer;
    const std::string uri = "file:///tmp/connect_stray_dots.sv";
    analyzer.open(uri, R"(
module producer(output logic [7:0] data);
endmodule
module consumer(input logic [7:0] data);
endmodule
module top;
    producer u_prod (.data());
    consumer u_cons (.data());
endmodule
)");

    const auto canonical = connect_apply_edit_json(analyzer, uri, "top.u_prod", "data",
                                                   "top.u_cons", "data", "data_w");
    REQUIRE(edited(analyzer, canonical, uri).find(".data(data_w)") != std::string::npos);

    for (const auto* spelling : {"top..u_prod", "top.u_prod."}) {
        const auto edit = connect_apply_edit_json(analyzer, uri, spelling, "data",
                                                  "top.u_cons", "data", "data_w");
        INFO("source path spelled " << spelling);
        CHECK(edit == canonical);
    }

    // A path that names nothing still reports why, rather than throwing.
    const auto missing = connect_apply_edit_json(analyzer, uri, "top.u_nope", "data",
                                                 "top.u_cons", "data", "data_w");
    CHECK(missing.find("not found") != std::string::npos);
}

// ── Edits made from the syntax tree ───────────────────────────────────────────

/// A module `top` with @p body after connecting `u_a.o` to `u_b.i` by `w`, or
/// the error.  Connect and Interface make the same edit.
static std::string connected(const std::string& body, const std::string& wire = "w") {
    const std::string leaves = "module a(input logic clk, output pkg::st_t o [2]);\nendmodule\n"
                               "module b(input logic clk, input pkg::st_t i [2]);\nendmodule\n";
    const std::string uri = "file:///tmp/connect_syntax_edit.sv";
    Analyzer analyzer;
    analyzer.open(uri, "module top;\n" + body + "endmodule\n" + leaves);
    const auto text = edited(
        analyzer, connect_apply_edit_json(analyzer, uri, "top.u_a", "o", "top.u_b", "i", wire), uri);
    CHECK(edited(analyzer,
                 interface_connect_edit_json(analyzer, uri, "u_a", "u_b", "o", "i", wire, "logic"),
                 uri) == text);
    const auto end = text.find("endmodule\n" + leaves);
    return end == std::string::npos ? text : text.substr(12, end - 12);
}

TEST_CASE("connect: only the connection changes", "[connect][interface]") {
    const std::string wire = "  pkg::st_t w [2];\n";
    // Parentheses and `;` in expressions and comments, two instances on a line.
    CHECK(connected("  a u_a (.clk(clk), .o(f((x) & y)) /* ); */); b u_b (.clk(clk), .i (/* ) */)\n"
                    "  ) ; // );\n") ==
          wire + "  a u_a (.clk(clk), .o(w) /* ); */); b u_b (.clk(clk), .i (w/* ) */)\n"
                 "  ) ; // );\n");
    // `.o` connects a signal; `.*` leaves room for more.
    CHECK(connected("  a u_a (.o, .clk);\n  b u_b (.*);\n") ==
          wire + "  a u_a (.o(w), .clk);\n  b u_b (.*, .i(w));\n");
    // A list on lines of its own, with a comment behind the last item.
    CHECK(connected("  a u_a (\n    .clk (clk) // the clock\n  );\n  b u_b ();\n") ==
          wire + "  a u_a (\n    .clk (clk), // the clock\n    .o(w)\n  );\n"
                 "  b u_b (\n      .i(w)\n  );\n");
}

TEST_CASE("connect: positional connections", "[connect][interface]") {
    const std::string wire = "  pkg::st_t w [2];\n";
    CHECK(connected("  a u_a (clk, old);\n  b u_b (clk);\n") ==
          wire + "  a u_a (clk, w);\n  b u_b (clk, w);\n");
    CHECK(connected("  a u_a (clk, );\n  b u_b (.clk(clk), .i());\n") ==
          wire + "  a u_a (clk,w );\n  b u_b (.clk(clk), .i(w));\n");
}

TEST_CASE("connect: refuses what it cannot edit exactly", "[connect][interface]") {
    const auto has = [](const std::string& text, const std::string& part) {
        INFO(text);
        return text.find(part) != std::string::npos;
    };
    CHECK(has(connected("  a u_a (.clk(clk)\n`ifdef X\n    , .o(x)\n`endif\n  );\n  b u_b ();\n"),
              "cannot connect u_a: "));
    for (const std::string wire : {"3w", "logic", "w x", ""})
        CHECK(has(connected("  a u_a ();\n  b u_b ();\n", wire), "is not an identifier"));
}

TEST_CASE("connect: ports are added in the style of the header", "[connect]") {
    const auto header = [](const std::string& module) {
        const std::string uri = "file:///tmp/connect_header.sv";
        Analyzer analyzer;
        analyzer.open(uri, module + "module b(input logic [1:0] i);\nendmodule\n"
                                    "module top;\n  a u_a ();\n  b u_b ();\nendmodule\n");
        const auto text = edited(
            analyzer, connect_apply_edit_json(analyzer, uri, "top.u_a", "n", "top.u_b", "i", "w"),
            uri);
        const auto end = text.find("module b(");
        return end == std::string::npos ? text : text.substr(0, end);
    };
    CHECK(header("module a;\nendmodule\n") ==
          "module a(\n    output logic [1:0] n\n);\nendmodule\n");
    CHECK(header("module a #(parameter P = f(1)) ();\nendmodule\n") ==
          "module a #(parameter P = f(1)) (\n    output logic [1:0] n\n);\nendmodule\n");
    CHECK(header("module a (\n  input logic c // );\n);\nendmodule\n") ==
          "module a (\n  input logic c, // );\n  output logic [1:0] n\n);\nendmodule\n");
    CHECK(header("module a (c);\n  input c;\nendmodule\n") ==
          "module a (c, n);\n  output logic [1:0] n;\n  input c;\nendmodule\n");
    // A parameter is no port.
    CHECK(header("module a #(parameter n = 1) ();\nendmodule\n").find("is a parameter of 'a'") !=
          std::string::npos);
}

TEST_CASE("interface: disconnects, and removes the wire nothing else uses",
          "[connect][interface]") {
    const auto disconnected = [](const std::string& body) {
        const std::string uri = "file:///tmp/interface_disconnect.sv";
        const std::string leaf = "module s(input logic i, output logic o);\nendmodule\n";
        Analyzer analyzer;
        analyzer.open(uri, "module top;\n" + body + "endmodule\n" + leaf);
        const auto text = edited(
            analyzer,
            interface_disconnect_edit_json(analyzer, uri, "u_a", "u_b", "o", "i", "w"), uri);
        return text.substr(12, text.find("endmodule\n" + leaf) - 12);
    };
    const std::string pair = "  s u_a (.o(w));\n  s u_b (.i(w), .o());\n";
    const std::string open = "  s u_a (.o());\n  s u_b (.i(), .o());\n";
    CHECK(disconnected("  logic x;\n  logic w;\n" + pair) == "  logic x;\n" + open);
    // Still used, or perhaps used, or declared together with another.
    for (const std::string other : {"  assign y = w;\n", "  s u_c (.i(w));\n", "  s u_c (.*);\n",
                                    "`ifdef X\n  assign y = w;\n`endif\n"})
        CHECK(disconnected("  logic w;\n" + pair + other) == "  logic w;\n" + open + other);
    CHECK(disconnected("  logic w, x;\n" + pair) == "  logic w, x;\n" + open);
    CHECK(disconnected("  logic w = x;\n" + pair) == "  logic w = x;\n" + open);
}

TEST_CASE("interface: `.clk` shows its signal, and a parameter is no port",
          "[connect][interface]") {
    const std::string uri = "file:///tmp/interface_by_name.sv";
    Analyzer analyzer;
    analyzer.open(uri, "module top(input logic clk);\n  s #(.P(1)) u_a (.clk);\n"
                       "  s u_b (.clk(clk));\nendmodule\n"
                       "module s #(parameter P = 0) (input logic clk);\nendmodule\n");
    const auto shown = interface_json(analyzer, uri, "u_a", "u_b");
    CHECK(shown.find("{\"inst1_port\":\"clk\",\"inst2_port\":\"clk\",\"signal\":\"clk\"") !=
          std::string::npos);
    CHECK(shown.find("\"P\"") == std::string::npos);
    CHECK(interface_json(analyzer, uri, "u_a", "nope").find("\"error\"") != std::string::npos);
}
