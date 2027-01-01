#include "analyzer.hpp"
#include "dynamic_file_index.hpp"
#include "name_resolver.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"
#include "syntax_index.hpp"
#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <slang/syntax/SyntaxTree.h>
#include <thread>
#include <vector>

static const std::string kMemory = R"(
module memory #(parameter WIDTH=8, DEPTH=256) (
    input  logic        clk,
    input  logic        we,
    input  logic [7:0]  addr,
    input  logic [7:0]  din,
    output logic [7:0]  dout
);
    logic [WIDTH-1:0] mem [0:DEPTH-1];
    always_ff @(posedge clk) begin
        if (we) mem[addr] <= din;
        dout <= mem[addr];
    end
endmodule

module top (
    input logic clk
);
    memory u_mem (
        .clk(clk), .we(1'b0), .addr(8'h0), .din(8'h0), .dout()
    );
endmodule
)";

/// Whether each use of @p name in the closed file @p from means one declaration, in
/// @p uri, as the name graphs of the project's shards have it.
static bool resolves_to(const Analyzer& analyzer, const std::filesystem::path& from,
                        std::string_view name, const std::string& uri) {
    const auto shards = analyzer.extra_index_snapshot_ptr();
    std::vector<names::File> files;
    for (const auto& shard : *shards)
        if (shard.index && shard.index->names)
            files.push_back({shard.uri, shard.index->names});
    const names::Project project(std::move(files));
    names::Resolver resolver(project);
    bool used = false;
    for (const auto shard : project.shards_of(uri_from_path(from))) {
        const auto& graph = project.graph(shard);
        const auto id = graph.find(name);
        if (id == names::kNone)
            continue;
        const auto [begin, end] = graph.used(id);
        for (const auto* use = begin; use != end; ++use) {
            const auto meaning = resolver.resolve(shard, *use);
            if (meaning.decls.size() != 1 || project.uri(meaning.decls.front()) != uri)
                return false;
            used = true;
        }
    }
    return used;
}

TEST_CASE("syntax_index: finds memory module and its ports", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kMemory);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    auto it = std::find_if(idx.modules.begin(), idx.modules.end(),
                           [](const ModuleEntry& m) { return m.name == "memory"; });
    REQUIRE(it != idx.modules.end());
    REQUIRE(idx.module_by_name.contains("memory"));
    CHECK(idx.modules[idx.module_by_name.at("memory")].name == "memory");
    CHECK(it->line > 0);
    CHECK(it->ports.size() >= 5);

    auto port_it = std::find_if(it->ports.begin(), it->ports.end(),
                                [](const PortEntry& p) { return p.name == "clk"; });
    REQUIRE(port_it != it->ports.end());
    REQUIRE(it->port_by_name.contains("clk"));
    CHECK(it->ports[it->port_by_name.at("clk")].name == "clk");
    CHECK(port_it->direction == "input");
}

TEST_CASE("syntax_index: finds top module", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kMemory);
    auto idx = SyntaxIndex::build(*tree);

    auto it = std::find_if(idx.modules.begin(), idx.modules.end(),
                           [](const ModuleEntry& m) { return m.name == "top"; });
    REQUIRE(it != idx.modules.end());
}

TEST_CASE("syntax_index: finds memory instantiation in top", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kMemory);
    auto idx = SyntaxIndex::build(*tree);

    auto it = std::find_if(idx.instances.begin(), idx.instances.end(),
                           [](const InstanceEntry& e) { return e.module_name == "memory"; });
    REQUIRE(it != idx.instances.end());
    CHECK(it->instance_name == "u_mem");
    CHECK(it->parent_module == "top");
}

TEST_CASE("syntax_index: finds instantiations nested in generate constructs", "[index]") {
    const std::string text = R"(
module child(input logic clk);
endmodule

module top #(parameter int N = 2) (input logic clk);
    for (genvar i = 0; i < N; i++) begin : gen_loop
        child u_loop (.clk(clk));
    end

    if (N > 1) begin : gen_if
        child u_if (.clk(clk));
    end else begin : gen_else
        child u_else (.clk(clk));
    end

    case (N)
        1: begin : gen_case_one
            child u_case_one (.clk(clk));
        end
        default: begin : gen_case_default
            child u_case_default (.clk(clk));
        end
    endcase

    generate
        begin : gen_region
            child u_region (.clk(clk));
        end
    endgenerate

    for (genvar j = 0; j < N; j++) begin : gen_outer
        if (N > 1) begin : gen_inner
            child u_nested (.clk(clk));
        end
    end
endmodule
)";
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    std::set<std::string> names;
    for (const auto& inst : idx.instances) {
        CHECK(inst.module_name == "child");
        CHECK(inst.parent_module == "top");
        names.insert(inst.instance_name);
    }

    CHECK(names == std::set<std::string>{"u_case_default", "u_case_one", "u_else", "u_if",
                                         "u_loop", "u_nested", "u_region"});
}

TEST_CASE("syntax_index: generate-nested instances keep connection metadata", "[index]") {
    const std::string text = R"(
module child(input logic clk, output logic done);
endmodule

module top(input logic clk);
    logic done;
    for (genvar i = 0; i < 2; i++) begin : gen_loop
        child u_loop (
            .clk  (clk),
            .done (done)
        );
    end
endmodule
)";
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    REQUIRE(idx.instances.size() == 1);
    const auto& inst = idx.instances.front();
    REQUIRE(inst.connections.size() == 2);
    CHECK(inst.connections[0].port_name == "clk");
    CHECK(inst.connections[0].signal_name == "clk");
    CHECK(inst.connections[1].port_name == "done");
    CHECK(inst.connections[1].signal_name == "done");
    // The instance body spans the connection lines so range-limited features
    // (inlay hints, stale-instance lint) see the whole instantiation.
    CHECK(inst.start_line < inst.connections[0].line - 1);
    CHECK(inst.end_line >= inst.connections[1].line - 1);
}

TEST_CASE("syntax_index: standalone package root preserves package symbols", "[index]") {
    const std::string text =
        "package standalone_pkg;\n"
        "    typedef enum { PKG_IDLE, PKG_DONE } pkg_state_t;\n"
        "    parameter int PKG_WIDTH = 8;\n"
        "endpackage\n";
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    CHECK(idx.package_names.contains("standalone_pkg"));
    REQUIRE(idx.package_symbols.contains("standalone_pkg"));
    const auto& symbols = idx.package_symbols.at("standalone_pkg");
    CHECK(std::find(symbols.begin(), symbols.end(), "pkg_state_t") != symbols.end());
    CHECK(std::find(symbols.begin(), symbols.end(), "PKG_IDLE") != symbols.end());
    CHECK(std::find(symbols.begin(), symbols.end(), "PKG_WIDTH") != symbols.end());
}

TEST_CASE("syntax_index: standalone interface root preserves interface identity", "[index]") {
    const std::string text =
        "interface standalone_if;\n"
        "    logic req;\n"
        "    modport master(output req);\n"
        "endinterface\n";
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    CHECK(idx.interface_names.contains("standalone_if"));
    REQUIRE(idx.module_by_name.contains("standalone_if"));
    const auto& entry = idx.modules.at(idx.module_by_name.at("standalone_if"));
    CHECK(entry.name == "standalone_if");
    CHECK(entry.modports.size() == 1);
    CHECK(entry.modports[0].name == "master");
}

TEST_CASE("syntax_index: standalone class and typedef roots are indexed", "[index]") {
    {
        const std::string text =
            "class standalone_cfg;\n"
            "    int timeout;\n"
            "endclass\n";
        auto tree = slang::syntax::SyntaxTree::fromText(text);
        REQUIRE(tree != nullptr);

        auto idx = SyntaxIndex::build(*tree);
        CHECK(std::ranges::count(idx.classes, "standalone_cfg", &ClassEntry::name) == 1);
    }

    {
        const std::string text =
            "typedef struct packed {\n"
            "    logic valid;\n"
            "} standalone_packet_t;\n";
        auto tree = slang::syntax::SyntaxTree::fromText(text);
        REQUIRE(tree != nullptr);

        auto idx = SyntaxIndex::build(*tree);
        REQUIRE(idx.typedefs.size() == 1);
        CHECK(idx.typedefs[0].name == "standalone_packet_t");
    }
}

static const std::string kPackageScoped = R"(
package cpu_pkg;
    parameter  int      WIDTH = 8;
    localparam int      DEPTH = WIDTH * 2;
    typedef logic [7:0] byte_t;
    class packet_cfg;
    endclass
endpackage

module top #(
    parameter int STAGES = 3
);
    localparam int LOCAL_DEPTH = 4;
endmodule
)";

TEST_CASE("syntax_index: an open buffer and a closed file have the same declarations",
          "[index]") {
    const std::string text = R"(
`define W 8
`define T item
localparam int unsigned TOP = 4'h3;
class item;
    `T held [4];
    function new(int a); endfunction
    extern function bit [3:0] get();
endclass
package p;
    parameter type kind_t = logic [ `W-1 : 0];
    function automatic int f(int a); return a; endfunction
endpackage
module m #(parameter type data_t = logic, int N = 2 * `W) (input data_t [N - 1:0] d [2]);
    task t; endtask
    genvar i;
    for (i = 0; i < 2; i++) begin : lane
        logic [ `W - 1:0] acc [N];
        wire w;
    end
endmodule
)";
    const std::string uri = "file:///tmp/lazyverilog_same_declarations.sv";
    Analyzer analyzer;
    analyzer.open(uri, text);
    const auto state = analyzer.get_state(uri);
    REQUIRE((state && state->tree));

    const auto listed = [](const SyntaxIndex& index) {
        std::vector<std::string> all;
        for (const auto& v : index.values)
            all.push_back(v.kind + " " + v.type + " " + v.parent_scope + "." + v.name + " = " + v.default_value);
        for (const auto& m : index.modules)
            for (const auto& p : m.ports)
                all.push_back(p.direction + " " + p.type + " " + m.name + "." + p.name + " = " +
                              p.default_value);
        for (const auto& c : index.classes) {
            for (const auto& f : c.fields)
                all.push_back("field " + f.type + " " + c.name + "." + f.name);
            for (const auto& m : c.methods)
                all.push_back("method " + m.return_type + " " + c.name + "." + m.name);
        }
        for (const auto& t : index.typedefs)
            all.push_back("type " + t.name + " = " + t.resolved);
        return all;
    };
    const auto closed = listed(SyntaxIndex::build(*state->tree, uri));
    CHECK(listed(get_structural_index(*state)) == closed);
    CHECK(listed(get_dynamic_index(*state)) == closed);
    CHECK(closed == std::vector<std::string>{
                        "localparam int unsigned .TOP = 4'h3",
                        "parameter type p.kind_t = logic [ `W-1 : 0]",
                        "function int p.f = ",
                        "task  m.t = ",
                        "variable logic [ `W - 1:0] [N] m.acc = ",
                        "parameter type m.data_t = logic",
                        "parameter int m.N = 2 * `W",
                        "input data_t [N - 1:0] [2] m.d = ",
                        "field item [4] item.held",
                        "method  item.new",
                        "method bit [3:0] item.get",
                        "type kind_t = logic [ `W-1 : 0]",
                        "type data_t = logic",
                    });
}

TEST_CASE("syntax_index: a type and a value keep the macro calls the source writes", "[index]") {
    const auto tree = slang::syntax::SyntaxTree::fromText(R"(
`define NOTHING
`define ADD(a, b) (a + b)
`define DECLARE(name, w) logic [w-1:0] name; localparam int name``_w = w * 2;
module m;
    logic [`NOT_DEFINED-1:0] a;
    logic [(`NOT_DEFINED*8)-1:0] b;
    logic `NOTHING [3:0] c;
    logic [`ADD(1, `NOT_DEFINED)-1:0] d;
    logic [`ADD(1, `ADD(2, 3)) : 0] e;
    `NOTHING logic f;
    localparam int P = `ADD(1, 2) * `ADD(1, 2);
    `DECLARE(g, 8)
endmodule
)");
    std::vector<std::string> all;
    for (const auto& v : SyntaxIndex::build(*tree).values)
        all.push_back(v.name + ": " + v.type + " = " + v.default_value);
    CHECK(all == std::vector<std::string>{
                     "a: logic [`NOT_DEFINED-1:0] = ",
                     "b: logic [(`NOT_DEFINED*8)-1:0] = ",
                     "c: logic `NOTHING [3:0] = ",
                     "d: logic [`ADD(1, `NOT_DEFINED)-1:0] = ",
                     "e: logic [`ADD(1, `ADD(2, 3)) : 0] = ",
                     "f: logic = ",
                     "P: int = `ADD(1, 2) * `ADD(1, 2)",
                     "g: logic [8-1:0] = ",
                     "g_w: int = 8 * 2",
                 });
}

TEST_CASE("syntax_index: package members get scoped-name lookup keys", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kPackageScoped);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);
    REQUIRE(idx.package_names.contains("cpu_pkg"));

    const auto width_key = package_scoped_key("cpu_pkg", "WIDTH");
    auto value_it = idx.package_value_by_scoped_name.find(width_key);
    REQUIRE(value_it != idx.package_value_by_scoped_name.end());
    REQUIRE(value_it->second < idx.values.size());
    CHECK(idx.values[value_it->second].name == "WIDTH");
    CHECK(idx.values[value_it->second].kind == "parameter");
    CHECK(idx.values[value_it->second].default_value == "8");

    const auto depth_key = package_scoped_key("cpu_pkg", "DEPTH");
    auto depth_it = idx.package_value_by_scoped_name.find(depth_key);
    REQUIRE(depth_it != idx.package_value_by_scoped_name.end());
    CHECK(idx.values[depth_it->second].kind == "localparam");
    CHECK(idx.values[depth_it->second].default_value == "WIDTH * 2");

    REQUIRE(idx.typedefs.size() == 1);
    CHECK(idx.typedefs[0].name == "byte_t");
    CHECK(idx.typedefs[0].parent_scope == "cpu_pkg");
    CHECK(idx.typedefs[0].resolved == "logic [7:0]");

    REQUIRE(idx.classes.size() == 1);
    CHECK(idx.classes[0].name == "packet_cfg");
    CHECK(idx.classes[0].parent_scope == "cpu_pkg");

    // Module members must not leak into the package-scoped maps.
    CHECK_FALSE(idx.package_value_by_scoped_name.contains(package_scoped_key("top", "STAGES")));
}

TEST_CASE("syntax_index: module parameters carry default values", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kPackageScoped);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    auto find_value = [&](std::string_view scope, std::string_view name) -> const ValueEntry* {
        for (const auto& v : idx.values) {
            if (v.parent_scope == scope && v.name == name)
                return &v;
        }
        return nullptr;
    };

    // A header #(...) parameter is the module's, like a port, and no value.
    const auto& top = idx.modules[idx.module_by_name.at("top")];
    REQUIRE(top.ports.size() == 1);
    CHECK(top.ports[0].name == "STAGES");
    CHECK(top.ports[0].direction == "parameter");
    CHECK(top.ports[0].default_value == "3");
    CHECK(find_value("top", "STAGES") == nullptr);

    // Body parameter -- previously absent from the index entirely.
    const auto* local_depth = find_value("top", "LOCAL_DEPTH");
    REQUIRE(local_depth != nullptr);
    CHECK(local_depth->kind == "localparam");
    CHECK(local_depth->type == "int");
    CHECK(local_depth->default_value == "4");
}

TEST_CASE("syntax_index: package parameters are indexed exactly once", "[index]") {
    auto tree = slang::syntax::SyntaxTree::fromText(kPackageScoped);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    // process_package() delegates parameter values to process_module(); a
    // duplicate here would double-count in every linear value scan.
    const auto width_count = std::count_if(idx.values.begin(), idx.values.end(),
                                           [](const ValueEntry& v) {
                                               return v.parent_scope == "cpu_pkg" &&
                                                      v.name == "WIDTH";
                                           });
    CHECK(width_count == 1);
}

TEST_CASE("syntax_index: package members are indexed exactly once", "[index]") {
    // process_package() collects exported symbol names only; process_module()
    // owns every entry.  Processing the same members in both would duplicate
    // each one, which also duplicates the reference occurrences synthesized
    // from index.values.
    const std::string text = R"(package dup_pkg;
    typedef logic [3:0] dup_t;
    typedef enum logic [1:0] { DUP_A, DUP_B } dup_e;
    class dup_c;
    endclass
    function int dup_f(); return 0; endfunction
    logic [7:0] dup_v;
    parameter int DUP_P = 1;
endpackage
)";
    auto tree = slang::syntax::SyntaxTree::fromText(text);
    REQUIRE(tree != nullptr);

    auto idx = SyntaxIndex::build(*tree);

    auto count_named = [](const auto& entries, std::string_view name) {
        return std::count_if(entries.begin(), entries.end(),
                             [&](const auto& e) { return e.name == name; });
    };

    CHECK(count_named(idx.typedefs, "dup_t") == 1);
    CHECK(count_named(idx.typedefs, "dup_e") == 1);
    CHECK(count_named(idx.classes, "dup_c") == 1);
    CHECK(count_named(idx.values, "dup_f") == 1);
    CHECK(count_named(idx.values, "dup_v") == 1);
    CHECK(count_named(idx.values, "DUP_P") == 1);

    // Exported-symbol bookkeeping must survive the de-duplication, including
    // enum members, which are not package-body members in their own right.
    const auto& symbols = idx.package_symbols["dup_pkg"];
    auto exported = [&](std::string_view n) {
        return std::find(symbols.begin(), symbols.end(), n) != symbols.end();
    };
    CHECK(exported("dup_t"));
    CHECK(exported("dup_e"));
    CHECK(exported("DUP_A"));
    CHECK(exported("DUP_B"));
    CHECK(exported("dup_c"));
    CHECK(exported("dup_f"));
    CHECK(exported("dup_v"));
    CHECK(exported("DUP_P"));

    // Every member kind must still be found in its package.
    REQUIRE(idx.typedefs.size() == 2);
    CHECK(idx.typedefs[0].name == "dup_t");
    CHECK(idx.typedefs[0].parent_scope == "dup_pkg");
    CHECK(idx.typedefs[1].name == "dup_e");
    CHECK(idx.typedefs[1].parent_scope == "dup_pkg");
    REQUIRE(idx.classes.size() == 1);
    CHECK(idx.classes[0].name == "dup_c");
    CHECK(idx.classes[0].parent_scope == "dup_pkg");
    CHECK(idx.package_value_by_scoped_name.contains(package_scoped_key("dup_pkg", "dup_f")));
    CHECK(idx.package_value_by_scoped_name.contains(package_scoped_key("dup_pkg", "dup_v")));
    CHECK(idx.package_value_by_scoped_name.contains(package_scoped_key("dup_pkg", "DUP_P")));
}

TEST_CASE("header text cache: a new generation drops previously cached text", "[index]") {
    // Every path that invalidates parse results bumps the background generation:
    // config reload, a changed header, a changed open buffer.  Cached text from
    // an older generation must never be handed to a parse running under a newer
    // one, or a shard would be built from text the edit already replaced.
    HeaderTextCache cache;
    cache.record_parse(1, {{"/proj/shared.svh", "localparam int W = 8;\n"}},
                       /*count_as_burst_parse=*/true);
    REQUIRE(cache.seed_candidates(1).size() == 1);

    auto after_bump = cache.seed_candidates(2);
    CHECK(after_bump.empty());

    // The cache is usable again under the new generation.
    cache.record_parse(2, {{"/proj/shared.svh", "localparam int W = 32;\n"}},
                       /*count_as_burst_parse=*/true);
    auto refilled = cache.seed_candidates(2);
    REQUIRE(refilled.size() == 1);
    CHECK(*refilled.front().text == "localparam int W = 32;\n");
}

TEST_CASE("header text cache: only widely shared headers are offered for seeding", "[index]") {
    // Seeding copies text into the target SourceManager, so it pays off only for
    // headers the next parse is likely to include.  A header every file pulls in
    // stays on offer; one that a single file of many pulled in drops off, which
    // is what keeps a design with hundreds of distinct headers from copying all
    // of them into every file's SourceManager.
    HeaderTextCache cache;
    for (int parse = 0; parse < 10; ++parse) {
        std::vector<HeaderTextCache::ParsedHeader> headers{
            {"/proj/common.svh", "localparam int W = 8;\n"}};
        if (parse == 0)
            headers.emplace_back("/proj/onlyone.svh", "localparam int X = 1;\n");
        cache.record_parse(1, headers, /*count_as_burst_parse=*/true);
    }

    const auto candidates = cache.seed_candidates(1);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().path == "/proj/common.svh");
}

TEST_CASE("header text cache: the header's own parse is not charged to the burst",
          "[index]") {
    // build_header_shards() parses a header by itself to build its shard, and
    // that parse goes through the same cache.  It is the one parse that can
    // never want the header it is parsing, so counting it in the denominator
    // would leave a header every project file includes sitting exactly on the
    // popularity threshold from the very first file -- no margin for the next
    // parse of anything else in the burst.
    HeaderTextCache cache;
    cache.record_parse(1, {{"/proj/defs.svh", "localparam int W = 8;\n"}},
                       /*count_as_burst_parse=*/true);
    cache.record_parse(1, {}, /*count_as_burst_parse=*/false);

    const auto candidates = cache.seed_candidates(1);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().path == "/proj/defs.svh");
}

TEST_CASE("header text cache: a shared header stays on offer while a burst fans out",
          "[index]") {
    // The regression this pins is a torn read, not a wrong rule: recording a
    // parse used to bump `parses` and each header's `hits` in two separate
    // critical sections, so a worker between them made a header every file
    // includes look unpopular for a moment.  A reader landing in that moment
    // declined to seed it and sent the next file to read the whole header from
    // disk again -- the exact O(files x header) cost the directives-only
    // projection exists to remove, and the reason the [scaling] carrier count
    // went to 2 on a shared CI runner roughly one run in 60.
    //
    // Recording is one critical section now, so no interleaving can expose a
    // ratio no single parse ever produced.
    constexpr char kHeader[] = "/proj/defs.svh";
    HeaderTextCache cache;
    cache.record_parse(1, {{kHeader, "localparam int W = 8;\n"}},
                       /*count_as_burst_parse=*/true);

    std::atomic<bool> stop{false};
    std::atomic<int> misses{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            if (cache.seed_candidates(1).empty())
                misses.fetch_add(1, std::memory_order_relaxed);
        }
    });

    for (int parse = 0; parse < 5000; ++parse)
        cache.record_parse(1, {{kHeader, "localparam int W = 8;\n"}},
                           /*count_as_burst_parse=*/true);

    stop.store(true, std::memory_order_relaxed);
    reader.join();
    CHECK(misses.load() == 0);
}

TEST_CASE("project index: a header is found through a configured include directory", "[index]") {
    // The configured include directories are resolved once and handed to slang
    // as additional include paths rather than rebuilt per SourceManager.  A
    // header that lives outside the including file's own directory can only be
    // resolved through them, so this is what proves they still reach the parse.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_incdir_resolution";
    fs::remove_all(dir);
    fs::create_directories(dir / "include");
    fs::create_directories(dir / "rtl");

    const auto header_path = dir / "include" / "widths.svh";
    const auto source_path = dir / "rtl" / "user.sv";

    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };

    write_file(header_path, "package widths_pkg;\n    localparam int BUS_W = 24;\nendpackage\n");
    write_file(source_path, "`include \"widths.svh\"\n"
                            "module user;\n    logic [widths_pkg::BUS_W-1:0] d;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({(dir / "include").string()});
    analyzer.set_extra_files({source_path.string()});
    analyzer.wait_for_background_index_idle();

    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);
    bool found = false;
    for (const auto& shard : snapshot->shards) {
        if (!shard.index)
            continue;
        for (const auto& value : shard.index->values) {
            if (value.name == "BUS_W" && value.default_value == "24")
                found = true;
        }
    }
    CHECK(found);

    fs::remove_all(dir);
}

TEST_CASE("project index: shared header text is indexed once per including file", "[index]") {
    // Background indexing seeds already-known header text into each file's
    // SourceManager so a shared header is not re-read once per including file.
    // Seeding must not change what lands in a shard, and unsaved editor text
    // must still win over anything the cache holds.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_header_text_cache";
    fs::remove_all(dir);
    fs::create_directories(dir);

    const auto header_path = dir / "shared.svh";
    const auto first_path = dir / "first.sv";
    const auto second_path = dir / "second.sv";

    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };

    auto shared_width = [](const ProjectIndexSnapshot& snapshot) -> std::string {
        // Every shard carries the header's declarations, so any shard answers.
        for (const auto& shard : snapshot.shards) {
            if (!shard.index)
                continue;
            for (const auto& value : shard.index->values) {
                if (value.name == "SHARED_W")
                    return value.default_value;
            }
        }
        return {};
    };

    write_file(header_path, "package shared_pkg;\n    localparam int SHARED_W = 8;\nendpackage\n");
    write_file(first_path, "`include \"shared.svh\"\n"
                           "module first;\n    logic [shared_pkg::SHARED_W-1:0] a;\nendmodule\n");
    write_file(second_path, "`include \"shared.svh\"\n"
                            "module second;\n    logic [shared_pkg::SHARED_W-1:0] b;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({first_path.string(), second_path.string()});
    analyzer.wait_for_background_index_idle();

    // Both files include the same header, so whichever parses second in the
    // burst is served from the cache rather than from disk.  It must still see
    // the header's declarations.
    const auto header_uri = uri_from_path(header_path);
    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);
    // Two including files plus one shard for the header itself: the header's
    // occurrences are indexed once and referenced from both dependents.
    REQUIRE(snapshot->shards.size() == 3);
    for (const auto& shard : snapshot->shards) {
        REQUIRE(shard.index);
        if (shard.uri == header_uri)
            continue;
        CHECK(std::find(shard.index->include_dependencies.begin(),
                        shard.index->include_dependencies.end(),
                        header_uri) != shard.index->include_dependencies.end());
    }
    CHECK(shared_width(*snapshot) == "8");

    // Editing the header through an open buffer must reach both dependents.
    // Cached disk text may never shadow the unsaved overlay.
    analyzer.open(header_uri, "package shared_pkg;\n    localparam int SHARED_W = 8;\nendpackage\n");
    analyzer.change(header_uri,
                    "package shared_pkg;\n    localparam int SHARED_W = 32;\nendpackage\n");
    analyzer.wait_for_background_index_idle();

    auto reparsed = analyzer.project_index_snapshot();
    REQUIRE(reparsed);
    REQUIRE(reparsed->shards.size() == 3);
    CHECK(shared_width(*reparsed) == "32");

    // The header's *own* shard, which is where its declarations live and what
    // a feature resolving a header symbol is told to consult.  Asking any
    // shard, as shared_width() does, does not pin this: an includer reparsed
    // through the open-buffer overlay carries the new value too, so the check
    // above passes even when the header's shard is describing what was last
    // saved.  It was -- the header reaches build_header_shards() through
    // SyntaxTree::fromFile(), and preload_open_text_overlays() skips the
    // overlay for the path being parsed, so the one buffer whose unsaved text
    // this shard is about was the one buffer it could not see.
    auto header_shard = std::find_if(reparsed->shards.begin(), reparsed->shards.end(),
                                     [&](const ProjectIndexSnapshot::Shard& shard) {
                                         return shard.uri == header_uri;
                                     });
    REQUIRE(header_shard != reparsed->shards.end());
    REQUIRE(header_shard->index);
    std::string from_header_shard;
    for (const auto& value : header_shard->index->values) {
        if (value.name == "SHARED_W")
            from_header_shard = value.default_value;
    }
    CHECK(from_header_shard == "32");

    fs::remove_all(dir);
}

TEST_CASE("project index: typing in a header reaches the index without reparsing every includer",
          "[index]") {
    // The editor path is enqueue_parse, and its fanout to the files that
    // `include the buffer is deferred until the typing stops and then reparses
    // one closed includer rather than all of them.  What has to survive both is
    // that the project index answers from the unsaved text; the rest of the
    // closed includers refresh when the file is saved and the watcher reports
    // it.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_header_edit_fanout";
    fs::remove_all(dir);
    fs::create_directories(dir);

    const auto header_path = dir / "shared.svh";
    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };
    auto shared_width = [](const ProjectIndexSnapshot& snapshot) -> std::string {
        for (const auto& shard : snapshot.shards) {
            if (!shard.index)
                continue;
            for (const auto& value : shard.index->values) {
                if (value.name == "SHARED_W" && value.default_value == "32")
                    return value.default_value;
            }
        }
        return {};
    };

    write_file(header_path, "package shared_pkg;\n    localparam int SHARED_W = 8;\nendpackage\n");
    std::vector<std::string> includers;
    for (int i = 0; i < 4; ++i) {
        const auto path = dir / ("blk" + std::to_string(i) + ".sv");
        write_file(path, "`include \"shared.svh\"\nmodule blk" + std::to_string(i) +
                             ";\n    logic [shared_pkg::SHARED_W-1:0] a;\nendmodule\n");
        includers.push_back(path.string());
    }

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files(includers);
    analyzer.wait_for_background_index_idle();

    const auto header_uri = uri_from_path(header_path);
    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);
    REQUIRE(shared_width(*snapshot).empty());

    analyzer.open(header_uri, "package shared_pkg;\n    localparam int SHARED_W = 8;\nendpackage\n");
    analyzer.enqueue_parse(header_uri,
                           "package shared_pkg;\n    localparam int SHARED_W = 32;\nendpackage\n");

    // The fanout waits for the parse queue to go idle, so poll rather than
    // asserting on one timing.
    std::string width;
    for (int attempt = 0; attempt < 100 && width != "32"; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        analyzer.wait_for_background_index_idle();
        if (auto reparsed = analyzer.project_index_snapshot())
            width = shared_width(*reparsed);
    }
    CHECK(width == "32");

    fs::remove_all(dir);
}

TEST_CASE("project index: header occurrences are scoped without losing includer resolution",
          "[index]") {
    // The occurrence walk decides a token's shard before doing any name work,
    // so a header included by many files is classified once instead of once per
    // includer.  Three things must survive that early exit:
    //
    //   * a macro defined in the header is recorded in the header's shard only;
    //   * a macro *expanded* in an includer stays with that includer, even
    //     though the macro body lives in the header;
    //   * declarations the header contributes still resolve for tokens in the
    //     includer, because the walk's context is built by the node handlers
    //     rather than by the token pass that is being skipped.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_header_occurrence_scope";
    fs::remove_all(dir);
    fs::create_directories(dir);

    const auto header_path = dir / "defs.svh";
    const auto top_path = dir / "top.sv";
    const auto other_path = dir / "other.sv";

    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };

    write_file(header_path, "`define HDR_ONE 1\n"
                            "`define HDR_TWO 2\n"
                            "localparam int HDR_LP = `HDR_ONE;\n"
                            "function automatic int hdr_add(input int a);\n"
                            "    return a + `HDR_TWO;\n"
                            "endfunction\n");
    write_file(top_path, "module top;\n"
                         "`include \"defs.svh\"\n"
                         "    int r;\n"
                         "    always_comb r = hdr_add(HDR_LP) + `HDR_ONE;\n"
                         "endmodule\n");
    write_file(other_path, "module other;\n"
                           "`include \"defs.svh\"\n"
                           "    int q;\n"
                           "    always_comb q = hdr_add(HDR_LP);\n"
                           "endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({top_path.string(), other_path.string()});
    analyzer.wait_for_background_index_idle();

    const auto header_uri = uri_from_path(header_path);
    const auto top_uri = uri_from_path(top_path);
    const auto other_uri = uri_from_path(other_path);

    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);
    REQUIRE(snapshot->shards.size() == 3);

    const ProjectIndexSnapshot::Shard* header_shard = nullptr;
    const ProjectIndexSnapshot::Shard* top_shard = nullptr;
    const ProjectIndexSnapshot::Shard* other_shard = nullptr;
    for (const auto& shard : snapshot->shards) {
        REQUIRE(shard.index);
        if (shard.uri == header_uri)
            header_shard = &shard;
        else if (shard.uri == top_uri)
            top_shard = &shard;
        else if (shard.uri == other_uri)
            other_shard = &shard;
    }
    REQUIRE(header_shard);
    REQUIRE(top_shard);
    REQUIRE(other_shard);

    // Occurrences physically located in the header, counted per shard.  Anything
    // other than the header's own shard would be a duplicate copy.
    auto header_located = [&](const ProjectIndexSnapshot::Shard& shard, std::string_view macro) {
        size_t count = 0;
        for (const auto& ref : shard.index->macro_references) {
            if (ref.name == macro &&
                shard.index->source_uri(ref.file_id) == header_uri)
                ++count;
        }
        return count;
    };

    // `HDR_ONE is defined in the header and expanded once there; both belong to
    // the header's shard and to no other.
    CHECK(header_located(*header_shard, "HDR_ONE") >= 2);
    CHECK(header_located(*top_shard, "HDR_ONE") == 0);
    CHECK(header_located(*other_shard, "HDR_ONE") == 0);
    CHECK(header_located(*top_shard, "HDR_TWO") == 0);
    CHECK(header_located(*other_shard, "HDR_TWO") == 0);

    // The expansion inside top.sv is attributed to top.sv even though the macro
    // body comes from the header.  Scoping on the expansion site rather than on
    // the raw buffer is what keeps this correct.
    auto own_file_macro_uses = [&](const ProjectIndexSnapshot::Shard& shard, std::string_view macro) {
        size_t count = 0;
        for (const auto& ref : shard.index->macro_references) {
            if (ref.name == macro &&
                shard.index->source_uri(ref.file_id) == shard.uri)
                ++count;
        }
        return count;
    };
    CHECK(own_file_macro_uses(*top_shard, "HDR_ONE") == 1);
    CHECK(own_file_macro_uses(*other_shard, "HDR_ONE") == 0);

    // Header declarations still resolve for includer tokens.
    CHECK(resolves_to(analyzer, top_path, "HDR_LP", header_uri));
    CHECK(resolves_to(analyzer, top_path, "hdr_add", header_uri));

    fs::remove_all(dir);
}

TEST_CASE("project index: a header-heavy file still resolves every name it can reach",
          "[index]") {
    // A file whose declaration table is dominated by `include`d content skips
    // building lookup entries for names it never mentions.  The names it *can*
    // reach are wider than the words in its own text, and each way of reaching
    // one is checked here:
    //
    //   * a plain reference to a header declaration;
    //   * a package member named only inside the body of a header-defined
    //     macro, reached through the scoped-name handler once the macro
    //     expands;
    //   * an escaped identifier, which slang reports with the backslash gone;
    //   * a package type and enum member reached through a wildcard import,
    //     in a file that *opens* with the `include -- there the first token of
    //     the parse tree belongs to the header's buffer, not the file's.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_header_mention_filter";
    fs::remove_all(dir);
    fs::create_directories(dir);

    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };

    // The headers have to dwarf the files including them, which is the shape the
    // filter engages for and the shape a real shared header has.
    std::string padding;
    for (int i = 0; i < 200; ++i)
        padding += "localparam int PAD" + std::to_string(i) + " = " + std::to_string(i) + ";\n";

    write_file(dir / "bigdefs.svh", "logic \\esc.sig ;\n" + padding);
    write_file(dir / "pkgdefs.svh", "package hdr_pkg;\n"
                                    "    typedef enum logic [1:0] { HDR_IDLE, HDR_RUN } hdr_state_t;\n"
                                    "    localparam int SECRET = 7;\n" +
                                        padding +
                                        "endpackage\n"
                                        "`define GET_SECRET hdr_pkg::SECRET\n");

    const auto user_path = dir / "user.sv";
    const auto scoped_path = dir / "scoped.sv";
    write_file(user_path, "module user;\n"
                          "`include \"bigdefs.svh\"\n"
                          "    logic a, c;\n"
                          "    always_comb a = PAD7;\n"
                          "    always_comb c = \\esc.sig ;\n"
                          "endmodule\n");
    write_file(scoped_path, "`include \"pkgdefs.svh\"\n"
                            "module scoped;\n"
                            "    import hdr_pkg::*;\n"
                            "    hdr_state_t st;\n"
                            "    int v;\n"
                            "    always_comb st = HDR_IDLE;\n"
                            "    always_comb v = `GET_SECRET;\n"
                            "endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files({user_path.string(), scoped_path.string()});
    analyzer.wait_for_background_index_idle();

    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);

    const auto user_uri = uri_from_path(user_path);
    const auto scoped_uri = uri_from_path(scoped_path);
    const auto pkgdefs_uri = uri_from_path(dir / "pkgdefs.svh");
    CHECK(resolves_to(analyzer, user_path, "PAD7", uri_from_path(dir / "bigdefs.svh")));
    CHECK(resolves_to(analyzer, user_path, "esc.sig", uri_from_path(dir / "bigdefs.svh")));
    CHECK(resolves_to(analyzer, scoped_path, "hdr_state_t", pkgdefs_uri));
    CHECK(resolves_to(analyzer, scoped_path, "HDR_IDLE", pkgdefs_uri));
    // SECRET is spelled nowhere in scoped.sv, only in the body of a macro that
    // the header defines.
    CHECK(resolves_to(analyzer, scoped_path, "SECRET", pkgdefs_uri));

    // Where the header's declarations end up.  A name user.sv resolves against
    // is kept in user.sv's shard; the rest of the header's bulk lives only in
    // the header's own shard, which is what stops N includers holding N copies.
    auto declares = [&](const std::string& uri, std::string_view name) {
        for (const auto& shard : snapshot->shards) {
            if (!shard.index || shard.uri != uri)
                continue;
            return std::any_of(shard.index->values.begin(), shard.index->values.end(),
                               [&](const ValueEntry& value) { return value.name == name; });
        }
        return false;
    };
    const auto bigdefs_uri = uri_from_path(dir / "bigdefs.svh");

    CHECK(declares(user_uri, "PAD7"));
    CHECK_FALSE(declares(user_uri, "PAD3"));
    CHECK(declares(bigdefs_uri, "PAD3"));

    fs::remove_all(dir);
}

TEST_CASE("syntax_index: a macro-declared class member resolves to the macro's own file",
          "[index]") {
    // A macro body can declare a whole member (UVM does this pervasively, e.g.
    // `UVM_SEQ_ITEM_PULL_IMP -> task get_next_item(...)).  Such a member's
    // position is reported at the macro's own definition site, so its file_id
    // must name that file too -- pairing an invocation-site file with a
    // definition-site line/col yields a location that exists in neither.
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / "lazyverilog_macro_decl_attribution";
    fs::create_directories(root);
    {
        std::ofstream header(root / "decl_macros.svh");
        header << "`define DECL_FIELD int magic_field;\n";
    }
    {
        std::ofstream source(root / "macro_decl_top.sv");
        source << "`include \"decl_macros.svh\"\n"
                  "class my_cls;\n"
                  "  `DECL_FIELD\n"
                  "  int normal_field;\n"
                  "endclass\n";
    }

    slang::SourceManager sm;
    sm.addUserDirectories(std::string_view(root.string()));
    auto tree = slang::syntax::SyntaxTree::fromFile((root / "macro_decl_top.sv").string(), sm);
    REQUIRE(tree);

    auto idx = SyntaxIndex::build(**tree);
    REQUIRE(idx.classes.size() == 1);

    auto field_named = [&](std::string_view name) -> const FieldEntry* {
        for (const auto& field : idx.classes[0].fields)
            if (field.name == name)
                return &field;
        return nullptr;
    };

    const auto* normal = field_named("normal_field");
    REQUIRE(normal != nullptr);
    CHECK(idx.source_uri(normal->file_id).ends_with("macro_decl_top.sv"));
    CHECK(normal->line == 4);

    // The macro-declared field is written at decl_macros.svh:1, not in the
    // file that invokes the macro.
    const auto* magic = field_named("magic_field");
    REQUIRE(magic != nullptr);
    CHECK(magic->line == 1);
    CHECK(idx.source_uri(magic->file_id).ends_with("decl_macros.svh"));
}

TEST_CASE("syntax_index: a type spelled as an object-like macro resolves to the aliased name",
          "[index]") {
    // The shard stores rendered type text, which preserves a macro's invocation
    // spelling.  That is right for dimensions -- Connect / Interface synthesize
    // source from port text -- but a base type name spelled `ITEM_T matches no
    // class in any lookup table, so member resolution on such a field dies at
    // the shard boundary while the live-AST path resolves it fine.
    const std::string source = "`define ITEM_T my_item\n"
                               "`define WIDTH 8\n"
                               "class my_item;\n"
                               "  int data_field;\n"
                               "endclass\n"
                               "class holder;\n"
                               "  `ITEM_T aliased;\n"
                               "  my_item plain;\n"
                               "  logic [`WIDTH-1:0] bus;\n"
                               "endclass\n";
    auto tree = slang::syntax::SyntaxTree::fromText(source);
    REQUIRE(tree != nullptr);
    auto idx = SyntaxIndex::build(*tree);

    auto holder = std::find_if(idx.classes.begin(), idx.classes.end(),
                               [](const ClassEntry& c) { return c.name == "holder"; });
    REQUIRE(holder != idx.classes.end());

    auto type_of = [&](std::string_view name) {
        for (const auto& field : holder->fields)
            if (field.name == name)
                return field.type;
        return std::string("<missing>");
    };

    CHECK(type_of("aliased") == "my_item");
    CHECK(type_of("plain") == "my_item");
    // A macro standing for a dimension keeps the user's spelling: there is no
    // base type name to resolve, and port/signal text is used to generate code.
    CHECK(type_of("bus").find("`WIDTH") != std::string::npos);
}

TEST_CASE("project index: the published shard order does not depend on hash order", "[index]") {
    // `module_by_name` keeps the first declaration it meets, on the promise that "first"
    // means something fixed.  The snapshot was built by walking two
    // unordered_maps, so "first" meant whichever bucket order the last rehash
    // produced.  SystemVerilog's module namespace is flat and global, so two
    // projects open in one session routinely both declare `fifo`, and the
    // winner could change on any republish -- one per indexing burst, one per
    // edit of a listed file -- with nothing in the tree having changed.
    //
    // Asserted as the invariant rather than by trying to catch a flip: headers
    // first, then files, each by path.  Eight files make an ascending bucket
    // order vanishingly unlikely to happen by accident.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_index_order";
    fs::remove_all(dir);
    fs::create_directories(dir);

    auto write_file = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    };

    write_file(dir / "shared.svh", "`define ORDER_W 4\n");
    std::vector<std::string> paths;
    for (char name = 'a'; name <= 'h'; ++name) {
        const auto path = dir / (std::string(1, name) + "_mod.sv");
        write_file(path, "`include \"shared.svh\"\nmodule m_" + std::string(1, name) +
                             ";\n    logic [`ORDER_W-1:0] sig;\nendmodule\n");
        paths.push_back(path.string());
    }

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_include_dirs({dir.string()});
    analyzer.set_extra_files(paths);
    analyzer.wait_for_background_index_idle();

    auto snapshot = analyzer.project_index_snapshot();
    REQUIRE(snapshot);
    REQUIRE(snapshot->shards.size() > 2);

    const auto header_uri = uri_from_path((dir / "shared.svh").string());
    bool seen_file = false;
    std::string previous;
    for (const auto& shard : snapshot->shards) {
        const bool is_header = shard.uri == header_uri;
        if (is_header) {
            // Headers lead: an includer's copy of a header's declarations can
            // be a burst behind, so a consumer scanning in order has to meet
            // the header's own shard first.
            CHECK(!seen_file);
        } else if (!seen_file) {
            seen_file = true;
            previous.clear();
        }
        CHECK(previous <= shard.path);
        previous = shard.path;
    }
    CHECK(seen_file);

    fs::remove_all(dir);
}

TEST_CASE("project index: a publish after an edit answers like a full rebuild", "[index]") {
    // A listed file's edit replaces one shard, and the publish it causes
    // patches that shard's slot into the installed snapshot instead of
    // re-gathering and re-sorting every shard under map_mutex_.  Whatever it
    // builds has to be what a fresh index of the same files builds: the same
    // slots in the same order, and the same class, specialization, macro and
    // module tables over them.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_incremental_publish";
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto write_file = [&dir](const std::string& name, const std::string& text) {
        std::ofstream out(dir / name, std::ios::binary);
        REQUIRE(out.good());
        out << text;
        return (dir / name).string();
    };

    write_file("defs.svh", "`define DEFS_W 4\nclass hdr_c;\n  int hdr_f;\nendclass\n");
    const auto base = write_file("base.sv", "`include \"defs.svh\"\n"
                                            "class base_c #(type T = int) extends hdr_c;\n"
                                            "  int base_f;\nendclass\n"
                                            "typedef base_c #(int) base_t;\n"
                                            "module fifo;\nendmodule\n");
    std::vector<std::string> paths{
        base,
        write_file("child.sv", "class child_c extends base_c;\n  int child_f;\nendclass\n"),
        write_file("a_fifo.sv", "module fifo;\nendmodule\nmodule top;\nendmodule\n"),
        write_file("z_other.sv", "class other_c;\nendclass\n"),
    };

    const auto index_of = [&](Analyzer& analyzer) {
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_include_dirs({dir.string()});
        analyzer.set_extra_files(paths);
        analyzer.wait_for_background_index_idle();
    };
    Analyzer edited;
    index_of(edited);
    const auto before = edited.project_index_snapshot();
    const auto declares = [](const ProjectIndexSnapshot& snapshot, const std::string& name) {
        return std::ranges::any_of(snapshot.shards, [&](const auto& shard) {
            return std::ranges::count(shard.index->classes, name, &ClassEntry::name) > 0;
        });
    };
    REQUIRE(declares(*before, "base_c"));
    REQUIRE_FALSE(declares(*before, "extra_c"));

    // The edit adds a field, a class, a specialization and a macro, and drops
    // the module: every table the publish fills has an entry come or go.
    write_file("base.sv", "`include \"defs.svh\"\n"
                          "`define BASE_M 1\n"
                          "class base_c #(type T = int) extends hdr_c;\n"
                          "  int base_f;\n  int base_g;\nendclass\n"
                          "class extra_c;\nendclass\n"
                          "typedef base_c #(int) base_t;\n"
                          "typedef base_c #(bit) bit_base_t;\n");
    edited.refresh_changed_extra_files({uri_from_path(base)});
    edited.wait_for_background_index_idle();
    const auto patched = edited.project_index_snapshot();
    REQUIRE(patched != before);

    Analyzer fresh;
    index_of(fresh);
    const auto full = fresh.project_index_snapshot();

    REQUIRE(patched->shards.size() == full->shards.size());
    for (size_t i = 0; i < full->shards.size(); ++i) {
        CHECK(patched->shards[i].path == full->shards[i].path);
        CHECK(patched->shards[i].index->classes.size() == full->shards[i].index->classes.size());
        CHECK(patched->shards[i].index->modules.size() == full->shards[i].index->modules.size());
    }
    CHECK(patched->macro_shard_slots == full->macro_shard_slots);
    REQUIRE(patched->module_by_name.size() == full->module_by_name.size());
    for (const auto& [name, ref] : full->module_by_name) {
        const auto it = patched->module_by_name.find(name);
        REQUIRE(it != patched->module_by_name.end());
        CHECK(it->second.shard_slot == ref.shard_slot);
        CHECK(it->second.module_index == ref.module_index);
        // The ref reads the shard the slot now holds, not the one it replaced.
        CHECK(it->second.shard == patched->shards[ref.shard_slot].index);
    }
    CHECK(patched->module_duplicates.size() == full->module_duplicates.size());
    CHECK(!patched->module_duplicates.contains("fifo"));

    REQUIRE(declares(*patched, "extra_c"));
    fs::remove_all(dir);
}

TEST_CASE("project index: a file closed before its first shard is read again", "[index]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_closed_early";
    std::filesystem::create_directories(dir);
    const auto path = (dir / "mid.sv").string();
    const std::string text = "module mid;\nendmodule\n";
    std::ofstream(path) << text;
    const auto uri = uri_from_path(path);

    // Opens the buffer while the first read of the file is running.
    Analyzer analyzer;
    analyzer.set_parse_paused(true);
    std::atomic<bool> opened{false};
    analyzer.set_background_index_hook_for_testing([&](const std::string&, bool) {
        if (!opened.exchange(true))
            analyzer.enqueue_parse(uri, text);
    });
    analyzer.set_extra_files({path});
    analyzer.wait_for_background_index_idle();
    // That read is dropped for the buffer, which has no shard before its parse.
    REQUIRE_FALSE(analyzer.has_filelist_shard_for_testing(uri));

    analyzer.close(uri);
    analyzer.wait_for_background_index_idle();
    CHECK(analyzer.has_filelist_shard_for_testing(uri));
    CHECK(analyzer.project_index_snapshot()->module_by_name.contains("mid"));

    // A file that is not listed is not read.
    const auto other = uri_from_path((dir / "other.sv").string());
    analyzer.enqueue_parse(other, "module other;\nendmodule\n");
    analyzer.close(other);
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(analyzer.has_filelist_shard_for_testing(other));
    std::filesystem::remove_all(dir);
}

TEST_CASE("project index: a publish that a clear overtook is dropped", "[index]") {
    // The publish builds with map_mutex_ released.  A clear landing in that
    // window (here: the filelist emptied) moves the epoch, and the finished
    // build must not put back the shards the clear dropped.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_publish_epoch_drop";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto path = (dir / "a.sv").string();
    std::ofstream(path, std::ios::binary) << "module a_mod;\nendmodule\n";

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    std::atomic<bool> armed{false};
    analyzer.set_project_index_build_hook_for_testing([&] {
        if (armed.exchange(false))
            analyzer.set_extra_files({});
    });
    analyzer.set_extra_files({path});
    analyzer.wait_for_background_index_idle();
    REQUIRE(analyzer.project_index_snapshot()->module_by_name.contains("a_mod"));

    std::ofstream(path, std::ios::binary) << "module a_mod;\nendmodule\nmodule b_mod;\nendmodule\n";
    armed = true;
    analyzer.refresh_changed_extra_files({uri_from_path(path)});
    analyzer.wait_for_background_index_idle();
    CHECK(!armed); // the edit's publish reached the build
    CHECK(analyzer.project_index_snapshot()->shards.empty());

    analyzer.set_project_index_build_hook_for_testing({});
    fs::remove_all(dir);
}

TEST_CASE("project index: idle waits until a publish dropped the snapshot it replaced",
          "[index]") {
    // The replaced snapshot is destroyed off map_mutex_, and it holds every
    // shard it was built from.  Idle has to cover that, or a caller that waits
    // for idle still finds a replaced shard alive.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_publish_drops_replaced";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto path = (dir / "a.sv").string();
    const auto uri = uri_from_path(path);
    std::ofstream(path, std::ios::binary) << "module a_mod;\nendmodule\n";

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({path});
    analyzer.wait_for_background_index_idle();
    std::weak_ptr<const SyntaxIndex> old_shard;
    {
        const auto snapshot = analyzer.extra_index_snapshot_ptr();
        for (const auto& shard : *snapshot)
            if (shard.uri == uri)
                old_shard = shard.index;
    }
    REQUIRE(!old_shard.expired());

    // Hold the window open: a waiter that is woken before the drop sees it.
    analyzer.set_project_index_install_hook_for_testing(
        [] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); });
    std::ofstream(path, std::ios::binary) << "module a_mod;\nendmodule\nmodule b_mod;\nendmodule\n";
    analyzer.refresh_changed_extra_files({uri});
    analyzer.wait_for_background_index_idle();
    analyzer.wait_for_index_cache_writes_idle();
    CHECK(old_shard.expired());
    CHECK(analyzer.project_index_snapshot()->module_by_name.contains("b_mod"));

    analyzer.set_project_index_install_hook_for_testing({});
    fs::remove_all(dir);
}

TEST_CASE("project index: a publish with no shard replaced keeps the snapshot", "[index]") {
    // Deleting a listed file that is already gone erases nothing but still
    // requests a publish: its input is the installed snapshot with no patches,
    // which is that snapshot unchanged, so it is installed again as is.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_publish_no_patches";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const auto a = (dir / "a.sv").string();
    const auto b = (dir / "b.sv").string();
    std::ofstream(a, std::ios::binary) << "module a_mod;\nendmodule\n";
    std::ofstream(b, std::ios::binary) << "module b_mod;\nendmodule\n";

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({a, b});
    analyzer.wait_for_background_index_idle();

    fs::remove(b);
    analyzer.refresh_changed_extra_files({}, {uri_from_path(b)});
    analyzer.wait_for_background_index_idle();
    const auto before = analyzer.project_index_snapshot();
    REQUIRE(before->module_by_name.contains("a_mod"));
    REQUIRE(!before->module_by_name.contains("b_mod"));

    analyzer.refresh_changed_extra_files({}, {uri_from_path(b)});
    analyzer.wait_for_background_index_idle();
    CHECK(analyzer.project_index_snapshot() == before);

    fs::remove_all(dir);
}

namespace {

/// A throwaway project of @p count trivial modules, indexed and ready to time.
///
/// Held by unique_ptr because Analyzer is neither movable nor copyable, and
/// both halves of a scaling comparison have to exist at once -- see the
/// interleaving note in the guards below.
struct SizedProject {
    std::filesystem::path dir;
    std::unique_ptr<Analyzer> analyzer;

    SizedProject(const std::string& tag, int count) {
        namespace fs = std::filesystem;
        dir = fs::temp_directory_path() / (tag + "_" + std::to_string(count));
        fs::remove_all(dir);
        fs::create_directories(dir);
        std::vector<std::string> paths;
        for (int i = 0; i < count; ++i) {
            const auto path = dir / ("m" + std::to_string(i) + ".sv");
            std::ofstream out(path);
            out << "module m" << i << ";\n  logic [7:0] sig;\nendmodule\n";
            paths.push_back(path.string());
        }
        analyzer = std::make_unique<Analyzer>();
        analyzer->set_project_index_publish_debounce_ms(0);
        analyzer->set_extra_files(paths);
        analyzer->wait_for_background_index_idle();
    }
    ~SizedProject() {
        analyzer.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

/// What 500 edits cost of a buffer that is not a filelist entry and that
/// nothing `include`s.  Every keystroke on it is the "nothing depends on me"
/// case.
double unrelated_edits_cost(Analyzer& analyzer, bool read_snapshots) {
    const std::string uri = "file:///tmp/lazyverilog_scaling_edit.sv";
    return scaling::cost([&] {
        for (int i = 0; i < 500; ++i) {
            analyzer.change(uri, "module edit;\n// e" + std::to_string(i) + "\nendmodule\n");
            if (read_snapshots) {
                // What a request handler does next.
                (void)analyzer.extra_index_snapshot_ptr();
                (void)analyzer.extra_file_snapshot_ptr();
            }
        }
    });
}

} // namespace

TEST_CASE("project index: an edit's include fanout does not scale with the project",
          "[index][scaling]") {
    // didChange asks "does anything `include this file", and for an ordinary
    // .sv file the answer is no.  Answering it used to walk every shard in the
    // project and compare the edited URI against each one's dependency list --
    // under map_mutex_, the lock every request handler and index worker
    // contends for, on every keystroke.  Measured at ~6.5 ns per shard per
    // keystroke, which is ~30 us at 5000 files and ~130 us at 20000, for a
    // question whose answer is always "no".
    //
    // Both halves do the same work on projects of 200 and 1600 files: ~1, and
    // ~FANOUT with the walk.
    SizedProject small("lazyverilog_fanout_scaling", 200);
    SizedProject large("lazyverilog_fanout_scaling", 1600);
    const std::string uri = "file:///tmp/lazyverilog_scaling_edit.sv";
    small.analyzer->open(uri, "module edit;\nendmodule\n");
    large.analyzer->open(uri, "module edit;\nendmodule\n");

    scaling::check(
        "edit fanout", 1.4, 1,
        [&] { return unrelated_edits_cost(*small.analyzer, /*read_snapshots=*/false); },
        [&] { return unrelated_edits_cost(*large.analyzer, /*read_snapshots=*/false); });
}

TEST_CASE("project index: indexing a file is linear in its modules", "[index][scaling]") {
    // A netlist is one file of thousands of modules.  Each of them used to split
    // the text of the whole file into lines, in the shard's build and in the
    // open buffer's.  The same number of modules either way, in 16 files or 1.
    const auto parsed = [](Analyzer& analyzer, int modules) {
        std::string text;
        for (int i = 0; i < modules; ++i) {
            const auto id = std::to_string(i);
            text += "module m" + id + "(input logic a, output logic b);\n  cell_x u(.a(a), .b(b));\n"
                    "endmodule\n";
        }
        analyzer.open("file:///tmp/lazyverilog_netlist.sv", text);
        return analyzer.get_state("file:///tmp/lazyverilog_netlist.sv");
    };
    Analyzer few, many;
    const auto small = parsed(few, 250), large = parsed(many, 4000);
    REQUIRE((small && small->tree && large && large->tree));
    const auto ms = [](auto&& body) {
        const auto start = std::chrono::steady_clock::now();
        body();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    };
    const auto check = [&](const char* what, auto&& build) {
        auto small_ms = std::numeric_limits<double>::max(), large_ms = small_ms;
        for (int round = 0; round < 7; ++round) {
            small_ms = std::min(small_ms, ms([&] {
                                    for (int i = 0; i < 16; ++i)
                                        CHECK(build(*small).instances.size() == 250);
                                }));
            large_ms = std::min(large_ms, ms([&] { CHECK(build(*large).instances.size() == 4000); }));
        }
        std::cerr << "[scaling] " << what << ": 16 x 250 modules " << small_ms << " ms, 4000 "
                  << large_ms << " ms, ratio " << large_ms / small_ms << "\n";
        CHECK(large_ms / small_ms < 2.5);
    };
    check("shard", [](const DocumentState& state) {
        return SyntaxIndex::build(*state.tree);
    });
    check("open buffer", [](const DocumentState& state) { return build_dynamic_file_index(state); });
}

TEST_CASE("project index: an unrelated edit does not rebuild the project snapshots",
          "[index][scaling]") {
    // The two ExtraFile/ExtraIndex snapshots summarize the shards.  Only the
    // ExtraFileInfo one consults docs_ at all -- it attaches the live state to
    // a project file that happens to be open -- and only for files it holds a
    // shard for.  Both were dropped on every open, change, parse commit and
    // close, whatever the buffer was.
    //
    // Each rebuild copies a path and a URI per project file under map_mutex_,
    // so the first hover, go-to-definition, RTL-tree or workspace-symbol
    // request after any keystroke anywhere paid 2N string copies while holding
    // the lock every request handler and index worker contends for -- for a
    // buffer the snapshots do not mention.
    //
    // A sample is 500 edits, each with the two snapshot reads a request handler
    // makes after it, on projects of 200 and 1600 files: ~1, and ~7 with the
    // rebuilds.
    //
    // At 1600 shards the rebuild cost 171 us per keystroke against 8 without it.
    SizedProject small("lazyverilog_snapshot_scaling", 200);
    SizedProject large("lazyverilog_snapshot_scaling", 1600);
    const std::string uri = "file:///tmp/lazyverilog_scaling_edit.sv";
    small.analyzer->open(uri, "module edit;\nendmodule\n");
    large.analyzer->open(uri, "module edit;\nendmodule\n");

    scaling::check(
        "unrelated edit and snapshots", 1.6, 1,
        [&] { return unrelated_edits_cost(*small.analyzer, /*read_snapshots=*/true); },
        [&] { return unrelated_edits_cost(*large.analyzer, /*read_snapshots=*/true); });
}

TEST_CASE("project index: the extra-file snapshots are ordered too", "[index]") {
    // The same defect as the published snapshot, in the two vectors request
    // handlers read directly.  connect.cpp's find_module() takes the first
    // shard whose module table holds the name, and definition and hover run
    // by-name lookups over the same order -- so it was decided by whichever
    // bucket order the last rehash of the shard map produced, and could change
    // on any republish with nothing in the tree having changed.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "lazyverilog_extra_snapshot_order";
    fs::remove_all(dir);
    fs::create_directories(dir);

    std::vector<std::string> paths;
    for (char name = 'a'; name <= 'h'; ++name) {
        const auto path = dir / (std::string(1, name) + "_mod.sv");
        std::ofstream out(path);
        out << "module m_" << name << ";\n  logic [7:0] sig;\nendmodule\n";
        paths.push_back(path.string());
    }

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files(paths);
    analyzer.wait_for_background_index_idle();

    const auto files = analyzer.extra_file_snapshot_ptr();
    REQUIRE(files);
    REQUIRE(files->size() == paths.size());
    CHECK(std::is_sorted(files->begin(), files->end(),
                         [](const ExtraFileInfo& a, const ExtraFileInfo& b) {
                             return a.path < b.path;
                         }));

    const auto indexes = analyzer.extra_index_snapshot_ptr();
    REQUIRE(indexes);
    REQUIRE(indexes->size() == paths.size());
    CHECK(std::is_sorted(indexes->begin(), indexes->end(),
                         [](const ExtraIndexInfo& a, const ExtraIndexInfo& b) {
                             return a.path < b.path;
                         }));

    fs::remove_all(dir);
}

TEST_CASE("project index: published when the last listed file is not there", "[project-index]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_missing_last";
    std::filesystem::create_directories(dir);
    const auto there = (dir / "there.sv").string();
    const auto gone = (dir / "gone.sv").string();
    std::filesystem::remove(gone);
    std::ofstream(there) << "module there;\nendmodule\n";
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({there, gone});
    analyzer.wait_for_background_index_idle();
    CHECK(analyzer.project_index_snapshot()->module_by_name.contains("there"));
    std::filesystem::remove_all(dir);
}
