#include "analyzer.hpp"
#include "features/document_highlight.hpp"
#include "features/references.hpp"
#include "name_graph.hpp"
#include "features/rename.hpp"
#include "string_utils.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <set>
#include <thread>
#include <filesystem>
#include <fstream>

namespace {

static std::pair<int, int> find_position(std::string_view text, std::string_view needle) {
    const size_t pos = text.find(needle);
    REQUIRE(pos != std::string_view::npos);

    int line = 0;
    int col = 0;
    for (size_t i = 0; i < pos; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }
    return {line, col};
}

static std::pair<int, int> find_position_after(std::string_view text, std::string_view needle,
                                               std::string_view after) {
    const size_t after_pos = text.find(after);
    REQUIRE(after_pos != std::string_view::npos);
    const size_t pos = text.find(needle, after_pos + after.size());
    REQUIRE(pos != std::string_view::npos);

    int line = 0;
    int col = 0;
    for (size_t i = 0; i < pos; ++i) {
        if (text[i] == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }
    return {line, col};
}

} // namespace

static std::filesystem::path write_temp_sv(const std::string& name, const std::string& text) {
    auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path);
    REQUIRE(out.good());
    out << text;
    out.close();
    return path;
}

TEST_CASE("references: verifies tokens against the same syntax-tree definition", "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_fixture.sv";
    analyzer.open(uri, R"(
module top;
    logic a;
    logic b;
    assign a = a;
    assign b = a;
endmodule
)");

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(4, 11);
    params.context.includeDeclaration = true;

    auto refs = provide_references(analyzer, params);
    REQUIRE(refs.size() == 4);
    CHECK(refs[0].range.start.line == 2);
    CHECK(refs[0].range.start.character == 10);
    CHECK(refs[1].range.start.line == 4);
    CHECK(refs[2].range.start.line == 4);
    CHECK(refs[3].range.start.line == 5);

    params.context.includeDeclaration = false;
    refs = provide_references(analyzer, params);
    REQUIRE(refs.size() == 3);
    CHECK(refs[0].range.start.line == 4);
}

// Every `i` in a module shares one index identity, so matching on it merged the
// loop variables of separate loops; each loop's `i` is its own declaration.
TEST_CASE("references: same-named loop variables in separate loops stay apart",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_loop_vars.sv";
    const std::string text = R"(
module top;
    logic [3:0] a, b;
    always_comb begin
        for (int i = 0; i < 4; i++) a[i] = 1'b0;
        for (int i = 0; i < 4; i++) b[i] = 1'b1;
    end
    for (genvar g = 0; g < 2; g++) begin : g_one
        assign a[g] = 1'b0;
    end
    for (genvar g = 0; g < 2; g++) begin : g_two
        assign b[g] = 1'b1;
    end
endmodule
)";
    analyzer.open(uri, text);

    const auto lines_of = [&](std::string_view needle, std::string_view after) {
        const auto [line, col] = find_position_after(text, needle, after);
        std::set<int> lines;
        for (const auto& r : analyzer.find_references(uri, line, col, true))
            lines.insert(r.line);
        return lines;
    };
    {
        const auto [line, col] = find_position_after(text, "g]", "assign b[");
        const auto d = analyzer.definition_of(uri, line, col);
        REQUIRE(d);
        CHECK(d->line == 10);
    }
    CHECK(lines_of("i]", "b[") == std::set<int>{5});
    CHECK(lines_of("i]", "a[") == std::set<int>{4});
    CHECK(lines_of("g]", "assign b[") == std::set<int>{10, 11});
    CHECK(lines_of("g]", "assign a[") == std::set<int>{7, 8});
}

// `.p,` is shorthand for `.p(p)`; `.p()` leaves the port unconnected, so its
// name refers to the port alone, never to the enclosing module's `p`.
TEST_CASE("references: an empty named connection is not a use of the same-named signal",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_empty_connection.sv";
    const std::string text = R"(
module leaf(output logic res_o, output logic other_o);
endmodule
module top(output logic res_o, output logic other_o);
    leaf u_leaf (
        .res_o( /* unconnected */ ),
        .other_o
    );
endmodule
)";
    analyzer.open(uri, text);

    const auto lines_of = [&](std::string_view needle, std::string_view after) {
        const auto [line, col] = find_position_after(text, needle, after);
        std::set<int> lines;
        for (const auto& r : analyzer.find_references(uri, line, col, true))
            lines.insert(r.line);
        return lines;
    };
    CHECK(lines_of("res_o", "module top(output logic ") == std::set<int>{3});
    CHECK(lines_of("other_o", "module top(output logic res_o, output logic ") ==
          std::set<int>{3, 6});
}

TEST_CASE("references: a struct field reached through a member access is not a same-named "
          "parameter",
          "[references]") {
    const auto pkg_path = write_temp_sv("lv_refs_field_pkg.sv", R"(package cfg_pkg;
    typedef struct packed {
        int unsigned PLEN;
    } cfg_t;
endpackage
)");
    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = "file:///tmp/references_field_vs_param.sv";
    const std::string text = R"(
module m #(
    parameter cfg_pkg::cfg_t Cfg = '0,
    parameter int unsigned PLEN = 56
) (output logic [7:0] a, output logic [7:0] b);
    assign a = Cfg.PLEN;
    assign b = PLEN;
endmodule
)";
    analyzer.open(uri, text);

    const auto [line, col] = find_position_after(text, "PLEN", "Cfg.");
    const auto def = analyzer.definition_of(uri, line, col);
    REQUIRE(def);
    CHECK(def->uri == uri_from_path(pkg_path));
    for (const auto& r : analyzer.find_references(uri, line, col, true))
        CHECK_FALSE((r.uri == uri && (r.line == 3 || r.line == 6)));
}

TEST_CASE("references: macro invocation resolves through macro SymbolID", "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_macro_fixture.sv";
    const std::string text = R"(`define WIDTH 8

module top;
    logic [`WIDTH-1:0] a;
    logic [`WIDTH-1:0] b;
endmodule
)";
    analyzer.open(uri, text);

    auto [line, col] = find_position_after(text, "WIDTH", "logic [");
    const auto refs = analyzer.find_references(uri, line, col, true);

    REQUIRE(refs.size() == 3);
    CHECK(refs[0].line == 0);
    CHECK(refs[0].col == 8);
    CHECK(refs[1].line == 3);
    CHECK(refs[1].col == 12);
    CHECK(refs[2].line == 4);
    CHECK(refs[2].col == 12);
}

TEST_CASE("references: macro definition finds macro invocations", "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_macro_definition_fixture.sv";
    const std::string text = R"(`define FOO 1

module top;
    localparam int A = `FOO;
    localparam int B = `FOO;
endmodule
)";
    analyzer.open(uri, text);

    auto [line, col] = find_position(text, "FOO");
    const auto refs = analyzer.find_references(uri, line, col, false);

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].line == 3);
    CHECK(refs[0].col == 24);
    CHECK(refs[1].line == 4);
    CHECK(refs[1].col == 24);
}

TEST_CASE("references: module declaration finds open cross-file instantiations by symbol id",
          "[references]") {
    const std::string memory = R"(module memory(input logic clk);
endmodule
)";
    const std::string top = R"(module memory_top;
    memory u_mem0(.clk(clk));
    memory u_mem1(.clk(clk));
endmodule
)";

    const auto memory_path = std::filesystem::temp_directory_path() /
                             "lazyverilog_refs_symbolid_memory.sv";
    const auto top_path =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_symbolid_top.sv";
    {
        std::ofstream out(memory_path);
        REQUIRE(out.good());
        out << memory;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({memory_path.string(), top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string memory_uri = uri_from_path(memory_path);
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(memory_uri, memory);
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position(memory, "memory");
    const auto refs = analyzer.find_references(memory_uri, line, col, true);

    REQUIRE(refs.size() == 3);
    CHECK(refs[0].uri == memory_uri);
    CHECK(refs[0].line == 0);
    CHECK(refs[0].col == 7);
    CHECK(refs[1].uri == top_uri);
    CHECK(refs[1].line == 1);
    CHECK(refs[1].col == 4);
    CHECK(refs[2].uri == top_uri);
    CHECK(refs[2].line == 2);
    CHECK(refs[2].col == 4);

    std::filesystem::remove(memory_path);
    std::filesystem::remove(top_path);
}

TEST_CASE("references: generic local does not fall back to closed project name matches",
          "[references]") {
    const std::string top = R"(module top;
    typedef enum logic [1:0] { IDLE, BUSY } state_t;
    state_t state;
    always_comb state = BUSY;
endmodule
)";
    const std::string unrelated = R"(package unrelated_pkg;
    int state;
    function int get_state();
        return state;
    endfunction
endpackage
)";

    const auto unrelated_path =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_unrelated_state.sv";
    {
        std::ofstream out(unrelated_path);
        REQUIRE(out.good());
        out << unrelated;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({unrelated_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string top_uri = "file:///tmp/lazyverilog_refs_local_state_top.sv";
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position(top, "state;");
    const auto refs = analyzer.find_references(top_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == top_uri);

    std::filesystem::remove(unrelated_path);
}

TEST_CASE("references: module-signal SymbolID separates same signal name across open modules",
          "[references]") {
    const std::string text = R"(module top_a;
    logic state;
    always_comb state = 1'b0;
endmodule

module top_b;
    logic state;
    always_comb state = 1'b1;
endmodule
)";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_open_module_signal_scope.sv";
    analyzer.open(uri, text);

    const auto [line, col] = find_position(text, "state;");
    const auto refs = analyzer.find_references(uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 10);
    CHECK(refs[1].uri == uri);
    CHECK(refs[1].line == 2);
    CHECK(refs[1].col == 16);
}

TEST_CASE("references: module-signal SymbolID excludes same-name closed project signals",
          "[references]") {
    const std::string current = R"(module top_a;
    logic state;
    always_comb state = 1'b0;
endmodule
)";
    const std::string closed = R"(module top_b;
    logic state;
    always_comb state = 1'b1;
endmodule
)";

    const auto closed_path =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_closed_module_state.sv";
    {
        std::ofstream out(closed_path);
        REQUIRE(out.good());
        out << closed;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({closed_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = "file:///tmp/lazyverilog_refs_current_module_state.sv";
    analyzer.open(uri, current);

    const auto [line, col] = find_position(current, "state;");
    const auto refs = analyzer.find_references(uri, line, col, true);

    REQUIRE(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == uri);

    std::filesystem::remove(closed_path);
}

TEST_CASE("references: module-local subroutine excludes same-name closed project subroutine",
          "[references]") {
    const std::string current = R"(module top;
    function int calc();
        return 1;
    endfunction

    initial begin
        int value = calc();
    end
endmodule
)";
    const std::string closed = R"(function int calc();
    return 2;
endfunction

module other;
    initial begin
        int value = calc();
    end
endmodule
)";

    const auto closed_path =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_closed_global_calc.sv";
    {
        std::ofstream out(closed_path);
        REQUIRE(out.good());
        out << closed;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({closed_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = "file:///tmp/lazyverilog_refs_current_local_calc.sv";
    analyzer.open(uri, current);

    const auto [line, col] = find_position_after(current, "calc", "function int");
    const auto refs = analyzer.find_references(uri, line, col, true);

    REQUIRE(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 17);
    CHECK(refs[1].line == 6);
    CHECK(refs[1].col == 20);

    std::filesystem::remove(closed_path);
}

TEST_CASE("references: module-local subroutine stays scoped when current file is indexed",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_module_subroutine";
    std::filesystem::create_directories(dir);

    const auto top_path = dir / "top.sv";
    const auto other_path = dir / "other.sv";

    const std::string top = R"(module top;
    task add_number();
    endtask

    initial begin
        add_number();
    end
endmodule
)";
    const std::string other = R"(task add_number();
endtask

module other;
    task add_number();
    endtask

    initial add_number();
endmodule
)";

    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }
    {
        std::ofstream out(other_path);
        REQUIRE(out.good());
        out << other;
    }

    Analyzer analyzer;
    // Include the open file in the project snapshot on purpose.  This mirrors a
    // real filelist-backed LSP session, where the current buffer is open but the
    // same disk file can also have a published background index shard.  The
    // reference engine must therefore use the owner-qualified subroutine ID
    // (`module_subroutine::top::add_number`), not the weak textual
    // `name:add_number` fallback from the project shard.
    analyzer.set_extra_files({top_path.string(), other_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position(top, "add_number();");
    const auto refs = analyzer.find_references(top_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == top_uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 9);
    CHECK(refs[1].uri == top_uri);
    CHECK(refs[1].line == 5);
    CHECK(refs[1].col == 8);

    std::filesystem::remove(top_path);
    std::filesystem::remove(other_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package-local subroutine excludes same-name package subroutine",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_package_subroutine";
    std::filesystem::create_directories(dir);

    const auto p_path = dir / "p.sv";
    const auto q_path = dir / "q.sv";

    const std::string p = R"(package p;
    task add_number();
    endtask

    function void use();
        add_number();
    endfunction
endpackage
)";
    const std::string q = R"(package q;
    task add_number();
    endtask

    function void use();
        add_number();
    endfunction
endpackage
)";

    {
        std::ofstream out(p_path);
        REQUIRE(out.good());
        out << p;
    }
    {
        std::ofstream out(q_path);
        REQUIRE(out.good());
        out << q;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({p_path.string(), q_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string p_uri = uri_from_path(p_path);
    analyzer.open(p_uri, p);

    const auto [line, col] = find_position(p, "add_number();");
    const auto refs = analyzer.find_references(p_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == p_uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 9);
    CHECK(refs[1].line == 5);
    CHECK(refs[1].col == 8);

    std::filesystem::remove(p_path);
    std::filesystem::remove(q_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: class method excludes same-name method in another class", "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_class_method";
    std::filesystem::create_directories(dir);

    const auto a_path = dir / "a.sv";
    const auto b_path = dir / "b.sv";

    const std::string a = R"(class A;
    function int calc();
        return 1;
    endfunction

    function void use();
        int value = calc();
    endfunction
endclass
)";
    const std::string b = R"(class B;
    function int calc();
        return 2;
    endfunction

    function void use();
        int value = calc();
    endfunction
endclass
)";

    {
        std::ofstream out(a_path);
        REQUIRE(out.good());
        out << a;
    }
    {
        std::ofstream out(b_path);
        REQUIRE(out.good());
        out << b;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({a_path.string(), b_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string a_uri = uri_from_path(a_path);
    analyzer.open(a_uri, a);

    const auto [line, col] = find_position(a, "calc();");
    const auto refs = analyzer.find_references(a_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == a_uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 17);
    CHECK(refs[1].line == 6);
    CHECK(refs[1].col == 20);

    std::filesystem::remove(a_path);
    std::filesystem::remove(b_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: object method call excludes same-name unit task", "[references]") {
    const auto dir =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_object_method_vs_unit_task";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "top.sv";

    const std::string header = R"(task req_data();
endtask

class Packet;
    int data;

    task req_data();
    endtask
endclass
)";
    const std::string top = R"(`include "params.svh"
module top;
    always_comb begin
        Packet p;
        p.req_data();
    end
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({header_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string top_uri = uri_from_path(top_path);
    const std::string header_uri = uri_from_path(header_path);
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position(top, "req_data();");
    const auto def = analyzer.definition_of(top_uri, line, col);
    REQUIRE(def.has_value());
    CHECK(def->uri == header_uri);
    CHECK(def->line == 6);

    const auto refs = analyzer.find_references(top_uri, line, col, true);
    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 6;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 4;
    }));
    CHECK(std::none_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 0;
    }));

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: changed watched file refreshes only that project shard", "[references]") {
    const auto path =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_watched_refresh.sv";
    {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << "module old_name; endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    auto project = analyzer.project_index_snapshot();
    REQUIRE(project);
    REQUIRE(project->module_by_name.size() == 1);
    CHECK(project->module_by_name.contains("old_name"));

    {
        std::ofstream out(path, std::ios::trunc);
        REQUIRE(out.good());
        out << "module new_name; endmodule\n";
    }

    // Simulate the exact event the server receives from workspace edits / file
    // watchers.  The analyzer should enqueue this one file only; no mtime scan
    // or full filelist refresh is needed to replace the stale closed-file shard.
    analyzer.refresh_changed_extra_files({uri_from_path(path)});
    analyzer.wait_for_background_index_idle();

    project = analyzer.project_index_snapshot();
    REQUIRE(project);
    REQUIRE(project->module_by_name.size() == 1);
    CHECK(project->module_by_name.contains("new_name"));

    std::filesystem::remove(path);
}

TEST_CASE("references: renamed package typedef finds closed project uses", "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_renamed_pkg_typedef";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto use_path = dir / "memory.sv";

    const std::string header = R"(package cpu_pkg;
typedef enum logic [1:0] {
    IDLE,
    FETCH
} states_t;
endpackage
)";
    const std::string use = R"(`include "params.svh"
module memory;
    import cpu_pkg::*;
    states_t state;
    always_comb state = states_t::IDLE;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(use_path);
        REQUIRE(out.good());
        out << use;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({use_path.string()});
    analyzer.wait_for_background_index_idle();

    const auto header_uri = uri_from_path(header_path);
    analyzer.open(header_uri, header);

    const auto [line, col] = find_position(header, "states_t");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 3);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 4 && ref.col == 2;
    }));

    std::filesystem::remove(use_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}


TEST_CASE("references: package typedef excludes unimported includer uses", "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_unimported_pkg_typedef";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto use_path = dir / "memory.sv";

    const std::string header = R"(package cpu_pkg;
typedef enum logic [1:0] {
    IDLE,
    FETCH
} state_t;
endpackage
)";
    const std::string use = R"(`include "params.svh"
module memory;
    state_t state;
    always_comb state = state_t::IDLE;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(use_path);
        REQUIRE(out.good());
        out << use;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({use_path.string()});
    analyzer.wait_for_background_index_idle();

    const auto header_uri = uri_from_path(header_path);
    const auto use_uri = uri_from_path(use_path);
    analyzer.open(header_uri, header);

    const auto [line, col] = find_position(header, "state_t");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 1);
    CHECK(refs[0].uri == header_uri);
    CHECK(std::none_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == use_uri;
    }));

    std::filesystem::remove(use_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package typedef from included header matches open includer uses",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_include_pkg_typedef";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto use_path = dir / "memory.sv";

    const std::string header = R"(package cpu_pkg;
typedef enum logic [1:0] {
    IDLE,
    FETCH
} states_t;
endpackage
)";
    const std::string use = R"(`include "params.svh"
module memory;
    import cpu_pkg::*;
    states_t state;
    always_comb state = states_t::IDLE;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(use_path);
        REQUIRE(out.good());
        out << use;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    const auto header_uri = uri_from_path(header_path);
    const auto use_uri = uri_from_path(use_path);
    analyzer.open(header_uri, header);
    analyzer.open(use_uri, use);

    const auto [line, col] = find_position(header, "states_t");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 3);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 4 && ref.col == 2;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == use_uri && ref.line == 3 && ref.col == 4;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == use_uri && ref.line == 4 && ref.col == 24;
    }));

    std::filesystem::remove(use_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: renamed unsaved included typedef reparses open includer",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_unsaved_include_typedef";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto use_path = dir / "memory.sv";

    const std::string disk_header = R"(package cpu_pkg;
typedef enum logic [1:0] {
    IDLE,
    FETCH
} state_t;
endpackage
)";
    const std::string open_header = R"(package cpu_pkg;
typedef enum logic [1:0] {
    IDLE,
    FETCH
} states_t;
endpackage
)";
    const std::string disk_use = R"(`include "params.svh"
module memory;
    import cpu_pkg::*;
    state_t state;
    always_comb state = state_t::IDLE;
endmodule
)";
    const std::string open_use = R"(`include "params.svh"
module memory;
    import cpu_pkg::*;
    states_t state;
    always_comb state = states_t::IDLE;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << disk_header;
    }
    {
        std::ofstream out(use_path);
        REQUIRE(out.good());
        out << disk_use;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    const auto header_uri = uri_from_path(header_path);
    const auto use_uri = uri_from_path(use_path);

    // Match the relevant Neovim rename ordering from /tmp/lsp-cpp.log without
    // any server-side WorkspaceEdit prediction:
    //
    // 1. params.svh is open with the old typedef spelling.
    // 2. Neovim opens memory.sv as part of applying edits, initially with the
    //    old on-disk text.
    // 3. Neovim sends didChange for params.svh.
    // 4. Neovim sends didChange for memory.sv.
    //
    // The final memory.sv parse must see the open, unsaved params.svh overlay;
    // otherwise its visible `states_t` tokens remain unresolved and references
    // from the typedef declaration only return the declaration itself.
    analyzer.open(header_uri, disk_header);
    analyzer.open(use_uri, disk_use);
    analyzer.change(header_uri, open_header);
    analyzer.change(use_uri, open_use);

    const auto [line, col] = find_position(open_header, "states_t");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 3);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 4 && ref.col == 2;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == use_uri && ref.line == 3 && ref.col == 4;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == use_uri && ref.line == 4 && ref.col == 24;
    }));

    std::filesystem::remove(use_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: typedef struct fields with same name stay separate", "[references]") {
    const std::string text = R"(typedef struct {
    logic [7:0] addr;
    logic       valid;
} packet_wo_data_t;

typedef struct {
    logic signed [7:0] addr;
    logic        [31:0] data;
    logic               valid;
} packet_ta;
)";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_typedef_struct_fields.sv";
    analyzer.open(uri, text);

    const auto [wo_line, wo_col] = find_position(text, "addr;");
    auto refs = analyzer.find_references(uri, wo_line, wo_col, true);
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 16);

    const auto [packet_ta_line, packet_ta_col] = find_position_after(text, "addr;", "} packet_wo_data_t;");
    refs = analyzer.find_references(uri, packet_ta_line, packet_ta_col, true);
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 6);
    CHECK(refs[0].col == 23);
}

TEST_CASE("references: enum members include declaration and uses", "[references]") {
    const std::string text = R"(typedef enum logic [1:0] {
    IDLE,
    BUSY
} state_t;

module top;
    state_t state;
    always_comb begin
        state = BUSY;
    end
endmodule
)";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_enum_members.sv";
    analyzer.open(uri, text);

    const auto [line, col] = find_position(text, "BUSY");
    const auto refs = analyzer.find_references(uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 2);
    CHECK(refs[0].col == 4);
    CHECK(refs[1].uri == uri);
    CHECK(refs[1].line == 8);
    CHECK(refs[1].col == 16);
}

TEST_CASE("references: struct and union member accesses use typedef-field SymbolID",
          "[references]") {
    const std::string text = R"(typedef struct {
    logic [7:0] addr;
    logic       valid;
} packet_t;

typedef union {
    logic [7:0] addr;
    logic [7:0] code;
} choice_t;

module top;
    packet_t pkt;
    choice_t choice;
    always_comb begin
        pkt.addr = '0;
        choice.addr = '0;
    end
endmodule
)";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_struct_union_members.sv";
    analyzer.open(uri, text);

    auto [line, col] = find_position_after(text, "addr", "pkt.");
    auto refs = analyzer.find_references(uri, line, col, true);
    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[0].col == 16);
    CHECK(refs[1].uri == uri);
    CHECK(refs[1].line == 14);
    CHECK(refs[1].col == 12);

    auto choice_pos = find_position_after(text, "addr", "choice.");
    line = choice_pos.first;
    col = choice_pos.second;
    refs = analyzer.find_references(uri, line, col, true);
    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == uri);
    CHECK(refs[0].line == 6);
    CHECK(refs[0].col == 16);
    CHECK(refs[1].uri == uri);
    CHECK(refs[1].line == 15);
    CHECK(refs[1].col == 15);
}

TEST_CASE("references: included struct field use survives duplicate object declaration",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_include_struct_field";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "top.sv";

    const std::string header = R"(typedef struct packed {
    logic valid;
    logic [3:0] id;
    logic [31:0] data;
} fifo_entry_t;
)";
    const std::string top = R"(`include "params.svh"
module top(output logic test);
    fifo_entry_t test;
    always_comb begin
        test.id = 1;
    end
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string header_uri = uri_from_path(header_path);
    analyzer.open(header_uri, header);

    const auto [line, col] = find_position_after(header, "id;", "[3:0]");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].uri == header_uri);
    CHECK(refs[0].line == 2);
    CHECK(refs[0].col == 16);
    CHECK(refs[1].uri == uri_from_path(top_path));
    CHECK(refs[1].line == 4);
    CHECK(refs[1].col == 13);

    std::filesystem::remove(top_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: included class method declaration matches closed member call",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     "lazyverilog_refs_include_class_method";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "memory_top.sv";

    const std::string header = R"(class Packet;
    int data;
    task req_data();
    endtask
endclass
)";
    const std::string top = R"(`include "params.svh"

module memory_top;
    always_comb begin
        Packet p;
        p.req_data();
    end
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string header_uri = uri_from_path(header_path);
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(header_uri, header);

    const auto [line, col] = find_position(header, "req_data");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 2 && ref.col == 9;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 5 && ref.col == 10;
    }));

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package class field declaration matches closed member access",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     "lazyverilog_refs_package_class_field";
    std::filesystem::create_directories(dir);

    const auto pkg_path = dir / "pkt_pkg.sv";
    const auto top_path = dir / "memory_top.sv";

    const std::string pkg = R"(package pkt_pkg;
    class Packet;
        int data;
        task req_data();
        endtask
    endclass
endpackage
)";
    const std::string top = R"(module memory_top;
    import pkt_pkg::*;
    always_comb begin
        Packet p;
        p.data = 1;
        p.req_data();
    end
endmodule
)";

    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << pkg;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string(), top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string pkg_uri = uri_from_path(pkg_path);
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(pkg_uri, pkg);

    const auto [line, col] = find_position(pkg, "data");
    const auto refs = analyzer.find_references(pkg_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == pkg_uri && ref.line == 2 && ref.col == 12;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 4 && ref.col == 10;
    }));

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

namespace {

// pkt_base.sv / pkt_child.sv from demo/, the smallest two-file inheritance
// fixture: `pkt_child extends pkt_base` and reaches `depth` without qualifying
// it.  Both files are project files; neither is open unless a test opens it.
struct InheritanceFixture {
    std::filesystem::path dir;
    std::filesystem::path base_path;
    std::filesystem::path child_path;
    std::string base_text;
    std::string child_text;
};

static InheritanceFixture make_inheritance_fixture(const std::string& name) {
    InheritanceFixture fx;
    fx.dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::create_directories(fx.dir);
    fx.base_path = fx.dir / "pkt_base.sv";
    fx.child_path = fx.dir / "pkt_child.sv";

    fx.base_text = R"(class pkt_base;
    int depth;

    function void apply();
    endfunction
endclass
)";
    fx.child_text = R"(class pkt_child extends pkt_base;
    function void bump();
        depth = depth + 1;
        apply();
    endfunction
endclass
)";

    {
        std::ofstream out(fx.base_path);
        REQUIRE(out.good());
        out << fx.base_text;
    }
    {
        std::ofstream out(fx.child_path);
        REQUIRE(out.good());
        out << fx.child_text;
    }
    return fx;
}

static void remove_inheritance_fixture(const InheritanceFixture& fx) {
    std::filesystem::remove(fx.base_path);
    std::filesystem::remove(fx.child_path);
    std::filesystem::remove(fx.dir);
}

} // namespace

TEST_CASE("references: base class declaration finds an extends clause in another file",
          "[references][inheritance]") {
    // `rename` is built on this list, so a miss here silently leaves
    // `class pkt_child extends pkt_base;` pointing at a name that no longer
    // exists.
    const auto fx = make_inheritance_fixture("lazyverilog_refs_extends_clause");

    Analyzer analyzer;
    analyzer.set_extra_files({fx.base_path.string(), fx.child_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string base_uri = uri_from_path(fx.base_path);
    const std::string child_uri = uri_from_path(fx.child_path);
    analyzer.open(base_uri, fx.base_text);

    const auto [line, col] = find_position(fx.base_text, "pkt_base");
    const auto refs = analyzer.find_references(base_uri, line, col, true);

    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == base_uri && ref.line == 0;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == child_uri && ref.line == 0 &&
               ref.col == (int)fx.child_text.find("pkt_base");
    }));

    remove_inheritance_fixture(fx);
}

TEST_CASE("references: base class field declaration finds inherited uses in another file",
          "[references][inheritance]") {
    // `depth` inside pkt_child is an unqualified inherited field access, which
    // go-to-definition already walks the `extends` chain for.  References has to
    // agree, or rename drops every derived-class use.
    const auto fx = make_inheritance_fixture("lazyverilog_refs_inherited_field");

    Analyzer analyzer;
    analyzer.set_extra_files({fx.base_path.string(), fx.child_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string base_uri = uri_from_path(fx.base_path);
    const std::string child_uri = uri_from_path(fx.child_path);
    analyzer.open(base_uri, fx.base_text);

    const auto [line, col] = find_position(fx.base_text, "depth");
    const auto refs = analyzer.find_references(base_uri, line, col, true);

    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == base_uri && ref.line == 1;
    }));
    const auto child_uses = std::count_if(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == child_uri && ref.line == 2;
    });
    CHECK(child_uses == 2); // `depth = depth + 1;`

    remove_inheritance_fixture(fx);
}

TEST_CASE("references: base class method declaration finds inherited calls in another file",
          "[references][inheritance]") {
    const auto fx = make_inheritance_fixture("lazyverilog_refs_inherited_method");

    Analyzer analyzer;
    analyzer.set_extra_files({fx.base_path.string(), fx.child_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string base_uri = uri_from_path(fx.base_path);
    const std::string child_uri = uri_from_path(fx.child_path);
    analyzer.open(base_uri, fx.base_text);

    const auto [line, col] = find_position(fx.base_text, "apply");
    const auto refs = analyzer.find_references(base_uri, line, col, true);

    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == base_uri && ref.line == 3;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == child_uri && ref.line == 3;
    }));

    remove_inheritance_fixture(fx);
}

TEST_CASE("references: method-local stays scoped when its own file is indexed",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_method_local";
    std::filesystem::create_directories(dir);

    const auto drv_path = dir / "drv.sv";
    const auto lib_path = dir / "lib.sv";

    const std::string drv = R"(class my_driver;
    task run_phase();
        int item;
        item = 1;
    endtask
endclass
)";
    const std::string lib = R"(module lib;
    initial begin
        int item;
        item = 2;
    end
endmodule
)";

    {
        std::ofstream out(drv_path);
        REQUIRE(out.good());
        out << drv;
    }
    {
        std::ofstream out(lib_path);
        REQUIRE(out.good());
        out << lib;
    }

    Analyzer analyzer;
    // The open file is in the filelist too, so it has a closed shard of its own
    // that offers a weak `name:item` identity for this method-local.
    analyzer.set_extra_files({drv_path.string(), lib_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string drv_uri = uri_from_path(drv_path);
    analyzer.open(drv_uri, drv);

    const auto [line, col] = find_position(drv, "item;");
    const auto refs = analyzer.find_references(drv_uri, line, col, true);

    CHECK(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == drv_uri);

    std::filesystem::remove(drv_path);
    std::filesystem::remove(lib_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package class method declaration matches closed member call",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     "lazyverilog_refs_package_class_method";
    std::filesystem::create_directories(dir);

    const auto pkg_path = dir / "pkt_pkg.sv";
    const auto top_path = dir / "memory_top.sv";

    const std::string pkg = R"(package pkt_pkg;
    class Packet;
        int data;
        task req_data();
        endtask
    endclass
endpackage
)";
    const std::string top = R"(module memory_top;
    import pkt_pkg::*;
    always_comb begin
        Packet p;
        p.data = 1;
        p.req_data();
    end
endmodule
)";

    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << pkg;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string(), top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string pkg_uri = uri_from_path(pkg_path);
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(pkg_uri, pkg);

    const auto [line, col] = find_position(pkg, "req_data");
    const auto refs = analyzer.find_references(pkg_uri, line, col, true);

    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == pkg_uri && ref.line == 3;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 5 && ref.col == 10;
    }));

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: included header declarations bridge unresolved includer names",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     "lazyverilog_refs_include_symbol_bridge";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "memory_top.sv";

    const std::string header = R"(typedef enum logic [1:0] {
    IDLE,
    RUN
} state_t;

typedef struct packed {
    logic valid;
} packet_t;

class Packet;
    int data;
endclass

parameter int DATA_WIDTH = 32;
logic [3:0] global_arr;
)";
    const std::string top = R"(`include "params.svh"

module memory_top;
    state_t state;
    packet_t pkt;
    Packet p;
    logic [DATA_WIDTH-1:0] bus;

    initial begin
        state = RUN;
        bus = global_arr[0];
        bus = pkt.valid;
        p.data = bus;
    end
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string header_uri = uri_from_path(header_path);
    const std::string top_uri = uri_from_path(top_path);
    analyzer.open(header_uri, header);

    auto has_top_reference = [&](std::string_view declaration_needle,
                                 std::string_view use_needle) {
        const auto [decl_line, decl_col] = find_position(header, declaration_needle);
        const auto [use_line, use_col] = find_position(top, use_needle);
        const auto refs = analyzer.find_references(header_uri, decl_line, decl_col, false);
        return std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
            return ref.uri == top_uri && ref.line == use_line && ref.col == use_col;
        });
    };

    // Each declaration lives in the standalone opened header, while each use is
    // in a closed project shard that only sees the declarations through
    // `include.  If the includer cannot classify a token precisely, it records
    // `name:<identifier>`; find-references must bridge those unresolved names
    // only for shards that actually include the declaration source file.
    CHECK(has_top_reference("state_t;", "state_t state"));
    CHECK(has_top_reference("RUN", "RUN"));
    CHECK(has_top_reference("packet_t;", "packet_t pkt"));
    CHECK(has_top_reference("valid;", "valid"));
    CHECK(has_top_reference("Packet;", "Packet p"));
    CHECK(has_top_reference("data;", "data ="));
    CHECK(has_top_reference("DATA_WIDTH", "DATA_WIDTH"));
    CHECK(has_top_reference("global_arr", "global_arr"));

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: included subroutine declaration matches closed includer call",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     "lazyverilog_refs_include_subroutine_decl";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "memory_top.sv";

    const std::string header = R"(task add_number();
endtask
)";
    const std::string top = R"(`include "params.svh"

module memory_top;
    initial begin
        add_number();
    end
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({top_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string header_uri = uri_from_path(header_path);
    analyzer.open(header_uri, header);

    const auto [line, col] = find_position(header, "add_number");
    const auto refs = analyzer.find_references(header_uri, line, col, true);

    const std::string top_uri = uri_from_path(top_path);
    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 0 && ref.col == 5;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 4 && ref.col == 8;
    }));

    std::filesystem::remove(header_path);
    std::filesystem::remove(top_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: included-header occurrences keep their actual source URI",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_include_uri";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto closed_path = dir / "closed.sv";
    const auto top_path = dir / "top.sv";

    const std::string header = R"(task add_number(
    input int a,
    input int b,
    output int result
);
    result = a + b;
endtask
)";
    // Line 0 intentionally contains a different identifier.  Before reference
    // entries carried their actual URI, a token from params.svh line 0 could be
    // reported against this parsed shard and appear to point at `address`.
    const std::string closed = R"(`include "params.svh"
module closed;
    input int address;
endmodule
)";
    const std::string top = R"(`include "params.svh"
module top;
    initial add_number();
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(closed_path);
        REQUIRE(out.good());
        out << closed;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({closed_path.string()});
    analyzer.wait_for_background_index_idle();

    const auto snapshots = analyzer.extra_index_snapshot_ptr();
    REQUIRE(snapshots != nullptr);
    // The including file's shard plus the header's own shard.  Header
    // occurrences are indexed once, under the header, so look across shards
    // rather than inside the includer's.
    REQUIRE(snapshots->size() == 2);
    REQUIRE(std::ranges::any_of(*snapshots, [&](const ExtraIndexInfo& info) {
        return info.uri == uri_from_path(header_path) && info.index_ref().names &&
               info.index_ref().names->find("add_number") != names::kNone;
    }));

    const std::string top_uri = uri_from_path(top_path);
    const std::string closed_uri = uri_from_path(closed_path);
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position(top, "add_number();");
    const auto refs = analyzer.find_references(top_uri, line, col, true);

    const std::string header_uri = uri_from_path(header_path);
    REQUIRE(refs.size() == 2);
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == header_uri && ref.line == 0 && ref.col == 5;
    }));
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == top_uri && ref.line == 2 && ref.col == 12;
    }));
    for (const auto& ref : refs)
        CHECK(ref.uri != closed_uri);

    std::filesystem::remove(top_path);
    std::filesystem::remove(closed_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: included typedef declaration keeps header URI", "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_include_typedef";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto includer_path = dir / "memory.sv";

    const std::string header = R"(typedef enum logic [1:0] {
    IDLE,
    FETCH,
    EXECUTE,
    ERROR
} state_t;
)";
    const std::string includer = R"(`include "params.svh"
module memory;
    logic unrelated;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(includer_path);
        REQUIRE(out.good());
        out << includer;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({includer_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string header_uri = uri_from_path(header_path);
    const std::string includer_uri = uri_from_path(includer_path);
    analyzer.open(header_uri, header);

    const auto snapshots = analyzer.extra_index_snapshot_ptr();
    REQUIRE(snapshots != nullptr);
    REQUIRE(snapshots->size() == 2);
    REQUIRE(std::ranges::any_of(*snapshots, [&](const ExtraIndexInfo& info) {
        return info.uri == header_uri && info.index_ref().names &&
               info.index_ref().names->find("state_t") != names::kNone;
    }));

    const auto [line, col] = find_position(header, "} state_t;");
    const auto refs = analyzer.find_references(header_uri, line, col + 2, true);

    REQUIRE(refs.size() == 1);
    CHECK(refs[0].uri == header_uri);
    CHECK(refs[0].line == 5);
    CHECK(refs[0].col == 2);
    CHECK(refs[0].uri != includer_uri);

    std::filesystem::remove(includer_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package parameter declaration finds qualified uses", "[references]") {
    const std::string text = R"(package p1;
    parameter int WIDTH = 8;
endpackage

module top;
    logic [p1::WIDTH-1:0] data;
    logic [p1::WIDTH-1:0] more;
endmodule
)";

    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_pkg_param.sv";
    analyzer.open(uri, text);

    // Invoke from the declaration itself.
    auto [line, col] = find_position_after(text, "WIDTH", "parameter int ");
    auto refs = analyzer.find_references(uri, line, col, true);

    // Declaration plus both qualified uses.
    REQUIRE(refs.size() == 3);
    for (const auto& ref : refs)
        CHECK(ref.uri == uri);
    CHECK(refs[0].line == 1);
    CHECK(refs[1].line == 5);
    CHECK(refs[2].line == 6);
}

TEST_CASE("references: module signal excludes same-named included struct field",
          "[references]") {
    const auto dir =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_include_struct_field_shadow";
    std::filesystem::create_directories(dir);

    const auto header_path = dir / "params.svh";
    const auto top_path = dir / "top.sv";

    const std::string header = R"(typedef struct packed {
    state_t state;
} a_t;

typedef enum logic [1:0] {
    IDLE,
    FETCH
} state_t;
)";
    const std::string top = R"(module top;
`include "params.svh"
state_t state;
endmodule
)";

    {
        std::ofstream out(header_path);
        REQUIRE(out.good());
        out << header;
    }
    {
        std::ofstream out(top_path);
        REQUIRE(out.good());
        out << top;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({header_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string top_uri = uri_from_path(top_path);
    const std::string header_uri = uri_from_path(header_path);
    analyzer.open(top_uri, top);

    const auto [line, col] = find_position_after(top, "state", "state_t ");
    const auto refs = analyzer.find_references(top_uri, line, col, true);

    CHECK(std::none_of(refs.begin(), refs.end(),
                       [&](const Location& ref) { return ref.uri == header_uri; }));
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].uri == top_uri);
    CHECK(refs[0].line == 2);

    std::filesystem::remove(top_path);
    std::filesystem::remove(header_path);
    std::filesystem::remove(dir);
}

TEST_CASE("references: package members are found in files that import them", "[references]") {
    const auto pkg = write_temp_sv("lazyverilog_refs_import_pkg.sv",
                                   "package common_pkg;\n"
                                   "typedef int my_int_t;\n"
                                   "typedef enum int { RED, GREEN } color_e;\n"
                                   "localparam int WIDTH = 8;\n"
                                   "function void foo();\n"
                                   "endfunction\n"
                                   "class my_cls;\n"
                                   "endclass\n"
                                   "endpackage\n");
    const auto use = write_temp_sv("lazyverilog_refs_import_use.sv",
                                   "module top;\n"
                                   "import common_pkg::*;\n"
                                   "    my_int_t x;\n"
                                   "    color_e c = RED;\n"
                                   "    logic [WIDTH-1:0] bus;\n"
                                   "    my_cls handle;\n"
                                   "    initial begin\n"
                                   "        foo();\n"
                                   "    end\n"
                                   "endmodule\n");
    const std::string pkg_uri = uri_from_path(pkg);
    const std::string use_uri = uri_from_path(use);
    auto read = [](const std::filesystem::path& path) {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };

    // Every package member kind must reach its use site, whether the importing
    // file is an open buffer or only a closed project shard.
    auto uses_in_importer = [&](int line, int col, bool open_importer) {
        Analyzer analyzer;
        analyzer.set_extra_files({pkg.string(), use.string()});
        analyzer.wait_for_background_index_idle();
        analyzer.open(pkg_uri, read(pkg));
        if (open_importer)
            analyzer.open(use_uri, read(use));
        int found = 0;
        for (const auto& ref : analyzer.find_references(pkg_uri, line, col, true)) {
            if (ref.uri == use_uri)
                ++found;
        }
        return found;
    };

    for (bool open_importer : {false, true}) {
        CHECK(uses_in_importer(1, 12, open_importer) == 1);  // typedef my_int_t
        CHECK(uses_in_importer(2, 21, open_importer) == 1);  // enum member RED
        CHECK(uses_in_importer(3, 18, open_importer) == 1);  // localparam WIDTH
        CHECK(uses_in_importer(4, 14, open_importer) == 1);  // function foo
        CHECK(uses_in_importer(6, 6, open_importer) == 1);   // class my_cls
    }

    // Starting from the use site must find the same pair.  The declaration
    // lives in a closed shard here, so this exercises the index-only recovery.
    {
        Analyzer analyzer;
        analyzer.set_extra_files({pkg.string(), use.string()});
        analyzer.wait_for_background_index_idle();
        analyzer.open(use_uri, read(use));
        const auto refs = analyzer.find_references(use_uri, 7, 9, true);
        CHECK(refs.size() == 2);
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [&](const Location& r) { return r.uri == pkg_uri && r.line == 4; }));
    }

    // An unrelated file that does not import the package must not be rewritten.
    {
        const auto other = write_temp_sv("lazyverilog_refs_import_other.sv", "module other;\n"
                                                                            "    int foo;\n"
                                                                            "    initial foo = 1;\n"
                                                                            "endmodule\n");
        Analyzer analyzer;
        analyzer.set_extra_files({pkg.string(), use.string(), other.string()});
        analyzer.wait_for_background_index_idle();
        analyzer.open(pkg_uri, read(pkg));
        for (const auto& ref : analyzer.find_references(pkg_uri, 4, 14, true))
            CHECK(ref.uri != uri_from_path(other));
        std::filesystem::remove(other);
    }

    std::filesystem::remove(pkg);
    std::filesystem::remove(use);
}

TEST_CASE("references: identifiers inside macro arguments are occurrences", "[references][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_macro_arg.sv";
    analyzer.open(uri, "`define LOG(MSG, LVL) $display(MSG)\n"
                       "`define ID(X) X\n"
                       "module top;\n"
                       "    int item;\n"
                       "    initial begin\n"
                       "        `LOG($sformatf(\"%0d\", item), 1)\n"
                       "        $display(item);\n"
                       "        item = `ID(item);\n"
                       "    end\n"
                       "endmodule\n");

    auto has = [](const std::vector<Location>& refs, int line, int col) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& r) { return r.line == line && r.col == col; });
    };

    // Rename has to rewrite the names the user typed as macro arguments too;
    // skipping them leaves the call sites referring to a name that is gone.
    for (auto [line, col] : {std::pair{3, 8}, std::pair{5, 30}}) {
        const auto refs = analyzer.find_references(uri, line, col, true);
        CHECK(refs.size() == 5);
        CHECK(has(refs, 3, 8));   // declaration
        CHECK(has(refs, 5, 30));  // nested inside `LOG's argument
        CHECK(has(refs, 6, 17));  // ordinary use
        CHECK(has(refs, 7, 8));   // ordinary use
        CHECK(has(refs, 7, 19));  // `ID's argument, the macro's whole expansion
    }

    // The invocation itself is still a reference to the macro, recorded once at
    // the name the user wrote rather than at the argument's expansion.
    const auto log_refs = analyzer.find_references(uri, 5, 10, true);
    CHECK(log_refs.size() == 2);
    CHECK(has(log_refs, 0, 8));
    CHECK(has(log_refs, 5, 9));

    const auto id_refs = analyzer.find_references(uri, 7, 16, true);
    CHECK(id_refs.size() == 2);
    CHECK(has(id_refs, 1, 8));
    CHECK(has(id_refs, 7, 16));
}

TEST_CASE("references: every macro usage slang expands is recorded under its own name",
          "[references][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_macro_refs.sv";
    analyzer.open(uri, "`define EMPTY\n"
                       "`define INNER 1\n"
                       "`define OUTER `INNER\n"
                       "`define TMP 2\n"
                       "module top;\n"
                       "    `EMPTY\n"
                       "    localparam int A = `OUTER;\n"
                       "    localparam int B = `TMP;\n"
                       "`undef TMP\n"
                       "endmodule\n");

    auto has = [](const std::vector<Location>& refs, int line, int col) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& r) { return r.line == line && r.col == col; });
    };

    // Expands to no token at all, so nothing in the tree says it was used.
    const auto empty_refs = analyzer.find_references(uri, 0, 8, true);
    CHECK(empty_refs.size() == 2);
    CHECK(has(empty_refs, 5, 5));

    // `OUTER's first token comes out of `INNER's body: the usage is `OUTER's.
    const auto outer_refs = analyzer.find_references(uri, 2, 8, true);
    CHECK(outer_refs.size() == 2);
    CHECK(has(outer_refs, 6, 24));
    for (const auto& r : analyzer.find_references(uri, 1, 8, true))
        CHECK_FALSE(r.line == 6);

    // The `undef names the macro too, and rename has to rewrite it.
    const auto tmp_refs = analyzer.find_references(uri, 3, 8, true);
    CHECK(tmp_refs.size() == 3);
    CHECK(has(tmp_refs, 7, 24));
    CHECK(has(tmp_refs, 8, 7));
}

TEST_CASE("definition: a macro usage goes to the `define in effect where it is written",
          "[definition][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_def_macro_in_effect.sv";
    analyzer.open(uri, "`define W 8\n"
                       "module top;\n"
                       "    logic [`W-1:0] a;\n"
                       "`define W 16\n"
                       "    logic [`W-1:0] b;\n"
                       "`define T 1\n"
                       "    localparam int A = `T;\n"
                       "`undef T\n"
                       "endmodule\n");

    const auto first = analyzer.definition_of(uri, 2, 12);
    REQUIRE(first);
    CHECK(first->line == 0);
    const auto first_info = analyzer.symbol_at(uri, 2, 12);
    REQUIRE(first_info);
    CHECK(first_info->detail == "8");

    const auto second = analyzer.definition_of(uri, 4, 12);
    REQUIRE(second);
    CHECK(second->line == 3);

    // Gone from the table at the end of the file, but in effect at the usage.
    const auto undefd = analyzer.definition_of(uri, 6, 24);
    REQUIRE(undefd);
    CHECK(undefd->line == 5);
    const auto on_undef = analyzer.definition_of(uri, 7, 7);
    REQUIRE(on_undef);
    CHECK(on_undef->line == 5);
}

TEST_CASE("references: a macro usage written inside another macro's arguments",
          "[references][macro][macro-arg]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_macro_in_arg.sv";
    // Lines 9-10 redefine INNER after every usage: the usages still mean line 0's.
    analyzer.open(uri, "`define INNER 1\n"
                       "`define OUTER(x) (x + 1)\n"
                       "`define TWICE(x) (x + x)\n"
                       "`define NONE(x) 0\n"
                       "module m;\n"
                       "    localparam int A = `OUTER(`INNER);\n"
                       "    localparam int B = `OUTER(`OUTER(`OUTER(`INNER)));\n"
                       "    localparam int C = `TWICE(`INNER) + `NONE(`INNER);\n"
                       "endmodule\n"
                       "`undef INNER\n"
                       "`define INNER 2\n");

    auto has = [](const std::vector<Location>& refs, int line, int col) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& r) { return r.line == line && r.col == col; });
    };
    auto count_on = [](const std::vector<Location>& refs, int line) {
        return std::count_if(refs.begin(), refs.end(),
                             [&](const Location& r) { return r.line == line; });
    };

    // Once per written occurrence: the argument TWICE uses twice and the one
    // NONE never expands each count once.
    const auto inner_refs = analyzer.find_references(uri, 0, 8, true);
    CHECK(has(inner_refs, 5, 31));
    CHECK(has(inner_refs, 6, 45));
    CHECK(has(inner_refs, 7, 31));
    CHECK(has(inner_refs, 7, 47));
    CHECK(count_on(inner_refs, 5) == 1);
    CHECK(count_on(inner_refs, 6) == 1);
    CHECK(count_on(inner_refs, 7) == 2);

    // Every nested level of `OUTER, once each.
    const auto outer_refs = analyzer.find_references(uri, 1, 8, true);
    CHECK(has(outer_refs, 5, 24));
    CHECK(has(outer_refs, 6, 24));
    CHECK(has(outer_refs, 6, 31));
    CHECK(has(outer_refs, 6, 38));
    CHECK(count_on(outer_refs, 6) == 3);

    // From the usage itself: the same answer, so rename rewrites all of them.
    const auto from_usage = analyzer.find_references(uri, 5, 31, true);
    CHECK(from_usage.size() == inner_refs.size());
    CHECK(has(from_usage, 0, 8));
    const auto nested = analyzer.find_references(uri, 6, 38, true);
    CHECK(nested.size() == outer_refs.size());
    auto ident = analyzer.identifier_at(uri, 7, 47);
    REQUIRE(ident);
    CHECK(ident->name == "INNER");
    CHECK(ident->col == 47);

    // Definition and hover land on the `define in effect there.
    for (auto [line, col] : {std::pair{5, 31}, {6, 45}, {7, 31}, {7, 47}}) {
        CAPTURE(line, col);
        const auto def = analyzer.definition_of(uri, line, col);
        REQUIRE(def);
        CHECK(def->line == 0);
        const auto info = analyzer.symbol_at(uri, line, col);
        REQUIRE(info);
        CHECK(info->kind == "macro");
        CHECK(info->detail == "1");
    }
    const auto nested_def = analyzer.definition_of(uri, 6, 38);
    REQUIRE(nested_def);
    CHECK(nested_def->line == 1);
}

TEST_CASE("document highlight: a macro usage inside another macro's arguments",
          "[document-highlight][macro][macro-arg]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_highlight_macro_in_arg.sv";
    analyzer.open(uri, "`define INNER 1\n"
                       "`define OUTER(x) (x + 1)\n"
                       "module m;\n"
                       "    localparam int A = `OUTER(`INNER) + `INNER;\n"
                       "endmodule\n");
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(3, 31);
    const auto highlights = provide_document_highlight(analyzer, params);
    auto has = [&](int line, int col) {
        return std::any_of(highlights.begin(), highlights.end(), [&](const lsDocumentHighlight& h) {
            return h.range.start.line == line && h.range.start.character == col;
        });
    };
    CHECK(has(0, 8));
    CHECK(has(3, 31));
    CHECK(has(3, 41));
}

TEST_CASE("rename: a macro body identifier does not answer for the whole invocation",
          "[references][rename][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_rename_macro_body.sv";
    analyzer.open(uri, "`define uvm_info(ID, MSG, VERB) uvm_report_info(ID, MSG, VERB)\n"
                       "module top;\n"
                       "    int item;\n"
                       "    initial begin\n"
                       "        `uvm_info(\"DRV\", $sformatf(\"%0d\", item), UVM_MEDIUM)\n"
                       "    end\n"
                       "endmodule\n");

    const std::string call = "        `uvm_info(\"DRV\", $sformatf(\"%0d\", item), UVM_MEDIUM)";

    // The macro expands to a call to uvm_report_info.  That name is written in
    // the `define, not here, so it must not be what rename offers at a column
    // the user typed something else at.
    const int item_col = (int)call.find("item");
    auto on_arg = analyzer.identifier_at(uri, 4, item_col);
    REQUIRE(on_arg.has_value());
    CHECK(on_arg->name == "item");
    CHECK(on_arg->line == 4);
    CHECK(on_arg->col == item_col);

    // The invocation itself still renames as the macro.
    const int macro_col = (int)call.find("uvm_info");
    auto on_macro = analyzer.identifier_at(uri, 4, macro_col);
    REQUIRE(on_macro.has_value());
    CHECK(on_macro->name == "uvm_info");
    CHECK(on_macro->line == 4);
    CHECK(on_macro->col == macro_col);

    const auto macro_refs = analyzer.find_references(uri, 4, macro_col, true);
    CHECK(macro_refs.size() == 2);
    CHECK(std::any_of(macro_refs.begin(), macro_refs.end(),
                      [](const Location& r) { return r.line == 0 && r.col == 8; }));
    CHECK(std::any_of(macro_refs.begin(), macro_refs.end(), [&](const Location& r) {
        return r.line == 4 && r.col == macro_col;
    }));
}

TEST_CASE("references: a method-local reaches its uses inside macro arguments",
          "[references][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_method_local_macro.sv";
    analyzer.open(uri, "`define INFO(A) uvm_report_info(A)\n"
                       "class item_t;\n"
                       "    bit [7:0] addr;\n"
                       "endclass\n"
                       "class drv;\n"
                       "    task run();\n"
                       "        item_t item;\n"
                       "        get(item);\n"
                       "        `INFO(item)\n"
                       "        `INFO(item.addr)\n"
                       "    endtask\n"
                       "endclass\n");

    // A local declared inside a class method has no scope-qualified SymbolID,
    // so references come from the AST verification path rather than the index.
    // That path still has to place a macro argument where the user wrote it.
    const auto refs = analyzer.find_references(uri, 6, 15, true);
    CHECK(refs.size() == 4);
    auto has = [&](int line, int col) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& r) { return r.line == line && r.col == col; });
    };
    CHECK(has(6, 15));  // declaration
    CHECK(has(7, 12));  // ordinary use
    CHECK(has(8, 14));  // macro argument
    CHECK(has(9, 14));  // macro argument, object of a member access
}

TEST_CASE("references: an unresolved local name does not match other project files",
          "[references][rename]") {
    // The open file is listed in the filelist, as any real project file is, so
    // it also has a closed shard of its own.  That shard knows the local only as
    // `name:item`, which must not become a bridge to every unrelated `item`.
    const auto lib = write_temp_sv("lazyverilog_refs_local_lib.sv", "class other;\n"
                                                                   "    task run();\n"
                                                                   "        int item;\n"
                                                                   "        use(item);\n"
                                                                   "    endtask\n"
                                                                   "endclass\n");
    const std::string drv_text = "class drv;\n"
                                 "    task run();\n"
                                 "        int item;\n"
                                 "        get(item);\n"
                                 "    endtask\n"
                                 "endclass\n";
    const auto drv = write_temp_sv("lazyverilog_refs_local_drv.sv", drv_text);
    Analyzer analyzer;
    analyzer.set_extra_files({lib.string(), drv.string()});
    analyzer.wait_for_background_index_idle();

    const std::string drv_uri = uri_from_path(drv);
    analyzer.open(drv_uri, drv_text);

    const auto refs = analyzer.find_references(drv_uri, 2, 12, true);
    CHECK(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri == drv_uri);

    std::filesystem::remove(lib);
    std::filesystem::remove(drv);
}

TEST_CASE("references: a class field reaches its handle.field uses", "[references][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_member_access.sv";
    analyzer.open(uri, "class item;\n"
                       "    int addr;\n"
                       "endclass\n"
                       "module top;\n"
                       "    item it;\n"
                       "    initial begin\n"
                       "        it.addr = 1;\n"
                       "        $display(it.addr);\n"
                       "    end\n"
                       "endmodule\n");

    // On the declaration of `addr`.
    auto refs = analyzer.find_references(uri, 1, 8, true);
    CHECK(refs.size() == 3);

    std::vector<int> lines;
    for (const auto& ref : refs)
        lines.push_back(ref.line);
    std::sort(lines.begin(), lines.end());
    CHECK(lines == std::vector<int>{1, 6, 7});
}

TEST_CASE("references: an open file reachable through a symlinked path is not "
          "double-counted against its own closed shard",
          "[references]") {
    // A client can open a document through a symlinked directory while the
    // project filelist reaches the identical on-disk file through its
    // canonical path.  find_references()'s "skip the open file's own closed
    // shard" guard used to compare those two URI spellings as raw strings, so
    // it failed to recognize them as the same file and walked the shard
    // anyway -- doubling every result under a second, differently-spelled URI.
    namespace fs = std::filesystem;
    const auto real_dir = fs::temp_directory_path() / "lazyverilog_refs_symlink_real";
    const auto link_dir = fs::temp_directory_path() / "lazyverilog_refs_symlink_link";
    fs::remove(link_dir);
    fs::remove_all(real_dir);
    fs::create_directories(real_dir);
    std::error_code ec;
    fs::create_directory_symlink(real_dir, link_dir, ec);
    if (ec) {
        SUCCEED("symlinks unavailable on this platform");
        return;
    }

    const auto real_path = real_dir / "item.sv";
    {
        std::ofstream out(real_path);
        REQUIRE(out.good());
        out << "class item;\n"
               "    int addr;\n"
               "endclass\n"
               "module top;\n"
               "    item it;\n"
               "    initial begin\n"
               "        it.addr = 1;\n"
               "        $display(it.addr);\n"
               "    end\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({real_path.string()});
    analyzer.wait_for_background_index_idle();

    // Open through the uncanonicalized (symlinked) spelling on purpose --
    // uri_from_path() would canonicalize it away and hide the mismatch.
    const std::string uri = "file://" + (link_dir / "item.sv").string();
    analyzer.open(uri, "class item;\n"
                       "    int addr;\n"
                       "endclass\n"
                       "module top;\n"
                       "    item it;\n"
                       "    initial begin\n"
                       "        it.addr = 1;\n"
                       "        $display(it.addr);\n"
                       "    end\n"
                       "endmodule\n");

    auto refs = analyzer.find_references(uri, 1, 8, true);
    CHECK(refs.size() == 3);

    fs::remove(link_dir);
    fs::remove_all(real_dir);
}

TEST_CASE("references: package member is found through pkg::name qualification",
          "[references]") {
    // A file that qualifies states the owning package at the use site, so it
    // must be found whether or not it also imports the package.  Before this
    // was indexed, only importing files matched and renaming a package
    // parameter silently left every qualifying file behind.
    const std::string pkg =
        "package cfg_pkg;\n"
        "    parameter int TL_AW = 32;\n"
        "endpackage\n";
    const std::string importer =
        "import cfg_pkg::*;\n"
        "module importer;\n"
        "    logic [TL_AW-1:0] addr;\n"
        "endmodule\n";
    const std::string qualifier_a =
        "module qualifier_a;\n"
        "    logic [cfg_pkg::TL_AW-1:0] addr;\n"
        "endmodule\n";
    const std::string qualifier_b =
        "module qualifier_b;\n"
        "    localparam int W = cfg_pkg::TL_AW;\n"
        "endmodule\n";

    const auto pkg_path = write_temp_sv("lazyverilog_refs_scoped_pkg.sv", pkg);
    const auto importer_path = write_temp_sv("lazyverilog_refs_scoped_importer.sv", importer);
    const auto qa_path = write_temp_sv("lazyverilog_refs_scoped_qa.sv", qualifier_a);
    const auto qb_path = write_temp_sv("lazyverilog_refs_scoped_qb.sv", qualifier_b);

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string(), importer_path.string(), qa_path.string(),
                              qb_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string pkg_uri = uri_from_path(pkg_path);
    analyzer.open(pkg_uri, pkg);

    const auto [line, col] = find_position(pkg, "TL_AW");
    const auto refs = analyzer.find_references(pkg_uri, line, col, true);

    std::set<std::string> uris;
    for (const auto& ref : refs)
        uris.insert(ref.uri);

    CHECK(uris.count(pkg_uri) == 1);
    CHECK(uris.count(uri_from_path(importer_path)) == 1);
    CHECK(uris.count(uri_from_path(qa_path)) == 1);
    CHECK(uris.count(uri_from_path(qb_path)) == 1);
    CHECK(refs.size() == 4);

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(importer_path);
    std::filesystem::remove(qa_path);
    std::filesystem::remove(qb_path);
}

TEST_CASE("references: pkg::name search from a use site includes its own occurrence",
          "[references]") {
    const std::string pkg =
        "package cfg_pkg;\n"
        "    parameter int TL_AW = 32;\n"
        "endpackage\n";
    const std::string user =
        "module user;\n"
        "    logic [cfg_pkg::TL_AW-1:0] addr;\n"
        "endmodule\n";

    const auto pkg_path = write_temp_sv("lazyverilog_refs_scoped_self_pkg.sv", pkg);
    const auto user_path = write_temp_sv("lazyverilog_refs_scoped_self_user.sv", user);

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string(), user_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string user_uri = uri_from_path(user_path);
    analyzer.open(user_uri, user);

    const auto [line, col] = find_position(user, "cfg_pkg::TL_AW");
    const auto refs = analyzer.find_references(user_uri, line + 0, col + 9, true);

    bool has_self = false;
    for (const auto& ref : refs)
        if (ref.uri == user_uri && ref.line == 1)
            has_self = true;
    CHECK(has_self);
    CHECK(refs.size() == 2);

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(user_path);
}

TEST_CASE("references: pkg::name does not merge same-named members of other packages",
          "[references]") {
    const std::string pkg_a =
        "package pkg_a;\n"
        "    parameter int WIDTH = 8;\n"
        "endpackage\n";
    const std::string pkg_b =
        "package pkg_b;\n"
        "    parameter int WIDTH = 16;\n"
        "endpackage\n";
    const std::string user =
        "module user;\n"
        "    logic [pkg_a::WIDTH-1:0] a;\n"
        "    logic [pkg_b::WIDTH-1:0] b;\n"
        "endmodule\n";

    const auto a_path = write_temp_sv("lazyverilog_refs_scoped_pkg_a.sv", pkg_a);
    const auto b_path = write_temp_sv("lazyverilog_refs_scoped_pkg_b.sv", pkg_b);
    const auto user_path = write_temp_sv("lazyverilog_refs_scoped_two_pkg_user.sv", user);

    Analyzer analyzer;
    analyzer.set_extra_files({a_path.string(), b_path.string(), user_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string a_uri = uri_from_path(a_path);
    analyzer.open(a_uri, pkg_a);

    const auto [line, col] = find_position(pkg_a, "WIDTH");
    const auto refs = analyzer.find_references(a_uri, line, col, true);

    // pkg_a::WIDTH and its declaration only -- pkg_b::WIDTH is a different
    // symbol that happens to share a name.
    CHECK(refs.size() == 2);
    for (const auto& ref : refs)
        CHECK(ref.uri != uri_from_path(b_path));

    std::filesystem::remove(a_path);
    std::filesystem::remove(b_path);
    std::filesystem::remove(user_path);
}

TEST_CASE("rename: package member rewrites pkg::name qualified uses", "[references][rename]") {
    const std::string pkg =
        "package cfg_pkg;\n"
        "    parameter int TL_AW = 32;\n"
        "endpackage\n";
    const std::string user =
        "module user;\n"
        "    logic [cfg_pkg::TL_AW-1:0] addr;\n"
        "endmodule\n";

    const auto pkg_path = write_temp_sv("lazyverilog_rename_scoped_pkg.sv", pkg);
    const auto user_path = write_temp_sv("lazyverilog_rename_scoped_user.sv", user);

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string(), user_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string pkg_uri = uri_from_path(pkg_path);
    analyzer.open(pkg_uri, pkg);

    const auto [line, col] = find_position(pkg, "TL_AW");
    const auto refs = analyzer.find_references(pkg_uri, line, col, true);

    // Rename edits are the reference set, so a qualified use left out here is a
    // file the rename would silently break.
    bool touches_user = false;
    for (const auto& ref : refs)
        if (ref.uri == uri_from_path(user_path))
            touches_user = true;
    CHECK(touches_user);

    std::filesystem::remove(pkg_path);
    std::filesystem::remove(user_path);
}

// References from the module-level declaration used to list the shadowing
// generate-block declaration and its uses, and rename inherited that: renaming
// the outer signal rewrote a different signal inside the generate block.
TEST_CASE("references: a generate-block declaration is not reported for the outer signal",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_generate_shadow.sv";
    const std::string text = R"(module top;
  logic [7:0] dout;
  assign dout = 8'h0;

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

    // From the module-level declaration (line 1, 0-based).
    auto refs = analyzer.find_references(uri, 1, 14, true);
    for (const auto& ref : refs) {
        CAPTURE(ref.line);
        CHECK(ref.line < 7);
    }
    CHECK(refs.size() == 2);
}

// A declaration in an unnamed generate block had two identities, and only its
// uses carried the block's.  From the declaration, references found the
// declaration alone, so rename left every use with the old name.
TEST_CASE("references: an unnamed generate block's declaration finds its uses",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_unnamed_generate.sv";
    const std::string text = R"(module top #(parameter int N = 2) (input logic [N-1:0] a);
  if (N > 0) begin : g
    for (genvar i = 0; i < N; i++) begin
      logic prev, next;
      assign prev = a[i];
      assign next = prev;
    end
  end
endmodule
)";
    analyzer.open(uri, text);

    const auto lines_from = [&](int line, int col) {
        std::vector<int> lines;
        for (const auto& ref : analyzer.find_references(uri, line, col, true))
            lines.push_back(ref.line);
        std::sort(lines.begin(), lines.end());
        return lines;
    };
    const std::vector<int> prev{3, 4, 5};
    CHECK(lines_from(3, 12) == prev); // declaration
    CHECK(lines_from(4, 13) == prev); // use
    CHECK(lines_from(5, 20) == prev); // use
    const std::vector<int> next{3, 5};
    CHECK(lines_from(3, 18) == next); // second declarator of the same declaration
    CHECK(lines_from(5, 13) == next);
}

TEST_CASE("references: an unnamed generate block's declaration stays apart from the outer signal",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_unnamed_generate_shadow.sv";
    const std::string text = R"(module top;
  if (1) begin : g
    logic dout;
    assign dout = 1'b0;
    if (1) begin
      logic dout;
      assign dout = 1'b1;
    end
  end
endmodule
)";
    analyzer.open(uri, text);

    const auto lines_from = [&](int line, int col) {
        std::vector<int> lines;
        for (const auto& ref : analyzer.find_references(uri, line, col, true))
            lines.push_back(ref.line);
        std::sort(lines.begin(), lines.end());
        return lines;
    };
    const std::vector<int> outer{2, 3};
    const std::vector<int> inner{5, 6};
    CHECK(lines_from(2, 10) == outer);
    CHECK(lines_from(3, 11) == outer);
    CHECK(lines_from(5, 12) == inner);
    CHECK(lines_from(6, 13) == inner);
}

// A name declared through a macro body has its declaration at the `define.  A
// use at module level or in a named block reports it; in an unnamed generate
// block the declaration carried the enclosing scope's identity, or none at all,
// so references and rename from a use left the `define out.
TEST_CASE("references: a macro-body declaration in an unnamed generate block",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_unnamed_generate_macro.sv";
    const std::string text = R"(`define D logic x;
module top;
  if (1) begin : g
    if (1) begin
      `D
      assign x = 1'b0;
    end
  end
  if (1) begin
    `D
    assign x = 1'b1;
  end
endmodule
)";
    analyzer.open(uri, text);

    const auto spans_from = [&](int line, int col) {
        std::vector<std::pair<int, int>> spans;
        for (const auto& ref : analyzer.find_references(uri, line, col, true))
            spans.emplace_back(ref.line, ref.col);
        std::sort(spans.begin(), spans.end());
        return spans;
    };
    // Under a named block, and with none: each block's own use and the `define.
    CHECK(spans_from(5, 13) == std::vector<std::pair<int, int>>{{0, 16}, {5, 13}});
    CHECK(spans_from(10, 11) == std::vector<std::pair<int, int>>{{0, 16}, {10, 11}});
}

// Every expansion declares at the same `define.  Linking the unnamed block's
// declaration there must leave the module's and a named block's declarations
// of the same macro in place.
TEST_CASE("references: a macro expanded in an unnamed block and elsewhere",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_unnamed_generate_macro_shared.sv";
    const std::string text = R"(`define D logic x;
module top;
  `D
  assign x = 1'b0;
  if (1) begin : g
    `D
    assign x = 1'b1;
    if (1) begin
      `D
      assign x = 1'b0;
    end
  end
endmodule
)";
    analyzer.open(uri, text);

    const auto spans_from = [&](int line, int col) {
        std::vector<std::pair<int, int>> spans;
        for (const auto& ref : analyzer.find_references(uri, line, col, true))
            spans.emplace_back(ref.line, ref.col);
        std::sort(spans.begin(), spans.end());
        return spans;
    };
    CHECK(spans_from(3, 9) == std::vector<std::pair<int, int>>{{0, 16}, {3, 9}});
    CHECK(spans_from(6, 11) == std::vector<std::pair<int, int>>{{0, 16}, {6, 11}});
    CHECK(spans_from(9, 13) == std::vector<std::pair<int, int>>{{0, 16}, {9, 13}});
}

// Asking "who calls this?" from a method's declaration used to answer nothing,
// while asking from the out-of-body definition or from a call site worked.  The
// extern prototype is the declaration a UVM class body actually shows, so a
// rename started there silently did nothing.

// Asking "who calls this?" from a method's declaration used to answer nothing,
// while asking from the out-of-body definition or from a call site worked.  The
// extern prototype is the declaration a UVM class body actually shows, so a
// rename started there silently did nothing.
TEST_CASE("references: from an extern method prototype", "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_extern_proto.sv";
    analyzer.open(uri, R"(package p;
  class base_c;
    int unsigned tag;
    extern function void bump(int amount);
  endclass

  function void base_c::bump(int amount);
    tag += amount;
  endfunction
endpackage

module top;
  initial begin
    p::base_c obj = new();
    obj.bump(3);
  end
endmodule
)");

    // Cursor on the prototype's name (line 3, 0-based).
    auto refs = analyzer.find_references(uri, 3, 25, true);
    std::vector<int> lines;
    for (const auto& ref : refs)
        lines.push_back(ref.line);
    std::sort(lines.begin(), lines.end());

    CAPTURE(lines);
    CHECK(std::find(lines.begin(), lines.end(), 3) != lines.end());  // prototype
    CHECK(std::find(lines.begin(), lines.end(), 6) != lines.end());  // out-of-body body
    CHECK(std::find(lines.begin(), lines.end(), 14) != lines.end()); // call site
}

// A method declaration knows its callers only if the call sites carry the same
// identity.  `handle.method()` on a package class and `super.method()` were both
// left unresolved, so references started from the declaration returned only the
// declaration itself.

// A method declaration knows its callers only if the call sites carry the same
// identity.  `handle.method()` on a package class and `super.method()` were both
// left unresolved, so references started from the declaration returned only the
// declaration itself.
TEST_CASE("references: from a class method declaration reaches handle and super calls",
          "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_method_decl.sv";
    analyzer.open(uri, R"(package p;
  class base_c;
    virtual function string name();
      return "base";
    endfunction
  endclass
  class mid_c extends base_c;
  endclass
  class leaf_c extends mid_c;
    virtual function string name();
      string s = super.name();
      return s;
    endfunction
  endclass
endpackage

module top;
  initial begin
    p::leaf_c leaf = new();
    string nm;
    nm = leaf.name();
  end
endmodule
)");

    auto contains_line = [](const std::vector<Location>& refs, int line) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& loc) { return loc.line == line; });
    };

    // From the base class declaration: the override and the `super.name()` call.
    auto base_refs = analyzer.find_references(uri, 2, 28, true);
    CHECK(contains_line(base_refs, 2));
    CHECK(contains_line(base_refs, 10));

    // From the derived declaration: the `leaf.name()` call site.
    auto leaf_refs = analyzer.find_references(uri, 9, 28, true);
    CHECK(contains_line(leaf_refs, 9));
    CHECK(contains_line(leaf_refs, 20));
}

// `import p::*;` lets a file spell a package type without the `p::` prefix.
// Those unqualified uses were invisible to references and rename, so renaming
// the type left them pointing at a name that no longer exists.

// `import p::*;` lets a file spell a package type without the `p::` prefix.
// Those unqualified uses were invisible to references and rename, so renaming
// the type left them pointing at a name that no longer exists.
TEST_CASE("references: wildcard-imported package type used unqualified in another file",
          "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-refs-wildcard";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto pkg = dir / "p_pkg.sv";
    const auto qualified = dir / "user_qualified.sv";
    const auto wildcard = dir / "user_wildcard.sv";
    {
        std::ofstream out(pkg);
        out << "package p;\n  class leaf_c;\n  endclass\nendpackage\n";
    }
    {
        std::ofstream out(qualified);
        out << "module user_qualified;\n  p::leaf_c h1;\nendmodule\n";
    }
    {
        std::ofstream out(wildcard);
        out << "module user_wildcard;\n  import p::*;\n  leaf_c h2;\nendmodule\n";
    }
    // The same import written in the module *header*, which is where RTL and UVM
    // code usually puts it.
    const auto header_wildcard = dir / "user_header_wildcard.sv";
    {
        std::ofstream out(header_wildcard);
        out << "module user_header_wildcard\n  import p::*;\n(\n  input logic clk\n);\n"
               "  leaf_c h3;\nendmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg.string(), qualified.string(), wildcard.string(),
                              header_wildcard.string()});
    analyzer.wait_for_background_index_idle();

    const auto pkg_uri = uri_from_path(pkg);
    analyzer.open(pkg_uri, "package p;\n  class leaf_c;\n  endclass\nendpackage\n");

    auto refs = analyzer.find_references(pkg_uri, 1, 8, true);
    const auto wildcard_uri = uri_from_path(wildcard);
    const auto qualified_uri = uri_from_path(qualified);
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == qualified_uri; }));
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == wildcard_uri && l.line == 2; }));
    const auto header_uri = uri_from_path(header_wildcard);
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == header_uri && l.line == 5; }));

    std::filesystem::remove_all(dir);
}

// `g_lane[0].acc` names the block's own signal.  It used to be recorded as an
// occurrence of the enclosing module's same-named signal, so find-references
// merged the two and rename rewrote a different object.
TEST_CASE("references: an indexed generate path belongs to the block, not the module",
          "[references][hierarchy]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_indexed_generate.sv";
    analyzer.open(uri, "module gen_top;\n"
                       "  logic [31:0] acc;\n"
                       "  logic [31:0] o_sum;\n"
                       "  assign o_sum = g_lane[0].acc;\n"
                       "  for (genvar gi = 0; gi < 4; gi++) begin : g_lane\n"
                       "    logic [31:0] acc;\n"
                       "    always_comb acc = o_sum;\n"
                       "  end\n"
                       "  assign acc = o_sum;\n"
                       "endmodule\n");

    SECTION("the module signal keeps only its own uses") {
        const auto refs = analyzer.find_references(uri, 1, 15, true);
        CHECK(refs.size() == 2); // declaration + `assign acc = o_sum;`
        CHECK(std::none_of(refs.begin(), refs.end(),
                           [](const Location& l) { return l.line == 3; }));
    }

    SECTION("the block signal owns the hierarchical use, written above the block") {
        const auto refs = analyzer.find_references(uri, 5, 17, true);
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [](const Location& l) { return l.line == 3 && l.col == 27; }));
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [](const Location& l) { return l.line == 6; }));
    }
}

// `dut.g_lane[0].acc` names a signal inside the DUT.  The testbench's own
// same-named signal used to swallow it, because once every member-access
// attempt missed the token fell through to the plain "any signal with this
// name in this module" lookup — so renaming the testbench signal rewrote a
// signal in another module.  A name written after a dot belongs to its
// receiver; when that cannot be resolved, it belongs to nobody.
TEST_CASE("references: a hierarchical member is never claimed by the enclosing module",
          "[references][hierarchy]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-refs-hier-shadow";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto dut = dir / "lane_top.sv";
    const auto tb = dir / "lane_tb.sv";
    {
        std::ofstream out(dut);
        out << "module lane_top;\n"
               "  for (genvar i = 0; i < 2; i++) begin : g_lane\n"
               "    logic [31:0] acc;\n"
               "  end\n"
               "endmodule\n";
    }
    const std::string tb_text = "module lane_tb;\n"
                                "  logic [31:0] acc;\n"
                                "  lane_top dut ();\n"
                                "  initial $display(\"%0h %0h\", acc, dut.g_lane[0].acc);\n"
                                "endmodule\n";
    {
        std::ofstream out(tb);
        out << tb_text;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({dut.string(), tb.string()});
    analyzer.wait_for_background_index_idle();

    const auto tb_uri = uri_from_path(tb);
    analyzer.open(tb_uri, tb_text);

    // Cursor on the testbench's own `acc` declaration.
    const auto refs = analyzer.find_references(tb_uri, 1, 15, true);

    // Its own use, yes; the DUT's lane signal, never.
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [](const Location& l) { return l.line == 3 && l.col == 30; }));
    CHECK(std::none_of(refs.begin(), refs.end(),
                       [](const Location& l) { return l.line == 3 && l.col > 40; }));

    // And from the other end: the lane signal owns the testbench's use of it.
    const auto dut_uri = uri_from_path(dut);
    analyzer.open(dut_uri, "module lane_top;\n"
                           "  for (genvar i = 0; i < 2; i++) begin : g_lane\n"
                           "    logic [31:0] acc;\n"
                           "  end\n"
                           "endmodule\n");
    const auto lane_refs = analyzer.find_references(dut_uri, 2, 17, true);
    CHECK(std::any_of(lane_refs.begin(), lane_refs.end(), [&](const Location& l) {
        return l.uri == tb_uri && l.line == 3 && l.col > 40;
    }));
    CHECK(std::none_of(lane_refs.begin(), lane_refs.end(), [&](const Location& l) {
        return l.uri == tb_uri && l.line == 1;
    }));

    std::filesystem::remove_all(dir);
}

// An interface member reached from another file — `bus.gnt` through a modport
// port, `tb_bus.drive(...)` through an instance — was recorded by nothing, so
// find-references returned only the uses written inside the interface itself
// and rename left the rest of the design pointing at the old name.
TEST_CASE("references: interface members used through a port or an instance",
          "[references][interface]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-refs-interface";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto iface = dir / "bus_if.sv";
    const auto user = dir / "lane_unit.sv";
    const auto tb = dir / "tb_bus_top.sv";
    const std::string iface_text = "interface bus_if(input logic clk);\n"
                                   "  logic req;\n"
                                   "  logic gnt;\n"
                                   "  modport slave (input req, output gnt);\n"
                                   "  task automatic drive(input logic a);\n"
                                   "    req <= a;\n"
                                   "  endtask\n"
                                   "endinterface\n";
    {
        std::ofstream out(iface);
        out << iface_text;
    }
    {
        std::ofstream out(user);
        out << "module lane_unit(bus_if.slave bus, input logic ok);\n"
               "  assign bus.gnt = ok;\n"
               "endmodule\n";
    }
    {
        std::ofstream out(tb);
        out << "module tb_bus_top;\n"
               "  logic clk;\n"
               "  bus_if tb_bus (.clk(clk));\n"
               "  initial tb_bus.drive(1'b1);\n"
               "  class driver;\n"
               "    virtual bus_if vif;\n"
               "    task automatic run();\n"
               "      vif.drive(1'b1);\n"
               "      if (vif.gnt) $display(\"granted\");\n"
               "    endtask\n"
               "  endclass\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({iface.string(), user.string(), tb.string()});
    analyzer.wait_for_background_index_idle();

    const auto iface_uri = uri_from_path(iface);
    analyzer.open(iface_uri, iface_text);

    const auto user_uri = uri_from_path(user);
    const auto tb_uri = uri_from_path(tb);

    SECTION("a signal reached through a modport port") {
        auto refs = analyzer.find_references(iface_uri, 2, 8, true); // `gnt` declaration
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [&](const Location& l) { return l.uri == user_uri && l.line == 1; }));
    }

    SECTION("a task called through an instance") {
        auto refs = analyzer.find_references(iface_uri, 4, 17, true); // `drive` declaration
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [&](const Location& l) { return l.uri == tb_uri && l.line == 3; }));
    }

    // A virtual interface handle is a class property, so no module declares it;
    // the receiver has to be resolved against the class that does.
    SECTION("a task called through a virtual interface handle") {
        auto refs = analyzer.find_references(iface_uri, 4, 17, true); // `drive` declaration
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [&](const Location& l) { return l.uri == tb_uri && l.line == 7; }));
    }

    SECTION("a signal read through a virtual interface handle") {
        auto refs = analyzer.find_references(iface_uri, 2, 8, true); // `gnt` declaration
        CHECK(std::any_of(refs.begin(), refs.end(),
                          [&](const Location& l) { return l.uri == tb_uri && l.line == 8; }));
    }

    std::filesystem::remove_all(dir);
}

// A struct field is only recorded as `typedef_field::` by a shard that parsed
// the typedef.  A file that merely *uses* the struct recorded nothing for
// `handle.field`, so references from the declaration returned the declaration
// alone and rename left every use behind, broken.  Uses now carry the same
// kind-neutral `class_member::` alias that a foreign class member does.
TEST_CASE("references: struct field uses in other files, typedef in a package",
          "[references][struct]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-refs-struct-field";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto pkg = dir / "beat_pkg.sv";
    const auto wildcard = dir / "user_wildcard.sv";
    const auto qualified = dir / "user_qualified.sv";
    const std::string pkg_text = "package beat_pkg;\n"
                                 "  typedef struct packed {\n"
                                 "    logic [7:0] tag;\n"
                                 "    logic       vld;\n"
                                 "  } beat_t;\n"
                                 "endpackage\n";
    {
        std::ofstream out(pkg);
        out << pkg_text;
    }
    {
        std::ofstream out(wildcard);
        out << "module user_wildcard(output logic o_hit);\n"
               "  import beat_pkg::*;\n"
               "  beat_t r_beat;\n"
               "  assign o_hit = r_beat.vld;\n"
               "endmodule\n";
    }
    {
        // No import: the type is named qualified, which is just as common.
        std::ofstream out(qualified);
        out << "module user_qualified(output logic o_hit);\n"
               "  beat_pkg::beat_t r_beat;\n"
               "  assign o_hit = r_beat.vld;\n"
               "endmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg.string(), wildcard.string(), qualified.string()});
    analyzer.wait_for_background_index_idle();

    const auto pkg_uri = uri_from_path(pkg);
    analyzer.open(pkg_uri, pkg_text);

    // Cursor on the `vld` field declaration.
    auto refs = analyzer.find_references(pkg_uri, 3, 16, true);

    const auto wildcard_uri = uri_from_path(wildcard);
    const auto qualified_uri = uri_from_path(qualified);
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == wildcard_uri && l.line == 3; }));
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == qualified_uri && l.line == 2; }));
    CHECK(std::any_of(refs.begin(), refs.end(),
                      [&](const Location& l) { return l.uri == pkg_uri && l.line == 3; }));

    std::filesystem::remove_all(dir);
}

// A subroutine body and a named begin/end block are scopes of their own.  They
// used to share the enclosing module's SymbolID, so find-references from a
// module signal swallowed every same-named formal, local and block declaration,
// and rename then rewrote all of them as if they were one object.
TEST_CASE("references: module, block and subroutine scopes do not merge same-named signals",
          "[references][rename][scope]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lazyverilog_refs_scope_shadow.sv";
    analyzer.open(uri, "module top;\n"
                       "    logic [7:0] count;\n"
                       "    always_comb begin : proc_shadow\n"
                       "        logic [7:0] count;\n"
                       "        count = 8'hFF;\n"
                       "    end\n"
                       "    function automatic logic [7:0] f(input logic [7:0] count);\n"
                       "        return count + 8'd1;\n"
                       "    endfunction\n"
                       "    assign count = f(8'h0);\n"
                       "endmodule\n");

    SECTION("module-level signal keeps only its own uses") {
        const auto refs = analyzer.find_references(uri, 1, 16, true);
        CHECK(refs.size() == 2);
        for (const auto& ref : refs)
            CHECK((ref.line == 1 || ref.line == 9));
    }

    SECTION("named block local keeps only its own uses") {
        const auto refs = analyzer.find_references(uri, 3, 20, true);
        CHECK(refs.size() == 2);
        for (const auto& ref : refs)
            CHECK((ref.line == 3 || ref.line == 4));
    }

    SECTION("subroutine formal keeps only its own uses") {
        const auto refs = analyzer.find_references(uri, 6, 55, true);
        CHECK(refs.size() == 2);
        for (const auto& ref : refs)
            CHECK((ref.line == 6 || ref.line == 7));
    }

    SECTION("a use inside the subroutine resolves to the formal, not the module signal") {
        auto loc = analyzer.definition_of(uri, 7, 15);
        REQUIRE(loc.has_value());
        CHECK(loc->line == 6);
        CHECK(loc->col == 55);
    }
}

// find_references() once resolved the clicked declaration with a tree lookup
// called deliberately without extra files, then recovered from the compact
// shards for Generic and PackageMember targets only.  ClassMember — what `a.b`
// becomes — was missing from that chain, so target_def stayed null and the
// request returned nothing at all from the use site, even though
// go-to-definition on the same token answered and a search started from the
// declaration found the very same use.  Rename inherited the hole and returned
// an empty edit with no error.
TEST_CASE("references: a cross-file member answers from its use site",
          "[references][struct][class][interface]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-refs-crossfile-member";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    const auto pkg = dir / "nav_pkg.sv";
    const auto intf = dir / "nav_if.sv";
    const auto user = dir / "nav_user.sv";

    {
        std::ofstream out(pkg);
        out << "package nav_pkg;\n"
               "  typedef struct packed {\n"
               "    logic [7:0] tag;\n"
               "    logic       vld;\n"
               "  } beat_t;\n"
               "  class packet;\n"
               "    int depth;\n"
               "  endclass\n"
               "endpackage\n";
    }
    {
        std::ofstream out(intf);
        out << "interface nav_if;\n"
               "  logic gnt;\n"
               "endinterface\n";
    }

    const std::string user_text = "module nav_user (nav_if vif, output logic o_hit);\n"
                                  "  import nav_pkg::*;\n"
                                  "  beat_t r_beat;\n"
                                  "  packet p;\n"
                                  "  assign o_hit = r_beat.vld;\n"
                                  "  initial begin\n"
                                  "    p.depth = 7;\n"
                                  "    o_hit   = vif.gnt;\n"
                                  "  end\n"
                                  "endmodule\n";
    {
        std::ofstream out(user);
        out << user_text;
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg.string(), intf.string(), user.string()});
    analyzer.wait_for_background_index_idle();

    const auto user_uri = uri_from_path(user);
    const auto pkg_uri = uri_from_path(pkg);
    const auto intf_uri = uri_from_path(intf);
    analyzer.open(user_uri, user_text);

    auto has = [](const std::vector<Location>& refs, const std::string& uri, int line) {
        return std::any_of(refs.begin(), refs.end(),
                           [&](const Location& l) { return l.uri == uri && l.line == line; });
    };

    SECTION("a struct field whose typedef lives in a package") {
        const auto [line, col] = find_position_after(user_text, "vld", "r_beat.");
        auto refs = analyzer.find_references(user_uri, line, col, true);
        CHECK(has(refs, pkg_uri, 3));   // the declaration
        CHECK(has(refs, user_uri, 4));  // the use under the cursor
    }

    SECTION("a class field whose class lives in a package") {
        const auto [line, col] = find_position_after(user_text, "depth", "p.");
        auto refs = analyzer.find_references(user_uri, line, col, true);
        CHECK(has(refs, pkg_uri, 6));
        CHECK(has(refs, user_uri, 6));
    }

    SECTION("an interface signal reached through a port") {
        const auto [line, col] = find_position_after(user_text, "gnt", "vif.");
        auto refs = analyzer.find_references(user_uri, line, col, true);
        CHECK(has(refs, intf_uri, 1));
        CHECK(has(refs, user_uri, 7));
    }

    SECTION("rename from the use site rewrites the declaration too") {
        const auto [line, col] = find_position_after(user_text, "vld", "r_beat.");
        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = user_uri;
        params.position = lsPosition(line, col);
        params.newName = "valid";

        auto edit = provide_rename(analyzer, params);
        REQUIRE(edit.changes.has_value());
        // Renaming a field from a use site must reach the declaration in the
        // other file, not just the token under the cursor.
        CHECK(edit.changes->contains(pkg_uri));
        CHECK(edit.changes->contains(user_uri));
    }

    std::filesystem::remove_all(dir);
}

// Two cursor positions returned a *partial* result — a plausible-looking,
// non-empty list missing the declaration and the sibling uses — and rename then
// rewrote only that subset, breaking compilation with no warning.  From an
// `extends` clause the search matched a single token, so renaming a class left
// its declaration behind and the derived class extended a name that no longer
// existed.  From an inherited member used unqualified in the derived class the
// search saw only that class's own uses, because the clicked token carries the
// kind-neutral `class_member::<deriving class>::<name>` alias rather than the
// declaring class's identity.
TEST_CASE("references: an inherited member and an extends clause reach their declaration",
          "[references][rename][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_inherited_member.sv";
    const std::string text = "package inh_pkg;\n"
                             "  class base_c;\n"
                             "    int depth;\n"
                             "    function void reset_base();\n"
                             "      depth = 0;\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "  class child_c extends base_c;\n"
                             "    function void bump();\n"
                             "      depth = depth + 1;\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "  class other_c;\n"
                             "    base_c handle;\n"
                             "    function void go();\n"
                             "      handle.depth = 9;\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "endpackage\n";
    analyzer.open(uri, text);

    auto lines_of = [](const std::vector<Location>& refs) {
        std::set<int> out;
        for (const auto& l : refs)
            out.insert(l.line);
        return out;
    };

    SECTION("an inherited member used in the derived class finds the whole symbol") {
        const auto [line, col] = find_position_after(text, "depth", "void bump();");
        auto refs = analyzer.find_references(uri, line, col, true);
        const auto seen = lines_of(refs);
        CHECK(seen.count(2) == 1);   // the declaration in the base class
        CHECK(seen.count(4) == 1);   // a use in the base class
        CHECK(seen.count(9) == 1);   // the uses under and beside the cursor
        CHECK(seen.count(15) == 1);  // the `handle.depth` use in a third class
    }

    SECTION("a class name in an extends clause finds the declaration") {
        const auto [line, col] = find_position_after(text, "base_c", "class child_c extends ");
        auto refs = analyzer.find_references(uri, line, col, true);
        const auto seen = lines_of(refs);
        CHECK(seen.count(1) == 1);   // `class base_c;`
        CHECK(seen.count(7) == 1);   // the extends clause itself
        CHECK(seen.count(13) == 1);  // `base_c handle;`
    }

    SECTION("rename from an extends clause rewrites the declaration, not just the clause") {
        const auto [line, col] = find_position_after(text, "base_c", "class child_c extends ");
        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        params.newName = "renamed_base";

        auto edit = provide_rename(analyzer, params);
        REQUIRE(edit.changes.has_value());
        REQUIRE(edit.changes->contains(uri));
        // Anything less than all three rewrites leaves the code uncompilable.
        CHECK(edit.changes->at(uri).size() == 3);
    }

    SECTION("rename from an inherited member rewrites the base declaration too") {
        const auto [line, col] = find_position_after(text, "depth", "void bump();");
        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        params.newName = "renamed_depth";

        auto edit = provide_rename(analyzer, params);
        REQUIRE(edit.changes.has_value());
        REQUIRE(edit.changes->contains(uri));
        // The declaration, the base's own use, both halves of `depth = depth + 1`
        // and the `handle.depth` use: five rewrites, not just the derived class's.
        CHECK(edit.changes->at(uri).size() == 5);
    }
}

// ── genvar ───────────────────────────────────────────────────────────────────
//
// A genvar is a real declaration, so find-references has to see the loop header
// and the body uses -- and rename has to rewrite all of them.  A rename that
// silently edits nothing is worse than one that errors.

static const std::string kGenvarReferencesFixture = R"(
module genvar_refs #(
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
endmodule
)";

TEST_CASE("references: genvar declaration finds its loop and body uses", "[references][genvar]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_genvar.sv";
    analyzer.open(uri, kGenvarReferencesFixture);

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(7, 11); // genvar gi;
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({7, 11}) == 1);  // the declaration
    CHECK(found.count({9, 13}) == 1);  // for (gi = 0
    CHECK(found.count({9, 21}) == 1);  // gi < N
    CHECK(found.count({9, 29}) == 1);  // gi++
    CHECK(found.count({10, 21}) == 1); // y[gi]
    CHECK(found.count({10, 29}) == 1); // a[gi]
}

TEST_CASE("references: genvar use site finds the same set", "[references][genvar]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_genvar_use.sv";
    analyzer.open(uri, kGenvarReferencesFixture);

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(10, 21); // y[gi]
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({7, 11}) == 1);
    CHECK(found.count({10, 21}) == 1);
    CHECK(found.count({10, 29}) == 1);
}

// ── nested member chains ─────────────────────────────────────────────────────
//
// Go-to-definition resolves `o.a.f` correctly, but references and rename only
// ever saw the one-dot form.  Rename therefore rewrote the declaration and the
// depth-1 use and silently left `o.a.f` pointing at a field that no longer
// exists.

static const std::string kNestedMemberFixture = R"(
module nest_refs;
    typedef struct packed { logic [3:0] f; } in_t;
    typedef struct packed { in_t a; }        out_t;

    out_t o;
    in_t  i;
    logic [3:0] r1, r2, r3;

    assign r1 = i.f;
    assign r2 = o.a.f;
    assign r3 = o.a.f;
endmodule
)";

TEST_CASE("references: a depth-2 member chain is found from the declaration",
          "[references][nested-member]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_nested_member.sv";
    analyzer.open(uri, kNestedMemberFixture);

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(2, 40); // the `f` field declaration
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({2, 40}) == 1);  // declaration
    CHECK(found.count({9, 18}) == 1);  // i.f
    CHECK(found.count({10, 20}) == 1); // o.a.f
    CHECK(found.count({11, 20}) == 1); // o.a.f
    CHECK(refs.size() == 4);
}

TEST_CASE("references: a depth-2 member chain finds the same set from its use site",
          "[references][nested-member]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_nested_member_use.sv";
    analyzer.open(uri, kNestedMemberFixture);

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(10, 20); // o.a.f
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({2, 40}) == 1);
    CHECK(found.count({9, 18}) == 1);
    CHECK(found.count({10, 20}) == 1);
    CHECK(found.count({11, 20}) == 1);
}

// The intermediate hop already worked -- its receiver is the plain identifier
// `o` -- so it must keep working.
TEST_CASE("references: the intermediate field of a chain is unchanged",
          "[references][nested-member]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_nested_member_mid.sv";
    analyzer.open(uri, kNestedMemberFixture);

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(3, 33); // the `a` field declaration
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({3, 33}) == 1);
    CHECK(found.count({10, 18}) == 1);
    CHECK(found.count({11, 18}) == 1);
}

TEST_CASE("references: a depth-3 chain and an array receiver resolve too",
          "[references][nested-member]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_nested_member_deep.sv";
    analyzer.open(uri, R"(
module nest_deep;
    typedef struct packed { logic [3:0] g; } lvl0_t;
    typedef struct packed { lvl0_t b; }      lvl1_t;
    typedef struct packed { lvl1_t c; }      lvl2_t;

    lvl2_t  deep;
    lvl1_t  arr [4];
    logic [3:0] r1, r2;

    assign r1 = deep.c.b.g;
    assign r2 = arr[1].b.g;
endmodule
)");

    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(2, 40); // the `g` field declaration
    params.context.includeDeclaration = true;

    const auto refs = provide_references(analyzer, params);

    std::set<std::pair<int, int>> found;
    for (const auto& ref : refs)
        found.insert({ref.range.start.line, ref.range.start.character});

    CHECK(found.count({2, 40}) == 1);  // declaration
    CHECK(found.count({10, 25}) == 1); // deep.c.b.g
    CHECK(found.count({11, 25}) == 1); // arr[1].b.g
}

// LSP measures Position.character in UTF-16 code units, but every column
// lazyverilog reported came from SourceManager::getColumnNumber(), which is a
// byte count.  The two agree on an ASCII line and diverge the moment a line
// holds a non-ASCII character -- CJK text in a $display or `uvm_info string is
// ordinary in production RTL.  Every fixture in tests/ was ASCII, which is why
// this went unnoticed.
namespace {

// Column of `needle` on its line, measured the way an LSP client measures it.
int utf16_col_of(std::string_view text, std::string_view needle) {
    const size_t pos = text.find(needle);
    REQUIRE(pos != std::string_view::npos);
    size_t line_start = text.rfind('\n', pos);
    line_start = (line_start == std::string_view::npos) ? 0 : line_start + 1;
    return (int)utf16_length(text.substr(line_start, pos - line_start));
}

int line_of(std::string_view text, std::string_view needle) {
    const size_t pos = text.find(needle);
    REQUIRE(pos != std::string_view::npos);
    return (int)std::count(text.begin(), text.begin() + (long)pos, '\n');
}

const std::string kUtfFixture =
    "module m_utf (\n"
    "    input  logic i_clk,\n"
    "    output logic o_data\n"
    ");\n"
    "    logic r_cnt;\n"
    "\n"
    "    always_ff @(posedge i_clk) begin\n"
    "        $display(\"plain ascii %0d\", r_cnt);\n"
    "    end\n"
    "\n"
    "    always_ff @(posedge i_clk) begin\n"
    "        $display(\"\xEA\xB3\x84\xEC\x88\x98\xEA\xB8\xB0 \xEA\xB0\x92 = %0d\", r_cnt);\n"
    "    end\n"
    "\n"
    "    assign o_data = r_cnt;\n"
    "endmodule\n";

} // namespace

TEST_CASE("references: columns on a non-ASCII line are UTF-16, not bytes",
          "[references][utf16]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/refs_utf16_fixture.sv";
    analyzer.open(uri, kUtfFixture);

    const int decl_line = line_of(kUtfFixture, "logic r_cnt;");
    const int decl_col = utf16_col_of(kUtfFixture, "r_cnt;");

    auto refs = analyzer.find_references(uri, decl_line, decl_col, true);
    REQUIRE(!refs.empty());

    // The occurrence on the Hangul line is the one that used to be reported at
    // its byte column, eight units to the right of where the text actually is.
    const int utf_line = line_of(kUtfFixture, "\xEA\xB3\x84\xEC\x88\x98\xEA\xB8\xB0");
    const int expected_col = utf16_col_of(kUtfFixture, "r_cnt);\n    end\n\n    assign");

    bool found = false;
    for (const auto& ref : refs) {
        if (ref.line == utf_line) {
            found = true;
            CHECK(ref.col == expected_col);
            // end_col must be a second conversion, not col + byte length.
            CHECK(ref.end_col == expected_col + 5);
        }
    }
    CHECK(found);
}

TEST_CASE("references: an ASCII line is unaffected by the conversion",
          "[references][utf16]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/refs_utf16_ascii_fixture.sv";
    analyzer.open(uri, kUtfFixture);

    const int decl_line = line_of(kUtfFixture, "logic r_cnt;");
    const int decl_col = utf16_col_of(kUtfFixture, "r_cnt;");

    auto refs = analyzer.find_references(uri, decl_line, decl_col, true);
    const int ascii_line = line_of(kUtfFixture, "plain ascii");
    const int expected_col = utf16_col_of(kUtfFixture, "r_cnt);\n    end\n\n    always_ff");

    bool found = false;
    for (const auto& ref : refs) {
        if (ref.line == ascii_line) {
            found = true;
            CHECK(ref.col == expected_col);
        }
    }
    CHECK(found);
}

TEST_CASE("definition: a request position on a non-ASCII line resolves",
          "[definition][utf16]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/def_utf16_fixture.sv";
    analyzer.open(uri, kUtfFixture);

    // The client sends a UTF-16 column.  Before the fix this resolved to
    // nothing, because the byte column was compared against it directly.
    const int utf_line = line_of(kUtfFixture, "\xEA\xB3\x84\xEC\x88\x98\xEA\xB8\xB0");
    const int utf_col = utf16_col_of(kUtfFixture, "r_cnt);\n    end\n\n    assign");

    auto def = analyzer.definition_of(uri, utf_line, utf_col);
    REQUIRE(def.has_value());
    CHECK(def->line == line_of(kUtfFixture, "logic r_cnt;"));
}

TEST_CASE("rename: a non-ASCII line is rewritten in place, not past its end",
          "[rename][utf16]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/rename_utf16_fixture.sv";
    analyzer.open(uri, kUtfFixture);

    TextDocumentRename::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line_of(kUtfFixture, "logic r_cnt;"),
                                 utf16_col_of(kUtfFixture, "r_cnt;"));
    params.newName = "r_counter";

    auto edit = provide_rename(analyzer, params);
    REQUIRE(edit.changes.has_value());
    REQUIRE(edit.changes->contains(uri));

    // Every edit must land on text that actually spells the old name.  A byte
    // column on the Hangul line pointed past the end of the line, so the client
    // clamped it and appended the new name after the semicolon.
    const int utf_line = line_of(kUtfFixture, "\xEA\xB3\x84\xEC\x88\x98\xEA\xB8\xB0");
    bool checked = false;
    for (const auto& e : edit.changes->at(uri)) {
        if (e.range.start.line == utf_line) {
            checked = true;
            CHECK(e.range.start.character ==
                  utf16_col_of(kUtfFixture, "r_cnt);\n    end\n\n    assign"));
            CHECK(e.range.end.character == e.range.start.character + 5);
            CHECK(e.newText == "r_counter");
        }
    }
    CHECK(checked);
}

static std::vector<int> reference_lines(const std::vector<Location>& refs,
                                        const std::string& uri) {
    std::vector<int> lines;
    for (const auto& ref : refs)
        if (ref.uri == uri)
            lines.push_back(ref.line);
    std::sort(lines.begin(), lines.end());
    return lines;
}

// UVMF writes `typedef agent_c agent_c_t; agent_c_t agent_c;` in every
// environment.  The typedef's target is the class, not the same-named field,
// so renaming the field must leave it alone and the class must keep it.
TEST_CASE("references: a field named like a class does not claim the typedef target",
          "[references][class]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_field_named_like_class.sv";
    const std::string text = R"(class agent;
  int x;
endclass

class env;
  typedef agent agent_t;
  agent_t agent;
  function void build();
    agent = new();
    agent.x = 1;
  endfunction
endclass
)";
    analyzer.open(uri, text);

    const auto [field_line, field_col] = find_position_after(text, "agent;", "agent_t ");
    CHECK(reference_lines(analyzer.find_references(uri, field_line, field_col, true), uri) ==
          std::vector<int>{6, 8, 9});

    CHECK(reference_lines(analyzer.find_references(uri, 0, 6, true), uri) ==
          std::vector<int>{0, 5});
}

// A bare call inside an out-of-block method body is the class's own method:
// leaving it out made rename rewrite the prototype and body but not the call.
TEST_CASE("references: a bare method call in an out-of-block body", "[references][class]") {
    const std::string text = R"(class drv;
  int n;
  extern task run();
  extern protected task one(int x);
  task inbody();
    one(1);
  endtask
endclass

task drv::run();
  one(2);
  n++;
endtask

task drv::one(int x);
  n = x;
endtask
)";
    const std::string packaged = "package p;\n" + text + "endpackage\n";
    for (const auto& [name, source, offset] :
         {std::tuple{"plain", text, 0}, std::tuple{"in a package", packaged, 1}}) {
        DYNAMIC_SECTION(name) {
            Analyzer analyzer;
            const std::string uri = "file:///tmp/references_oob_bare_call.sv";
            analyzer.open(uri, source);
            const std::vector<int> want{3 + offset, 5 + offset, 10 + offset, 14 + offset};
            const auto [proto_line, proto_col] = find_position(source, "one(int x);");
            CHECK(reference_lines(analyzer.find_references(uri, proto_line, proto_col, true),
                                  uri) == want);
            const auto [call_line, call_col] = find_position(source, "one(2)");
            CHECK(reference_lines(analyzer.find_references(uri, call_line, call_col, true),
                                  uri) == want);
            const auto [n_line, n_col] = find_position(source, "n;");
            CHECK(reference_lines(analyzer.find_references(uri, n_line, n_col, true), uri) ==
                  std::vector<int>{1 + offset, 11 + offset, 15 + offset});
        }
    }
}

// A class field declared in a header that is opened on its own: the package
// that includes it also holds other `addr`s -- an interface clocking signal, a
// DPI formal -- which the include bridge used to hand to references and rename.
TEST_CASE("references: a header class field skips same-named names in the includer",
          "[references][class]") {
    const auto dir =
        std::filesystem::temp_directory_path() / "lazyverilog_refs_header_field_bridge";
    std::filesystem::create_directories(dir);
    const auto item_path = dir / "item.svh";
    const auto drv_path = dir / "drv.svh";
    const auto pkg_path = dir / "pkg.sv";
    const std::string item = R"(class item;
  rand bit [7:0] addr;
  function bit low();
    return addr[0];
  endfunction
endclass
)";
    const std::string drv = R"(class drv;
  virtual bus_if vif;
  extern task drive(item it);
endclass

task drv::drive(item it);
  vif.cb.addr <= it.addr;
endtask
)";
    const std::string pkg = R"(package pkg;
  import "DPI-C" function int golden(input int addr);
  `include "item.svh"
  `include "drv.svh"
endpackage
)";
    for (const auto& [path, text] :
         {std::pair{item_path, item}, std::pair{drv_path, drv}, std::pair{pkg_path, pkg}}) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string item_uri = uri_from_path(item_path);
    const std::string drv_uri = uri_from_path(drv_path);
    const std::string pkg_uri = uri_from_path(pkg_path);
    analyzer.open(item_uri, item);

    const auto [line, col] = find_position(item, "addr;");
    const auto refs = analyzer.find_references(item_uri, line, col, true);
    CAPTURE(refs.size());
    CHECK(reference_lines(refs, item_uri) == std::vector<int>{1, 3});
    CHECK(reference_lines(refs, pkg_uri).empty());
    const auto [use_line, use_col] = find_position(drv, "addr;");
    const auto [cb_line, cb_col] = find_position(drv, "addr <=");
    CHECK(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == drv_uri && ref.line == use_line && ref.col == use_col;
    }));
    CHECK_FALSE(std::any_of(refs.begin(), refs.end(), [&](const Location& ref) {
        return ref.uri == drv_uri && ref.line == cb_line && ref.col == cb_col;
    }));

    std::filesystem::remove_all(dir);
}

// `t.op` in another open buffer, where `t` is a formal of an out-of-block
// method: go-to-definition found the field, references did not.
TEST_CASE("references: a class field reaches handle.field in another open buffer",
          "[references][class]") {
    Analyzer analyzer;
    const std::string txn_uri = "file:///tmp/references_open_txn.svh";
    const std::string pred_uri = "file:///tmp/references_open_pred.svh";
    const std::string txn = R"(class txn;
  int op;
endclass
)";
    const std::string pred = R"(class pred;
  int seen;
  extern function void write(txn t);
  function void inline_write(txn u);
    seen = u.op;
  endfunction
endclass

function void pred::write(txn t);
  if (t.op == 1)
    seen = t.op;
endfunction
)";
    analyzer.open(txn_uri, txn);
    analyzer.open(pred_uri, pred);

    const auto refs = analyzer.find_references(txn_uri, 1, 6, true);
    CHECK(reference_lines(refs, txn_uri) == std::vector<int>{1});
    CHECK(reference_lines(refs, pred_uri) == std::vector<int>{4, 9, 10});
}

// A method's formal or local spelled like a field of its class is its own
// name.  Classifying it as the field made renaming `cfg::set`'s formal `n`
// rewrite the field and every field use, and renaming the field rewrite the
// formal but not `this.n` -- broken code either way.
TEST_CASE("references: a method formal or local is not the same-named field",
          "[references][class]") {
    const std::string text = R"(package cpkg;
  class base;
    int bf;
    virtual function void hook(); endfunction
  endclass
  class cfg extends base;
    int n;
    int addr;
    rand bit [3:0] len;
    constraint c_len { len < 8; }
    extern function void set(int n);
    extern function void set2(int addr);
    function void set3(int addr);
      this.addr = addr;
    endfunction
    function void hook(); bf = n; endfunction
    covergroup cg; coverpoint len; endgroup
  endclass
  function void cfg::set(int n);
    this.n = n;
  endfunction
  function void cfg::set2(int addr);
    int len;
    len = addr;
    this.addr = addr + len;
  endfunction
endpackage
)";
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_formal_vs_field.sv";
    analyzer.open(uri, text);
    const auto lines = [&](int line, int col) {
        return reference_lines(analyzer.find_references(uri, line, col, true), uri);
    };
    // 0-based lines: field n 6, set prototype 10, hook 15, set formal 18, this.n 19.
    CHECK(lines(18, 29) == std::vector<int>{10, 18, 19});
    CHECK(lines(6, 8) == std::vector<int>{6, 15, 19});
    // local len 22 vs field len 8, constraint 9, coverpoint 16.
    CHECK(lines(22, 8) == std::vector<int>{22, 23, 24});
    CHECK(lines(8, 19) == std::vector<int>{8, 9, 16});
    // field addr: this.addr in set3 (13) and in the out-of-block set2 (24).
    CHECK(lines(7, 8) == std::vector<int>{7, 13, 24});

    TextDocumentRename::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(6, 8);
    params.newName = "count";
    const auto edit = provide_rename(analyzer, params);
    REQUIRE(edit.changes.has_value());
    std::set<std::pair<int, int>> sites;
    for (const auto& change : edit.changes->at(uri))
        sites.emplace(change.range.start.line, change.range.start.character);
    CHECK(sites == std::set<std::pair<int, int>>{{6, 8}, {15, 31}, {19, 9}});
}

// The class and its out-of-block bodies in two headers that one package
// includes.  The bare `n = v` in the body still has to reach the field asked
// from the class's header, or renaming the field leaves an undefined name.
TEST_CASE("references: a bare field use in an out-of-block body in a sibling header",
          "[references][class]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_oob_sibling";
    std::filesystem::create_directories(dir);
    const auto cfg_path = dir / "cfg.svh";
    const auto impl_path = dir / "cfg_impl.svh";
    const auto pkg_path = dir / "pkg.sv";
    const std::string cfg = R"(class cfg;
  int n;
  extern function void set(int v);
  extern function void set_n(int n);
endclass
)";
    const std::string impl = R"(function void cfg::set(int v);
  this.n = v;
  n = v;
endfunction
function void cfg::set_n(int n);
  this.n = n;
endfunction
)";
    const std::string pkg = R"(package pkg;
  `include "cfg.svh"
  `include "cfg_impl.svh"
endpackage
)";
    for (const auto& [path, text] :
         {std::pair{cfg_path, cfg}, std::pair{impl_path, impl}, std::pair{pkg_path, pkg}}) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    }

    Analyzer analyzer;
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();
    const std::string cfg_uri = uri_from_path(cfg_path);
    const std::string impl_uri = uri_from_path(impl_path);
    analyzer.open(uri_from_path(pkg_path), pkg);
    analyzer.open(cfg_uri, cfg);
    analyzer.open(impl_uri, impl);

    const auto refs = analyzer.find_references(cfg_uri, 1, 6, true);
    CHECK(reference_lines(refs, cfg_uri) == std::vector<int>{1});
    CHECK(reference_lines(refs, impl_uri) == std::vector<int>{1, 2, 5});

    std::filesystem::remove_all(dir);
}

// A `line directive renumbers slang's lines, but the editor addresses the
// lines of the file as written.  Every position must stay physical.
TEST_CASE("references: positions after a `line directive stay physical", "[references][line]") {
    const std::string text = "`define W 8\n"
                             "module top;\n"
                             "`line 100 \"gen.sv\" 0\n"
                             "  logic [`W-1:0] a;\n"
                             "  logic b;\n"
                             "  assign b = a[0];\n"
                             "endmodule\n";
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_line_directive.sv";
    analyzer.open(uri, text);

    const auto def = analyzer.definition_of(uri, 5, 13);
    REQUIRE(def.has_value());
    CHECK(def->uri == uri);
    CHECK(def->line == 3);
    CHECK(def->col == 17);

    CHECK(reference_lines(analyzer.find_references(uri, 3, 17, true), uri) ==
          std::vector<int>{3, 5});
    CHECK(reference_lines(analyzer.find_references(uri, 0, 8, true), uri) ==
          std::vector<int>{0, 3});
}

// On the first line, the user's `line and the one naming the document share a
// line number, and the document's must still win.
TEST_CASE("references: a `line directive on the first line keeps the document URI",
          "[references][line]") {
    const std::string text = "`line 100 \"gen.sv\" 0\n"
                             "module top;\n"
                             "  logic a;\n"
                             "  assign a = 1'b0;\n"
                             "endmodule\n";
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_line_directive_first.sv";
    analyzer.open(uri, text);
    const auto def = analyzer.definition_of(uri, 3, 9);
    REQUIRE(def.has_value());
    CHECK(def->uri == uri);
    CHECK(def->line == 2);
}

TEST_CASE("references: asked right behind an edit, they are of the edited text", "[references]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_behind_edit.sv";
    analyzer.open(uri, "module top;\n  logic a;\n  assign a = 1'b0;\nendmodule\n");
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, "module top;\n  logic b, a;\n  assign a = b;\n"
                                "  assign b = 1'b0;\nendmodule\n");
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        analyzer.set_parse_paused(false);
    });
    TextDocumentReferences::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(1, 8);
    const auto found = provide_references(analyzer, params);
    later.join();
    CHECK(found.size() == 3);
}

TEST_CASE("references: from the text of a `define, those of what it means at a call",
          "[references][macro]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/references_define_body.sv";
    analyzer.open(uri, "`define COPY(l, dot, r) \\\n"            // 0
                       "  assign l``dot``len = r``dot``len; \\\n" // 1
                       "  assign l.id = r.id;\n"                 // 2
                       "module m;\n"                             // 3
                       "  struct packed {logic len, id;} a, b;\n" // 4
                       "  `COPY(a, ., b)\n"                       // 5
                       "endmodule\n");
    // `len` and `id`, in the text and where they are declared.
    for (const auto& [line, col, declared] :
         {std::tuple{1, 18, 23}, {1, 32, 23}, {2, 11, 28}, {4, 23, 23}, {4, 28, 28}}) {
        CAPTURE(line, col);
        const auto found = analyzer.find_references(uri, line, col, true);
        REQUIRE(found.size() == 2);
        CHECK(std::pair(found[0].line, found[0].col) == std::pair(4, declared));
        CHECK(std::pair(found[1].line, found[1].col) == std::pair(5, 2));
        const auto definition = analyzer.definition_of(uri, line, col);
        REQUIRE(definition);
        CHECK(std::pair(definition->line, definition->col) == std::pair(4, declared));

        // A rename says why not, rather than that it changed nothing.
        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        params.newName = "other";
        CHECK_THROWS_AS(provide_rename(analyzer, params), RenameRefused);
    }
}

TEST_CASE("references: a use in a file two modules include is one of each", "[references]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_refs_shared_include";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto write = [&](const char* name, const std::string& text) {
        std::ofstream(dir / name) << text;
        return uri_from_path(dir / name);
    };
    const auto loads = write("load.svh", "function int get(input int i);\n  return i >= Depth;\n"
                                         "endfunction\n");
    const auto ram = [](const std::string& name) {
        return "module " + name + " #(parameter int Depth = 4) ();\n  logic mem [Depth];\n"
               "`include \"load.svh\"\nendmodule\n";
    };
    const auto one = write("one.sv", ram("one"));
    const auto two = write("two.sv", ram("two"));

    Analyzer analyzer;
    analyzer.set_extra_files({(dir / "one.sv").string(), (dir / "two.sv").string()});
    analyzer.wait_for_background_index_idle();
    for (const auto& [uri, name] : {std::pair(one, "one"), std::pair(two, "two")}) {
        CAPTURE(name);
        analyzer.open(uri, ram(name));
        const auto [line, col] = find_position(ram(name), "Depth");
        std::set<std::pair<std::string, int>> at;
        for (const auto& each : analyzer.find_references(uri, line, col, true))
            at.emplace(each.uri, each.line);
        CHECK(at == std::set<std::pair<std::string, int>>{{uri, 0}, {uri, 1}, {loads, 1}});
        // One text for both: to change it for one changes the other.
        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        params.newName = "Words";
        CHECK_THROWS_AS(provide_rename(analyzer, params), RenameRefused);
    }
    std::filesystem::remove_all(dir);
}
