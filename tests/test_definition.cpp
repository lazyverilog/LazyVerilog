#include "analyzer.hpp"
#include "features/hover.hpp"
#include "formal_arguments.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <tuple>
#include <vector>

static const std::string kDefinitionFixture = R"(
module child (
    input logic clk,
    output logic done
);
endmodule

module top;
    child u_child (
        .clk(clk),
        .done(done)
    );
endmodule
)";

TEST_CASE("definition: instance resolves to module declaration", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_fixture.sv";
    analyzer.open(uri, kDefinitionFixture);

    auto loc = analyzer.definition_of(uri, 8, 11);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 1);
    CHECK(loc->col == 7);
    CHECK(loc->end_col == 12);
}

TEST_CASE("definition: named port resolves to port declaration", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_fixture.sv";
    analyzer.open(uri, kDefinitionFixture);

    auto loc = analyzer.definition_of(uri, 9, 10);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 2);
    CHECK(loc->col == 16);
    CHECK(loc->end_col == 19);
}

TEST_CASE("definition: current-file lookup accepts Windows-style file URI", "[definition][path][uri]") {
    Analyzer analyzer;
    const std::string uri = "file:///C:/lazyverilog/definition_windows_uri.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "    logic ready;\n"
                  "    assign ready = 1'b1;\n"
                  "endmodule\n");

    auto loc = analyzer.definition_of(uri, 2, 11);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 1);
    CHECK(loc->col == 10);
    CHECK(loc->end_col == 15);
}

static std::string read_text(const std::string& path) {
    std::ifstream input(path);
    REQUIRE(input.good());
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

static std::filesystem::path find_repo_file(const std::filesystem::path& relative) {
    auto dir = std::filesystem::current_path();
    while (true) {
        auto candidate = dir / relative;
        if (std::filesystem::exists(candidate))
            return candidate;
        if (!dir.has_parent_path() || dir == dir.parent_path())
            break;
        dir = dir.parent_path();
    }
    return relative;
}

static std::filesystem::path write_temp_sv(const std::string& name, const std::string& text) {
    auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path);
    REQUIRE(out.good());
    out << text;
    out.close();
    return path;
}

static const std::string kExtraDefinitionFixture = R"(`define EXTRA_WIDTH 16
typedef logic [3:0] extra_t;
function int calc(input int lhs, input int rhs);
    return lhs + rhs;
endfunction

module child(input logic clk, output logic done);
endmodule
)";

static const std::string kTopUsingExtraFixture = R"(module top;
    logic clk, done;
    child u_child (
        .clk(clk),
        .done(done)
    );
    initial begin
        calc(.lhs(1), .rhs(2));
    end
    logic [`EXTRA_WIDTH-1:0] data;
    extra_t value;
endmodule
)";

TEST_CASE("definition: module lookup uses vcode extra files", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra.sv", kExtraDefinitionFixture);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto loc = analyzer.definition_of(top_uri, 2, 11);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(extra_path));
    CHECK(loc->line == 6);
    CHECK(loc->col == 7);

    std::filesystem::remove(extra_path);
}

TEST_CASE("definition: named port lookup uses vcode extra files", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra_port.sv", kExtraDefinitionFixture);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top_port.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto loc = analyzer.definition_of(top_uri, 3, 10);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(extra_path));
    CHECK(loc->line == 6);
    CHECK(loc->col == 25);

    std::filesystem::remove(extra_path);
}

// Two buffers open with no filelist carrying either: no lazyverilog.toml, or
// a new file not yet in the .f.  References between them always worked;
// go-to-definition answered nothing, because it searched filelist shards only.
static const std::string kOpenSubFixture =
    "module sub #(parameter int W = 4) (input logic clk);\nendmodule\n";
static const std::string kOpenTopFixture =
    "module top(input logic clk);\n  sub #(.W(8)) u_sub(.clk(clk));\nendmodule\n";

TEST_CASE("definition: a module declared only in another open buffer resolves", "[definition]") {
    Analyzer analyzer;
    const std::string sub_uri = "file:///tmp/lazyverilog_open_only/sub.sv";
    const std::string top_uri = "file:///tmp/lazyverilog_open_only/top.sv";
    analyzer.open(sub_uri, kOpenSubFixture);
    analyzer.open(top_uri, kOpenTopFixture);

    auto module = analyzer.definition_of(top_uri, 1, 3);
    REQUIRE(module.has_value());
    CHECK(module->uri == sub_uri);
    CHECK(module->line == 0);
    CHECK(module->col == 7);

    auto port = analyzer.definition_of(top_uri, 1, 23);
    REQUIRE(port.has_value());
    CHECK(port->uri == sub_uri);
    CHECK(port->line == 0);
    CHECK(port->col == 47);
}

TEST_CASE("definition: a module open but not in the filelist resolves", "[definition]") {
    Analyzer analyzer;
    const auto top_path = write_temp_sv("lazyverilog_partial_top.sv", kOpenTopFixture);
    const std::string top_uri = uri_from_path(top_path);
    const std::string sub_uri = "file:///tmp/lazyverilog_partial/sub.sv";
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kOpenTopFixture);
    analyzer.open(sub_uri, kOpenSubFixture);

    auto loc = analyzer.definition_of(top_uri, 1, 3);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == sub_uri);
    CHECK(loc->line == 0);

    std::filesystem::remove(top_path);
}

TEST_CASE("definition: a filelist answer still wins over an unlisted open buffer", "[definition]") {
    Analyzer analyzer;
    const auto listed_path = write_temp_sv("lazyverilog_listed_sub.sv", kOpenSubFixture);
    const std::string top_uri = "file:///tmp/lazyverilog_listed_wins/top.sv";
    // Nearer to top.sv than the listed copy, and still met after it.
    const std::string open_uri = "file:///tmp/lazyverilog_listed_wins/sub.sv";
    analyzer.set_extra_files({listed_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(open_uri, kOpenSubFixture);
    analyzer.open(top_uri, kOpenTopFixture);

    auto loc = analyzer.definition_of(top_uri, 1, 3);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(listed_path));

    std::filesystem::remove(listed_path);
}

TEST_CASE("definition: macro lookup resolves local define", "[definition]") {
    Analyzer analyzer;
    const auto top_path = find_repo_file("tests/definition_memory_top.sv");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    auto loc = analyzer.definition_of(top_uri, 52, 24);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == top_uri);
    CHECK(loc->line == 1);
    CHECK(loc->col == 8);
    CHECK(loc->end_col == 13);
}

TEST_CASE("definition: typedef lookup resolves named type", "[definition]") {
    Analyzer analyzer;
    const auto top_path = find_repo_file("tests/definition_memory_top.sv");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    auto loc = analyzer.definition_of(top_uri, 20, 12);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == top_uri);
    CHECK(loc->line == 18);
    CHECK(loc->col == 2);
    CHECK(loc->end_col == 10);
}

TEST_CASE("definition: class type lookup resolves class declaration", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_definition_class_type.sv";
    analyzer.open(uri,
                  "class packet_cfg;\n"
                  "endclass\n"
                  "\n"
                  "module top;\n"
                  "    packet_cfg cfg;\n"
                  "endmodule\n");

    auto loc = analyzer.definition_of(uri, 4, 8);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 0);
    CHECK(loc->col == 6);
    CHECK(loc->end_col == 16);
}

TEST_CASE("definition: variable lookup prefers same module scope", "[definition]") {
    Analyzer analyzer;
    const auto top_path = find_repo_file("tests/definition_memory_top.sv");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    auto loc = analyzer.definition_of(top_uri, 84, 11);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == top_uri);
    CHECK(loc->line == 54);
    CHECK(loc->col == 40);
}

TEST_CASE("definition: unqualified name ignores aggregate fields", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_definition_aggregate_field_scope.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "    typedef struct packed {\n"
                  "        logic valid;\n"
                  "    } fifo_entry_t;\n"
                  "    fifo_entry_t fifo_entry;\n"
                  "    logic valid;\n"
                  "    always_comb begin\n"
                  "        valid = fifo_entry.valid;\n"
                  "    end\n"
                  "endmodule\n");

    // The left-hand `valid` is an ordinary unqualified module variable use.
    // A packed-struct field happens to have the same spelling and appears
    // earlier in the same module text, but it is only visible through member
    // access (`fifo_entry.valid`) and must not shadow the module signal.
    auto lhs = analyzer.definition_of(uri, 7, 8);
    REQUIRE(lhs.has_value());
    CHECK(lhs->uri == uri);
    CHECK(lhs->line == 5);
    CHECK(lhs->col == 10);
    CHECK(lhs->end_col == 15);

    // The right-hand member access should still resolve to the aggregate field.
    auto rhs = analyzer.definition_of(uri, 7, 27);
    REQUIRE(rhs.has_value());
    CHECK(rhs->uri == uri);
    CHECK(rhs->line == 2);
    CHECK(rhs->col == 14);
    CHECK(rhs->end_col == 19);
}

TEST_CASE("definition: included aggregate field does not shadow module signal", "[definition]") {
    Analyzer analyzer;
    const auto header_path = write_temp_sv("lazyverilog_definition_valid_params.svh",
                                           "typedef struct packed {\n"
                                           "    logic valid;\n"
                                           "    logic [31:0] data;\n"
                                           "} fifo_entry_t;\n");
    const auto top_path =
        write_temp_sv("lazyverilog_definition_valid_top.sv",
                      "module memory_top;\n"
                      "`include \"lazyverilog_definition_valid_params.svh\"\n"
                      "fifo_entry_t fifo_entry;\n"
                      "logic valid;\n"
                      "always_comb begin\n"
                      "    valid = fifo_entry.valid;\n"
                      "end\n"
                      "endmodule\n");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    // The included header defines fifo_entry_t.valid before the module signal
    // declaration.  The unqualified LHS must still resolve to the module-level
    // `logic valid`, not the aggregate field.
    auto lhs = analyzer.definition_of(top_uri, 5, 4);
    REQUIRE(lhs.has_value());
    CHECK(lhs->uri == top_uri);
    CHECK(lhs->line == 3);
    CHECK(lhs->col == 6);
    CHECK(lhs->end_col == 11);

    // Keep the member-access behavior intact for the RHS.
    auto rhs = analyzer.definition_of(top_uri, 5, 23);
    REQUIRE(rhs.has_value());
    CHECK(rhs->uri == uri_from_path(header_path));
    CHECK(rhs->line == 1);
    CHECK(rhs->col == 10);
    CHECK(rhs->end_col == 15);

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
}

TEST_CASE("definition: included function formal does not shadow module port", "[definition]") {
    Analyzer analyzer;
    const auto header_path = write_temp_sv("lazyverilog_definition_func_arg.svh",
                                           "function automatic logic [7:0] foo(\n"
                                           "    input logic [7:0] i_data\n"
                                           ");\n"
                                           "    foo = i_data;\n"
                                           "endfunction\n");
    const auto top_path =
        write_temp_sv("lazyverilog_definition_func_arg_top.sv",
                      "module test (\n"
                      "    i_data\n"
                      ");\n"
                      "`include \"lazyverilog_definition_func_arg.svh\"\n"
                      "input logic [7:0] i_data;\n"
                      "always_comb begin\n"
                      "    foo(.i_data(i_data));\n"
                      "end\n"
                      "endmodule\n");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    // The included function declares a formal named `i_data` before the module
    // port declaration.  The connected expression must still resolve to the
    // module port, not the function formal.
    auto expr = analyzer.definition_of(top_uri, 6, 17);
    REQUIRE(expr.has_value());
    CHECK(expr->uri == top_uri);
    CHECK(expr->line == 4);
    CHECK(expr->col == 18);
    CHECK(expr->end_col == 24);

    // The named-argument label keeps resolving to the formal.
    auto label = analyzer.definition_of(top_uri, 6, 10);
    REQUIRE(label.has_value());
    CHECK(label->uri == uri_from_path(header_path));
    CHECK(label->line == 1);
    CHECK(label->col == 22);
    CHECK(label->end_col == 28);

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
}

TEST_CASE("definition: function formal visible only inside its body", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_definition_func_scope.sv";
    analyzer.open(uri,
                  "module m;\n"
                  "    function automatic logic [7:0] foo(input logic [7:0] arg_data);\n"
                  "        foo = arg_data;\n"
                  "    endfunction\n"
                  "    logic [7:0] arg_data;\n"
                  "    assign arg_data = foo(8'd1);\n"
                  "endmodule\n");

    // Inside the function body the formal wins.
    auto inside = analyzer.definition_of(uri, 2, 15);
    REQUIRE(inside.has_value());
    CHECK(inside->line == 1);
    CHECK(inside->col == 57);
    CHECK(inside->end_col == 65);

    // Outside the function the module-level declaration wins.
    auto outside = analyzer.definition_of(uri, 5, 12);
    REQUIRE(outside.has_value());
    CHECK(outside->line == 4);
    CHECK(outside->col == 16);
    CHECK(outside->end_col == 24);
}

TEST_CASE("definition: named subroutine argument resolves to formal argument", "[definition]") {
    Analyzer analyzer;
    const auto top_path = find_repo_file("tests/definition_memory_top.sv");
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, read_text(top_path.string()));

    auto loc = analyzer.definition_of(top_uri, 182, 17);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == top_uri);
    CHECK(loc->line == 24);
    CHECK(loc->col == 27);
    CHECK(loc->end_col == 28);
}

TEST_CASE("definition: macro lookup uses open extra file AST", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra_macro.sv", kExtraDefinitionFixture);
    const std::string extra_uri = uri_from_path(extra_path);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top_macro.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(extra_uri, kExtraDefinitionFixture);
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto loc = analyzer.definition_of(top_uri, 9, 13);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(extra_path));
    CHECK(loc->line == 0);
    CHECK(loc->col == 8);
    CHECK(loc->end_col == 19);

    std::filesystem::remove(extra_path);
}

// A literal argument to a nested macro, and a default argument value, are
// visible at their spelling inside the `define -- outside the subtree of the
// module that expands them.  The cursor walk must not skip that subtree.
TEST_CASE("definition: an identifier inside a same-file define body resolves", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_define_body_edge.sv";
    const std::string module_line = "module edge_m; logic sig_lit; logic sig_dflt; assign sig_a = "
                                    "`LIT; assign sig_b = `DFLT(); endmodule\n";
    analyzer.open(uri, "`define INNER(x) x\n"
                       "`define LIT `INNER(sig_lit)\n"
                       "`define DFLT(a=sig_dflt) a\n" +
                           module_line);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    for (const auto& [line, col, name] :
         {std::tuple{1, 19, std::string("sig_lit")}, std::tuple{2, 15, std::string("sig_dflt")}}) {
        INFO(name);
        const auto loc = analyzer.definition_of(uri, line, col);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 3);
        CHECK(loc->col == int(module_line.find(name + ";")));

        params.position = lsPosition(line, col);
        CHECK(provide_hover(analyzer, params).has_value());
    }
}

// A keystroke in a listed open file no longer rebuilds the whole snapshot of
// project files; it patches that file's entry.  The patch must carry the new
// syntax tree, or a macro moved by the edit resolves to where it used to be
// until the file's shard is rebuilt.
TEST_CASE("definition: macro lookup follows an edit to an open extra file", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra_macro_edit.sv", kExtraDefinitionFixture);
    const std::string extra_uri = uri_from_path(extra_path);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top_macro_edit.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(extra_uri, kExtraDefinitionFixture);
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto before = analyzer.definition_of(top_uri, 9, 13);
    REQUIRE(before.has_value());
    CHECK(before->line == 0);

    analyzer.enqueue_parse(extra_uri, "// one\n// two\n" + kExtraDefinitionFixture);
    const auto parsed = analyzer.get_parsed_state(extra_uri, std::chrono::seconds(10));
    REQUIRE(parsed != nullptr);
    REQUIRE(parsed->tree != nullptr);

    auto after = analyzer.definition_of(top_uri, 9, 13);
    REQUIRE(after.has_value());
    CHECK(after->uri == extra_uri);
    CHECK(after->line == 2);
    CHECK(after->col == 8);

    std::filesystem::remove(extra_path);
}

TEST_CASE("definition: slang built-in macro has no user-facing definition", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_builtin_macro_definition.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "    int value = `SV_COV_ERROR;\n"
                  "endmodule\n");

    CHECK_FALSE(analyzer.definition_of(uri, 1, 18).has_value());
}

TEST_CASE("definition: named subroutine argument lookup uses open extra file AST", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra_arg.sv", kExtraDefinitionFixture);
    const std::string extra_uri = uri_from_path(extra_path);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top_arg.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(extra_uri, kExtraDefinitionFixture);
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto loc = analyzer.definition_of(top_uri, 7, 15);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(extra_path));
    CHECK(loc->line == 2);
    CHECK(loc->col == 28);

    std::filesystem::remove(extra_path);
}

TEST_CASE("definition: generic lookup uses open extra file AST", "[definition]") {
    Analyzer analyzer;
    const auto extra_path =
        write_temp_sv("lazyverilog_definition_extra_generic.sv", kExtraDefinitionFixture);
    const std::string extra_uri = uri_from_path(extra_path);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_top_generic.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(extra_uri, kExtraDefinitionFixture);
    analyzer.open(top_uri, kTopUsingExtraFixture);

    auto loc = analyzer.definition_of(top_uri, 10, 6);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(extra_path));
    CHECK(loc->line == 1);
    CHECK(loc->col == 20);

    std::filesystem::remove(extra_path);
}

TEST_CASE("definition: package members included as text require import", "[definition]") {
    Analyzer analyzer;
    const auto header_path =
        write_temp_sv("lazyverilog_definition_package_member.svh",
                      "package cpu_pkg;\n"
                      "task add_number(input int a, input int b, output int result);\n"
                      "    result = a + b;\n"
                      "endtask\n"
                      "endpackage\n");
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_definition_package_member_top.sv");

    // Including a header that contains a package declaration makes the package
    // syntax visible to slang's parsed tree, but it does not import the package
    // members into the following module scope.  Go-to-definition / references
    // must therefore not treat cpu_pkg::add_number as an unqualified
    // add_number declaration in top_no_import.
    analyzer.open(top_uri, "`include \"lazyverilog_definition_package_member.svh\"\n"
                           "module top_no_import;\n"
                           "    initial begin\n"
                           "        add_number();\n"
                           "    end\n"
                           "endmodule\n");
    CHECK_FALSE(analyzer.definition_of(top_uri, 3, 11).has_value());

    // A wildcard import in the module makes the package task visible at the
    // call site, so the same unqualified name should now resolve to the header
    // declaration.
    analyzer.open(top_uri, "`include \"lazyverilog_definition_package_member.svh\"\n"
                           "module top_with_import;\n"
                           "    import cpu_pkg::*;\n"
                           "    initial begin\n"
                           "        add_number();\n"
                           "    end\n"
                           "endmodule\n");
    auto imported = analyzer.definition_of(top_uri, 4, 11);
    REQUIRE(imported.has_value());
    CHECK(imported->uri == uri_from_path(header_path));
    CHECK(imported->line == 1);
    CHECK(imported->col == 5);

    std::filesystem::remove(header_path);
}

TEST_CASE("definition: nested include cursor matching is file-aware", "[definition]") {
    Analyzer analyzer;
    const auto b_path = write_temp_sv("B_nested_collision.svh",
                                      "// B line 0\n"
                                      "// B line 1\n"
                                      "parameter int B_PARAMETER = 2;\n");
    const auto a_path = write_temp_sv("A_nested_collision.svh",
                                      "`include \"B_nested_collision.svh\"\n"
                                      "parameter int A_PARAMETER = 1;\n");
    const std::string top_uri =
        uri_from_path(std::filesystem::temp_directory_path() / "top_nested_collision.sv");
    analyzer.open(top_uri, "`include \"A_nested_collision.svh\"\n"
                           "module top;\n"
                           "  localparam int X = A_PARAMETER;\n"
                           "endmodule\n");

    auto ident = analyzer.identifier_at(top_uri, 2, 22);
    REQUIRE(ident.has_value());
    CHECK(ident->name == "A_PARAMETER");

    auto loc = analyzer.definition_of(top_uri, 2, 22);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(a_path));
    CHECK(loc->line == 1);
    CHECK(loc->col == 14);

    std::filesystem::remove(a_path);
    std::filesystem::remove(b_path);
}

TEST_CASE("extra file cache refreshes on explicit filelist reset and drops removed files",
          "[definition]") {
    Analyzer analyzer;
    const auto extra_path = write_temp_sv("lazyverilog_definition_cache.sv",
                                          "module child(input logic clk, output logic done);\n"
                                          "endmodule\n");
    const std::string top_uri = "file:///tmp/lazyverilog_definition_cache_top.sv";
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    auto snapshots = analyzer.extra_file_snapshot_ptr();
    REQUIRE(snapshots != nullptr);
    REQUIRE(snapshots->size() == 1);
    CHECK((*snapshots)[0].state == nullptr);
    analyzer.open(top_uri, "module top;\n"
                           "    logic clk, done;\n"
                           "    child u_child(.clk(clk), .done(done));\n"
                           "endmodule\n");

    auto original = analyzer.definition_of(top_uri, 2, 31);
    REQUIRE(original.has_value());
    CHECK(original->line == 0);

    {
        std::ofstream out(extra_path);
        out << "module child(input logic clk, output logic ack);\nendmodule\n";
    }
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(analyzer.definition_of(top_uri, 2, 31).has_value());

    std::filesystem::remove(extra_path);
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();
    snapshots = analyzer.extra_file_snapshot_ptr();
    REQUIRE(snapshots != nullptr);
    CHECK(snapshots->empty());
}

// ── Package-qualified resolution (D1, F1, F3) ────────────────────────────────

// Closed extra file: never opened, so every lookup goes through SyntaxIndex.
static const std::string kCpuPkg = R"(package cpu_pkg;
    parameter  int      WIDTH = 8;
    localparam int      DEPTH = WIDTH * 2;
    typedef logic [7:0] byte_t;
    class packet_cfg;
    endclass
endpackage
)";

static const std::string kTopUsingCpuPkg = R"(module top;
localparam DEPTH = 1;
import cpu_pkg::DEPTH;
logic [cpu_pkg::WIDTH-1:0] data;
logic [DEPTH-1:0] addr;
cpu_pkg::byte_t b;
cpu_pkg::packet_cfg cfg;
endmodule
)";

TEST_CASE("definition: qualified package parameter resolves to closed extra file",
          "[definition]") {
    auto pkg_path = write_temp_sv("lazyverilog_def_cpu_pkg_closed.sv", kCpuPkg);

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_def_top_closed.sv";
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kTopUsingCpuPkg);

    // F1 -- cursor on WIDTH in `cpu_pkg::WIDTH`
    auto loc = analyzer.definition_of(top_uri, 3, 16);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 1);

    // F3 -- cursor on byte_t in `cpu_pkg::byte_t`
    auto type_loc = analyzer.definition_of(top_uri, 5, 12);
    REQUIRE(type_loc.has_value());
    CHECK(type_loc->uri == uri_from_path(pkg_path));
    CHECK(type_loc->line == 3);

    // A qualified class must still resolve now that the generic bare-name
    // fallback no longer runs for qualified names.
    auto class_loc = analyzer.definition_of(top_uri, 6, 12);
    REQUIRE(class_loc.has_value());
    CHECK(class_loc->uri == uri_from_path(pkg_path));
    CHECK(class_loc->line == 4);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: qualified package member does not resolve to a local declaration",
          "[definition]") {
    auto pkg_path = write_temp_sv("lazyverilog_def_cpu_pkg_shadow.sv", kCpuPkg);

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_def_top_shadow.sv";
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, kTopUsingCpuPkg);

    // D1, qualified half: `import cpu_pkg::DEPTH;` names the package's DEPTH,
    // even though module top declares its own `localparam DEPTH = 1` first.
    auto qualified = analyzer.definition_of(top_uri, 2, 17);
    REQUIRE(qualified.has_value());
    CHECK(qualified->uri == uri_from_path(pkg_path));
    CHECK(qualified->line == 2);

    // D1, unqualified half: a bare DEPTH use still resolves to the local
    // declaration in the current file.
    auto unqualified = analyzer.definition_of(top_uri, 4, 7);
    REQUIRE(unqualified.has_value());
    CHECK(unqualified->uri == top_uri);
    CHECK(unqualified->line == 1);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: qualified package parameter resolves when package is an open buffer",
          "[definition]") {
    // "Open buffer" in this codebase means a project file that is *also* open in
    // the editor, i.e. ExtraFileInfo::state is non-null (analyzer.hpp:48-51).
    // That exercises the live-index branch rather than the closed-shard branch.
    auto pkg_path = write_temp_sv("lazyverilog_def_cpu_pkg_open.sv", kCpuPkg);
    const std::string pkg_uri = uri_from_path(pkg_path);

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_def_top_open.sv";
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(pkg_uri, kCpuPkg);
    analyzer.open(top_uri, kTopUsingCpuPkg);

    auto loc = analyzer.definition_of(top_uri, 3, 16);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == pkg_uri);
    CHECK(loc->line == 1);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: qualified package parameter resolves within a single file",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_def_same_file_pkg.sv";
    analyzer.open(uri, kCpuPkg + "\n" + kTopUsingCpuPkg);

    // `cpu_pkg::WIDTH` on the `logic [cpu_pkg::WIDTH-1:0]` line.
    auto loc = analyzer.definition_of(uri, 11, 16);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 1);
}

TEST_CASE("definition: unqualified name does not leak into another module's parameters",
          "[definition]") {
    // D1's original repro: module top has no DEPTH and no import, so DEPTH is
    // unresolvable.  It must not silently resolve into an unrelated module's
    // header parameter in a closed project file.
    auto other_path = write_temp_sv("lazyverilog_def_other_module.sv",
                                    "module other_mod #(\n"
                                    "    parameter int DEPTH = 16\n"
                                    ")();\n"
                                    "endmodule\n");

    Analyzer analyzer;
    const std::string top_uri = "file:///tmp/lazyverilog_def_leak_top.sv";
    analyzer.set_extra_files({other_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri,
                  "module top;\n"
                  "logic [DEPTH-1:0] addr;\n"
                  "endmodule\n");

    auto loc = analyzer.definition_of(top_uri, 1, 7);
    CHECK_FALSE(loc.has_value());

    std::filesystem::remove(other_path);
}

// ── Performance guard ────────────────────────────────────────────────────────

// Qualified-name resolution must stay keyed.  The obvious implementation --
// scanning every ValueEntry across the current index and every project shard --
// is invisible in functional tests and only shows up at project scale, so this
// guards the shape of the lookup rather than any single feature.
//
// The probe is a member no package declares because that is the worst case: it
// is looked up in every shard before nothing is returned.  (An unqualified name
// still scans the values of every shard: find_generic_definition_from_index().)
namespace {

/// An open file naming a member its package does not declare, in a project of 40
/// closed packages of @p parameters parameters each.
struct UndeclaredMember {
    std::filesystem::path dir;
    std::string uri = "file:///tmp/lazyverilog_undeclared_member_top.sv";
    Analyzer analyzer;

    explicit UndeclaredMember(int parameters)
        : dir(std::filesystem::temp_directory_path() /
              ("lazyverilog_undeclared_member_" + std::to_string(parameters))) {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::vector<std::string> paths;
        for (int p = 0; p < 40; ++p) {
            std::string text = "package perf_pkg_" + std::to_string(p) + ";\n";
            for (int v = 0; v < parameters; ++v)
                text += "    parameter int P_" + std::to_string(p) + "_" + std::to_string(v) +
                        " = " + std::to_string(v) + ";\n";
            const auto path = dir / ("perf_pkg_" + std::to_string(p) + ".sv");
            std::ofstream(path) << text << "endpackage\n";
            paths.push_back(path.string());
        }
        analyzer.set_extra_files(paths);
        analyzer.wait_for_background_index_idle();
        analyzer.open(uri, "module perf_top;\n"
                           "logic [perf_pkg_0::NOT_DECLARED-1:0] addr;\n"
                           "endmodule\n");
    }
    ~UndeclaredMember() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    /// Twenty go-to-definitions on it.
    double lookup_cost() {
        return scaling::cost([&] {
            for (int i = 0; i < 20; ++i)
                CHECK_FALSE(analyzer.definition_of(uri, 1, 20).has_value());
        });
    }
};

} // namespace

TEST_CASE("definition: a package member nothing declares is looked up by its key",
          "[definition][scaling]") {
    // Each closed file costs a keyed lookup, so both projects have as many.
    UndeclaredMember small(20);
    UndeclaredMember large(640); // 32x the values
    scaling::check(
        "definition of an undeclared member", 3.0, 1, [&] { return small.lookup_cost(); },
        [&] { return large.lookup_cost(); });
}

TEST_CASE("definition: class member access walks the extends chain across files",
          "[definition]") {
    Analyzer analyzer;
    const auto base_path = write_temp_sv("lazyverilog_definition_pkt_base.sv",
                                         "class pkt_base;\n"
                                         "    int depth;\n"
                                         "\n"
                                         "    function void apply();\n"
                                         "    endfunction\n"
                                         "endclass\n");
    const std::string top_uri = "file:///tmp/lazyverilog_definition_pkt_child.sv";
    analyzer.set_extra_files({base_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(top_uri, "class pkt_child extends pkt_base;\n"
                           "endclass\n"
                           "\n"
                           "module top;\n"
                           "    pkt_child child;\n"
                           "    initial begin\n"
                           "        child.depth = 1;\n"
                           "        child.apply();\n"
                           "    end\n"
                           "endmodule\n");

    auto field = analyzer.definition_of(top_uri, 6, 15);
    REQUIRE(field.has_value());
    CHECK(field->uri == uri_from_path(base_path));
    CHECK(field->line == 1);
    CHECK(field->col == 8);

    auto method = analyzer.definition_of(top_uri, 7, 15);
    REQUIRE(method.has_value());
    CHECK(method->uri == uri_from_path(base_path));
    CHECK(method->line == 3);

    std::filesystem::remove(base_path);
}

TEST_CASE("definition: unqualified inherited member inside a class body resolves to the base",
          "[definition]") {
    Analyzer analyzer;
    const auto base_path = write_temp_sv("lazyverilog_definition_inherited_base.sv",
                                         "class pkt_base;\n"
                                         "    int depth;\n"
                                         "endclass\n");
    const std::string child_uri = "file:///tmp/lazyverilog_definition_inherited_child.sv";
    analyzer.set_extra_files({base_path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(child_uri, "class pkt_child extends pkt_base;\n"
                             "    function void bump();\n"
                             "        depth = depth + 1;\n"
                             "    endfunction\n"
                             "endclass\n");

    auto loc = analyzer.definition_of(child_uri, 2, 8);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(base_path));
    CHECK(loc->line == 1);
    CHECK(loc->col == 8);

    // A method local of the same name still shadows the inherited member.
    analyzer.open(child_uri, "class pkt_child extends pkt_base;\n"
                             "    function void bump();\n"
                             "        int depth;\n"
                             "        depth = 1;\n"
                             "    endfunction\n"
                             "endclass\n");
    auto shadowed = analyzer.definition_of(child_uri, 3, 8);
    REQUIRE(shadowed.has_value());
    CHECK(shadowed->uri == child_uri);
    CHECK(shadowed->line == 2);

    std::filesystem::remove(base_path);
}

TEST_CASE("definition: imported package subroutine resolves while the package file is open",
          "[definition]") {
    Analyzer analyzer;
    const auto pkg_path = write_temp_sv("lazyverilog_definition_open_pkg.sv",
                                        "package common_pkg;\n"
                                        "typedef int my_int_t;\n"
                                        "\n"
                                        "function void foo();\n"
                                        "endfunction\n"
                                        "endpackage\n");
    const std::string pkg_uri = uri_from_path(pkg_path);
    const std::string top_uri = "file:///tmp/lazyverilog_definition_open_pkg_top.sv";
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    // The package buffer being open routes the lookup through the dynamic
    // open-file shard instead of the disk-backed one; both must report the
    // declaration position.
    analyzer.open(pkg_uri, "package common_pkg;\n"
                           "typedef int my_int_t;\n"
                           "\n"
                           "function void foo();\n"
                           "endfunction\n"
                           "endpackage\n");
    analyzer.open(top_uri, "module top;\n"
                           "import common_pkg::*;\n"
                           "    initial begin\n"
                           "        foo();\n"
                           "    end\n"
                           "endmodule\n");

    auto loc = analyzer.definition_of(top_uri, 3, 9);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == pkg_uri);
    CHECK(loc->line == 3);
    CHECK(loc->col == 14);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("identifiers inside macro arguments resolve instead of the macro", "[definition][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_macro_arg.sv";
    analyzer.open(uri, "`define INFO(ID, MSG) $display(ID, MSG)\n"
                       "class item_t;\n"
                       "    bit [7:0] addr;\n"
                       "endclass\n"
                       "class drv;\n"
                       "    task run();\n"
                       "        item_t item;\n"
                       "        `INFO(\"DRV\", $sformatf(\"a=%0h\", item.addr))\n"
                       "    endtask\n"
                       "endclass\n");

    // Macro arguments are text the user typed at the call site, so a name there
    // resolves like any other; only the rest of the invocation is the macro.
    const std::string call = "        `INFO(\"DRV\", $sformatf(\"a=%0h\", item.addr))";

    auto object = analyzer.definition_of(uri, 7, (int)call.find("item.addr"));
    REQUIRE(object.has_value());
    CHECK(object->uri == uri);
    CHECK(object->line == 6);
    CHECK(object->col == 15);

    auto member = analyzer.definition_of(uri, 7, (int)call.find("item.addr") + 5);
    REQUIRE(member.has_value());
    CHECK(member->uri == uri);
    CHECK(member->line == 2);
    CHECK(member->col == 14);

    // The macro name itself still goes to the `define.
    auto macro = analyzer.definition_of(uri, 7, (int)call.find("`INFO") + 1);
    REQUIRE(macro.has_value());
    CHECK(macro->line == 0);
    CHECK(macro->col == 8);
}

TEST_CASE("definition: a macro argument expanded into several contexts resolves to its "
          "own declaration",
          "[definition][macro]") {
    // `uvm_field_object(cfg, ...) expands ARG into many positions, including as
    // the suffix of a member access (`uvm_copy_object(ARG, local_rhs__.ARG,...)).
    // Every one of those expanded tokens maps back to the same original range,
    // so all of them "contain" the cursor and the resolver must pick the one
    // used in its own right rather than whichever it happens to reach first.
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_macro_arg_multi.sv";
    analyzer.open(uri, "`define COPY_FIELD(ARG) \\\n"
                       "    function void do_copy(peer_t rhs); \\\n"
                       "        ARG = rhs.ARG; \\\n"
                       "    endfunction\n"
                       "class peer_t;\n"
                       "    int unrelated_field;\n"
                       "endclass\n"
                       "class holder;\n"
                       "    int cfg;\n"
                       "    `COPY_FIELD(cfg)\n"
                       "endclass\n");

    const std::string call = "    `COPY_FIELD(cfg)";
    auto arg = analyzer.definition_of(uri, 9, (int)call.find("(cfg") + 1);
    REQUIRE(arg.has_value());
    CHECK(arg->uri == uri);
    CHECK(arg->line == 8); // holder's own `int cfg;`, not peer_t's
}

// ── Member access whose receiver type lives in another file ──────────────────

static const std::string kPackageClassDefinitionFixture = R"(package tb_pkg;
    class phase_obj;
        extern virtual function void raise_objection();
    endclass

    class driver_base;
        phase_obj port_handle;
    endclass
endpackage
)";

TEST_CASE("definition: method called through a package-class argument resolves",
          "[definition][class]") {
    Analyzer analyzer;
    const auto pkg_path = write_temp_sv("lazyverilog_definition_pkg_class_arg.sv",
                                        kPackageClassDefinitionFixture);
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_definition_pkg_arg.sv";
    analyzer.open(uri, "import tb_pkg::*;\n"
                       "class my_drv;\n"
                       "    task run(phase_obj arg_phase);\n"
                       "        arg_phase.raise_objection();\n"
                       "    endtask\n"
                       "endclass\n");

    // Line 3, on `raise_objection`.
    auto loc = analyzer.definition_of(uri, 3, 20);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 2);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: method called through an inherited handle resolves",
          "[definition][class]") {
    Analyzer analyzer;
    const auto pkg_path = write_temp_sv("lazyverilog_definition_pkg_class_field.sv",
                                        kPackageClassDefinitionFixture);
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_definition_pkg_field.sv";
    // `port_handle` is declared by driver_base in the package file, so both the
    // receiver's type and the method live outside the open buffer.
    analyzer.open(uri, "import tb_pkg::*;\n"
                       "class my_drv extends driver_base;\n"
                       "    task run();\n"
                       "        port_handle.raise_objection();\n"
                       "    endtask\n"
                       "endclass\n");

    auto loc = analyzer.definition_of(uri, 3, 22);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 2);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: package parameter resolves through a wildcard import",
          "[definition][package]") {
    Analyzer analyzer;
    // Shaped like UVM's `uvm_object_globals.svh`: a typedef'd parameter type,
    // a parameter defined in terms of another parameter, and an enum next to
    // them, all inside a package body pulled in through an include.
    const auto inc_path = write_temp_sv("lazyverilog_definition_pkg_param_inc.svh",
                                        "typedef bit [7:0] flag_t;\n"
                                        "parameter int P_INT = 3;\n"
                                        "parameter flag_t P_TYPED = 8'h1;\n"
                                        "parameter flag_t P_DERIVED = P_TYPED;\n"
                                        "typedef enum int { MODE_ONE = 1 } mode_e;\n");
    const auto pkg_path = write_temp_sv("lazyverilog_definition_pkg_param.sv",
                                        "package flag_pkg;\n"
                                        "`include \"lazyverilog_definition_pkg_param_inc.svh\"\n"
                                        "endpackage\n");
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_definition_pkg_param_use.sv";
    analyzer.open(uri, "import flag_pkg::*;\n"
                       "module top;\n"
                       "    int a = P_INT;\n"
                       "    int b = P_TYPED;\n"
                       "    int c = P_DERIVED;\n"
                       "    int d = MODE_ONE;\n"
                       "endmodule\n");

    auto param_loc = analyzer.definition_of(uri, 2, 13);
    REQUIRE(param_loc.has_value());
    CHECK(param_loc->uri == uri_from_path(inc_path));
    CHECK(param_loc->line == 1);

    // The parameter's type and its initializer must not change the answer, and
    // the enum member next to them keeps working.
    CHECK(analyzer.definition_of(uri, 3, 13).has_value());
    CHECK(analyzer.definition_of(uri, 4, 13).has_value());
    CHECK(analyzer.definition_of(uri, 5, 13).has_value());

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(inc_path);
}

TEST_CASE("definition: macro-generated typedef resolves to its declaration",
          "[definition][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_definition_macro_typedef.sv";
    analyzer.open(uri, "`define UTILS(T) typedef registry #(T) type_id;\n"
                       "class registry #(type T = int);\n"
                       "endclass\n"
                       "class my_item;\n"
                       "    `UTILS(my_item)\n"
                       "endclass\n"
                       "module top;\n"
                       "    initial my_item::type_id::create();\n"
                       "endmodule\n");

    auto loc = analyzer.definition_of(uri, 7, 22);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    // `type_id` here is a literal in the macro *body*, not a substituted
    // argument -- must not be confused with the isMacroArgLoc-only case.
    CHECK(loc->line == 0);
    CHECK(loc->col == 39);
}

TEST_CASE("definition: class-scoped typedef resolves from a closed package file",
          "[definition]") {
    const auto pkg_path = write_temp_sv("lazyverilog_definition_closed_type_id.sv",
                                        "package type_pkg;\n"
                                        "    class registry #(type T = int);\n"
                                        "        static function T create();\n"
                                        "        endfunction\n"
                                        "    endclass\n"
                                        "    class my_item;\n"
                                        "        typedef registry #(my_item) type_id;\n"
                                        "    endclass\n"
                                        "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    // The package file stays closed, so the class body is reachable only
    // through its SyntaxIndex shard.
    const std::string uri = "file:///tmp/lazyverilog_definition_closed_type_id_use.sv";
    analyzer.open(uri, "import type_pkg::*;\n"
                       "module top;\n"
                       "    initial my_item::type_id::create();\n"
                       "endmodule\n");

    auto loc = analyzer.definition_of(uri, 2, 22);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 6);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: static method called directly on a parameterized closed-file "
          "class resolves without a type_id hop",
          "[definition]") {
    // `ClassName #(params)::method()` parses its qualifier as ClassNameSyntax,
    // not the plain IdentifierNameSyntax a `pkg::name`/`my_item::type_id`
    // qualifier parses as.  The scoped-name handler only recognized the latter,
    // so a parameterized qualifier fell through to an unscoped bare-name
    // lookup that had no way to find a member scoped to a different class --
    // e.g. `uvm_config_db #(int)::get(...)`.
    const auto pkg_path = write_temp_sv("lazyverilog_definition_param_class_static.sv",
                                        "package registry_pkg;\n"
                                        "    class registry #(type T = int);\n"
                                        "        static function T get();\n"
                                        "        endfunction\n"
                                        "    endclass\n"
                                        "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_definition_param_class_static_use.sv";
    analyzer.open(uri, "import registry_pkg::*;\n"
                       "module top;\n"
                       "    initial registry #(int)::get();\n"
                       "endmodule\n");

    auto loc = analyzer.definition_of(uri, 2, 30);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 2);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: field on a receiver with a parameterized declared type",
          "[definition]") {
    // `Container #(byte)` used to resolve the receiver's class name to `byte`
    // (the trailing parameter) instead of `Container`, since the type-name
    // heuristic grabbed the last identifier-like run in the type text.
    const auto pkg_path = write_temp_sv("lazyverilog_definition_param_field.sv",
                                        "package pkg;\n"
                                        "    class Container #(type REQ = int, RSP = REQ);\n"
                                        "        int seq_item_export;\n"
                                        "    endclass\n"
                                        "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/lazyverilog_definition_param_field_use.sv";
    analyzer.open(uri, "import pkg::*;\n"
                       "module top;\n"
                       "    Container #(byte) sequencer;\n"
                       "    initial sequencer.seq_item_export = 1;\n"
                       "endmodule\n");

    auto loc = analyzer.definition_of(uri, 3, 24);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 2);

    std::filesystem::remove(pkg_path);
}

TEST_CASE("definition: class method declared entirely inside a macro body resolves "
          "from a closed package file",
          "[definition][macro]") {
    // Mirrors UVM's `UVM_SEQ_ITEM_PULL_IMP, which expands to a whole
    // `task get_next_item(...); ... endtask` member -- the method name is a
    // macro-body literal, not a substituted argument.  Closed-file indexing
    // used to compute the entry's location from the raw (unresolved)
    // macro-expansion buffer location, which has no real line numbers, so the
    // entry landed at line 0 and find_class_member_definition's `line <= 0`
    // guard silently dropped it.
    const std::string macro_line =
        "    `define GEN_ITEM_METHOD(IMP) task get_next_item(); IMP.get_next_item(); "
        "endtask\n";
    const auto pkg_path = write_temp_sv("lazyverilog_definition_macro_method.sv",
                                        "package pkg;\n" + macro_line +
                                        "    class base;\n"
                                        "        `GEN_ITEM_METHOD(imp)\n"
                                        "    endclass\n"
                                        "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string use_line = "    initial b.get_next_item();\n";
    const std::string uri = "file:///tmp/lazyverilog_definition_macro_method_use.sv";
    analyzer.open(uri, "import pkg::*;\n"
                       "module top;\n"
                       "    base b;\n" +
                           use_line + "endmodule\n");

    auto loc = analyzer.definition_of(uri, 3, (int)use_line.find("get_next_item"));
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(pkg_path));
    CHECK(loc->line == 1);
    CHECK(loc->col == (int)macro_line.find("get_next_item"));

    std::filesystem::remove(pkg_path);
}

// `T::type_id::create(...)` is the most-typed line in a UVM testbench, and the
// class it is written on always has a `create` of its own -- `uvm_object::create`,
// generated by the same factory macro that declares `type_id`.  The scoped-name
// handler only understood a single `::` hop, so the nested qualifier was dropped
// and `create` resolved against the enclosing class instead of the registry the
// alias names.
static const std::string kScopedTypedefSource = R"(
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

module m;
    initial begin
        thing::type_id::create("x", 0);
    end
endmodule
)";

// Line/column of the `create` in `thing::type_id::create`.
static std::pair<int, int> scoped_typedef_call_position() {
    const auto offset = kScopedTypedefSource.find("thing::type_id::create");
    REQUIRE(offset != std::string::npos);
    int line = 0;
    int col = 0;
    for (size_t i = 0; i < offset; ++i) {
        if (kScopedTypedefSource[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }
    return {line, col + (int)std::string("thing::type_id::").size()};
}

TEST_CASE("definition: T::type_id::create resolves through the alias, not the caller's class",
          "[definition][scoped]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_scoped_typedef.sv";
    analyzer.open(uri, kScopedTypedefSource);

    const auto [line, col] = scoped_typedef_call_position();
    auto loc = analyzer.definition_of(uri, line, col);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri);
    CHECK(loc->line == 2); // registry_base::create, not thing::create
}

TEST_CASE("hover: T::type_id::create describes the alias target's method",
          "[definition][scoped]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_scoped_typedef_hover.sv";
    analyzer.open(uri, kScopedTypedefSource);

    const auto [line, col] = scoped_typedef_call_position();
    auto info = analyzer.symbol_at(uri, line, col);
    REQUIRE(info.has_value());
    CHECK(info->name == "create");
    // `registry_base create(string name, int parent)`, not `thing create(string name = "")`.
    CHECK(info->doc.find("function registry_base create") != std::string::npos);
    CHECK(info->doc.find("int parent") != std::string::npos);
}

TEST_CASE("definition: loop variable resolves to its own for-loop declaration",
          "[definition][scope]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_for_loop_scope.sv";
    analyzer.open(uri,
                  "module m;\n"
                  "always_comb begin\n"
                  "    for (int i = 0; i < 10; i++) begin\n"
                  "        o_data[i] = 1;\n"
                  "    end\n"
                  "\n"
                  "    for (int i = 0; i < 10; i++) begin\n"
                  "        address[i] = 1;\n"
                  "    end\n"
                  "end\n"
                  "endmodule\n");

    auto first = analyzer.definition_of(uri, 3, 15);
    REQUIRE(first.has_value());
    CHECK(first->line == 2);
    CHECK(first->col == 13);

    auto second = analyzer.definition_of(uri, 7, 16);
    REQUIRE(second.has_value());
    CHECK(second->line == 6);
    CHECK(second->col == 13);
}

TEST_CASE("definition: block-local declaration does not shadow a later sibling block",
          "[definition][scope]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_block_scope.sv";
    analyzer.open(uri,
                  "module m;\n"
                  "always_comb begin\n"
                  "    begin\n"
                  "        int tmp;\n"
                  "        tmp = 1;\n"
                  "    end\n"
                  "    begin\n"
                  "        int tmp;\n"
                  "        tmp = 2;\n"
                  "    end\n"
                  "end\n"
                  "endmodule\n");

    auto loc = analyzer.definition_of(uri, 8, 8);
    REQUIRE(loc.has_value());
    CHECK(loc->line == 7);
}


TEST_CASE("definition: `include path resolves to the included file", "[definition][include]") {
    Analyzer analyzer;
    const auto inc_path = write_temp_sv("lazyverilog_definition_include_target.svh",
                                        "parameter int INCLUDED_PARAMETER = 7;\n");
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_definition_include_top.sv");
    analyzer.open(top_uri, "`include \"lazyverilog_definition_include_target.svh\"\n"
                           "module top;\n"
                           "  localparam int X = INCLUDED_PARAMETER;\n"
                           "endmodule\n");

    // Cursor inside the quoted path.  The path is a string literal, so this
    // resolves through the preprocessor's include relation rather than through
    // an identifier lookup.
    auto loc = analyzer.definition_of(top_uri, 0, 14);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(inc_path));
    CHECK(loc->line == 0);
    CHECK(loc->col == 0);

    std::filesystem::remove(inc_path);
}

TEST_CASE("definition: `include of a missing file stays unresolved", "[definition][include]") {
    Analyzer analyzer;
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_definition_include_missing.sv");
    analyzer.open(top_uri, "`include \"lazyverilog_definition_no_such_header.svh\"\n"
                           "module top;\n"
                           "endmodule\n");

    CHECK_FALSE(analyzer.definition_of(top_uri, 0, 14).has_value());
}

TEST_CASE("definition: `include resolution reports the directly included file",
          "[definition][include]") {
    Analyzer analyzer;
    const auto inner_path = write_temp_sv("lazyverilog_definition_include_inner.svh",
                                          "parameter int INNER_PARAMETER = 2;\n");
    const auto outer_path =
        write_temp_sv("lazyverilog_definition_include_outer.svh",
                      "`include \"lazyverilog_definition_include_inner.svh\"\n"
                      "parameter int OUTER_PARAMETER = 1;\n");
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_definition_include_nested_top.sv");
    analyzer.open(top_uri, "`include \"lazyverilog_definition_include_outer.svh\"\n"
                           "module top;\n"
                           "  localparam int X = INNER_PARAMETER;\n"
                           "endmodule\n");

    // The nested header is in the same SourceManager, but its directive lives in
    // the outer header -- not on this line -- so it must not win here.
    auto loc = analyzer.definition_of(top_uri, 0, 14);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(outer_path));

    std::filesystem::remove(outer_path);
    std::filesystem::remove(inner_path);
}

TEST_CASE("definition: a line without an `include is unaffected", "[definition][include]") {
    Analyzer analyzer;
    const auto inc_path = write_temp_sv("lazyverilog_definition_include_unaffected.svh",
                                        "parameter int INCLUDED_PARAMETER = 7;\n");
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_definition_include_unaffected_top.sv");
    analyzer.open(top_uri, "`include \"lazyverilog_definition_include_unaffected.svh\"\n"
                           "module top;\n"
                           "  localparam int X = 1;\n"
                           "  logic unresolved_name;\n"
                           "endmodule\n");

    // An unresolvable position on an ordinary line must not fall back to the
    // file's include target.
    auto loc = analyzer.definition_of(top_uri, 2, 19);
    CHECK((!loc.has_value() || loc->uri != uri_from_path(inc_path)));

    std::filesystem::remove(inc_path);
}

TEST_CASE("hover: `include path reports the included file", "[definition][include]") {
    Analyzer analyzer;
    const auto inc_path = write_temp_sv("lazyverilog_hover_include_target.svh",
                                        "parameter int INCLUDED_PARAMETER = 7;\n");
    const std::string top_uri = uri_from_path(std::filesystem::temp_directory_path() /
                                              "lazyverilog_hover_include_top.sv");
    analyzer.open(top_uri, "`include \"lazyverilog_hover_include_target.svh\"\n"
                           "module top;\n"
                           "endmodule\n");

    auto info = analyzer.symbol_at(top_uri, 0, 14);
    REQUIRE(info.has_value());
    CHECK(info->kind == "include");
    CHECK(info->name == "lazyverilog_hover_include_target.svh");

    std::filesystem::remove(inc_path);
}

// The open-buffer index skipped `extern` method prototypes that the closed-file
// shard builder already indexed, so a class written in the extern style lost every
// method the moment its file was opened: `obj.bump()` resolved while the file
// was closed and stopped resolving once it was open.
TEST_CASE("definition: a call to an extern-declared method in an open buffer", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_extern_method.sv";
    analyzer.open(uri, R"(package p;
  class base_c;
    extern function void bump(int amount);
  endclass
  function void base_c::bump(int amount);
  endfunction
endpackage

module top;
  initial begin
    p::base_c obj = new();
    obj.bump(3);
  end
endmodule
)");

    auto loc = analyzer.definition_of(uri, 11, 9);
    REQUIRE(loc.has_value());
    CHECK(loc->line == 2); // the extern prototype
}

// A declaration inside a generate block is a different signal from the
// module-level one that shares its name.  The index recorded generate-block
// declarations nowhere, so every use inside the block resolved to the outer
// declaration.
TEST_CASE("definition: a generate-block declaration shadows the module-level one",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_generate_shadow.sv";
    const std::string text = R"(module top;
  logic [7:0] dout;

  genvar i;
  generate
    for (i = 0; i < 2; i++) begin : g_lanes
      logic [7:0] dout;
      assign dout = 8'h1;
    end
  endgenerate
endmodule
)";
    analyzer.open(uri, text);

    // `dout` on the assign inside the generate block (line 7, 0-based).
    auto inner = analyzer.definition_of(uri, 7, 13);
    REQUIRE(inner.has_value());
    CHECK(inner->line == 6);

    // The module-level declaration still answers for itself.
    auto outer = analyzer.definition_of(uri, 1, 14);
    REQUIRE(outer.has_value());
    CHECK(outer->line == 1);
}

// Navigating a testbench by hierarchy (`tb.u_dut.sig`) resolved nothing: the
// index knows instances and each module's signals, but nothing walked the path.

// Navigating a testbench by hierarchy (`tb.u_dut.sig`) resolved nothing: the
// index knows instances and each module's signals, but nothing walked the path.
TEST_CASE("definition: hierarchical reference resolves through instance paths",
          "[definition]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-definition-hier";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto sub = dir / "hier_sub.sv";
    const auto dut = dir / "hier_dut.sv";
    {
        std::ofstream out(sub);
        out << "module hier_sub (input logic clk);\n"
               "  logic [7:0] stage;\n"
               "endmodule\n";
    }
    {
        std::ofstream out(dut);
        out << "module hier_dut (input logic clk);\n"
               "  logic [7:0] din;\n"
               "  genvar i;\n"
               "  generate\n"
               "    for (i = 0; i < 2; i++) begin : g_lanes\n"
               "      hier_sub u_sub (.clk(clk));\n"
               "    end\n"
               "  endgenerate\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({sub.string(), dut.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = uri_from_path(dir / "hier_tb.sv");
    const std::string text =
        "module hier_tb;\n"
        "  logic clk;\n"
        "  hier_dut u_dut (.clk(clk));\n"
        "  initial begin\n"
        "    force hier_tb.u_dut.din = 8'h5a;\n"
        "    $display(\"%0h\", hier_tb.u_dut.g_lanes[0].u_sub.stage);\n"
        "    $display(\"%0h\", u_dut.nosuch_signal);\n"
        "  end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    SECTION("plain instance path") {
        const auto col = (int)text.find("u_dut.din") + 6;
        const auto line_start = text.rfind('\n', text.find("u_dut.din")) + 1;
        auto loc = analyzer.definition_of(uri, 4, (int)(text.find("u_dut.din") + 6 - line_start));
        (void)col;
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri_from_path(dut));
        CHECK(loc->line == 1);
    }

    SECTION("through a named generate block") {
        const auto needle = text.find("u_sub.stage");
        const auto line_start = text.rfind('\n', needle) + 1;
        auto loc = analyzer.definition_of(uri, 5, (int)(needle + 6 - line_start));
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri_from_path(sub));
        CHECK(loc->line == 1);
    }

    SECTION("unresolvable path answers nothing") {
        const auto needle = text.find("nosuch_signal");
        const auto line_start = text.rfind('\n', needle) + 1;
        auto loc = analyzer.definition_of(uri, 6, (int)(needle - line_start));
        CHECK_FALSE(loc.has_value());
    }

    std::filesystem::remove_all(dir);
}

// The open-buffer index skipped `extern` method prototypes that the closed-file
// shard builder already indexed, so a class written in the extern style lost every
// method the moment its file was opened: `obj.bump()` resolved while the file
// was closed and stopped resolving once it was open.

// `parameter type foo_t = ...` parses as TypeParameterDeclarationSyntax, a
// sibling of ParameterDeclarationSyntax, so every `as_if<ParameterDeclaration>`
// site used to skip it and the whole declaration never reached the index.  It
// then had no definition, no hover and no references — not even with the cursor
// on the declaration itself.  cva6 parameterizes its entire core this way.
TEST_CASE("definition: type parameter resolves from its use and its declaration",
          "[definition][parameter]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_type_parameter.sv";
    const std::string text = "module type_param #(\n"
                             "    parameter type data_t = logic [7:0]\n"
                             ") (\n"
                             "    input  data_t d_i,\n"
                             "    output data_t d_o\n"
                             ");\n"
                             "  assign d_o = d_i;\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    SECTION("from the port that uses it") {
        auto loc = analyzer.definition_of(uri, 3, 11);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 1);
        CHECK(loc->col == 19);
    }

    SECTION("from the declaration itself") {
        auto loc = analyzer.definition_of(uri, 1, 19);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 1);
        CHECK(loc->col == 19);
    }

    SECTION("references cover the declaration and both uses") {
        const auto refs = analyzer.find_references(uri, 1, 19, true);
        CHECK(refs.size() == 3);
    }
}

// A receiver was resolved from a single identifier, so the second dot of
// `a.b.c` had nothing to look up: `b` is a field of `a`'s type, not something
// the enclosing module declares.  cva6 writes `csr_addr.csr_decode.priv_lvl`.
TEST_CASE("definition: member access resolves through a multi-level receiver",
          "[definition][member]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_member_chain.sv";
    analyzer.open(uri, "package p;\n"
                       "    typedef struct packed {\n"
                       "        logic [1:0] rw;\n"
                       "        logic       priv_lvl;\n"
                       "    } addr_t;\n"
                       "    typedef struct packed {\n"
                       "        addr_t decode;\n"
                       "    } csr_t;\n"
                       "endpackage\n"
                       "module top;\n"
                       "    p::csr_t csr_addr;\n"
                       "    logic hit;\n"
                       "    assign hit = csr_addr.decode.priv_lvl;\n"
                       "endmodule\n");

    SECTION("first hop still resolves") {
        auto loc = analyzer.definition_of(uri, 12, 26);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 6);
        CHECK(loc->col == 15);
    }

    SECTION("second hop resolves through the intermediate field's type") {
        auto loc = analyzer.definition_of(uri, 12, 33);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 3);
        CHECK(loc->col == 20);
    }
}

// An interface port had no recorded type at all, so neither the modport name nor
// any signal reached through the port could be resolved.  Both facts were already
// in the index (interface_names, ModuleEntry::modports, the interface's ports) —
// only the lookup was missing.
TEST_CASE("definition: interface port members and modport names resolve", "[definition][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_interface_port.sv";
    analyzer.open(uri, "interface simple_bus;\n"
                       "    logic aw_valid;\n"
                       "    logic b_valid;\n"
                       "    modport Slave (input aw_valid, output b_valid);\n"
                       "endinterface\n"
                       "module dev (\n"
                       "    simple_bus.Slave bus\n"
                       ");\n"
                       "    assign bus.b_valid = bus.aw_valid;\n"
                       "endmodule\n");

    SECTION("modport name in the port header") {
        auto loc = analyzer.definition_of(uri, 6, 16);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 3);
        CHECK(loc->col == 12);
    }

    SECTION("signal reached through the interface port") {
        auto loc = analyzer.definition_of(uri, 8, 30);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 1);
        CHECK(loc->col == 10);
    }

    SECTION("the port itself still resolves to its declaration") {
        auto loc = analyzer.definition_of(uri, 8, 12);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 6);
        CHECK(loc->col == 21);
    }
}

// `g_lane[0].acc` parses as a ScopedNameSyntax, not a member-access expression,
// so the receiver was lost and the cursor resolved as a bare identifier — to the
// module's own same-named signal, silently answering with a different object.
TEST_CASE("definition: an indexed generate path resolves inside the block",
          "[definition][hierarchy]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_indexed_generate.sv";
    analyzer.open(uri, "module gen_top;\n"
                       "  logic [31:0] acc;\n"
                       "  logic [31:0] o_sum;\n"
                       "  for (genvar gi = 0; gi < 4; gi++) begin : g_lane\n"
                       "    logic [31:0] acc;\n"
                       "    logic [31:0] lane_data;\n"
                       "  end\n"
                       "  assign o_sum = g_lane[0].acc + g_lane[1].lane_data;\n"
                       "  assign acc   = o_sum;\n"
                       "endmodule\n");

    SECTION("the shadowed name resolves to the block declaration") {
        auto loc = analyzer.definition_of(uri, 7, 27);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 4);
        CHECK(loc->col == 17);
    }

    SECTION("a name only the block declares resolves too") {
        auto loc = analyzer.definition_of(uri, 7, 43);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 5);
        CHECK(loc->col == 17);
    }

    SECTION("the module's own signal still resolves to itself") {
        auto loc = analyzer.definition_of(uri, 8, 9);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 1);
        CHECK(loc->col == 15);
    }
}

// `parameter type T_BEAT = pkg::outer_t` is indexed as a typedef with no fields
// of its own, so member lookup on a value declared with it found a type name
// that owns nothing and stopped.  The alias hop reaches the type the parameter
// stands for; a plain `typedef outer_t beat_t;` alias has the same shape.
TEST_CASE("definition: member access resolves through a type-parameter alias",
          "[definition][typeparam]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_type_parameter_alias.sv";
    analyzer.open(uri, "package beat_pkg;\n"
                       "    typedef struct packed {\n"
                       "        logic [7:0] tag;\n"
                       "        logic       vld;\n"
                       "    } inner_t;\n"
                       "    typedef struct packed {\n"
                       "        inner_t      inner;\n"
                       "        logic [31:0] payload;\n"
                       "    } outer_t;\n"
                       "endpackage\n"
                       "module lane #(\n"
                       "    parameter type T_BEAT = beat_pkg::outer_t\n"
                       ") (\n"
                       "    input  T_BEAT i_beat,\n"
                       "    output logic  o_hit\n"
                       ");\n"
                       "    typedef T_BEAT beat_alias_t;\n"
                       "    beat_alias_t r_beat;\n"
                       "    assign o_hit = i_beat.inner.vld & r_beat.payload[0];\n"
                       "endmodule\n");

    SECTION("first level through the type parameter") {
        auto loc = analyzer.definition_of(uri, 18, 26);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 6);
        CHECK(loc->col == 21);
    }

    SECTION("second level through the type parameter") {
        auto loc = analyzer.definition_of(uri, 18, 32);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 3);
        CHECK(loc->col == 20);
    }

    SECTION("through a typedef alias of the type parameter") {
        auto loc = analyzer.definition_of(uri, 18, 46);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 7);
        CHECK(loc->col == 21);
    }

    SECTION("the type parameter itself still resolves") {
        auto loc = analyzer.definition_of(uri, 13, 11);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 11);
        CHECK(loc->col == 19);
    }
}

// A virtual interface handle is spelled `virtual simple_bus #(...)`, so
// splitting the declared type on its first dot returned `virtual simple_bus #(`
// and every member lookup missed.  Completion already stripped those keywords;
// definition and hover now share that reduction.
TEST_CASE("definition: members resolve through a virtual interface handle",
          "[definition][interface]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_virtual_interface.sv";
    analyzer.open(uri, "interface simple_bus #(parameter int W_ADDR = 8) (input logic clk);\n"
                       "    logic req;\n"
                       "    task automatic drive(input logic [W_ADDR-1:0] a);\n"
                       "        req <= 1'b1;\n"
                       "    endtask\n"
                       "endinterface\n"
                       "module tb;\n"
                       "    class driver;\n"
                       "        virtual simple_bus #(.W_ADDR(8)) vif;\n"
                       "        virtual interface simple_bus plain_vif;\n"
                       "        task automatic run();\n"
                       "            vif.drive(8'h10);\n"
                       "            if (vif.req) $display(\"busy\");\n"
                       "            plain_vif.drive(8'h20);\n"
                       "        endtask\n"
                       "    endclass\n"
                       "endmodule\n");

    // The task lands on its declaration line; which token of that declaration
    // answers depends on whether the interface is reached from this file's own
    // index or from a project shard, so only the line is pinned here.
    SECTION("task called through a parameterised virtual interface") {
        auto loc = analyzer.definition_of(uri, 11, 16);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 2);
    }

    SECTION("signal read through a virtual interface") {
        auto loc = analyzer.definition_of(uri, 12, 20);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 1);
        CHECK(loc->col == 10);
    }

    SECTION("`virtual interface` spelling resolves too") {
        auto loc = analyzer.definition_of(uri, 13, 22);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 2);
    }
}

// A request holds one snapshot, but the hierarchical walk took the identifier
// from the latest document and the path from the snapshot.  An edit in between
// gave it a column past the end of the snapshot's line: a heap over-read that
// the nightly fuzzer found through rename.
TEST_CASE("definition: a hierarchical path is read from the request's own snapshot",
          "[definition][hierarchy]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-definition-hier-snapshot";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto dut = dir / "snap_dut.sv";
    {
        std::ofstream out(dut);
        out << "module snap_dut;\n"
               "  logic din;\n"
               "endmodule\n";
    }
    Analyzer analyzer;
    analyzer.set_extra_files({dut.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = uri_from_path(dir / "snap_tb.sv");
    analyzer.open(uri, "module snap_tb;\n"
                       "  snap_dut u_dut ();\n"
                       "  initial force u_dut.din = 1'b0;\n"
                       "endmodule\n");
    const auto before = analyzer.get_state(uri);
    REQUIRE(before);
    REQUIRE(before->tree);

    // Every line is now far longer, with a plain name at each column asked below.
    const std::string filler(120, ' ');
    analyzer.change(uri, "module snap_tb;\n" + filler + "logic plain;\n" +
                             "  logic other_name_long_enough_for_every_column;\n"
                             "endmodule\n");
    analyzer.wait_for_background_index_idle();
    REQUIRE(analyzer.get_state(uri)->tree);

    // On `din` in the snapshot; a different name in the latest document.
    const auto din_col = 22;
    const auto name = name_in_state(*before, uri, 2, din_col);
    REQUIRE(name.has_value());
    const auto declaration = analyzer.declaration_of(before, *name);
    REQUIRE(declaration.has_value());
    CHECK(declaration->uri == uri_from_path(dut));
    CHECK(declaration->line == 1);

    // Past the end of the snapshot's line, on `plain` in the latest document.
    CHECK_FALSE(name_in_state(*before, uri, 1, 122).has_value());

    std::filesystem::remove_all(dir);
}

// The walk back over `u_dut.` took the LSP column as a byte offset, so a
// multibyte character earlier on the line made it start inside the name and
// find no path at all.
TEST_CASE("definition: a hierarchical path after a multibyte character",
          "[definition][hierarchy]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-definition-hier-utf8";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto dut = dir / "utf8_dut.sv";
    {
        std::ofstream out(dut);
        out << "module utf8_dut;\n"
               "  logic din;\n"
               "endmodule\n";
    }
    Analyzer analyzer;
    analyzer.set_extra_files({dut.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = uri_from_path(dir / "utf8_tb.sv");
    // Each `é` is one UTF-16 unit and two bytes.
    analyzer.open(uri, "module utf8_tb;\n"
                       "  utf8_dut u_dut ();\n"
                       "  initial /* \xC3\xA9\xC3\xA9\xC3\xA9 */ force u_dut.din = 1'b0;\n"
                       "endmodule\n");

    // `din` starts at UTF-16 column 32 (byte 35).
    const auto loc = analyzer.definition_of(uri, 2, 33);
    REQUIRE(loc.has_value());
    CHECK(loc->uri == uri_from_path(dut));
    CHECK(loc->line == 1);

    std::filesystem::remove_all(dir);
}

// Hierarchical references resolved only the simplest shape.  The instance name
// itself matched no declarator, a generate-block label had no type so its
// members were unreachable, and an indexed generate segment broke the walk at
// the very first step.
TEST_CASE("definition: hierarchical paths through instances and generate blocks",
          "[definition][hierarchy]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_hier_generate";
    std::filesystem::create_directories(dir);
    const auto leaf = dir / "hier_leaf.sv";
    {
        std::ofstream out(leaf);
        out << "module hier_leaf (input logic d_i);\n"
               "  logic state_q;\n"
               "  assign state_q = d_i;\n"
               "endmodule\n";
    }
    const std::string top_text = "module hier_top;\n"
                                 "  logic probe;\n"
                                 "  for (genvar i = 0; i < 2; i++) begin : gen_lane\n"
                                 "    logic [7:0] lane_count;\n"
                                 "    hier_leaf u_leaf (.d_i(1'b0));\n"
                                 "  end\n"
                                 "  assign probe = gen_lane[0].u_leaf.state_q;\n"
                                 "  assign probe = gen_lane.lane_count[0];\n"
                                 "endmodule\n";
    const auto top = dir / "hier_top.sv";
    {
        std::ofstream out(top);
        out << top_text;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({leaf.string(), top.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(top);
    analyzer.open(uri, top_text);

    SECTION("instance name inside a hierarchical path") {
        auto loc = analyzer.definition_of(uri, 6, 29);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 4);
    }

    // `dut.g_lane[0].acc` from another module: the block is the last hop and
    // the leaf is one of its declarations, which carries the label in the index.
    SECTION("a generate-block signal reached through an instance from another file") {
        const auto tb = dir / "hier_tb.sv";
        const std::string tb_text = "module hier_tb;\n"
                                    "  logic [7:0] lane_count;\n"
                                    "  hier_top u_top ();\n"
                                    "  initial $display(\"%0h\", u_top.gen_lane[0].lane_count);\n"
                                    "endmodule\n";
        {
            std::ofstream out(tb);
            out << tb_text;
        }

        Analyzer tb_analyzer;
        tb_analyzer.set_extra_files({leaf.string(), top.string(), tb.string()});
        tb_analyzer.wait_for_background_index_idle();
        const auto tb_uri = uri_from_path(tb);
        tb_analyzer.open(tb_uri, tb_text);

        auto loc = tb_analyzer.definition_of(uri_from_path(tb), 3, 44);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 3); // the declaration inside gen_lane, not the tb copy
    }

    // Hover once had a lookup of its own, which did not run the
    // hierarchical walk, so a path go-to-definition answered had no hover at
    // all.  Checked here with the declaring file open, which is when hover has
    // a tree to describe the declaration from.
    SECTION("hover describes a signal reached through a generate path") {
        Analyzer hover_analyzer;
        hover_analyzer.set_extra_files({leaf.string(), top.string()});
        hover_analyzer.wait_for_background_index_idle();
        hover_analyzer.open(uri_from_path(top), top_text);

        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri_from_path(top);
        params.position = lsPosition(6, 38); // `state_q` in gen_lane[0].u_leaf.state_q

        auto hover = provide_hover(hover_analyzer, params);
        REQUIRE(hover.has_value());
        REQUIRE(hover->contents.second.has_value());
        CHECK(hover->contents.second->value.find("state_q") != std::string::npos);
    }

    // The declaring file is not open: hover has no tree to read the declaration
    // from and has to describe it from that file's index shard instead.
    SECTION("hover works when the declaring file is only a project file") {
        const auto tb = dir / "hier_tb_hover.sv";
        const std::string tb_text = "module hier_tb_hover;\n"
                                    "  logic probe;\n"
                                    "  hier_top u_top ();\n"
                                    "  assign probe = u_top.gen_lane[0].lane_count[0];\n"
                                    "endmodule\n";
        {
            std::ofstream out(tb);
            out << tb_text;
        }

        Analyzer hover_analyzer;
        hover_analyzer.set_extra_files({leaf.string(), top.string(), tb.string()});
        hover_analyzer.wait_for_background_index_idle();
        hover_analyzer.open(uri_from_path(tb), tb_text);

        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri_from_path(tb);
        params.position = lsPosition(3, 36); // `lane_count`

        auto hover = provide_hover(hover_analyzer, params);
        REQUIRE(hover.has_value());
        REQUIRE(hover->contents.second.has_value());
        CHECK(hover->contents.second->value.find("lane_count") != std::string::npos);
        // The shard carries no type for a generate-block declaration; hover
        // reads it back from the declaration's own line.
        CHECK(hover->contents.second->value.find("logic [7:0]") != std::string::npos);
    }

    SECTION("signal reached through an indexed generate segment") {
        auto loc = analyzer.definition_of(uri, 6, 36);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri_from_path(leaf));
        CHECK(loc->line == 1);
    }

    SECTION("declaration inside a named generate block") {
        auto loc = analyzer.definition_of(uri, 7, 27);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 3);
        CHECK(loc->col == 16);
    }

    std::filesystem::remove_all(dir);
}

// `new` is lexed as a keyword rather than an identifier, so `super.new(...)`
// never reached the member-access path.  `super` also has to resolve to the base
// class explicitly: a constructor is always redeclared by the derived class, so
// walking the hierarchy from the derived class stops at the wrong `new`.
TEST_CASE("definition: super.new resolves to the base class constructor",
          "[definition][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_super_new.sv";
    analyzer.open(uri, "package p;\n"
                       "    class base_txn;\n"
                       "        int payload;\n"
                       "        function new(int payload);\n"
                       "            this.payload = payload;\n"
                       "        endfunction\n"
                       "    endclass\n"
                       "    class byte_txn extends base_txn;\n"
                       "        function new(int payload);\n"
                       "            super.new(payload);\n"
                       "        endfunction\n"
                       "    endclass\n"
                       "endpackage\n");

    auto loc = analyzer.definition_of(uri, 9, 18);
    REQUIRE(loc.has_value());
    // The base constructor, not byte_txn's own `new` on line 8.
    CHECK(loc->line == 3);
    // On `new`, not on the `function` keyword eight columns to its left:
    // `        function new(int payload);`
    CHECK(loc->col == 17);
}

// An out-of-body method body (`function void d2::build`) is the class's scope,
// so `super.build` there means the base's `build`, not the first `build` the
// file happens to declare.  Both shapes are asserted: each base must win in its
// own derived class.
TEST_CASE("definition: super.m in an out-of-body method resolves in the base",
          "[definition][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_oob_super.sv";
    analyzer.open(uri, "class base_a;\n"                              // 0
                       "  virtual function void build(int a);\n"      // 1
                       "  endfunction\n"                              // 2
                       "endclass\n"                                   // 3
                       "class base_b;\n"                              // 4
                       "  int pfield;\n"                              // 5
                       "  virtual function void build(int a);\n"      // 6
                       "  endfunction\n"                              // 7
                       "endclass\n"                                   // 8
                       "class d1 extends base_a;\n"                   // 9
                       "  extern virtual function void build(int a);\n" // 10
                       "endclass\n"                                   // 11
                       "class d2 extends base_b;\n"                   // 12
                       "  extern virtual function void build(int a);\n" // 13
                       "endclass\n"                                   // 14
                       "function void d1::build(int a);\n"            // 15
                       "  super.build(a);\n"                          // 16
                       "endfunction\n"                                // 17
                       "function void d2::build(int a);\n"            // 18
                       "  super.build(a);\n"                          // 19
                       "endfunction\n");                              // 20

    auto in_d1 = analyzer.definition_of(uri, 16, 8);
    REQUIRE(in_d1.has_value());
    CHECK(in_d1->line == 1);
    auto in_d2 = analyzer.definition_of(uri, 19, 8);
    REQUIRE(in_d2.has_value());
    CHECK(in_d2->line == 6);
}

// `agent_t::type_id::create` -- the qualifier is a typedef declared in the
// enclosing class (every UVMF environment declares its agents this way), so the
// members belong to the class it names.
TEST_CASE("definition: a typedef'd class qualifier resolves through the alias",
          "[definition][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_typedef_qualifier.sv";
    analyzer.open(uri, "class agent_reg;\n"                           // 0
                       "  static function int create();\n"            // 1
                       "  endfunction\n"                              // 2
                       "endclass\n"                                   // 3
                       "class agent;\n"                               // 4
                       "  typedef agent_reg type_id;\n"               // 5
                       "endclass\n"                                   // 6
                       "class env;\n"                                 // 7
                       "  typedef agent agent_t;\n"                   // 8
                       "  function void build();\n"                   // 9
                       "    void'(agent_t::type_id::create());\n"     // 10
                       "  endfunction\n"                              // 11
                       "endclass\n");                                 // 12

    const std::string line10 = "    void'(agent_t::type_id::create());";
    auto type_id = analyzer.definition_of(uri, 10, (int)line10.find("type_id"));
    REQUIRE(type_id.has_value());
    CHECK(type_id->line == 5);
    auto create = analyzer.definition_of(uri, 10, (int)line10.find("create"));
    REQUIRE(create.has_value());
    CHECK(create->line == 1);
}

// `arr[0].field` reaches its member through an element select.  The receiver
// chain already treated the select as transparent, but the *type* text did not: the
// type name was the last word of `el_t [0:3]`, so member lookup searched for a type
// named `3`.  Arrays of
// structs are ordinary RTL, so every register bank and per-lane state array lost
// go-to-definition on its fields.
TEST_CASE("definition: member access through an array element resolves to the field",
          "[definition][struct]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_array_member.sv";
    analyzer.open(uri, "module arr_top;\n"
                       "  typedef struct packed {\n"
                       "    logic [7:0] fa;\n"
                       "    logic [7:0] fb;\n"
                       "  } el_t;\n"
                       "  el_t single;\n"
                       "  el_t unpk [0:3];\n"
                       "  el_t twod [0:1][0:1];\n"
                       "  int  idx;\n"
                       "  always_comb begin\n"
                       "    single.fa     = 8'h01;\n"
                       "    unpk[0].fa    = 8'h02;\n"
                       "    unpk[idx].fb  = 8'h03;\n"
                       "    twod[0][1].fa = 8'h04;\n"
                       "  end\n"
                       "endmodule\n");

    // `fa` is declared on line 2 col 16, `fb` on line 3 col 16.
    SECTION("no index at all still resolves") {
        auto loc = analyzer.definition_of(uri, 10, 11);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 2);
        CHECK(loc->col == 16);
    }

    SECTION("a constant index resolves to the element type's field") {
        auto loc = analyzer.definition_of(uri, 11, 12);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 2);
        CHECK(loc->col == 16);
    }

    SECTION("a variable index resolves too") {
        auto loc = analyzer.definition_of(uri, 12, 14);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 3);
        CHECK(loc->col == 16);
    }

    SECTION("a two-dimensional index resolves too") {
        auto loc = analyzer.definition_of(uri, 13, 15);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 2);
        CHECK(loc->col == 16);
    }
}

// ── genvar ───────────────────────────────────────────────────────────────────
//
// A genvar is a declaration like any other: `gi` in `y[gi]` names the
// `genvar gi;` above it.  Both spellings have to work -- the separate
// declaration paired with a bare `for`, and the inline `for (genvar gj = 0;`.

static const std::string kGenvarFixture = R"(
module genvar_top #(
    parameter int N = 4
) (
    input  logic [N-1:0] a,
    output logic [N-1:0] y
);
    genvar gi;
    generate
        for (gi = 0; gi < N; gi++) begin : g_lane
            assign y[gi] = a[gi];
        end
    endgenerate

    for (genvar gj = 0; gj < N; gj++) begin : g_inline
        logic lane_bit;
        assign lane_bit = a[gj];
    end
endmodule
)";

TEST_CASE("definition: genvar use resolves to its declaration", "[definition][genvar]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_genvar.sv";
    analyzer.open(uri, kGenvarFixture);

    SECTION("from an index expression inside the generate block") {
        auto loc = analyzer.definition_of(uri, 10, 21); // y[gi]
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 7);
        CHECK(loc->col == 11);
        CHECK(loc->end_col == 13);
    }

    SECTION("from the loop header") {
        auto loc = analyzer.definition_of(uri, 9, 13); // for (gi = 0
        REQUIRE(loc.has_value());
        CHECK(loc->line == 7);
        CHECK(loc->col == 11);
    }

    SECTION("the declaration itself resolves to itself") {
        auto loc = analyzer.definition_of(uri, 7, 11);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 7);
        CHECK(loc->col == 11);
    }

    SECTION("an inline genvar resolves to its loop header declaration") {
        auto loc = analyzer.definition_of(uri, 16, 28); // a[gj]
        REQUIRE(loc.has_value());
        CHECK(loc->line == 14);
        CHECK(loc->col == 16);
        CHECK(loc->end_col == 18);
    }
}

TEST_CASE("hover: genvar reports its kind", "[definition][hover][genvar]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_genvar.sv";
    analyzer.open(uri, kGenvarFixture);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(10, 21); // y[gi]

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    const auto& markup = hover->contents.second->value;
    CHECK(markup.find("gi") != std::string::npos);
    CHECK(markup.find("genvar") != std::string::npos);
}

// ── named parameter overrides ────────────────────────────────────────────────
//
// `.WIDTH(16)` in an instantiation names the child's parameter, exactly the way
// `.clk(clk)` names its port.  Ports resolved; parameters did not, but only when
// the child module happened to live in the same file -- cross-file took the
// index path and worked, so the same cursor gave two answers depending on file
// layout.

static const std::string kNamedParameterFixture = R"(
module param_child #(
    parameter int WIDTH = 8,
    parameter int DEPTH = 16
) (
    input  logic             clk,
    input  logic [WIDTH-1:0] din,
    output logic [WIDTH-1:0] dout
);
    always_ff @(posedge clk) dout <= din;
endmodule

module param_parent (input logic clk);
    logic [15:0] a, b;
    param_child #(
        .WIDTH (16),
        .DEPTH (32)
    ) u_child (
        .clk  (clk),
        .din  (a),
        .dout (b)
    );
endmodule
)";

TEST_CASE("definition: named parameter override resolves in the same file",
          "[definition][named-parameter]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_named_parameter.sv";
    analyzer.open(uri, kNamedParameterFixture);

    SECTION("first parameter") {
        auto loc = analyzer.definition_of(uri, 15, 9); // .WIDTH (16)
        REQUIRE(loc.has_value());
        CHECK(loc->uri == uri);
        CHECK(loc->line == 2);
        CHECK(loc->col == 18);
        CHECK(loc->end_col == 23);
    }

    SECTION("second parameter") {
        auto loc = analyzer.definition_of(uri, 16, 9); // .DEPTH (32)
        REQUIRE(loc.has_value());
        CHECK(loc->line == 3);
        CHECK(loc->col == 18);
    }

    SECTION("named ports keep working") {
        auto loc = analyzer.definition_of(uri, 18, 9); // .clk (clk)
        REQUIRE(loc.has_value());
        CHECK(loc->line == 5);
        CHECK(loc->col == 29);
    }
}

TEST_CASE("hover: named parameter override reports the child parameter",
          "[definition][hover][named-parameter]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_named_parameter.sv";
    analyzer.open(uri, kNamedParameterFixture);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(15, 9); // .WIDTH (16)

    auto hover = provide_hover(analyzer, params);
    REQUIRE(hover.has_value());
    REQUIRE(hover->contents.second.has_value());
    const auto& markup = hover->contents.second->value;
    CHECK(markup.find("WIDTH") != std::string::npos);
    CHECK(markup.find("parameter") != std::string::npos);
}

TEST_CASE("definition: a body localparam is not mistaken for a parameter port",
          "[definition][named-parameter]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_named_parameter_localparam.sv";
    analyzer.open(uri, R"(
module lp_child #(
    parameter int WIDTH = 8
) (
    input logic clk
);
    localparam int DEPTH = 4;
    always_ff @(posedge clk) begin
    end
endmodule

module lp_parent (input logic clk);
    lp_child #(
        .WIDTH (16)
    ) u_child (
        .clk (clk)
    );
endmodule
)");

    // `.WIDTH` must reach the header parameter, not the body localparam that
    // shares the module.
    auto loc = analyzer.definition_of(uri, 13, 9);
    REQUIRE(loc.has_value());
    CHECK(loc->line == 2);
    CHECK(loc->col == 18);
}

// The window between a didChange and the parse it starts.
//
// Neovim -- and nvim-cmp with it -- issues hover, go-to-definition and
// signature help from the same notification that carried the edit, so the
// snapshot these requests find is the text-only placeholder enqueue_parse()
// installed and `tree` is null.  Giving up there answered *every* request made
// while the user types with nothing, and the client renders that: measured
// against a live server on an unchanged file and position, 5 of 5 hovers came
// back null when issued alongside the didChange and 5 of 5 were correct when
// issued after the parse had landed.
//
// The parse worker is held with set_parse_paused() so the window is a state the
// test enters rather than one it races the worker for -- the same reason the
// folding tests do it.  Pausing also forces the *fallback* half of
// get_parsed_state(): its wait times out and the answer comes from the snapshot
// one keystroke old, which is the path worth pinning.  With the worker running,
// the wait returns the current parse and the answer is simply correct.
TEST_CASE("definition: an edit in flight still resolves", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_reparse.sv";
    analyzer.open(uri, kDefinitionFixture);

    const auto settled = analyzer.definition_of(uri, 8, 11);
    REQUIRE(settled.has_value());

    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, kDefinitionFixture + std::string("\n// edit\n"));

    auto placeholder = analyzer.get_state(uri);
    REQUIRE(placeholder != nullptr);
    REQUIRE(placeholder->tree == nullptr); // really in the window

    const auto in_flight = analyzer.definition_of(uri, 8, 11);
    CHECK(in_flight.has_value());
    if (in_flight)
        CHECK(in_flight->line == settled->line);

    analyzer.set_parse_paused(false);
}

TEST_CASE("definition: hover during an edit in flight still answers", "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_reparse.sv";
    analyzer.open(uri, kDefinitionFixture);

    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(8, 11);

    REQUIRE(provide_hover(analyzer, params).has_value());

    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, kDefinitionFixture + std::string("\n// edit\n"));

    auto placeholder = analyzer.get_state(uri);
    REQUIRE(placeholder != nullptr);
    REQUIRE(placeholder->tree == nullptr);

    CHECK(provide_hover(analyzer, params).has_value());

    analyzer.set_parse_paused(false);
}

// Two register classes in the shape a UVM register model is generated in: each
// embeds a covergroup with a `sample` method, declares a `sample` of its own,
// and calls `rd_cg.sample(data)`.
static const std::string kEmbeddedCovergroupFixture =
    "class a_reg;\n"                                       // 0
    "  covergroup rd_cg with function sample(int data);\n" // 1
    "  endgroup\n"                                         // 2
    "  function new();\n"                                  // 3
    "    rd_cg = new();\n"                                 // 4
    "  endfunction\n"                                      // 5
    "  virtual function void sample(int data);\n"          // 6
    "    rd_cg.sample(data);\n"                            // 7
    "  endfunction\n"                                      // 8
    "endclass\n"                                           // 9
    "class b_reg;\n"                                       // 10
    "  covergroup rd_cg with function sample(int data);\n" // 11
    "  endgroup\n"                                         // 12
    "  function new();\n"                                  // 13
    "    rd_cg = new();\n"                                 // 14
    "  endfunction\n"                                      // 15
    "  virtual function void sample(int data);\n"          // 16
    "    rd_cg.sample(data);\n"                            // 17
    "  endfunction\n"                                      // 18
    "endclass\n";

TEST_CASE("definition: an embedded covergroup's sample() is its own, per class",
          "[definition][covergroup]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_embedded_covergroup.sv";
    analyzer.open(uri, kEmbeddedCovergroupFixture);

    const auto at = [&](int line, int col) {
        auto loc = analyzer.definition_of(uri, line, col);
        REQUIRE(loc.has_value());
        return std::make_pair(loc->line, loc->col);
    };
    // `rd_cg.sample` calls the covergroup's sample(), not the class's own.
    CHECK(at(7, 10) == std::make_pair(1, 33));
    CHECK(at(17, 10) == std::make_pair(11, 33));
    // The receiver is the covergroup the class embeds.
    CHECK(at(17, 4) == std::make_pair(11, 13));
    // A declaration is its own definition, not the first same-named one.
    CHECK(at(11, 33) == std::make_pair(11, 33));
    CHECK(at(16, 24) == std::make_pair(16, 24));
}

// Clocking blocks and DPI imports were absent from both indexes, so
// `vif.drv_cb.ready` and a DPI call resolved to nothing.  The closed half reads
// the interface/package shard; the open half reads the open buffer's index.
TEST_CASE("definition: clocking blocks, clockvars and DPI imports resolve",
          "[definition][clocking]") {
    const std::string decls = "interface cbd_if (input logic clk);\n"
                              "  logic valid;\n"
                              "  logic ready;\n"
                              "  clocking drv_cb @(posedge clk);\n"
                              "    output valid;\n"
                              "    input  ready;\n"
                              "  endclocking\n"
                              "endinterface\n"
                              "package cbd_pkg;\n"
                              "  import \"DPI-C\" function int c_model(input int v);\n"
                              "  import \"DPI-C\" context task c_wait(input int n);\n"
                              "endpackage\n";
    const std::string user = "module cbd_user;\n"
                             "  import cbd_pkg::*;\n"
                             "  class drv;\n"
                             "    virtual cbd_if vif;\n"
                             "    task run();\n"
                             "      while (!vif.drv_cb.ready) @(vif.drv_cb);\n"
                             "      c_wait(c_model(1));\n"
                             "    endtask\n"
                             "  endclass\n"
                             "endmodule\n";
    const auto path = write_temp_sv("lazyverilog_def_clocking_decls.sv", decls);
    const auto decl_uri = uri_from_path(path);
    const std::string uri = "file:///tmp/lazyverilog_def_clocking_user.sv";

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    SECTION("declarations in a closed file") {}
    SECTION("declarations in an open buffer") { analyzer.open(decl_uri, decls); }
    analyzer.open(uri, user);

    const auto expect = [&](int line, int col, int def_line, int def_col) {
        auto loc = analyzer.definition_of(uri, line, col);
        REQUIRE(loc.has_value());
        CHECK(loc->uri == decl_uri);
        CHECK(loc->line == def_line);
        CHECK(loc->col == def_col);
    };
    expect(5, 26, 5, 11); // vif.drv_cb.ready
    expect(5, 42, 3, 11); // @(vif.drv_cb)
    expect(6, 7, 10, 30); // c_wait
    expect(6, 14, 9, 30); // c_model

    auto clockvar = analyzer.symbol_at(uri, 5, 26);
    REQUIRE(clockvar.has_value());
    CHECK(clockvar->kind == "clockvar");
    CHECK(clockvar->detail == "input");
    auto dpi = analyzer.symbol_at(uri, 6, 14);
    REQUIRE(dpi.has_value());
    CHECK(dpi->kind == "function");
    CHECK(dpi->doc.find("c_model") != std::string::npos);

    std::filesystem::remove(path);
}

// What the branch writes is read for the request alone, and hover then asked those names
// for what only the kept ones had: the server ended.
TEST_CASE("definition: a module of another file in a branch that is off", "[definition]") {
    Analyzer analyzer;
    const auto path = write_temp_sv("lazyverilog_definition_branch.sv",
                                    "module spare (input logic clk);\nendmodule\n");
    const std::string uri = "file:///tmp/lazyverilog_definition_branch_top.sv";
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(uri, "module top (input logic clk);\n"
                       "`ifdef SPARE\n"
                       "  spare u_spare (.clk(clk));\n"
                       "`endif\n"
                       "endmodule\n");
    const auto loc = analyzer.definition_of(uri, 2, 4);
    REQUIRE(loc);
    CHECK(loc->uri == uri_from_path(path));
    const auto shown = analyzer.symbol_at(uri, 2, 4);
    REQUIRE(shown);
    CHECK(shown->kind == "module");
    CHECK(shown->doc.find("clk") != std::string::npos);
    std::filesystem::remove(path);
}

// References listed these places while go-to-definition answered nothing there.
TEST_CASE("definition: every place that references list leads to the declaration",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_everywhere.sv";
    analyzer.open(uri, "`define CHECK(name, prop) name: assert property (@(posedge clk) prop);\n"
                       "module m (input logic clk);\n"
                       "  typedef struct packed { logic lock; logic [1:0] mode; } cfg_t;\n"
                       "  logic valid;\n"
                       "  cfg_t cfg;\n"
                       "  assign cfg = '{lock: 1'b0, mode: 2'b01};\n"
                       "  `CHECK(a_known, valid)\n"
                       "  `UNKNOWN(a_other, valid)\n"
                       "`ifdef FORMAL\n"
                       "  always_comb assert (valid);\n"
                       "`endif\n"
                       "endmodule\n");
    const auto leads_to = [&](int line, int col, int def_line, int def_col) {
        INFO("from " << line << ":" << col);
        const auto loc = analyzer.definition_of(uri, line, col);
        REQUIRE(loc);
        CHECK(loc->uri == uri);
        CHECK(std::pair(loc->line, loc->col) == std::pair(def_line, def_col));
        CHECK(analyzer.symbol_at(uri, line, col)); // hover goes by the same answer
    };
    leads_to(5, 17, 2, 32);  // '{lock: ...}
    leads_to(5, 29, 2, 50);  // '{mode: ...}
    leads_to(6, 18, 3, 8);   // the argument of a macro
    leads_to(7, 20, 3, 8);   // of one that nothing defines
    leads_to(9, 22, 3, 8);   // in a branch that is off
}

// `parameter type` hides what the object is.  The member was looked for among the
// module's own signals, and found one of the same name.
TEST_CASE("definition: a member of an unknown object is no signal of the module",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/definition_unknown_member.sv";
    analyzer.open(uri, "module m #(parameter type req_t = logic) (output req_t bus_o);\n"
                       "  logic req;\n"
                       "  assign bus_o.req = req;\n"
                       "  assign bus_o.req.id = req;\n"
                       "endmodule\n");
    CHECK_FALSE(analyzer.definition_of(uri, 2, 15));
    CHECK_FALSE(analyzer.definition_of(uri, 3, 15));
    CHECK(analyzer.definition_of(uri, 2, 21)); // the signal itself
}

namespace {

/// A file of four modules of @p statements assignments each, then a tiny last
/// module holding the cursor.  Last, so that stopping once the cursor is
/// answered does not skip the bulk too.
struct IdentifierAtFile {
    const std::string uri = "file:///tmp/lazyverilog_identifier_at_scaling.sv";
    int line = 0;
    Analyzer analyzer;

    explicit IdentifierAtFile(int statements) {
        std::string text;
        for (int m = 0; m < 4; ++m) {
            text += "module bulk" + std::to_string(m) + ";\n  logic [7:0] acc;\n";
            for (int i = 0; i < statements; ++i)
                text += "  assign acc[" + std::to_string(i % 8) + "] = acc[" +
                        std::to_string((i + 1) % 8) + "] ^ 1'b1;\n";
            text += "endmodule\n";
        }
        line = int(std::count(text.begin(), text.end(), '\n')) + 2;
        text += "module last;\n  logic probe;\n  assign probe = 1'b0;\nendmodule\n";
        analyzer.open(uri, text);
    }

    /// Twenty lookups of the cursor.
    double lookup_cost() {
        return scaling::cost([&] {
            for (int k = 0; k < 20; ++k) {
                const auto found = analyzer.identifier_at(uri, line, 10);
                REQUIRE(found.has_value());
                REQUIRE(found->name == "probe");
            }
        });
    }
};

} // namespace

// Classifying the token under the cursor walked every node of the file, so
// hover and go-to-definition in a large register block paid for the whole
// file on every request.  The walk now skips subtrees that cannot hold the
// cursor, so code far from it costs nothing.
TEST_CASE("definition: the cursor lookup does not walk code away from the cursor",
          "[definition][scaling]") {
    IdentifierAtFile small(250);
    IdentifierAtFile large(4000); // 16x the code outside the cursor's module
    // A whole-file walk is ~16; skipping the other modules is ~1.
    scaling::check(
        "identifier at the cursor", 4.0, 1, [&] { return small.lookup_cost(); },
        [&] { return large.lookup_cost(); });
}

TEST_CASE("definition: a member of an object of a `parameter type` is that of the type it is given",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_type_parameter.sv";
    analyzer.open(uri, "module alu #(parameter type req_t = logic) (input req_t req_i);\n" // 0
                       "  logic on;\n"                                                     // 1
                       "  assign on = req_i.valid;\n"                                      // 2
                       "endmodule\n"                                                       // 3
                       "module top;\n"                                                     // 4
                       "  typedef struct packed { logic valid; } my_req_t;\n"              // 5
                       "  my_req_t req;\n"                                                 // 6
                       "  alu #(.req_t(my_req_t)) u_alu (.req_i(req));\n"                  // 7
                       "endmodule\n");
    const auto valid = analyzer.definition_of(uri, 2, 21);
    REQUIRE(valid);
    CHECK(valid->line == 5);
    CHECK(valid->col == 32);
}

TEST_CASE("definition: a name in the text of a `define means what it does at a call",
          "[definition][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_define_body.sv";
    analyzer.open(uri, "`define NEXT(x) \\\n"          // 0
                       "  (x + step)\n"                // 1
                       "module m;\n"                   // 2
                       "  logic [3:0] step, q;\n"      // 3
                       "  assign q = `NEXT(4'd1);\n"   // 4
                       "endmodule\n");
    const auto step = analyzer.definition_of(uri, 1, 8);
    REQUIRE(step);
    CHECK(step->line == 3);
    CHECK(step->col == 14);
    // On the backtick of the call as well as on the name behind it.
    for (const int col : {13, 14}) {
        const auto macro = analyzer.definition_of(uri, 4, col);
        REQUIRE(macro);
        CHECK(macro->line == 0);
    }
}

TEST_CASE("hover: what a tree declares without a name of its own has its type",
          "[definition][hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_hover_kinds.sv";
    analyzer.open(uri, "module m #(parameter type data_t = logic [7:0]) ();\n" // 0
                       "  struct packed { logic [1:0] way; } req;\n"           // 1
                       "  logic [1:0] w;\n"                                    // 2
                       "  always_comb begin\n"                                 // 3
                       "    for (int unsigned i = 0; i < 4; i++)\n"            // 4
                       "      w = req.way;\n"                                  // 5
                       "  end\n"
                       "endmodule\n");
    const auto shown = [&](int line, int col) {
        const auto info = analyzer.symbol_at(uri, line, col);
        REQUIRE(info);
        return std::pair{info->kind, info->detail};
    };
    CHECK(shown(5, 14) == std::pair<std::string, std::string>{"field", "logic [1:0]"});
    CHECK(shown(4, 29) == std::pair<std::string, std::string>{"variable", "int unsigned"});
    CHECK(shown(0, 26) == std::pair<std::string, std::string>{"parameter", "type = logic [7:0]"});
}

TEST_CASE("definition: what another buffer declares stays while that is read again", "[definition]") {
    const std::string use = "file:///tmp/pending_use.sv", package = "file:///tmp/pending_pkg.sv";
    const std::string declares = "package p;\n  function int f(int a, int b); return a; endfunction\n"
                                 "endpackage\n";
    Analyzer analyzer;
    analyzer.open(package, declares);
    analyzer.open(use, "module m;\n  int x;\n  initial x = p::f(1, 2);\nendmodule\n");
    analyzer.set_parse_paused(true);
    for (int edit = 0; edit < 3; ++edit) {
        analyzer.enqueue_parse(package, declares + std::string(size_t(edit + 1), '\n'));
        REQUIRE(analyzer.get_state(package)->tree == nullptr);
        const auto found = analyzer.definition_of(use, 2, 17);
        REQUIRE(found.has_value());
        CHECK(found->uri == package);
        CHECK(found->line == 1);
        const auto callee = analyzer.callees(analyzer.get_state(use), {{2, 17}});
        REQUIRE(callee.size() == 1);
        REQUIRE(callee[0].formals);
        CHECK(callee[0].formals->size() == 2);
        const auto members = analyzer.members_after(analyzer.get_state(use), {2, 17});
        REQUIRE(members.has_value());
        CHECK(std::ranges::count(members->members, "f", &Analyzer::Members::Member::name) == 1);
    }
    analyzer.set_parse_paused(false);
}

TEST_CASE("definition: a localparam takes none of the types a class is given", "[definition]") {
    for (const std::string between : {"", "localparam type L = A, ", "localparam int N = 1, "}) {
        CAPTURE(between);
        const std::string uri = "file:///tmp/localparam_type.sv";
        Analyzer analyzer;
        analyzer.open(uri, "class A1;\n  int fa;\nendclass\nclass B1;\n  int fb;\nendclass\n"
                           "class C #(type A = int, " + between + "parameter type D = int);\n  D d;\n"
                           "endclass\nmodule m;\n  C#(A1, B1) c;\n  initial c.d.fb = 1;\nendmodule\n");
        const auto found = analyzer.definition_of(uri, 11, 14);
        REQUIRE(found.has_value());
        CHECK(found->line == 4);
    }
}

TEST_CASE("definition: which file is open does not decide what a macro is",
          "[definition][hover]") {
    Analyzer analyzer;
    const auto dir = std::filesystem::path(
        std::filesystem::temp_directory_path() / "lazyverilog_definition_near_macro");
    std::filesystem::create_directories(dir / "zz");
    std::filesystem::create_directories(dir / "ip/near");
    const auto write = [&](const std::string& name, const std::string& text) {
        std::ofstream(dir / name, std::ios::binary) << text;
        return (dir / name).string();
    };
    const auto far = write("zz/far.sv", "`define W 99\n");
    const auto near = write("ip/near/defs.sv", "`define W 1\n`undef W\n`define W 8\n");
    const auto use = write("ip/near/use.sv", "module u; logic [`W:0] a; endmodule\n");
    analyzer.set_extra_files({far, near, use});
    analyzer.wait_for_background_index_idle();
    const auto uri = uri_from_path(use);
    analyzer.open(uri, "module u; logic [`W:0] a; endmodule\n");
    const auto check = [&] {
        const auto at = analyzer.definition_of(uri, 0, 18);
        REQUIRE(at);
        CHECK(at->uri == uri_from_path(near));
        CHECK(at->line == 2);
        const auto info = analyzer.symbol_at(uri, 0, 18);
        REQUIRE(info);
        CHECK(info->detail == "8");
    };
    check();
    analyzer.open(uri_from_path(far), "`define W 99\n");
    check();
    std::filesystem::remove_all(dir);
}

TEST_CASE("hover: is where go-to-definition is, on an escaped name and an include", "[hover]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/hover_escaped.sv";
    const std::string text = "module t;\n  wire \\a+b ;\n  assign c = \\a+b ;\nendmodule\n";
    analyzer.open(uri, text);
    for (const int col : {13, 14, 15, 16}) {
        CAPTURE(col);
        CHECK(analyzer.definition_of(uri, 2, col).has_value());
        CHECK(analyzer.symbol_at(uri, 2, col).has_value());
    }
    CHECK_FALSE(analyzer.symbol_at(uri, 0, 2)); // a keyword
}

TEST_CASE("definition: of a class that a typedef announces is the class", "[definition]") {
    Analyzer analyzer;
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_forward_typedef";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto write = [&](const std::string& name, const std::string& text) {
        std::ofstream(dir / name, std::ios::binary) << text;
        return (dir / name).string();
    };
    const std::string early = "typedef class comp;\nclass obj; comp c; endclass\n";
    const std::string env = "class env extends comp; endclass\n";
    const auto a = write("a.svh", early);
    const auto b = write("b.svh", "class comp extends obj; endclass\n");
    const auto c = write("c.svh", env);
    std::string top;
    SECTION("in a package") {
        top = "package p;\n`include \"a.svh\"\n`include \"b.svh\"\n`include \"c.svh\"\nendpackage\n";
    }
    SECTION("outside of any") {
        top = "`include \"a.svh\"\n`include \"b.svh\"\n`include \"c.svh\"\n";
    }
    analyzer.set_extra_files({write("p.sv", top)});
    analyzer.wait_for_background_index_idle();
    analyzer.open(uri_from_path(a), early);
    analyzer.open(uri_from_path(c), env);
    for (const auto& [file, line, col] : {std::tuple{a, 0, 14}, {a, 1, 11}, {c, 0, 18}}) {
        CAPTURE(file, line);
        const auto at = analyzer.definition_of(uri_from_path(file), line, col);
        REQUIRE(at);
        CHECK(at->uri == uri_from_path(b));
        CHECK(at->col == 6);
        const auto info = analyzer.symbol_at(uri_from_path(file), line, col);
        REQUIRE(info);
        CHECK(info->kind == "class");
    }
    std::filesystem::remove_all(dir);
}
