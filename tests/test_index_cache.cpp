// Guards the on-disk shard cache.
//
// Everything here is about one property: a shard that comes back from disk must
// answer exactly what the shard that went in would have answered.  A cache that
// is merely *close* is worse than no cache, because the difference shows up as
// a symbol that resolves before a restart and not after -- the hardest kind of
// bug for a user to report.
//
// So the round-trip tests compare whole tables rather than spot-checking a few
// fields, and they build their input by parsing real source rather than by
// hand: a hand-built index only ever exercises the fields whoever wrote the
// test remembered.
#include "name_graph.hpp"
#include "formal_arguments.hpp"
#include "index_cache.hpp"
#include "syntax_index.hpp"
#include "syntax_index_shared.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

/// A throwaway directory that cleans itself up.
class TempDir {
  public:
    explicit TempDir(const std::string& tag) {
        path_ = std::filesystem::temp_directory_path() / ("lazyverilog-cache-" + tag);
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

    std::filesystem::path write(const std::string& name, const std::string& text) const {
        const auto file = path_ / name;
        // A name may address a subdirectory: include directories only mean
        // something when there is more than one place a header can live.
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary);
        out << text;
        return file;
    }

  private:
    std::filesystem::path path_;
};

const char* kSource = R"(
`define WIDTH_OF(x) $bits(x)

package cfg_pkg;
    parameter int DEPTH = 8;
    import "DPI-C" function int c_model(input int v);
    typedef logic [7:0] byte_t;
    typedef enum { IDLE, BUSY, DONE } state_e;
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } split_t;

    function automatic int doubled(int v);
        return v * 2;
    endfunction

    class request;
        int unsigned id;
        byte_t payload;
        function new(int unsigned id_);
            this.id = id_;
        endfunction
        virtual function int cost();
            return doubled(id);
        endfunction
    endclass

    class request_queue #(type T = request, int N = 4) extends queue_base #(T, .DEPTH(N));
        T head;
    endclass
endpackage

interface bus_if (input logic clk);
    logic        valid;
    logic [31:0] data;
    modport master (output valid, output data);
    modport slave  (input valid, input data);
    clocking cb @(posedge clk);
        output valid;
        input  data;
    endclocking
endinterface

module leaf #(parameter int W = 4) (
    input  logic         clk,
    input  logic [W-1:0] d,
    output logic [W-1:0] q
);
    always_ff @(posedge clk) q <= d;
endmodule

module top import cfg_pkg::*; (
    input logic clk,
    bus_if      bus
);
    localparam int LOCAL_W = DEPTH;
    logic [LOCAL_W-1:0] stage;
    state_e             state;

    leaf #(.W(LOCAL_W)) u_leaf (.clk(clk), .d(stage), .q());

    for (genvar gi = 0; gi < 2; gi++) begin : g_lane
        logic [7:0] acc;
    end
endmodule
)";

/// Build an index the way the background indexer does: parsed from a real file,
/// Declarations depth, scoped to that file.
SyntaxIndex build_index(const std::filesystem::path& file) {
    auto sm = make_lsp_source_manager();
    auto tree_or_error = slang::syntax::SyntaxTree::fromFile(file.string(), *sm);
    REQUIRE(tree_or_error);
    auto tree = *tree_or_error;
    REQUIRE(tree != nullptr);

    const auto buffers = tree->getSourceBufferIds();
    REQUIRE(!buffers.empty());
    const auto source = sm->getSourceText(buffers.front());
    const auto uri = uri_from_source_buffer(*sm, buffers.front());
    REQUIRE(!uri.empty());
    return SyntaxIndex::build(*tree, source, IndexDepth::Declarations, uri);
}

/// Field-by-field equality over every table the cache stores.  Written out
/// rather than defaulted because the entry structs have no operator==, and
/// adding one to them purely for a test would put it on the request path's
/// types.
void require_same_index(const SyntaxIndex& a, const SyntaxIndex& b) {
    REQUIRE(a.source_files == b.source_files);
    REQUIRE(a.include_dependencies == b.include_dependencies);
    REQUIRE(a.interface_names == b.interface_names);
    REQUIRE(a.package_names == b.package_names);
    REQUIRE(a.package_symbols == b.package_symbols);

    REQUIRE(a.modules.size() == b.modules.size());
    for (size_t i = 0; i < a.modules.size(); ++i) {
        const auto& x = a.modules[i];
        const auto& y = b.modules[i];
        INFO("module " << x.name);
        CHECK(x.name == y.name);
        CHECK(x.file_id == y.file_id);
        CHECK(x.line == y.line);
        CHECK(x.col == y.col);
        CHECK(x.header_semi_line == y.header_semi_line);
        CHECK(x.header_semi_col == y.header_semi_col);
        CHECK(x.has_port_list == y.has_port_list);
        CHECK(x.ansi_port_list == y.ansi_port_list);
        CHECK(x.port_list_has_ports == y.port_list_has_ports);
        CHECK(x.port_list_close_line == y.port_list_close_line);
        CHECK(x.port_list_close_col == y.port_list_close_col);
        REQUIRE(x.ports.size() == y.ports.size());
        for (size_t p = 0; p < x.ports.size(); ++p) {
            INFO("port " << x.ports[p].name);
            CHECK(x.ports[p].name == y.ports[p].name);
            CHECK(x.ports[p].file_id == y.ports[p].file_id);
            CHECK(x.ports[p].direction == y.ports[p].direction);
            CHECK(x.ports[p].type == y.ports[p].type);
            CHECK(x.ports[p].decl_type == y.ports[p].decl_type);
            CHECK(x.ports[p].signal_decl_type == y.ports[p].signal_decl_type);
            CHECK(x.ports[p].default_value == y.ports[p].default_value);
            CHECK(x.ports[p].line == y.ports[p].line);
            CHECK(x.ports[p].col == y.ports[p].col);
        }
        REQUIRE(x.modports.size() == y.modports.size());
        for (size_t m = 0; m < x.modports.size(); ++m) {
            CHECK(x.modports[m].name == y.modports[m].name);
            CHECK(x.modports[m].file_id == y.modports[m].file_id);
            CHECK(x.modports[m].line == y.modports[m].line);
            CHECK(x.modports[m].col == y.modports[m].col);
        }
        // Derived on load, so it has to be rebuilt, not carried.
        CHECK(x.port_by_name == y.port_by_name);
        CHECK(x.port_order == y.port_order);
        CHECK(x.facts == y.facts);
    }
    CHECK(a.skipped_modules == b.skipped_modules);

    REQUIRE(a.instances.size() == b.instances.size());
    for (size_t i = 0; i < a.instances.size(); ++i) {
        const auto& x = a.instances[i];
        const auto& y = b.instances[i];
        INFO("instance " << x.instance_name);
        CHECK(x.module_name == y.module_name);
        CHECK(x.instance_name == y.instance_name);
        CHECK(x.parent_module == y.parent_module);
        CHECK(x.file_id == y.file_id);
        CHECK(x.line == y.line);
        CHECK(x.start_line == y.start_line);
        CHECK(x.end_line == y.end_line);
        REQUIRE(x.connections.size() == y.connections.size());
        for (size_t c = 0; c < x.connections.size(); ++c) {
            CHECK(x.connections[c].port_name == y.connections[c].port_name);
            CHECK(x.connections[c].signal_name == y.connections[c].signal_name);
            CHECK(x.connections[c].file_id == y.connections[c].file_id);
            CHECK(x.connections[c].line == y.connections[c].line);
            CHECK(x.connections[c].col == y.connections[c].col);
            CHECK(x.connections[c].hint_col == y.connections[c].hint_col);
        }
    }

    REQUIRE(a.classes.size() == b.classes.size());
    for (size_t i = 0; i < a.classes.size(); ++i) {
        const auto& x = a.classes[i];
        const auto& y = b.classes[i];
        INFO("class " << x.name);
        CHECK(x.name == y.name);
        CHECK(x.file_id == y.file_id);
        CHECK(x.base_class == y.base_class);
        CHECK(x.parent_scope == y.parent_scope);
        CHECK(x.line == y.line);
        CHECK(x.col == y.col);
        const auto same_params = [](const std::vector<ClassParamEntry>& p,
                                    const std::vector<ClassParamEntry>& q) {
            REQUIRE(p.size() == q.size());
            for (size_t k = 0; k < p.size(); ++k) {
                CHECK(p[k].name == q[k].name);
                CHECK(p[k].value == q[k].value);
            }
        };
        same_params(x.params, y.params);
        same_params(x.base_args, y.base_args);
        REQUIRE(x.fields.size() == y.fields.size());
        for (size_t f = 0; f < x.fields.size(); ++f) {
            CHECK(x.fields[f].name == y.fields[f].name);
            CHECK(x.fields[f].type == y.fields[f].type);
            CHECK(x.fields[f].file_id == y.fields[f].file_id);
            CHECK(x.fields[f].line == y.fields[f].line);
            CHECK(x.fields[f].col == y.fields[f].col);
        }
        REQUIRE(x.methods.size() == y.methods.size());
        for (size_t m = 0; m < x.methods.size(); ++m) {
            INFO("method " << x.methods[m].name);
            CHECK(x.methods[m].name == y.methods[m].name);
            CHECK(x.methods[m].return_type == y.methods[m].return_type);
            CHECK(x.methods[m].params == y.methods[m].params);
            CHECK(x.methods[m].is_task == y.methods[m].is_task);
            CHECK(x.methods[m].file_id == y.methods[m].file_id);
            CHECK(x.methods[m].line == y.methods[m].line);
            CHECK(x.methods[m].col == y.methods[m].col);
        }
    }

    REQUIRE(a.typedefs.size() == b.typedefs.size());
    for (size_t i = 0; i < a.typedefs.size(); ++i) {
        const auto& x = a.typedefs[i];
        const auto& y = b.typedefs[i];
        INFO("typedef " << x.name);
        CHECK(x.name == y.name);
        CHECK(x.resolved == y.resolved);
        CHECK(x.parent_scope == y.parent_scope);
        CHECK(x.file_id == y.file_id);
        CHECK(x.is_enum == y.is_enum);
        CHECK(x.is_struct == y.is_struct);
        CHECK(x.line == y.line);
        CHECK(x.col == y.col);
        REQUIRE(x.enum_members.size() == y.enum_members.size());
        for (size_t e = 0; e < x.enum_members.size(); ++e) {
            CHECK(x.enum_members[e].name == y.enum_members[e].name);
            CHECK(x.enum_members[e].file_id == y.enum_members[e].file_id);
            CHECK(x.enum_members[e].line == y.enum_members[e].line);
            CHECK(x.enum_members[e].col == y.enum_members[e].col);
        }
        REQUIRE(x.fields.size() == y.fields.size());
        for (size_t f = 0; f < x.fields.size(); ++f) {
            CHECK(x.fields[f].name == y.fields[f].name);
            CHECK(x.fields[f].type == y.fields[f].type);
            CHECK(x.fields[f].file_id == y.fields[f].file_id);
            CHECK(x.fields[f].line == y.fields[f].line);
            CHECK(x.fields[f].col == y.fields[f].col);
        }
    }

    REQUIRE(a.macros.size() == b.macros.size());
    for (size_t i = 0; i < a.macros.size(); ++i) {
        CHECK(a.macros[i].name == b.macros[i].name);
        CHECK(a.macros[i].file_id == b.macros[i].file_id);
        CHECK(a.macros[i].is_function_like == b.macros[i].is_function_like);
        CHECK(a.macros[i].params == b.macros[i].params);
        CHECK(a.macros[i].line == b.macros[i].line);
        CHECK(a.macros[i].col == b.macros[i].col);
        CHECK(a.macros[i].body == b.macros[i].body);
    }

    REQUIRE(a.values.size() == b.values.size());
    for (size_t i = 0; i < a.values.size(); ++i) {
        const auto& x = a.values[i];
        const auto& y = b.values[i];
        INFO("value " << x.name);
        CHECK(x.name == y.name);
        CHECK(x.type == y.type);
        CHECK(x.kind == y.kind);
        CHECK(x.parent_scope == y.parent_scope);
        CHECK(x.generate_label == y.generate_label);
        CHECK(x.default_value == y.default_value);
        CHECK(x.file_id == y.file_id);
        CHECK(x.scope_start_line == y.scope_start_line);
        CHECK(x.scope_end_line == y.scope_end_line);
        CHECK(x.line == y.line);
        CHECK(x.col == y.col);
        CHECK(x.signature == y.signature);
    }

    REQUIRE(a.imports.size() == b.imports.size());
    for (size_t i = 0; i < a.imports.size(); ++i) {
        CHECK(a.imports[i].package_name == b.imports[i].package_name);
        CHECK(a.imports[i].symbol_name == b.imports[i].symbol_name);
        CHECK(a.imports[i].wildcard == b.imports[i].wildcard);
        CHECK(a.imports[i].parent_scope == b.imports[i].parent_scope);
        CHECK(a.imports[i].file_id == b.imports[i].file_id);
        CHECK(a.imports[i].start_line == b.imports[i].start_line);
        CHECK(a.imports[i].end_line == b.imports[i].end_line);
        CHECK(a.imports[i].start_col == b.imports[i].start_col);
        CHECK(a.imports[i].end_col == b.imports[i].end_col);
    }

    REQUIRE(a.macro_references.size() == b.macro_references.size());
    for (size_t i = 0; i < a.macro_references.size(); ++i) {
        const auto& x = a.macro_references[i];
        const auto& y = b.macro_references[i];
        INFO("reference " << x.name << " @" << x.line << ":" << x.col);
        CHECK(x.name == y.name);
        CHECK(x.file_id == y.file_id);
        CHECK(x.line == y.line);
        CHECK(x.col == y.col);
        CHECK(x.end_col == y.end_col);
    }

    REQUIRE((a.names != nullptr) == (b.names != nullptr));
    if (a.names)
        CHECK((*a.names == *b.names));

    CHECK(a.module_by_name == b.module_by_name);
    CHECK(a.class_by_name == b.class_by_name);
    CHECK(a.typedef_by_name == b.typedef_by_name);
    CHECK(a.source_file_ids == b.source_file_ids);
    CHECK(a.package_value_by_scoped_name == b.package_value_by_scoped_name);
    CHECK(a.package_type_by_scoped_name == b.package_type_by_scoped_name);
    CHECK(a.package_class_by_scoped_name == b.package_class_by_scoped_name);
}

IndexCache::Key some_key() {
    return IndexCache::Key{
        .content = IndexCache::digest_bytes("content"),
        .config = IndexCache::digest_bytes("config"),
        .dependencies = {{"file:///a.svh", IndexCache::digest_bytes("a")},
                         {"file:///b.svh", IndexCache::digest_bytes("b")}},
    };
}

} // namespace

TEST_CASE("index cache: a parsed shard survives a round trip unchanged", "[index-cache]") {
    TempDir dir("roundtrip");
    const auto file = dir.write("design.sv", kSource);
    const auto original = build_index(file);

    // The corpus has to actually populate what is being compared, or the
    // comparison passes by describing two empty indexes.
    REQUIRE(original.modules.size() >= 3);
    REQUIRE(!original.classes.empty());
    const auto queue = original.class_by_name.find("request_queue");
    REQUIRE(queue != original.class_by_name.end());
    const auto& queue_class = original.classes[queue->second];
    REQUIRE(queue_class.params.size() == 2);
    CHECK(queue_class.params[0].name == "T");
    CHECK(queue_class.params[0].value == "request");
    CHECK(queue_class.params[1].value == "4");
    REQUIRE(queue_class.base_args.size() == 2);
    CHECK(queue_class.base_args[0].name.empty());
    CHECK(queue_class.base_args[0].value == "T");
    CHECK(queue_class.base_args[1].name == "DEPTH");
    CHECK(queue_class.base_args[1].value == "N");
    REQUIRE(!original.typedefs.empty());
    REQUIRE(!original.values.empty());
    REQUIRE(!original.instances.empty());
    REQUIRE(!original.macro_references.empty());
    REQUIRE(!original.package_names.empty());
    REQUIRE(!original.interface_names.empty());
    REQUIRE(!original.package_symbols.empty());
    REQUIRE(!original.macros.empty());
    CHECK(original.macros.front().body == "$bits(x)");

    const auto bytes = serialize_index_shard(some_key(), original);
    const auto loaded = deserialize_index_shard(bytes);
    REQUIRE(loaded.has_value());
    require_same_index(original, loaded->index);
}

TEST_CASE("index cache: the name graph round-trips", "[index-cache][names]") {
    TempDir dir("roundtrip-names");
    dir.write("part.svh", "int from_part;\n");
    const auto path = dir.write("design.sv", R"(
package p;
`include "part.svh"
class base #(type T = int, int N = 1);
    extern virtual function int f(int a, int b[string]);
    static T held[$];
endclass
class child extends base #(logic, 2);
endclass
endpackage
import p::*;
export p::base;
export *::*;
`define NET(n) wire n;
module leaf (input clk, input d);
endmodule
module top (input clk);
    `NET(made)
    `NOBODY_DEFINES(clk)
    leaf u (.clk, .d(made));
    child c;
    initial void'(c.f(.a(1), .b(c.held[0])));
endmodule
)");
    const auto tree = slang::syntax::SyntaxTree::fromFile(path.string());
    REQUIRE(tree);
    auto index = SyntaxIndex::build(**tree);
    index.names = names::build(**tree).front().graph;
    const auto& graph = *index.names;
    REQUIRE_FALSE(graph.files.empty());
    REQUIRE_FALSE(graph.exprs.empty());
    REQUIRE_FALSE(graph.scopes.empty());
    REQUIRE_FALSE(graph.decls.empty());
    REQUIRE_FALSE(graph.uses.empty());
    REQUIRE_FALSE(graph.imports.empty());
    REQUIRE_FALSE(graph.specialized.empty());
    REQUIRE_FALSE(graph.includes.empty());
    REQUIRE(graph.unexpanded == std::vector<std::string>{"NOBODY_DEFINES"});

    const auto loaded = deserialize_index_shard(serialize_index_shard(some_key(), index));
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->index.names);
    require_same_index(index, loaded->index);
}

// What format 23 and format 24 store differently from 22, in one shard.
TEST_CASE("index cache: port order, skipped modules and macro constructors round-trip",
          "[index-cache]") {
    TempDir dir("roundtrip-formats");
    const auto original = build_index(dir.write("design.sv", R"(
`define PORT_COMMON function new(string name, int max_size = 1); endfunction
class port_c;
    `PORT_COMMON
endclass
module leaf (clk, d);
    input d;
    input clk;
endmodule
`ifdef NEVER_DEFINED
module other (input a);
endmodule
`endif
)"));
    const auto loaded = deserialize_index_shard(serialize_index_shard(some_key(), original));
    REQUIRE(loaded.has_value());
    require_same_index(original, loaded->index);

    const auto& index = loaded->index;
    REQUIRE(index.modules.size() == 1);
    CHECK(index.modules[0].port_order.status == PortOrderStatus::Known);
    REQUIRE(index.modules[0].port_order.slots.size() == 2);
    CHECK(index.modules[0].port_order.slots[0].name == "clk");
    CHECK(index.modules[0].port_order.slots[1].name == "d");
    REQUIRE(index.skipped_modules.size() == 1);
    CHECK(index.skipped_modules[0].name == "other");
    REQUIRE(index.classes.size() == 1);
    REQUIRE(index.classes[0].methods.size() == 1);
    CHECK(index.classes[0].methods[0].name == "new");
    CHECK(index.classes[0].methods[0].return_type.empty());
}

TEST_CASE("index cache: the key round-trips with the shard", "[index-cache]") {
    TempDir dir("key");
    const auto file = dir.write("design.sv", kSource);
    const auto key = some_key();

    const auto loaded = deserialize_index_shard(serialize_index_shard(key, build_index(file)));
    REQUIRE(loaded.has_value());
    CHECK(loaded->key.content == key.content);
    CHECK(loaded->key.config == key.config);
    REQUIRE(loaded->key.dependencies.size() == key.dependencies.size());
    for (size_t i = 0; i < key.dependencies.size(); ++i) {
        CHECK(loaded->key.dependencies[i].first == key.dependencies[i].first);
        CHECK(loaded->key.dependencies[i].second == key.dependencies[i].second);
    }
}

TEST_CASE("index cache: an empty index round-trips", "[index-cache]") {
    // The degenerate shape a file that fails to parse produces.  It must load
    // back as an empty index rather than as a read failure, or every such file
    // is re-parsed on every launch forever.
    const auto loaded = deserialize_index_shard(serialize_index_shard(some_key(), SyntaxIndex{}));
    REQUIRE(loaded.has_value());
    require_same_index(SyntaxIndex{}, loaded->index);
}

TEST_CASE("index cache: store and load through the filesystem", "[index-cache]") {
    TempDir dir("store");
    const auto file = dir.write("design.sv", kSource);
    const auto original = build_index(file);

    auto cache = IndexCache::open(dir.path());
    REQUIRE(cache.has_value());

    const std::string uri = "file:///project/design.sv";
    CHECK(!cache->load(uri).has_value()); // nothing stored yet

    cache->store(uri, some_key(), original);
    const auto loaded = cache->load(uri);
    REQUIRE(loaded.has_value());
    require_same_index(original, loaded->index);

    // Written inside the project, so it must not show up in `git status`.
    CHECK(std::filesystem::exists(cache->directory() / ".gitignore"));
}

#ifdef _WIN32
TEST_CASE("index cache: a project deeper than MAX_PATH still stores and loads shards",
          "[index-cache]") {
    // Without the long-path prefix every shard write in such a tree failed
    // quietly and every launch reparsed the whole project.
    namespace fs = std::filesystem;
    // A root that can still be created the ordinary way, whose cache directory
    // (25 characters deeper) and shards cannot.
    const auto start = fs::absolute(fs::temp_directory_path() / "lazyverilog-cache-long-path");
    REQUIRE(start.native().size() < 200);
    const auto root = start / std::string(234 - start.native().size(), 'd');
    REQUIRE(root.native().size() == 235);

    // libstdc++'s remove_all() never returns on a tree past MAX_PATH, so the
    // long directory is renamed short first -- before the test as well, in
    // case an earlier run died part way.
    struct ShortenOnExit {
        fs::path root;
        void operator()() const {
            std::error_code ec;
            fs::rename(root, root.parent_path() / "x", ec);
        }
        ~ShortenOnExit() { (*this)(); }
    };
    ShortenOnExit{root}();
    TempDir base("long-path");
    // Destroyed before `base`, whatever REQUIRE ends the test.
    ShortenOnExit shorten{root};
    REQUIRE(fs::absolute(base.path()) == start);
    std::error_code ec;
    fs::create_directories(root, ec);
    REQUIRE_FALSE(ec);
    const auto file = base.write("design.sv", kSource);
    const auto original = build_index(file);

    auto cache = IndexCache::open(root);
    REQUIRE(cache.has_value());
    REQUIRE(cache->directory().native().size() >= 260);

    const std::string uri = "file:///project/a_design_file_with_a_long_name.sv";
    CHECK(!cache->load(uri).has_value());
    cache->store(uri, some_key(), original);
    const auto loaded = cache->load(uri);
    REQUIRE(loaded.has_value());
    require_same_index(original, loaded->index);

    // Past MAX_PATH the directory cannot be listed reliably, so it is not
    // swept at all rather than swept wrong.
    CHECK(cache->prune_missing_sources({}) == 0);
    CHECK(cache->load(uri).has_value());
}
#endif

TEST_CASE("index cache: a rewritten shard replaces the previous one", "[index-cache]") {
    TempDir dir("rewrite");
    auto cache = IndexCache::open(dir.path());
    REQUIRE(cache.has_value());

    const std::string uri = "file:///project/design.sv";
    SyntaxIndex first;
    first.modules.push_back(ModuleEntry{.name = "before"});
    SyntaxIndex second;
    second.modules.push_back(ModuleEntry{.name = "after"});

    cache->store(uri, some_key(), first);
    cache->store(uri, some_key(), second);

    const auto loaded = cache->load(uri);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->index.modules.size() == 1);
    CHECK(loaded->index.modules.front().name == "after");

    // A store leaves exactly one file behind: the temporary it wrote through is
    // renamed, never left for the next launch to trip over.
    size_t shards = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cache->directory())) {
        if (entry.path().extension() == ".idx")
            ++shards;
        CHECK(entry.path().extension() != ".tmp");
    }
    CHECK(shards == 1);
}

TEST_CASE("index cache: two files with the same basename get separate shards", "[index-cache]") {
    // An RTL tree is full of these -- every block has its own `pkg.sv`.  The
    // shard name carries a hash of the full URI for exactly this reason.
    TempDir dir("basename");
    auto cache = IndexCache::open(dir.path());
    REQUIRE(cache.has_value());

    SyntaxIndex a;
    a.modules.push_back(ModuleEntry{.name = "from_a"});
    SyntaxIndex b;
    b.modules.push_back(ModuleEntry{.name = "from_b"});

    cache->store("file:///project/a/pkg.sv", some_key(), a);
    cache->store("file:///project/b/pkg.sv", some_key(), b);

    const auto loaded_a = cache->load("file:///project/a/pkg.sv");
    const auto loaded_b = cache->load("file:///project/b/pkg.sv");
    REQUIRE(loaded_a.has_value());
    REQUIRE(loaded_b.has_value());
    REQUIRE(loaded_a->index.modules.size() == 1);
    REQUIRE(loaded_b->index.modules.size() == 1);
    CHECK(loaded_a->index.modules.front().name == "from_a");
    CHECK(loaded_b->index.modules.front().name == "from_b");
}

TEST_CASE("index cache: a truncated or corrupt shard is a miss, not a crash", "[index-cache]") {
    // The shard on disk is whatever survived the last run.  A killed process,
    // a full disk, or a future version's format all have to degrade to "parse
    // it again" rather than to a bad index or a fault.
    TempDir dir("corrupt");
    const auto file = dir.write("design.sv", kSource);
    const auto bytes = serialize_index_shard(some_key(), build_index(file));
    REQUIRE(bytes.size() > 64);

    SECTION("truncated at every length") {
        // Every prefix, not a few: the failure has to come from the bounds
        // check, not from where a particular cut happened to land.
        for (size_t length = 0; length < bytes.size(); length += 7)
            CHECK(!deserialize_index_shard(std::string_view(bytes).substr(0, length)).has_value());
    }

    SECTION("wrong magic") {
        auto bad = bytes;
        bad[0] = 'X';
        CHECK(!deserialize_index_shard(bad).has_value());
    }

    SECTION("wrong format version") {
        auto bad = bytes;
        bad[4] = static_cast<char>(bad[4] + 1);
        CHECK(!deserialize_index_shard(bad).has_value());
    }

    SECTION("a corrupt byte in the body never yields a bad index") {
        // Flipping bytes hits string-table indices, counts, and file ids, and
        // what reads a loaded index does not check them again.
        for (size_t i = 12; i < bytes.size(); i += 101) {
            auto bad = bytes;
            bad[i] = static_cast<char>(~bad[i]);
            CHECK_FALSE(deserialize_index_shard(bad).has_value());
        }
    }
}

TEST_CASE("index cache: an out-of-range file id is rejected, whichever entry holds it",
          "[index-cache]") {
    // A stored file_id has to address the table it was written against; an entry
    // pointing outside it would hand the request path a URI belonging to another
    // file, or none.  Fourteen entry types carry one, and the check used to be
    // three hand-written scans over three of them -- so the other eleven were
    // accepted and degraded to an empty URI at request time instead.
    //
    // This walks every one of them.  The point is the coverage: a fifteenth
    // entry type added without the check should fail here rather than in a
    // user's editor.
    TempDir dir("file-id-range");
    const auto file = dir.write("design.sv", kSource);
    // Full depth, unlike the shard the background indexer stores: it is the only
    // one that collects macros, and this test is about covering every entry kind
    // the codec can write.  The codec does not vary with depth.
    auto sm = make_lsp_source_manager();
    auto tree_or_error = slang::syntax::SyntaxTree::fromFile(file.string(), *sm);
    REQUIRE(tree_or_error);
    auto tree = *tree_or_error;
    REQUIRE(tree != nullptr);
    const auto buffers = tree->getSourceBufferIds();
    REQUIRE(!buffers.empty());
    const auto original =
        SyntaxIndex::build(*tree, sm->getSourceText(buffers.front()), IndexDepth::Full,
                           uri_from_source_buffer(*sm, buffers.front()));
    const auto out_of_range = static_cast<SourceFileID>(original.source_files.size());
    REQUIRE(out_of_range != kInvalidSourceFileID);

    // A shard whose ids are all in range round-trips, so a rejection below is
    // the id and not the fixture.
    REQUIRE(deserialize_index_shard(serialize_index_shard(some_key(), original)).has_value());

    const auto rejects_with = [&](auto&& corrupt) {
        auto index = original;
        corrupt(index);
        return !deserialize_index_shard(serialize_index_shard(some_key(), index)).has_value();
    };
    // Stamp every entry of one kind rather than picking one out: which
    // declaration in the fixture ends up first is not this test's business, and
    // a nested vector that is empty on the first outer entry is not evidence of
    // anything.  `touched` is what keeps that from passing vacuously -- it says
    // the fixture really did produce an entry of this kind to corrupt.
    size_t touched = 0;
    const auto mark = [&](auto& entry) {
        entry.file_id = out_of_range;
        ++touched;
    };
    const auto rejects_every = [&](auto&& stamp) {
        touched = 0;
        const bool rejected = rejects_with(stamp);
        CHECK(touched > 0);
        return rejected;
    };

    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.modules) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& m : i.modules) for (auto& e : m.ports) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& m : i.modules) for (auto& e : m.modports) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.instances) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& n : i.instances) for (auto& e : n.connections) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.classes) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& c : i.classes) for (auto& e : c.fields) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& c : i.classes) for (auto& e : c.methods) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.typedefs) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& t : i.typedefs) for (auto& e : t.enum_members) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& t : i.typedefs) for (auto& e : t.fields) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.macros) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.values) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.imports) mark(e); }));
    CHECK(rejects_every([&](SyntaxIndex& i) { for (auto& e : i.macro_references) mark(e); }));

    // kInvalidSourceFileID is not out of range -- it is how an entry says it has
    // no file, and rejecting it would make every such shard a permanent miss.
    CHECK_FALSE(rejects_with([&](SyntaxIndex& i) {
        for (auto& reference : i.macro_references)
            reference.file_id = kInvalidSourceFileID;
    }));
}

TEST_CASE("index cache: digests separate what a parse depends on", "[index-cache]") {
    CHECK(IndexCache::digest_bytes("module a; endmodule") ==
          IndexCache::digest_bytes("module a; endmodule"));
    CHECK(IndexCache::digest_bytes("module a; endmodule") !=
          IndexCache::digest_bytes("module b; endmodule"));
    // A one-bit difference has to move the digest; this is the case a weak
    // hash gets wrong and it is the case source edits actually produce.
    CHECK(IndexCache::digest_bytes("parameter int W = 8;") !=
          IndexCache::digest_bytes("parameter int W = 9;"));
    CHECK(IndexCache::digest_bytes("") == IndexCache::digest_bytes(""));
    CHECK(!IndexCache::digest_bytes("x").empty());

    // Order matters to the preprocessor, so it has to matter to the digest.
    const std::vector<std::filesystem::path> dirs{"/a", "/b"};
    const std::vector<std::filesystem::path> swapped{"/b", "/a"};
    CHECK(IndexCache::config_digest({"A=1", "B=2"}, dirs) !=
          IndexCache::config_digest({"B=2", "A=1"}, dirs));
    CHECK(IndexCache::config_digest({"A=1"}, dirs) !=
          IndexCache::config_digest({"A=1"}, swapped));
    CHECK(IndexCache::config_digest({"A=1"}, dirs) == IndexCache::config_digest({"A=1"}, dirs));
    // Concatenation must not alias: ["AB"] and ["A","B"] are different configs.
    CHECK(IndexCache::config_digest({"AB"}, {}) != IndexCache::config_digest({"A", "B"}, {}));
    // A define must not alias with an include directory of the same spelling.
    CHECK(IndexCache::config_digest({"x"}, {}) != IndexCache::config_digest({}, {"x"}));
}

TEST_CASE("index cache: a file that cannot be read has no digest", "[index-cache]") {
    // Distinct from a zero digest: two unreadable files must not compare equal,
    // or a deleted header would validate against another deleted header.
    TempDir dir("missing");
    CHECK(!IndexCache::digest_file(dir.path() / "not-here.sv").has_value());

    const auto file = dir.write("here.sv", "module m; endmodule\n");
    const auto digest = IndexCache::digest_file(file);
    REQUIRE(digest.has_value());
    CHECK(*digest == IndexCache::digest_bytes("module m; endmodule\n"));
}

// ── The cache inside the analyzer ───────────────────────────────────────────
//
// The round-trip tests above prove a shard survives disk.  These prove the
// harder half: that a shard is *reused* when it should be and *not* when it
// should not.  A cache that never invalidates is fast and wrong, and the
// symptom -- an edit that navigation ignores until the directory is deleted --
// is one a user has no way to diagnose.
#include "analyzer.hpp"
#include "config.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <set>
#include <thread>

namespace {

/// A project whose files can be rewritten between analyzer runs.
class CacheProject {
  public:
    explicit CacheProject(const std::string& tag) : dir_(tag) {}

    void write(const std::string& name, const std::string& text) const { dir_.write(name, text); }

    std::filesystem::path root() const { return std::filesystem::canonical(dir_.path()); }

    /// One cold index of the whole project, through the same entry point the
    /// server uses.  Returns the published snapshot.
    std::shared_ptr<const ProjectIndexSnapshot> index(Analyzer& analyzer,
                                                      const std::vector<std::string>& files,
                                                      const std::vector<std::string>& defines = {},
                                                      const std::vector<std::string>& incdirs = {}) const {
        std::vector<std::string> paths;
        for (const auto& name : files)
            paths.push_back((root() / name).string());
        std::vector<std::string> include_dirs;
        for (const auto& dir : incdirs)
            include_dirs.push_back((root() / dir).string());
        if (include_dirs.empty())
            include_dirs.push_back(root().string());
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_config(defines, include_dirs, paths,
                                    IndexCacheStorage::for_root(root()));
        analyzer.wait_for_background_index_idle();
        // Shard writes are deliberately off the indexing path, so a test that
        // asserts on what the *next* launch sees has to wait for them.  The
        // server never does.
        analyzer.wait_for_index_cache_writes_idle();
        return analyzer.project_index_snapshot();
    }

    size_t shard_files() const {
        const auto directory = IndexCache::directory_for(root());
        if (!std::filesystem::exists(directory))
            return 0;
        size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            count += entry.path().extension() == ".idx";
        return count;
    }

  private:
    TempDir dir_;
};

/// Names of every value in the snapshot, which is what an edit has to move.
std::set<std::string> snapshot_values(const std::shared_ptr<const ProjectIndexSnapshot>& snapshot) {
    std::set<std::string> names;
    if (!snapshot)
        return names;
    for (const auto& shard : snapshot->shards) {
        if (!shard.index)
            continue;
        for (const auto& value : shard.index->values)
            names.insert(value.name);
    }
    return names;
}

std::set<std::string> snapshot_modules(const std::shared_ptr<const ProjectIndexSnapshot>& s) {
    std::set<std::string> names;
    if (s) {
        for (const auto& [name, ref] : s->module_by_name)
            names.insert(name);
    }
    return names;
}

} // namespace

TEST_CASE("index cache: a second launch reproduces the first launch's index", "[index-cache]") {
    CacheProject project("analyzer-hit");
    project.write("defs.svh", "localparam int SHARED_A = 1;\nlocalparam int SHARED_B = 2;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a (input logic clk);\n"
                          "  logic [7:0] sig_a;\nendmodule\n");
    project.write("b.sv", "`include \"defs.svh\"\nmodule b (input logic clk);\n"
                          "  logic [7:0] sig_b;\nendmodule\n");

    std::set<std::string> cold_modules, cold_values;
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv", "b.sv"});
        cold_modules = snapshot_modules(snapshot);
        cold_values = snapshot_values(snapshot);
    }
    CHECK(cold_modules == std::set<std::string>{"a", "b"});
    CHECK(project.shard_files() > 0);

    // Nothing changed on disk, so the second launch must answer identically --
    // that equality is the entire contract.
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv", "b.sv"});
        CHECK(snapshot_modules(snapshot) == cold_modules);
        CHECK(snapshot_values(snapshot) == cold_values);
    }
}

TEST_CASE("index cache: editing a file between launches is picked up", "[index-cache]") {
    CacheProject project("analyzer-edit");
    project.write("defs.svh", "localparam int SHARED_A = 1;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a; logic [7:0] before_edit; endmodule\n");

    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"});
        CHECK(snapshot_values(snapshot).count("before_edit") == 1);
    }

    // Same size, same name, only the contents differ -- the case a size- or
    // mtime-keyed cache is most likely to get wrong.
    project.write("a.sv", "`include \"defs.svh\"\nmodule a; logic [7:0] afterr_edit; endmodule\n");
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"});
        const auto values = snapshot_values(snapshot);
        CHECK(values.count("afterr_edit") == 1);
        CHECK(values.count("before_edit") == 0);
    }
}

TEST_CASE("index cache: editing a shared header invalidates its includers", "[index-cache]") {
    // The case the dependency digests exist for: nothing about a.sv or b.sv
    // changed, so their own digests still match.  Only the header moved.
    CacheProject project("analyzer-header");
    project.write("defs.svh", "localparam int HDR_BEFORE = 1;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a; endmodule\n");
    project.write("b.sv", "`include \"defs.svh\"\nmodule b; endmodule\n");

    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv", "b.sv"});
        CHECK(snapshot_values(snapshot).count("HDR_BEFORE") == 1);
    }

    project.write("defs.svh", "localparam int HDR_AFTER = 1;\n");
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv", "b.sv"});
        const auto values = snapshot_values(snapshot);
        CHECK(values.count("HDR_AFTER") == 1);
        CHECK(values.count("HDR_BEFORE") == 0);
    }
}

TEST_CASE("index cache: changing a define invalidates every shard", "[index-cache]") {
    // No file changed at all.  What changed is what a parse of those files
    // means, which is why the config digest is part of the key.
    CacheProject project("analyzer-define");
    project.write("a.sv", "module a;\n`ifdef PICK_LEFT\n  logic left_branch;\n"
                          "`else\n  logic right_branch;\n`endif\nendmodule\n");

    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"}, {"PICK_LEFT"});
        CHECK(snapshot_values(snapshot).count("left_branch") == 1);
    }
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"}, {});
        const auto values = snapshot_values(snapshot);
        CHECK(values.count("right_branch") == 1);
        CHECK(values.count("left_branch") == 0);
    }
}

TEST_CASE("index cache: a deleted header forces its includer to be reparsed", "[index-cache]") {
    // A dependency that cannot be read is a miss, not a match against another
    // unreadable file.  The includer then reparses and reports the failure the
    // user should see, rather than serving an index of a file that no longer
    // resolves.
    CacheProject project("analyzer-deleted");
    project.write("defs.svh", "localparam int GONE_SOON = 1;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a; endmodule\n");

    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"});
        CHECK(snapshot_values(snapshot).count("GONE_SOON") == 1);
    }

    std::filesystem::remove(project.root() / "defs.svh");
    {
        Analyzer analyzer;
        const auto snapshot = project.index(analyzer, {"a.sv"});
        CHECK(snapshot_values(snapshot).count("GONE_SOON") == 0);
        CHECK(snapshot_modules(snapshot).count("a") == 1);
    }
}

TEST_CASE("index cache: a corrupt shard on disk falls back to parsing", "[index-cache]") {
    CacheProject project("analyzer-corrupt");
    project.write("a.sv", "module a; logic [7:0] still_here; endmodule\n");

    {
        Analyzer analyzer;
        (void)project.index(analyzer, {"a.sv"});
    }
    REQUIRE(project.shard_files() > 0);

    // Whatever survived the last run is what the next one reads.  Garbage has
    // to cost a reparse, never an answer.
    for (const auto& entry :
         std::filesystem::directory_iterator(IndexCache::directory_for(project.root()))) {
        if (entry.path().extension() != ".idx")
            continue;
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out << "not a shard at all, but long enough to look like one";
    }

    Analyzer analyzer;
    const auto snapshot = project.index(analyzer, {"a.sv"});
    CHECK(snapshot_values(snapshot).count("still_here") == 1);
    CHECK(snapshot_modules(snapshot).count("a") == 1);
}

TEST_CASE("index cache: no project root means no cache and no directory", "[index-cache]") {
    // A server with no lazyverilog.toml must behave exactly as it did before
    // the cache existed, and must not scatter .cache directories.
    CacheProject project("analyzer-rootless");
    project.write("a.sv", "module a; logic [7:0] uncached; endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_config({}, {project.root().string()},
                                {(project.root() / "a.sv").string()});
    analyzer.wait_for_background_index_idle();

    CHECK(snapshot_values(analyzer.project_index_snapshot()).count("uncached") == 1);
    CHECK(!std::filesystem::exists(IndexCache::directory_for(project.root())));
}

TEST_CASE("header text cache: a projected header keeps the digest of the real one",
          "[index-cache]") {
    // Once a header's own shard exists, the burst serves the rest of its files
    // that header's *directives* instead of the header.  A parse seeded from
    // here therefore never sees the file, and the shard cache still has to key
    // that parse's shard on the file -- so the digest is taken when the full
    // text enters and travels with the entry, unchanged, across project().
    HeaderTextCache cache;
    const std::string full = "`define A 1\nlocalparam int DECL = 3;\n";
    const auto expected = IndexCache::digest_source_buffer(full);

    cache.record_parse(1, {{"/proj/shared.svh", full}}, /*count_as_burst_parse=*/true);
    REQUIRE(cache.seed_candidates(1).size() == 1);
    CHECK(cache.seed_candidates(1).front().digest == expected);

    cache.project(1, "/proj/shared.svh", "`define A 1\n");
    const auto after = cache.seed_candidates(1);
    REQUIRE(after.size() == 1);
    CHECK(*after.front().text == "`define A 1\n");
    CHECK(after.front().digest == expected);
}

TEST_CASE("index cache: a burst's projected header does not cost anyone a shard",
          "[index-cache]") {
    // The digests a shard is keyed on come from what the burst's parses read,
    // and most of a burst reads a shared header only as the projection above.
    // Every project file still has to end up with a shard, and the next launch
    // still has to reuse them.
    CacheProject project("analyzer-projected-header");

    std::string shared = "`define SHARED_MACRO 1\n";
    for (int i = 0; i < 4000; ++i)
        shared += "// pad pad pad pad pad pad pad pad pad pad pad pad pad pad\n";
    shared += "localparam int SHARED_FROM_HEADER = 7;\n";
    project.write("shared.svh", shared);

    std::vector<std::string> files;
    for (int i = 0; i < 8; ++i) {
        const auto name = "m" + std::to_string(i) + ".sv";
        project.write(name, "`include \"shared.svh\"\nmodule m" + std::to_string(i) +
                                ";\n  logic [7:0] sig_" + std::to_string(i) + ";\nendmodule\n");
        files.push_back(name);
    }

    std::set<std::string> cold_values;
    {
        Analyzer analyzer;
        cold_values = snapshot_values(project.index(analyzer, files));
    }

    // One per project file plus the header's own.
    CHECK(project.shard_files() == files.size() + 1);

    Analyzer analyzer;
    const auto warm = project.index(analyzer, files);
    CHECK(snapshot_values(warm) == cold_values);
    for (int i = 0; i < 8; ++i)
        CHECK(snapshot_modules(warm).count("m" + std::to_string(i)) == 1);
}


TEST_CASE("index cache: a header created after its includer is picked up", "[index-cache]") {
    // Writing the file that `include`s a header before writing the header is
    // the ordinary order to work in.  The first index finds nothing, and no
    // file the shard key hashes changes when the header appears -- so without
    // recording that the search found nothing, the shard stays valid and the
    // header is invisible until the includer itself is touched.
    CacheProject project("analyzer-late-header");
    project.write("a.sv", "`include \"late.svh\"\nmodule a;\n  logic [7:0] sig_a;\nendmodule\n");

    {
        Analyzer analyzer;
        const auto cold = project.index(analyzer, {"a.sv"});
        CHECK(snapshot_values(cold).count("late_from_header") == 0);
    }

    project.write("late.svh", "localparam int late_from_header = 4;\n");

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"a.sv"});
    CHECK(snapshot_values(warm).count("late_from_header") == 1);
}

TEST_CASE("index cache: an unresolved system include still validates its shard",
          "[index-cache]") {
    // `` `include <x> `` searches system directories only, and the parse path
    // configures none, so it resolves to nothing however many `+incdir+`s name a
    // file of that name.  The preload re-runs that search against the recorded
    // resolution -- so the recorded resolution has to say it was a system
    // include, or the re-run is a *user* search, finds the file in an incdir,
    // disagrees with the recorded "found nothing", and throws the shard away.
    //
    // It did exactly that: slang strips the delimiters before putting the path
    // in the diagnostic, so the first-character test that classified these was
    // false for every include, and any project using angle brackets rebuilt its
    // whole cache on every launch with nothing to show it.
    //
    // The sentinel is what makes a hit visible -- see "an unchanged project is
    // served from the shards" for why a warm assertion on the index alone
    // cannot tell a hit from a silent reparse.
    CacheProject project("analyzer-system-include");
    project.write("inc/shared.svh", "localparam int from_shared = 1;\n");
    project.write("a.sv", "`include <shared.svh>\nmodule a;\n  logic [7:0] sig_a;\nendmodule\n");

    const std::vector<std::string> incdirs{"inc"};
    {
        Analyzer analyzer;
        const auto cold = project.index(analyzer, {"a.sv"}, {}, incdirs);
        // slang did not find it, so it is genuinely absent from the index.
        CHECK(snapshot_values(cold).count("from_shared") == 0);
    }

    const auto directory = IndexCache::directory_for(project.root());
    size_t edited = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() != ".idx")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        auto loaded = deserialize_index_shard(bytes);
        REQUIRE(loaded);

        ValueEntry sentinel;
        sentinel.name = "only_a_reused_shard_has_this";
        sentinel.kind = "variable";
        sentinel.file_id = kInvalidSourceFileID;
        loaded->index.values.push_back(sentinel);

        const auto rewritten =
            serialize_index_shard(loaded->key, loaded->index, loaded->stands_alone);
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out.write(rewritten.data(), static_cast<std::streamsize>(rewritten.size()));
        ++edited;
    }
    REQUIRE(edited == 1);

    Analyzer analyzer;
    const auto warm = snapshot_values(project.index(analyzer, {"a.sv"}, {}, incdirs));
    CHECK(warm.count("only_a_reused_shard_has_this") == 1);
    CHECK(warm.count("sig_a") == 1);
    // Still not found, because a system include still does not search incdirs.
    CHECK(warm.count("from_shared") == 0);
}

TEST_CASE("index cache: a header shadowed from an earlier directory is picked up",
          "[index-cache]") {
    // An override directory ahead of the shared one in the search order is how
    // a design substitutes a header without editing anything that includes it.
    // Nothing hashed changes: the includer is untouched and the header it used
    // to resolve to is still there, byte for byte.  Only the decision changed.
    CacheProject project("analyzer-shadowed-header");
    project.write("base/defs.svh", "localparam int from_base = 1;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a;\n  logic [7:0] sig_a;\nendmodule\n");

    const std::vector<std::string> incdirs{"override", "base"};
    std::filesystem::create_directories(project.root() / "override");

    {
        Analyzer analyzer;
        const auto cold = project.index(analyzer, {"a.sv"}, {}, incdirs);
        CHECK(snapshot_values(cold).count("from_base") == 1);
        CHECK(snapshot_values(cold).count("from_override") == 0);
    }

    project.write("override/defs.svh", "localparam int from_override = 2;\n");

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"a.sv"}, {}, incdirs);
    CHECK(snapshot_values(warm).count("from_override") == 1);
    // And the one it shadowed is gone: nothing includes it any more.
    CHECK(snapshot_values(warm).count("from_base") == 0);
}

TEST_CASE("index cache: an unchanged project is served from the shards", "[index-cache]") {
    // Every other warm test here asserts the second launch produces the right
    // index -- which a launch that quietly reparsed everything also does.  That
    // blind spot hid a real regression: hashing slang's buffer instead of the
    // file compared a NUL-terminated string against the file's bytes, so no
    // shard ever validated and the cache was doing nothing at all.
    //
    // So this one makes a hit visibly different from a parse.  The stored shard
    // is edited on disk, keeping its key, to hold a symbol the source does not
    // contain.  If the symbol comes back, the shard was read; if it does not,
    // the file was parsed and the cache is dead.
    CacheProject project("analyzer-served-from-disk");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");

    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv"});
    }

    const auto directory = IndexCache::directory_for(project.root());
    size_t edited = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() != ".idx")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        auto loaded = deserialize_index_shard(bytes);
        REQUIRE(loaded);

        ValueEntry sentinel;
        sentinel.name = "only_a_reused_shard_has_this";
        sentinel.kind = "variable";
        sentinel.file_id = kInvalidSourceFileID;
        loaded->index.values.push_back(sentinel);

        const auto rewritten =
            serialize_index_shard(loaded->key, loaded->index, loaded->stands_alone);
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out.write(rewritten.data(), static_cast<std::streamsize>(rewritten.size()));
        ++edited;
    }
    REQUIRE(edited == 1);

    Analyzer analyzer;
    const auto warm = snapshot_values(project.index(analyzer, {"a.sv"}));
    CHECK(warm.count("only_a_reused_shard_has_this") == 1);
    CHECK(warm.count("sig_a") == 1);
}

TEST_CASE("index cache: macros, clocking blocks and DPI imports are served from the shards",
          "[index-cache][clocking]") {
    // Closed files answer hover/definition for these only through their
    // shards.  The stored macro body is rewritten on disk, keeping the key, so
    // the hover below can only show it if the warm launch read the shard.
    CacheProject project("analyzer-closed-file-facts");
    project.write("defs.sv", "`define LOG_MSG(m) $display(m)\n"
                             "package defs_pkg;\n"
                             "  import \"DPI-C\" function int c_model(input int v);\n"
                             "endpackage\n"
                             "interface cb_if (input logic clk);\n"
                             "  logic ready;\n"
                             "  clocking cb @(posedge clk);\n"
                             "    input ready;\n"
                             "  endclocking\n"
                             "endinterface\n");
    {
        Analyzer analyzer;
        project.index(analyzer, {"defs.sv"});
    }

    size_t edited = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(IndexCache::directory_for(project.root()))) {
        if (entry.path().extension() != ".idx")
            continue;
        std::string bytes;
        {
            std::ifstream in(entry.path(), std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        auto loaded = deserialize_index_shard(bytes);
        REQUIRE(loaded);
        for (auto& mac : loaded->index.macros) {
            if (mac.name == "LOG_MSG") {
                mac.body = "only_a_reused_shard_has_this";
                ++edited;
            }
        }
        const auto rewritten =
            serialize_index_shard(loaded->key, loaded->index, loaded->stands_alone);
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out.write(rewritten.data(), static_cast<std::streamsize>(rewritten.size()));
    }
    REQUIRE(edited == 1);

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"defs.sv"});
    std::set<std::string> kinds;
    for (const auto& shard : warm->shards) {
        for (const auto& value : shard.index->values)
            kinds.insert(value.name + ":" + value.kind + ":" + value.parent_scope);
    }
    CHECK(kinds.count("c_model:function:defs_pkg") == 1);
    CHECK(kinds.count("cb:clocking:cb_if") == 1);
    CHECK(kinds.count("ready:clockvar:cb_if.cb") == 1);

    // `LOG_MSG` is defined only in the closed file; this buffer's own parse
    // never sees the define.
    const std::string uri = uri_from_path(project.root() / "user.sv");
    analyzer.open(uri, "module user;\n  initial `LOG_MSG(\"x\");\nendmodule\n");
    const auto hover = analyzer.symbol_at(uri, 1, 12);
    REQUIRE(hover.has_value());
    CHECK(hover->kind == "macro");
    CHECK(hover->detail == "only_a_reused_shard_has_this");
    const auto def = analyzer.definition_of(uri, 1, 12);
    REQUIRE(def.has_value());
    CHECK(def->uri == uri_from_path(project.root() / "defs.sv"));
    CHECK(def->line == 0);
    CHECK(def->col == 8);
}

TEST_CASE("index cache: a shard is keyed on the defines it was parsed with", "[index-cache]") {
    // A reload folds the projects one after the other and only then starts a new
    // burst: the defines can change while a file of the old one is being read.
    CacheProject project("keyed-on-own-defines");
    project.write("inc.svh", "`ifdef WIDE\nmodule h_wide; endmodule\n`else\n"
                             "module h_narrow; endmodule\n`endif\n");
    project.write("a.sv", "`include \"inc.svh\"\n`ifdef WIDE\nmodule a_wide; endmodule\n`else\n"
                          "module a_narrow; endmodule\n`endif\n");
    project.write("lazyverilog.toml", "");
    const auto root = project.root();
    const auto modules = [&](Analyzer& analyzer, const std::vector<std::string>& defines) {
        auto resolver = std::make_shared<ProjectRootResolver>();
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(resolver);
        analyzer.set_parse_inputs_for_root(root, defines, {}, Analyzer::Reindex::Deferred);
        analyzer.set_project_config({}, {}, {(root / "a.sv").string()},
                                    std::make_shared<IndexCacheStorage>(resolver));
        analyzer.wait_for_background_index_idle();
        analyzer.wait_for_index_cache_writes_idle();
        std::set<std::string> names;
        for (const auto& [name, at] : analyzer.project_index_snapshot()->module_by_name)
            names.insert(name);
        return names;
    };
    {
        Analyzer analyzer;
        analyzer.set_background_index_hook_for_testing([&](const std::string&, bool built) {
            if (built)
                analyzer.set_parse_inputs_for_root(root, {"WIDE"}, {}, Analyzer::Reindex::Deferred);
        });
        modules(analyzer, {});
    }
    { // They are there, under the old ones: the header's as well.
        Analyzer same;
        std::atomic<int> parses{0};
        same.set_background_index_hook_for_testing(
            [&](const std::string&, bool built) { parses += built ? 0 : 1; });
        CHECK(modules(same, {}) == std::set<std::string>{"a_narrow", "h_narrow"});
        CHECK(parses == 0);
    }
    Analyzer changed;
    CHECK(modules(changed, {"WIDE"}) == std::set<std::string>{"a_wide", "h_wide"});
}

TEST_CASE("index cache: an unchanged implicit project is served from the user cache",
          "[index-cache]") {
    // The implicit project's version of the test above, through the storage
    // the server builds: the resolver marks the root implicit, so the shards
    // go to the user cache.  The same sentinel tells a hit from a reparse.
    CacheProject project("analyzer-implicit-served");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");
    const auto root = project.root();
    const auto directory = IndexCache::implicit_directory_for(root);
    if (!directory)
        return; // no user cache: implicit projects run uncached
    std::error_code stale;
    std::filesystem::remove_all(*directory, stale); // a crashed earlier run's shards

    const auto index = [&](Analyzer& analyzer) {
        auto resolver = std::make_shared<ProjectRootResolver>();
        resolver->set_implicit_roots({root});
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(resolver);
        analyzer.set_parse_inputs_for_root(root, {}, {}, Analyzer::Reindex::Deferred);
        analyzer.set_project_config({}, {}, {(root / "a.sv").string()},
                                    std::make_shared<IndexCacheStorage>(resolver));
        analyzer.wait_for_background_index_idle();
        analyzer.wait_for_index_cache_writes_idle();
        return analyzer.project_index_snapshot();
    };
    {
        Analyzer analyzer;
        index(analyzer);
    }
    CHECK_FALSE(std::filesystem::exists(IndexCache::directory_for(root)));

    size_t edited = 0;
    for (const auto& entry : std::filesystem::directory_iterator(*directory)) {
        if (entry.path().extension() != ".idx")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        in.close();
        auto loaded = deserialize_index_shard(bytes);
        REQUIRE(loaded);
        ValueEntry sentinel;
        sentinel.name = "only_an_implicit_shard_has_this";
        sentinel.kind = "variable";
        sentinel.file_id = kInvalidSourceFileID;
        loaded->index.values.push_back(sentinel);
        const auto rewritten =
            serialize_index_shard(loaded->key, loaded->index, loaded->stands_alone);
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out.write(rewritten.data(), static_cast<std::streamsize>(rewritten.size()));
        ++edited;
    }
    CHECK(edited == 1);

    Analyzer analyzer;
    const auto warm = snapshot_values(index(analyzer));
    CHECK(warm.count("only_an_implicit_shard_has_this") == 1);
    CHECK(warm.count("sig_a") == 1);
    std::error_code ec;
    std::filesystem::remove_all(*directory, ec);
}

TEST_CASE("index cache: the filelist's order does not change the index", "[index-cache]") {
    // The background queue is filled largest-file-first rather than in filelist
    // order, so that one worker is not left on a generated register block while
    // the rest idle.  That is only allowed because the order a file is indexed
    // in cannot change what is indexed -- including which file a shared
    // header's declarations are reported from, which is decided by a claim that
    // the first worker to reach the header takes.
    //
    // Sizes are deliberately uneven, so the two orders really do differ.
    CacheProject project("analyzer-filelist-order");
    project.write("defs.svh", "localparam int shared_from_header = 5;\n");
    std::vector<std::string> files;
    for (int i = 0; i < 8; ++i) {
        const std::string name = "m" + std::to_string(i) + ".sv";
        std::string       body = "`include \"defs.svh\"\nmodule m" + std::to_string(i) + ";\n";
        for (int pad = 0; pad < i * 40; ++pad)
            body += "  logic [7:0] pad_" + std::to_string(i) + "_" + std::to_string(pad) + ";\n";
        body += "  logic [7:0] sig_" + std::to_string(i) + ";\nendmodule\n";
        project.write(name, body);
        files.push_back(name);
    }

    const auto attribution = [](const std::shared_ptr<const ProjectIndexSnapshot>& snapshot) {
        std::map<std::string, std::string> by_name;
        if (!snapshot)
            return by_name;
        for (const auto& shard : snapshot->shards) {
            if (!shard.index)
                continue;
            for (const auto& value : shard.index->values)
                by_name.emplace(value.name, shard.uri);
        }
        return by_name;
    };

    Analyzer   forward_analyzer;
    const auto forward = attribution(project.index(forward_analyzer, files));
    REQUIRE(forward.count("shared_from_header") == 1);
    REQUIRE(forward.count("sig_7") == 1);

    std::vector<std::string> reversed(files.rbegin(), files.rend());
    Analyzer                 reversed_analyzer;
    const auto               backward = attribution(project.index(reversed_analyzer, reversed));

    CHECK(backward == forward);
}

TEST_CASE("index cache: a warm launch is identical however many threads preload it",
          "[index-cache]") {
    // The preload checks each file independently, so it runs on as many threads
    // as the CPU slice allows.  What that must not change is the answer, and the
    // part most easily lost is attribution: installing a hit claims the header
    // shards it carries, first claim winning, so a result list ordered by which
    // thread finished first would hand a shared header to a different includer
    // from one launch to the next -- and every feature that resolves a header
    // symbol reads that attribution.
    //
    // Enough files that a multi-core slice really does split them, all sharing
    // one header, which is the shape where a claim has to be decided at all.
    CacheProject project("analyzer-preload-parallel");
    project.write("defs.svh", "localparam int shared_from_header = 3;\n");
    std::vector<std::string> files;
    for (int i = 0; i < 12; ++i) {
        const std::string name = "m" + std::to_string(i) + ".sv";
        project.write(name, "`include \"defs.svh\"\nmodule m" + std::to_string(i) +
                                ";\n  logic [7:0] sig_" + std::to_string(i) + ";\nendmodule\n");
        files.push_back(name);
    }

    // Where each name is reported from -- the attribution, not just the set.
    const auto attribution = [](const std::shared_ptr<const ProjectIndexSnapshot>& snapshot) {
        std::map<std::string, std::string> by_name;
        if (!snapshot)
            return by_name;
        for (const auto& shard : snapshot->shards) {
            if (!shard.index)
                continue;
            for (const auto& value : shard.index->values)
                by_name.emplace(value.name, shard.uri);
        }
        return by_name;
    };

    {
        Analyzer cold;
        REQUIRE(project.index(cold, files) != nullptr);
    }

    std::map<std::string, std::string> first;
    for (int launch = 0; launch < 5; ++launch) {
        Analyzer   warm;
        const auto snapshot = project.index(warm, files);
        REQUIRE(snapshot != nullptr);
        const auto seen = attribution(snapshot);
        REQUIRE(seen.count("shared_from_header") == 1);
        REQUIRE(seen.count("sig_11") == 1);
        if (launch == 0)
            first = seen;
        else
            CHECK(seen == first);
    }
}

TEST_CASE("index cache: an unchanged include resolution is still a hit", "[index-cache]") {
    // The check above must not cost the reuse it is guarding.  A project whose
    // headers resolve exactly as they did is the case this cache exists for.
    CacheProject project("analyzer-stable-resolution");
    project.write("defs.svh", "localparam int shared_decl = 9;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a;\n  logic [7:0] sig_a;\nendmodule\n");

    std::set<std::string> cold;
    {
        Analyzer analyzer;
        cold = snapshot_values(project.index(analyzer, {"a.sv"}));
    }
    const auto shards_after_cold = project.shard_files();

    Analyzer analyzer;
    CHECK(snapshot_values(project.index(analyzer, {"a.sv"})) == cold);
    // A reparse would have rewritten them; the count is the same either way,
    // so what this pins is that the index is reproduced, not that it was read.
    CHECK(project.shard_files() == shards_after_cold);
    CHECK(cold.count("shared_decl") == 1);
}

TEST_CASE("index cache: a guarded header included twice is still a hit", "[index-cache]") {
    // slang skips a header-guarded file the second time it is `include`d, and
    // that directive then carries no buffer.  Recorded as unresolved, it never
    // matched the header the warm check finds, so the shard was never reused.
    // The first read can also come through another header, or under another
    // spelling, so the repeat has no identical directive before it.
    const auto [name, first] = GENERATE(table<const char*, const char*>(
        {{"analyzer-guarded-twice", "`include \"defs.svh\"\n"},
         {"analyzer-guarded-nested", "`include \"inner.svh\"\n"},
         {"analyzer-guarded-respelled", "`include \"./defs.svh\"\n"}}));
    CacheProject project(name);
    project.write("defs.svh",
                  "`ifndef DEFS_SVH\n`define DEFS_SVH\nlocalparam int shared_decl = 9;\n`endif\n");
    project.write("inner.svh", "`include \"defs.svh\"\n");
    project.write("a.sv", std::string(first) + "`include \"defs.svh\"\n"
                          "module a;\n  logic [7:0] sig_a;\nendmodule\n");
    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv"});
    }

    // Plant a sentinel in every shard, keeping its key: it only comes back
    // from a shard that was read rather than reparsed.
    size_t edited = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(IndexCache::directory_for(project.root()))) {
        if (entry.path().extension() != ".idx")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        in.close();
        auto loaded = deserialize_index_shard(bytes);
        REQUIRE(loaded);
        if (loaded->index.modules.empty())
            continue; // the header's shard; a.sv's holds the module
        ValueEntry sentinel;
        sentinel.name = "only_a_reused_shard_has_this";
        sentinel.kind = "variable";
        sentinel.file_id = kInvalidSourceFileID;
        loaded->index.values.push_back(sentinel);
        const auto rewritten =
            serialize_index_shard(loaded->key, loaded->index, loaded->stands_alone);
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out.write(rewritten.data(), static_cast<std::streamsize>(rewritten.size()));
        ++edited;
    }
    REQUIRE(edited == 1);

    Analyzer analyzer;
    const auto warm = snapshot_values(project.index(analyzer, {"a.sv"}));
    CHECK(warm.count("only_a_reused_shard_has_this") == 1);
    CHECK(warm.count("shared_decl") == 1);
}

TEST_CASE("index cache: a shard whose file is gone is removed", "[index-cache]") {
    // A shard is named from its file's URI, so editing a file rewrites its
    // shard in place and the directory does not grow.  Deleting or renaming one
    // is what leaves an orphan behind, and nothing ever collected them: on a
    // tree with generated or frequently renamed RTL the directory grows without
    // bound, inside the user's own checkout.
    CacheProject project("analyzer-prune");
    project.write("keep.sv", "module keep;\n  logic [7:0] kept;\nendmodule\n");
    project.write("goes.sv", "module goes;\n  logic [7:0] gone;\nendmodule\n");

    {
        Analyzer analyzer;
        project.index(analyzer, {"keep.sv", "goes.sv"});
    }
    REQUIRE(project.shard_files() == 2);

    // Deleted from the project and from disk, which is what a rename looks like
    // from the old name's side.
    std::filesystem::remove(project.root() / "goes.sv");

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"keep.sv"});
    CHECK(snapshot_values(warm).count("kept") == 1);
    CHECK(project.shard_files() == 1);
}

TEST_CASE("index cache: a shard whose file still exists is kept", "[index-cache]") {
    // Only files that are definitely gone.  A file out of the project today is
    // legitimately reusable when it comes back -- a filelist edit, a branch
    // switch -- and re-reading it costs a parse that the shard already paid
    // for.  Skipping one costs a stat.
    CacheProject project("analyzer-prune-keeps");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");
    project.write("b.sv", "module b;\n  logic [7:0] sig_b;\nendmodule\n");

    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv", "b.sv"});
    }
    REQUIRE(project.shard_files() == 2);

    // b.sv drops out of the filelist but stays on disk.
    Analyzer analyzer;
    project.index(analyzer, {"a.sv"});
    CHECK(project.shard_files() == 2);
}

TEST_CASE("index cache: shards from a previous format version are collected", "[index-cache]") {
    // A format bump makes every stored shard a miss, so nothing will rewrite or
    // read one again.  Left alone they stay in the user's checkout forever, and
    // a change to how shards are *named* strands them the same way without any
    // bump at all.
    CacheProject project("analyzer-prune-old-format");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");

    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv"});
    }
    REQUIRE(project.shard_files() == 1);

    // A shard that is ours -- same magic -- from a version this build does not
    // know.  Byte four of the header is the version.
    //
    // The shard is found by extension, not by taking the directory's first
    // entry: the cache writes a .gitignore beside the shards and iteration
    // order is whatever the filesystem says, so "first" was the .gitignore on
    // CI and the shard here.  Copying the wrong file produced something with no
    // magic at all, which the sweep then correctly left alone.
    const auto directory = IndexCache::directory_for(project.root());
    std::filesystem::path source;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() == ".idx")
            source = entry.path();
    }
    REQUIRE(!source.empty());

    const auto stale = directory / "ghost.sv.0123456789abcdef0123456789abcdef.idx";
    {
        std::ifstream in(source, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(bytes.size() > 12);
        bytes[4] = static_cast<char>(0xfe);  // a version number nothing wrote
        std::ofstream out(stale, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    REQUIRE(project.shard_files() == 2);

    Analyzer analyzer;
    project.index(analyzer, {"a.sv"});
    CHECK(project.shard_files() == 1);
    CHECK(!std::filesystem::exists(stale));
}

TEST_CASE("index cache: an incremental burst does not sweep the shard directory",
          "[index-cache]") {
    // The sweep reads the head of every shard in the directory and stats its
    // source.  That is affordable once per full reindex, where the burst has
    // walked every configured file and so knows which shards are referenced.
    //
    // An incremental burst does not.  Editing a shared header re-queues the
    // files that `include it and bumps the generation -- on every keystroke --
    // and the preload that follows carries those one or two paths and nothing
    // else.  Sweeping against that "live" set opened and stat'ed every other
    // shard in the project to decide what to do with it: measured at 302 shard
    // opens per keystroke on a 301-shard project and 802 on an 801-shard one,
    // on the indexing worker itself when the CPU slice leaves no room for the
    // writer thread.
    //
    // Which shards those are is arbitrary, too -- the re-queued includer is
    // whichever one the shard map happens to yield first -- so the set the
    // sweep was told is live had no relation to the set that is.
    //
    // Asserted through the one thing a sweep and a non-sweep disagree about: an
    // orphaned shard belonging to a file outside the edited header's fan-out
    // survives the incremental burst, and the next full reindex collects it.
    // That is the cost of the trade, stated outright -- disk space until the
    // next reindex, never a shard that is served, because validating one hashes
    // a file that is not there.
    CacheProject project("analyzer-prune-incremental");
    project.write("defs.svh", "`define W 8\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a;\n  logic [`W-1:0] sig_a;\nendmodule\n");
    // Deliberately not an includer: it must not be what the header's fan-out
    // re-queues, or it lands in the sweep's live set and proves nothing.
    project.write("b.sv", "module b;\n  logic [7:0] sig_b;\nendmodule\n");

    Analyzer analyzer;
    project.index(analyzer, {"a.sv", "b.sv"});
    const auto after_full = project.shard_files();
    REQUIRE(after_full == 3); // a, b, and the header's own shard

    // Gone from disk, so its shard is exactly what a sweep collects.
    std::filesystem::remove(project.root() / "b.sv");

    // An edit to the header, which is what fans out to its includers.
    const auto header_uri = uri_from_path((project.root() / "defs.svh").string());
    analyzer.open(header_uri, "`define W 8\n");
    analyzer.change(header_uri, "`define W 16\n");
    analyzer.wait_for_background_index_idle();
    analyzer.wait_for_index_cache_writes_idle();

    CHECK(project.shard_files() == after_full);

    // The next burst that carries the whole filelist collects it.
    Analyzer reindexed;
    project.index(reindexed, {"a.sv"});
    CHECK(project.shard_files() < after_full);
}

TEST_CASE("index cache: a file not written by this cache is left alone", "[index-cache]") {
    // The sweep runs inside a directory under the user's project.  Anything
    // without our magic is someone else's and is not ours to delete.
    CacheProject project("analyzer-prune-foreign");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");

    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv"});
    }

    const auto foreign = IndexCache::directory_for(project.root()) / "someone-elses.idx";
    {
        std::ofstream out(foreign, std::ios::binary);
        out << "this file belongs to something that is not lazyverilog";
    }

    Analyzer analyzer;
    project.index(analyzer, {"a.sv"});
    CHECK(std::filesystem::exists(foreign));
}

TEST_CASE("index cache: a source replaced by a directory is a miss, not a crash",
          "[index-cache]") {
    // The shape that took the whole server down.  Digesting a path is how the
    // preload decides whether a stored shard is still good, and it only reaches
    // a path that already has one -- so this fires on the *second* launch, from
    // a background worker, where an escaping exception is std::terminate.
    //
    // libstdc++ opens a directory without complaint and throws out of
    // basic_filebuf::underflow on the first read, whatever the stream's
    // exception mask says, so `if (!in)` never sees it.
    CacheProject project("analyzer-source-is-directory");
    project.write("a.sv", "module a;\n  logic [7:0] sig_a;\nendmodule\n");
    project.write("b.sv", "module b;\n  logic [7:0] sig_b;\nendmodule\n");

    {
        Analyzer analyzer;
        const auto cold = project.index(analyzer, {"a.sv", "b.sv"});
        CHECK(snapshot_modules(cold) == std::set<std::string>{"a", "b"});
    }
    REQUIRE(project.shard_files() > 0);

    std::filesystem::remove(project.root() / "a.sv");
    std::filesystem::create_directories(project.root() / "a.sv");

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"a.sv", "b.sv"});
    // The unreadable entry drops out; every other file still indexes.
    CHECK(snapshot_modules(warm) == std::set<std::string>{"b"});
}

TEST_CASE("index cache: an `include`d header replaced by a directory is a miss, not a crash",
          "[index-cache]") {
    // Same fault, reached through a dependency digest rather than the file's
    // own: a shard is keyed on every header its parse read, so the preload
    // digests those too.
    CacheProject project("analyzer-header-is-directory");
    project.write("defs.svh", "localparam int from_header = 1;\n");
    project.write("a.sv", "`include \"defs.svh\"\nmodule a;\n  logic [7:0] sig_a;\nendmodule\n");

    {
        Analyzer analyzer;
        const auto cold = project.index(analyzer, {"a.sv"});
        CHECK(snapshot_values(cold).count("from_header") == 1);
    }

    std::filesystem::remove(project.root() / "defs.svh");
    std::filesystem::create_directories(project.root() / "defs.svh");

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"a.sv"});
    // The header is gone as far as the preprocessor is concerned, but the
    // includer still parses and still has a module.
    CHECK(snapshot_modules(warm) == std::set<std::string>{"a"});
    CHECK(snapshot_values(warm).count("from_header") == 0);
}

TEST_CASE("index cache: a directory named like a shard is left alone by the sweep",
          "[index-cache]") {
    // The sweep reads the head of every *.idx in its directory to find out
    // whose it is.  One that is a directory would throw there for the same
    // reason, and it is not ours to delete either.
    CacheProject project("analyzer-shard-is-directory");
    project.write("a.sv", "module a;\nendmodule\n");
    {
        Analyzer analyzer;
        project.index(analyzer, {"a.sv"});
    }

    const auto intruder = IndexCache::directory_for(project.root()) / "not-a-shard.idx";
    std::filesystem::create_directories(intruder);

    Analyzer analyzer;
    const auto warm = project.index(analyzer, {"a.sv"});
    CHECK(snapshot_modules(warm) == std::set<std::string>{"a"});
    CHECK(std::filesystem::is_directory(intruder));
}

TEST_CASE("index cache: an unreadable path has no digest", "[index-cache]") {
    // digest_file() answers "what did I read"; for anything that is not an
    // ordinary file there is no answer, and nullopt is how the caller is told
    // it cannot key a shard on this.
    TempDir dir("digest-not-a-file");
    const auto as_directory = dir.path() / "looks-like-source.sv";
    std::filesystem::create_directories(as_directory);
    CHECK(!IndexCache::digest_file(as_directory).has_value());
    CHECK(!IndexCache::digest_file(dir.path()).has_value());

    // And the ordinary case still works, so the guard has not swallowed it.
    const auto file = dir.write("real.sv", "module m; endmodule\n");
    CHECK(IndexCache::digest_file(file).has_value());
}

// ── Work an edit elsewhere discarded mid-parse ──────────────────────────────
//
// The cold start that left a whole UVM library unindexed: a worker had already
// taken uvm_pkg.sv off the queue when opening a header bumped the generation.
// The result is rightly not committed -- it may be stale -- but the bump only
// re-queues what it changed, so the file was never parsed again.  The hook
// makes the bump land inside the parse every time, at either point the worker
// checks the generation.
namespace {

std::shared_ptr<const ProjectIndexSnapshot> index_with_bump_mid_parse(const CacheProject& project,
                                                                      bool headers_built) {
    // LIB_VAL lives only in the header's own shard, so it is there only if
    // the header was built under the current generation.
    project.write("lib.svh", "localparam int LIB_VAL = 1;\n");
    project.write("lib.sv", "`include \"lib.svh\"\nmodule lib; endmodule\n");
    project.write("other.sv", "module other; endmodule\n");

    Analyzer analyzer;
    std::atomic<bool> bumped{false};
    const auto other_uri = uri_from_path((project.root() / "other.sv").string());
    analyzer.set_background_index_hook_for_testing([&](const std::string& path, bool stage) {
        if (stage == headers_built && path.ends_with("lib.sv") && !bumped.exchange(true))
            analyzer.refresh_changed_extra_files({other_uri});
    });
    auto snapshot = project.index(analyzer, {"lib.sv", "other.sv"});
    REQUIRE(bumped);
    return snapshot;
}

} // namespace

TEST_CASE("index cache: a parse discarded by a generation bump is redone", "[index-cache]") {
    CacheProject project("requeue-file");
    const auto snapshot = index_with_bump_mid_parse(project, /*headers_built=*/false);
    CHECK(snapshot_modules(snapshot) == std::set<std::string>{"lib", "other"});
    CHECK(snapshot_values(snapshot).count("LIB_VAL") == 1);
}

TEST_CASE("index cache: header shards discarded by a generation bump are rebuilt",
          "[index-cache]") {
    CacheProject project("requeue-headers");
    const auto snapshot = index_with_bump_mid_parse(project, /*headers_built=*/true);
    CHECK(snapshot_modules(snapshot) == std::set<std::string>{"lib", "other"});
    CHECK(snapshot_values(snapshot).count("LIB_VAL") == 1);
}

// ── A filelist entry that another file also `include`s ──────────────────────
//
// A glob-built filelist (`find -name '*.sv'`) lists every UVM sequence a
// package `include`s.  Each such file used to be parsed twice per burst -- once
// from the queue, once as a claimed header -- and to get two shards, one per
// role, written to the same cache file.  On opentitan that was 1964 of 5995
// parses.  One parse now serves both roles, whichever reaches the file first.
namespace {

/// pkg.sv `include`s cls.sv (a class that parses on its own) and frag.sv (a
/// fragment: it uses a macro only the package defines).  @p pkg_first decides
/// which is larger, and so which the largest-first queue reaches first.
void write_listed_include_project(const CacheProject& project, bool pkg_first) {
    std::string pad;
    for (int i = 0; i < 200; ++i)
        pad += "  localparam int pad_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    project.write("pkg.sv", "`define FRAG_DECL(n) int n;\npackage listed_pkg;\n"
                            "`include \"cls.sv\"\n`include \"frag.sv\"\n" +
                                (pkg_first ? pad : std::string{}) + "endpackage\n");
    project.write("cls.sv", "class listed_cls;\n  int listed_field;\nendclass\n" +
                                (pkg_first ? std::string{} : "/*" + pad + "*/\n"));
    project.write("frag.sv", "`FRAG_DECL(frag_var)\n" +
                                 (pkg_first ? std::string{} : "/*" + pad + pad + "*/\n"));
}

size_t shards_for(const std::shared_ptr<const ProjectIndexSnapshot>& snapshot,
                  const std::string& uri) {
    size_t count = 0;
    for (const auto& shard : snapshot->shards)
        count += shard.uri == uri && shard.index;
    return count;
}

} // namespace

TEST_CASE("index cache: a listed file that is also `include`d is parsed once", "[index-cache]") {
    for (const bool pkg_first : {true, false}) {
        CAPTURE(pkg_first);
        CacheProject project(pkg_first ? "listed-include-pkg-first" : "listed-include-cls-first");
        write_listed_include_project(project, pkg_first);
        const auto cls_uri = uri_from_path((project.root() / "cls.sv").string());

        Analyzer analyzer;
        std::atomic<int> queued_parses{0};
        analyzer.set_background_index_hook_for_testing([&](const std::string& path, bool built) {
            if (!built && (path.ends_with("cls.sv") || path.ends_with("frag.sv")))
                ++queued_parses;
        });
        const auto snapshot = project.index(analyzer, {"pkg.sv", "cls.sv", "frag.sv"});
        REQUIRE(snapshot);

        // A standalone file's own shard is the header's: one entry, not two.
        CHECK(shards_for(snapshot, cls_uri) == 1);
        // The package reaches both first, so the header build's parse is the
        // files' parse and the queue never parses them again.
        if (pkg_first)
            CHECK(queued_parses == 0);

        // And the index says what it said before: the class is declared, and
        // the fragment's variable comes from the package that expands it.
        const auto values = snapshot_values(snapshot);
        CHECK(values.count("frag_var") == 1);
        bool cls_declared = false;
        for (const auto& shard : snapshot->shards) {
            if (shard.uri == cls_uri && shard.index) {
                for (const auto& cls : shard.index->classes)
                    cls_declared |= cls.name == "listed_cls";
            }
        }
        CHECK(cls_declared);
    }
}

TEST_CASE("index cache: a listed `include`d file is one shard on a warm start too",
          "[index-cache]") {
    CacheProject project("listed-include-warm");
    write_listed_include_project(project, /*pkg_first=*/true);
    const auto cls_uri = uri_from_path((project.root() / "cls.sv").string());
    {
        Analyzer analyzer;
        project.index(analyzer, {"pkg.sv", "cls.sv", "frag.sv"});
    }

    // A sentinel in cls.sv's shard tells a hit from a reparse.
    const IndexCache cache = *IndexCache::open(project.root());
    auto loaded = cache.load(cls_uri);
    REQUIRE(loaded);
    CHECK(loaded->stands_alone);
    ValueEntry sentinel;
    sentinel.name = "only_the_cached_cls_shard_has_this";
    sentinel.kind = "variable";
    sentinel.file_id = kInvalidSourceFileID;
    loaded->index.values.push_back(sentinel);
    cache.store(cls_uri, loaded->key, loaded->index, loaded->stands_alone);

    Analyzer analyzer;
    const auto snapshot = project.index(analyzer, {"pkg.sv", "cls.sv", "frag.sv"});
    REQUIRE(snapshot);
    CHECK(shards_for(snapshot, cls_uri) == 1);
    size_t sentinels = 0;
    for (const auto& shard : snapshot->shards) {
        if (!shard.index)
            continue;
        for (const auto& value : shard.index->values)
            sentinels += value.name == sentinel.name;
    }
    CHECK(sentinels == 1);
    CHECK(snapshot_values(snapshot).count("frag_var") == 1);
}

TEST_CASE("index cache: a listed file adopted by a discarded header build is redone",
          "[index-cache]") {
    // The package's header build takes cls.sv off the queue; a generation bump
    // then discards that build, so the file has to go back on the queue.
    CacheProject project("listed-include-requeue");
    write_listed_include_project(project, /*pkg_first=*/true);
    project.write("other.sv", "module other; endmodule\n");
    const auto other_uri = uri_from_path((project.root() / "other.sv").string());

    Analyzer analyzer;
    std::atomic<bool> bumped{false};
    std::atomic<bool> cls_redone{false};
    analyzer.set_background_index_hook_for_testing([&](const std::string& path, bool built) {
        if (built && path.ends_with("pkg.sv") && !bumped.exchange(true))
            analyzer.refresh_changed_extra_files({other_uri});
        else if (built && bumped && path.ends_with("cls.sv"))
            cls_redone = true;
        // The requeue puts cls.sv ahead of the package's redo, but a second
        // worker can still be parsing it when the package claims its headers.
        // An in-flight file is neither queued nor known, so the package would
        // parse it again as a header: two shards, as before the adoption.
        // Hold the package until cls.sv's redo is committed.
        if (!built && bumped && path.ends_with("pkg.sv")) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!cls_redone && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const auto snapshot = project.index(analyzer, {"pkg.sv", "cls.sv", "frag.sv", "other.sv"});
    REQUIRE(bumped);
    REQUIRE(snapshot);
    const auto values = snapshot_values(snapshot);
    CHECK(values.count("frag_var") == 1);
    const auto cls_uri = uri_from_path((project.root() / "cls.sv").string());
    CHECK(shards_for(snapshot, cls_uri) == 1);
    // The package's redo alone would rebuild cls.sv as a header; the file's
    // own shard only comes back if the adopted entry was requeued.
    CHECK(analyzer.has_filelist_shard_for_testing(cls_uri));
}

TEST_CASE("index cache: a closed file's `line directive leaves its positions physical",
          "[index-cache][line]") {
    CacheProject project("analyzer-line-directive");
    project.write("a.sv", "// first\n"
                          "`line 100 \"gen.sv\" 0\n"
                          "module leaf;\n"
                          "endmodule\n");
    project.write("h.svh", "`line 50 \"other.sv\" 0\n"
                           "typedef logic h_t;\n");
    const std::string user = "`include \"h.svh\"\n"
                             "module top;\n"
                             "  leaf u();\n"
                             "  h_t x;\n"
                             "endmodule\n";
    project.write("b.sv", user);
    const auto a_uri = uri_from_path(project.root() / "a.sv");
    const auto b_uri = uri_from_path(project.root() / "b.sv");
    const auto h_uri = uri_from_path(project.root() / "h.svh");

    // Cold, then served from the shards: both must answer the same.
    for (const bool warm : {false, true}) {
        CAPTURE(warm);
        Analyzer analyzer;
        project.index(analyzer, {"a.sv", "b.sv"});
        analyzer.open(b_uri, user);

        const auto leaf = analyzer.definition_of(b_uri, 2, 3);
        REQUIRE(leaf.has_value());
        CHECK(leaf->uri == a_uri);
        CHECK(leaf->line == 2);

        const auto type = analyzer.definition_of(b_uri, 3, 3);
        REQUIRE(type.has_value());
        CHECK(type->uri == h_uri);
        CHECK(type->line == 1);

        const auto refs = analyzer.find_references(b_uri, 2, 3, true);
        const auto at = [&](const std::string& uri, int line) {
            return std::any_of(refs.begin(), refs.end(), [&](const Location& r) {
                return r.uri == uri && r.line == line;
            });
        };
        CHECK(at(a_uri, 2));
        CHECK(at(b_uri, 2));
    }
}

namespace {

/// Everything a published snapshot holds, one line per fact, as a sorted
/// multiset per shard and the shards sorted too: what a lookup can find, not
/// the order a launch happened to install it in.  Positions are kept, so a
/// copy of a declaration under another scope or file is a difference.
std::vector<std::string> snapshot_facts(const std::shared_ptr<const ProjectIndexSnapshot>& s,
                                        const std::string& root_uri) {
    std::vector<std::string> shards;
    if (!s)
        return shards;
    const auto short_uri = [&](std::string uri) {
        return uri.starts_with(root_uri) ? uri.substr(root_uri.size()) : uri;
    };
    for (const auto& shard : s->shards) {
        if (!shard.index)
            continue;
        const auto& x = *shard.index;
        const auto file = [&](SourceFileID id) { return short_uri(std::string(x.source_uri(id))); };
        std::vector<std::string> lines;
        const auto add = [&](std::string line) { lines.push_back(std::move(line)); };
        for (const auto& p : x.package_names)
            add("package " + p);
        for (const auto& i : x.interface_names)
            add("interface " + i);
        for (const auto& m : x.modules) {
            std::string ports;
            for (const auto& p : m.ports)
                ports += " " + p.name + ":" + p.direction + ":" + p.type;
            add("module " + m.name + " " + file(m.file_id) + ":" + std::to_string(m.line) + ":" +
                std::to_string(m.col) + ports);
        }
        for (const auto& i : x.instances)
            add("instance " + i.module_name + " " + i.instance_name + " in " + i.parent_module +
                " " + file(i.file_id) + ":" + std::to_string(i.line));
        for (const auto& c : x.classes) {
            std::string members;
            for (const auto& f : c.fields)
                members += " f:" + f.name + ":" + f.type + "@" + std::to_string(f.line);
            for (const auto& m : c.methods)
                members += " m:" + m.name + m.params + "@" + std::to_string(m.line);
            add("class " + c.name + " in " + c.parent_scope + " extends " + c.base_class + " " +
                file(c.file_id) + ":" + std::to_string(c.line) + ":" + std::to_string(c.col) +
                members);
        }
        for (const auto& t : x.typedefs) {
            std::string members;
            for (const auto& e : t.enum_members)
                members += " " + e.name + "@" + file(e.file_id) + ":" + std::to_string(e.line) +
                           ":" + std::to_string(e.col);
            for (const auto& f : t.fields)
                members += " f:" + f.name + ":" + f.type;
            add("typedef " + t.name + " in " + t.parent_scope + " = " + t.resolved + " " +
                file(t.file_id) + ":" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                members);
        }
        for (const auto& m : x.macros)
            add("macro " + m.name + " " + file(m.file_id) + ":" + std::to_string(m.line) + " " +
                m.body);
        for (const auto& v : x.values)
            add("value " + v.kind + " " + v.name + " in " + v.parent_scope + "." +
                v.generate_label + " : " + v.type + " " + file(v.file_id) + ":" +
                std::to_string(v.line) + ":" + std::to_string(v.col) + " " + v.signature);
        for (const auto& i : x.imports)
            add("import " + i.package_name + "::" + (i.wildcard ? "*" : i.symbol_name) + " in " +
                i.parent_scope + " " + std::to_string(i.start_line) + "-" +
                std::to_string(i.end_line));
        for (const auto& r : x.macro_references)
            add("macro use " + r.name + " " + file(r.file_id) + ":" +
                std::to_string(r.line) + ":" + std::to_string(r.col));
        for (const auto& [key, at] : x.package_type_by_scoped_name)
            add("scoped-type " + key + " -> " +
                (at < x.typedefs.size() ? x.typedefs[at].name : std::string("?")));
        for (const auto& [key, at] : x.package_value_by_scoped_name)
            add("scoped-value " + key + " -> " +
                (at < x.values.size() ? x.values[at].name : std::string("?")));
        for (const auto& [key, at] : x.package_class_by_scoped_name)
            add("scoped-class " + key + " -> " +
                (at < x.classes.size() ? x.classes[at].name : std::string("?")));
        if (x.names) { // what nothing above lists, as it is stored
            SyntaxIndex only;
            only.source_files = {""};
            only.names = x.names;
            add("names " + IndexCache::digest_bytes(serialize_index_shard({}, only)).hex());
        }
        std::sort(lines.begin(), lines.end());
        std::string text = "shard " + short_uri(shard.uri) + "\n";
        for (const auto& line : lines)
            text += "  " + line + "\n";
        shards.push_back(std::move(text));
    }
    std::sort(shards.begin(), shards.end());
    return shards;
}

/// The first fact of @p a that is not in @p b, for a readable failure.
std::string first_difference(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        if (i >= a.size() || i >= b.size() || a[i] != b[i])
            return "cold:\n" + (i < a.size() ? a[i] : std::string("<none>")) + "\nwarm:\n" +
                   (i < b.size() ? b[i] : std::string("<none>"));
    }
    return {};
}

} // namespace

TEST_CASE("index cache: a fragment listed and `include`d gives a warm launch the cold index",
          "[index-cache][cold-warm]") {
    // frag.sv is a filelist entry of its own and a fragment its package
    // `include`s.  Parsed alone it is not a whole file (the macro is the
    // package's), so the burst keeps two indexes under its URI: its own, at
    // compilation-unit scope, and the one derived from the package, scoped to
    // the package.  Both used to be written to one cache file, the second
    // overwriting the first, and a warm launch served that one file in both
    // roles -- so the package-free copy of `RED`, which a file that never
    // imports the package resolves through, was gone after a restart.
    CacheProject project("cold-warm-fragment");
    project.write("pkg.sv", "`define FRAG_FN(n) function void n(); endfunction\n"
                            "package colors_pkg;\n  `include \"frag.sv\"\nendpackage\n");
    project.write("frag.sv", "typedef enum {RED, GREEN} color_t;\n`FRAG_FN(paint)\n");
    const std::vector<std::string> files{"pkg.sv", "frag.sv"};
    const auto root_uri = uri_from_path(project.root().string()) + "/";

    std::vector<std::string> cold;
    {
        Analyzer analyzer;
        cold = snapshot_facts(project.index(analyzer, files), root_uri);
    }
    REQUIRE(!cold.empty());
    for (int launch = 0; launch < 2; ++launch) {
        CAPTURE(launch);
        Analyzer analyzer;
        const auto warm = snapshot_facts(project.index(analyzer, files), root_uri);
        INFO(first_difference(cold, warm));
        CHECK(warm == cold);
    }
}

namespace {

/// Index @p files with no cache, then twice from the cache it wrote, and check
/// every launch publishes the same facts.  @p prepare points an analyzer at
/// the project, as the server would.
void check_warm_equals_cold(const std::filesystem::path& cache_root,
                            const std::string& root_uri,
                            const std::function<std::shared_ptr<const ProjectIndexSnapshot>(
                                Analyzer&)>& index) {
    std::error_code ec;
    std::filesystem::remove_all(cache_root / ".cache", ec);
    std::vector<std::string> cold;
    {
        Analyzer analyzer;
        cold = snapshot_facts(index(analyzer), root_uri);
    }
    REQUIRE(!cold.empty());
    for (int launch = 0; launch < 2; ++launch) {
        CAPTURE(launch);
        Analyzer analyzer;
        const auto warm = snapshot_facts(index(analyzer), root_uri);
        INFO(first_difference(cold, warm));
        CHECK(warm == cold);
    }
}

/// A verification-flavoured project: packages that `include fragments and
/// whole classes, some of them listed too, macros from the includer, enums in
/// classes, packages and structs, generate blocks, covergroups, and files that
/// are broken or half-typed.
void write_varied_project(const CacheProject& project) {
    project.write("macros.svh", "`ifndef MACROS_SVH\n`define MACROS_SVH\n"
                                "`define DECL_FN(n) function int n(); return 0; endfunction\n"
                                "`define CP_BITS(name, sig) name: coverpoint sig { bins b[] = {[0:3]}; }\n"
                                "`define FATAL(m) $fatal(1, m)\n"
                                "`endif\n");
    // A fragment: its macros and package are the includer's.  Listed too.
    project.write("agent_tdefs.sv", "typedef enum {ZERO, NON_ZERO, POSITIVE} value_t;\n"
                                    "typedef struct packed { logic [3:0] op; value_t kind; } instr_t;\n"
                                    "`DECL_FN(get_kind)\n"
                                    "function automatic void check(int v);\n"
                                    "  if (v < 0) `FATAL(\"negative\");\n"
                                    "endfunction\n");
    // A whole class, standing alone.  Listed too.
    project.write("agent_cfg.sv", "class agent_cfg;\n"
                                  "  typedef enum {ACTIVE, PASSIVE} mode_t;\n"
                                  "  mode_t mode = ACTIVE;\n"
                                  "  rand int unsigned depth;\n"
                                  "  function new(int d = 4); depth = d; endfunction\n"
                                  "endclass\n");
    // A class body using the includer's macro and the fragment's enum.  Not
    // listed: only ever a header.
    project.write("agent_cov.sv", "class agent_cov;\n"
                                  "  instr_t instr;\n"
                                  "  covergroup cg;\n"
                                  "    cp_kind: coverpoint instr.kind { ignore_bins nz = {NON_ZERO}; }\n"
                                  "    `CP_BITS(cp_op, instr.op)\n"
                                  "  endgroup\n"
                                  "  function new(); cg = new(); endfunction\n"
                                  "endclass\n");
    project.write("agent_pkg.sv", "`include \"macros.svh\"\n"
                                  "package agent_pkg;\n"
                                  "  `include \"agent_tdefs.sv\"\n"
                                  "  `include \"agent_cfg.sv\"\n"
                                  "  `include \"agent_cov.sv\"\n"
                                  "  localparam int unsigned AGENT_W = 8;\n"
                                  "endpackage : agent_pkg\n");
    project.write("bus_if.sv", "interface bus_if #(parameter int W = 8) (input logic clk);\n"
                               "  logic [W-1:0] data;\n  logic valid, ready;\n"
                               "  modport mst (output data, valid, input ready);\n"
                               "  modport slv (input data, valid, output ready);\n"
                               "endinterface\n");
    project.write("lane.sv", "module lane #(parameter int W = 8) (input logic clk, input logic [W-1:0] d,\n"
                             "  output logic [W-1:0] q);\n"
                             "  always_ff @(posedge clk) q <= d;\nendmodule\n");
    project.write("top.sv", "`include \"macros.svh\"\n"
                            "module top import agent_pkg::*; (input logic clk, input logic rst_n);\n"
                            "  typedef enum logic [1:0] {IDLE, BUSY, DONE} state_e;\n"
                            "  state_e state;\n"
                            "  value_t v = POSITIVE;\n"
                            "  bus_if #(.W(AGENT_W)) bus (.clk(clk));\n"
                            "  for (genvar i = 0; i < 4; i++) begin : g_lane\n"
                            "    logic [7:0] acc;\n"
                            "    lane #(.W(8)) u_lane (.clk, .d(acc), .q());\n"
                            "  end\n"
                            "  always_ff @(posedge clk or negedge rst_n)\n"
                            "    if (!rst_n) state <= IDLE; else state <= BUSY;\n"
                            "endmodule\n");
    // Broken: an unterminated module and a half-typed statement.
    project.write("broken.sv", "module broken (input logic a, output logic y);\n"
                               "  typedef enum {B_RED, B_GREEN} b_color_t;\n"
                               "  assign y = a &\n"
                               "  always_comb begin\n");
    // Half-typed class, as in the middle of an edit.
    project.write("half.sv", "package half_pkg;\n"
                             "  typedef enum {H_ON, H_OFF} h_t;\n"
                             "  class half_c;\n"
                             "    h_t h;\n"
                             "    function void set(h_t x);\n"
                             "      h = \n"
                             "endpackage\n");
}

const std::vector<std::string> kVariedFiles{"agent_pkg.sv", "agent_tdefs.sv", "agent_cfg.sv",
                                            "bus_if.sv",    "lane.sv",        "top.sv",
                                            "broken.sv",    "half.sv"};

} // namespace

TEST_CASE("index cache: a warm launch publishes the cold launch's index on varied code",
          "[index-cache][cold-warm]") {
    CacheProject project("cold-warm-varied");
    write_varied_project(project);
    const auto root_uri = uri_from_path(project.root().string()) + "/";
    const auto index = [&](Analyzer& analyzer) { return project.index(analyzer, kVariedFiles); };

    SECTION("unchanged") { check_warm_equals_cold(project.root(), root_uri, index); }

    SECTION("after an edit to a listed fragment and to a header-only class") {
        {
            Analyzer analyzer;
            project.index(analyzer, kVariedFiles); // fills the cache with the old text
        }
        project.write("agent_tdefs.sv", "typedef enum {ZERO, NEGATIVE} value_t;\n"
                                        "`DECL_FN(get_sign)\n");
        project.write("agent_cov.sv", "class agent_cov;\n  value_t last;\nendclass\n");
        // Warm from the stale cache against cold from none.
        std::vector<std::string> warm;
        {
            Analyzer analyzer;
            warm = snapshot_facts(project.index(analyzer, kVariedFiles), root_uri);
        }
        std::error_code ec;
        std::filesystem::remove_all(project.root() / ".cache", ec);
        Analyzer analyzer;
        const auto cold = snapshot_facts(project.index(analyzer, kVariedFiles), root_uri);
        INFO(first_difference(cold, warm));
        CHECK(warm == cold);
    }

    SECTION("with a byte changed in every shard") {
        std::vector<std::string> cold;
        for (const double where : {0.3, 0.6, 0.9, 0.99}) {
            std::error_code ec;
            std::filesystem::remove_all(project.root() / ".cache", ec);
            {
                Analyzer analyzer;
                cold = snapshot_facts(project.index(analyzer, kVariedFiles), root_uri);
            }
            for (const auto& entry :
                 std::filesystem::directory_iterator(IndexCache::directory_for(project.root()))) {
                std::fstream file(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
                const auto at = std::streamoff(double(entry.file_size()) * where);
                file.seekg(at);
                const char was = char(file.get());
                file.seekp(at);
                file.put(char(~was));
            }
            Analyzer analyzer;
            CHECK(snapshot_facts(project.index(analyzer, kVariedFiles), root_uri) == cold);
        }
    }

    SECTION("with a damaged shard") {
        {
            Analyzer analyzer;
            project.index(analyzer, kVariedFiles);
        }
        // Truncate every shard of the fragment, both of its roles.
        size_t damaged = 0;
        for (const auto& entry :
             std::filesystem::directory_iterator(IndexCache::directory_for(project.root()))) {
            if (!entry.path().filename().string().starts_with("agent_tdefs.sv."))
                continue;
            std::filesystem::resize_file(entry.path(), entry.file_size() / 2);
            ++damaged;
        }
        CHECK(damaged == 2);
        std::vector<std::string> warm;
        {
            Analyzer analyzer;
            warm = snapshot_facts(project.index(analyzer, kVariedFiles), root_uri);
        }
        std::error_code ec;
        std::filesystem::remove_all(project.root() / ".cache", ec);
        Analyzer analyzer;
        const auto cold = snapshot_facts(project.index(analyzer, kVariedFiles), root_uri);
        INFO(first_difference(cold, warm));
        CHECK(warm == cold);
    }
}

TEST_CASE("index cache: a header of one project included by another keeps both indexes warm",
          "[index-cache][cold-warm]") {
    // core-v-verif's shape: a package in one project `include`s a fragment
    // that is a filelist entry of another, parsed there with other inputs.
    CacheProject project("cold-warm-two-projects");
    project.write("chip_a/lazyverilog.toml", "[design]\n");
    project.write("chip_b/lazyverilog.toml", "[design]\n");
    project.write("chip_a/pkg.sv", "`define FRAG_FN(n) function void n(); endfunction\n"
                                   "package a_pkg;\n  `include \"frag.sv\"\nendpackage\n");
    project.write("chip_b/rtl/frag.sv", "`ifdef WIDE\ntypedef enum {W0, W1} width_t;\n"
                                        "`else\ntypedef enum {N0} width_t;\n`endif\n"
                                        "`FRAG_FN(paint)\n");
    const auto root = project.root();
    const auto root_uri = uri_from_path(root.string()) + "/";
    const auto index = [&](Analyzer& analyzer) {
        auto resolver = std::make_shared<ProjectRootResolver>();
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(resolver);
        analyzer.set_parse_inputs_for_root(root / "chip_a", {"WIDE"},
                                           {(root / "chip_b" / "rtl").string()},
                                           Analyzer::Reindex::Deferred);
        analyzer.set_parse_inputs_for_root(root / "chip_b", {}, {}, Analyzer::Reindex::Deferred);
        analyzer.set_project_config({}, {},
                                    {(root / "chip_a" / "pkg.sv").string(),
                                     (root / "chip_b" / "rtl" / "frag.sv").string()},
                                    std::make_shared<IndexCacheStorage>(resolver));
        analyzer.wait_for_background_index_idle();
        analyzer.wait_for_index_cache_writes_idle();
        return analyzer.project_index_snapshot();
    };
    for (const auto* sub : {"chip_a", "chip_b"}) {
        std::error_code ec;
        std::filesystem::remove_all(root / sub / ".cache", ec);
    }
    std::vector<std::string> cold;
    {
        Analyzer analyzer;
        cold = snapshot_facts(index(analyzer), root_uri);
    }
    // Both readings of the fragment are in the cold index.
    const auto joined = [](const std::vector<std::string>& facts) {
        std::string all;
        for (const auto& f : facts)
            all += f;
        return all;
    };
    CHECK(joined(cold).find("W0@") != std::string::npos);
    CHECK(joined(cold).find("N0@") != std::string::npos);
    for (int launch = 0; launch < 2; ++launch) {
        CAPTURE(launch);
        Analyzer analyzer;
        const auto warm = snapshot_facts(index(analyzer), root_uri);
        INFO(first_difference(cold, warm));
        CHECK(warm == cold);
    }
}

TEST_CASE("index cache: a header two projects include with other defines stays warm for both",
          "[index-cache][cold-warm]") {
    // axi4_avip and core-v-verif, each with its own lazyverilog.toml, both
    // including one UVM copy: the header's shard is built for an includer,
    // keyed on that includer's inputs, and two configs are two shards.  Kept
    // in one file, each project's write replaced the other's, so every warm
    // launch parsed the other project's includers again and never saved it.
    for (const bool same_defines : {false, true}) {
        CAPTURE(same_defines);
        CacheProject project(same_defines ? "two-configs-same" : "two-configs-other");
        project.write("a/lazyverilog.toml", "[design]\n");
        project.write("b/lazyverilog.toml", "[design]\n");
        project.write("a/lib.svh", "`ifdef SIM\n`define LIBM(n) int n;\n`else\n"
                                   "`define LIBM(n) byte n;\n`endif\n"
                                   "typedef enum {L0, L1} lib_t;\n");
        const auto root = project.root();
        std::vector<std::string> files;
        for (int i = 0; i < 6; ++i) {
            for (const char* d : {"a", "b"}) {
                const auto name = std::string(d) + "/m" + std::to_string(i) + ".sv";
                project.write(name, "`include \"lib.svh\"\nmodule " + std::string(d) +
                                        std::to_string(i) + "; `LIBM(q) endmodule\n");
                files.push_back((root / name).string());
            }
        }
        const auto launch = [&](std::vector<std::string>* facts) {
            Analyzer analyzer;
            std::atomic<int> parses{0};
            analyzer.set_background_index_hook_for_testing(
                [&](const std::string&, bool built) { parses += built ? 0 : 1; });
            auto resolver = std::make_shared<ProjectRootResolver>();
            analyzer.set_project_index_publish_debounce_ms(0);
            analyzer.set_project_root_resolver(resolver);
            const std::vector<std::string> incdirs{(root / "a").string()};
            analyzer.set_parse_inputs_for_root(root / "a", {"SIM"}, incdirs,
                                               Analyzer::Reindex::Deferred);
            analyzer.set_parse_inputs_for_root(
                root / "b", same_defines ? std::vector<std::string>{"SIM"}
                                         : std::vector<std::string>{"SYN"},
                incdirs, Analyzer::Reindex::Deferred);
            analyzer.set_project_config({}, {}, files,
                                        std::make_shared<IndexCacheStorage>(resolver));
            analyzer.wait_for_background_index_idle();
            analyzer.wait_for_index_cache_writes_idle();
            if (facts)
                *facts = snapshot_facts(analyzer.project_index_snapshot(),
                                        uri_from_path(root.string()) + "/");
            return parses.load();
        };
        std::vector<std::string> cold;
        CHECK(launch(&cold) > 0);
        for (int warm_launch = 0; warm_launch < 3; ++warm_launch) {
            CAPTURE(warm_launch);
            std::vector<std::string> warm;
            CHECK(launch(&warm) == 0);
            INFO(first_difference(cold, warm));
            CHECK(warm == cold);
        }
    }
}

namespace {

/// Where find_references() finds @p needle's symbol, as `file:line` sorted.
std::vector<std::string> reference_places(const Analyzer& analyzer, const std::string& uri,
                                          const std::string& text, const std::string& needle) {
    const auto at = text.find(needle);
    REQUIRE(at != std::string::npos);
    const int line = static_cast<int>(std::count(text.begin(), text.begin() + at, '\n'));
    const int col = static_cast<int>(at - (text.rfind('\n', at) == std::string::npos
                                               ? 0
                                               : text.rfind('\n', at) + 1));
    std::vector<std::string> places;
    for (const auto& ref : analyzer.find_references(uri, line, col, true))
        places.push_back(std::filesystem::path(path_from_file_uri(ref.uri)).filename().string() +
                         ":" + std::to_string(ref.line + 1));
    std::ranges::sort(places);
    places.erase(std::unique(places.begin(), places.end()), places.end());
    return places;
}

} // namespace

TEST_CASE("index cache: references find a class held at file scope and in its package",
          "[index-cache][cold-warm][references]") {
    // OpenTitan's key_sideload agent: every class file is listed and is also
    // `include`d in the package.  Its own shard has the class at file scope,
    // the one built for the package has it in the package: two identities.
    // Uses in the package's other files are recorded under the package one,
    // and a search for only the file-scope one missed them -- on a cold start
    // always, and once each role had its own cache file, on a warm one too.
    CacheProject project("refs-two-identities");
    project.write("cfg.sv", "class agent_cfg;\n  int depth;\nendclass\n");
    project.write("drv.sv", "class agent_drv;\n  agent_cfg cfg;\nendclass\n");
    const std::string cov = "class agent_cov;\n  agent_cfg cfg_h;\nendclass\n";
    project.write("cov.sv", cov);
    project.write("pkg.sv", "package agent_pkg;\n  typedef class agent_cfg;\n"
                            "  `include \"cfg.sv\"\n  `include \"drv.sv\"\n"
                            "  `include \"cov.sv\"\nendpackage\n");
    const std::vector<std::string> files{"pkg.sv", "cfg.sv", "drv.sv", "cov.sv"};
    const auto cov_uri = uri_from_path((project.root() / "cov.sv").string());
    const auto cfg_uri = uri_from_path((project.root() / "cfg.sv").string());
    const std::string cfg_text = "class agent_cfg;\n  int depth;\nendclass\n";
    const std::vector<std::string> expected{"cfg.sv:1", "cov.sv:2", "drv.sv:2", "pkg.sv:2"};
    for (int launch = 0; launch < 3; ++launch) {
        CAPTURE(launch);
        Analyzer analyzer;
        project.index(analyzer, files);
        // From a use and from the declaration; references are asked in open
        // files.
        analyzer.open(cov_uri, cov);
        analyzer.open(cfg_uri, cfg_text);
        CHECK(reference_places(analyzer, cov_uri, cov, "agent_cfg") == expected);
        CHECK(reference_places(analyzer, cfg_uri, cfg_text, "agent_cfg") == expected);
    }
}
TEST_CASE("index cache: definition finds a member only the package's reading of its class has",
          "[index-cache][cold-warm][definition]") {
    // OpenTitan's chip_jtag_csr_rw_vseq: `p_sequencer.jtag_sequencer_h`.  The
    // sequencer's file is listed and `include`d in the package; its field is
    // declared through a macro the package defines first.  The file's own
    // shard, parsed alone, knows no macro and so no field: only the shard
    // built for the package has it, and a member lookup that saw only the
    // own one found nothing.
    CacheProject project("def-two-identities");
    project.write("mac.svh", "`define SEQR_H(t, n) t n;\n");
    project.write("vseqr.sv", "class vseqr;\n  `SEQR_H(int, jtag_h)\nendclass\n");
    const std::string vseq = "class vseq;\n  vseqr p_sequencer;\n"
                             "  function void f();\n    p_sequencer.jtag_h = 1;\n"
                             "  endfunction\nendclass\n";
    project.write("vseq.sv", vseq);
    project.write("pkg.sv", "`include \"mac.svh\"\npackage chip_pkg;\n"
                            "  `include \"vseqr.sv\"\n  `include \"vseq.sv\"\nendpackage\n");
    const auto vseq_uri = uri_from_path((project.root() / "vseq.sv").string());
    for (int launch = 0; launch < 3; ++launch) {
        CAPTURE(launch);
        Analyzer analyzer;
        project.index(analyzer, {"pkg.sv", "vseqr.sv", "vseq.sv"});
        analyzer.open(vseq_uri, vseq);
        const auto def = analyzer.definition_of(vseq_uri, 3, 16);
        REQUIRE(def.has_value());
        CHECK(std::filesystem::path(path_from_file_uri(def->uri)).filename() == "vseqr.sv");
        CHECK(def->line == 1);
    }
}

TEST_CASE("index cache: a file its includer's macros have read more of is indexed as read there",
          "[index-cache][cold-warm][definition]") {
    // Without an error either way, only the skipped text tells the two readings
    // apart.  Listed as well as `include`d, listed first, and open.
    const std::string item = "class item;\n`ifdef WITH_GO\n"
                             "  function void go(int len, int gap); endfunction\n`endif\nendclass\n";
    const std::string use = "class user;\n  item h;\n  function void f(); h.go(1, 2); endfunction\nendclass\n";
    const std::string pkg = "`define WITH_GO\npackage p;\n  `include \"item.svh\"\n"
                            "  `include \"user.svh\"\nendpackage\n";
    for (const auto& files : {std::vector<std::string>{"pkg.sv"}, {"pkg.sv", "item.svh"},
                              {"item.svh", "pkg.sv"}}) {
        CacheProject project("header-ifdef");
        project.write("item.svh", item);
        project.write("user.svh", use);
        project.write("pkg.sv", pkg);
        const auto use_uri = uri_from_path((project.root() / "user.svh").string());
        const auto item_uri = uri_from_path((project.root() / "item.svh").string());
        for (int launch = 0; launch < 3; ++launch) {
            CAPTURE(files, launch);
            Analyzer analyzer;
            if (launch == 2)
                analyzer.open(item_uri, item);
            project.index(analyzer, files);
            analyzer.open(use_uri, use);
            const auto callees = analyzer.callees(analyzer.get_parsed_state(use_uri), {{2, 23}});
            REQUIRE(callees.size() == 1);
            REQUIRE(callees[0].formals);
            CHECK(callees[0].formals->size() == 2);
        }
    }
}

TEST_CASE("index cache: what a listed file includes only on its own is indexed and watched",
          "[index-cache][cold-warm]") {
    // The package's reading of the listed file skips only.svh; the file's own
    // reading takes it.  When the package came first, its worker made both
    // readings, and only.svh had no shard and no one to tell of an edit.
    for (const bool stands_alone : {true, false}) {
        for (const bool pkg_first : {true, false}) {
            CAPTURE(stands_alone, pkg_first);
            CacheProject project("own-include-" + std::to_string(stands_alone) +
                                 std::to_string(pkg_first));
            const std::string pad = "/*" + std::string(4000, 'x') + "*/\n";
            project.write("pkg.sv", "`define IN_PKG\n`define DECL(n) int n;\npackage p;\n"
                                    "`include \"part.sv\"\nendpackage\n" +
                                        (pkg_first ? pad : std::string{}));
            project.write("part.sv", "`ifndef IN_PKG\n`include \"only.svh\"\n`endif\n" +
                                         std::string(stands_alone ? "class part; endclass\n"
                                                                  : "`DECL(part)\n") +
                                         (pkg_first ? std::string{} : pad));
            project.write("only.svh", "class only_old; endclass\n");
            // The first one listed is parsed first.
            const std::vector<std::string> files{pkg_first ? "pkg.sv" : "part.sv",
                                                 pkg_first ? "part.sv" : "pkg.sv"};
            const auto root_uri = uri_from_path(project.root().string()) + "/";
            const auto only_uri = uri_from_path((project.root() / "only.svh").string());

            // Cold, and then from the shards the first launch wrote.
            std::vector<std::string> cold;
            for (int launch = 0; launch < 2; ++launch) {
                CAPTURE(launch);
                Analyzer analyzer;
                const auto snapshot = project.index(analyzer, files);
                CHECK(shards_for(snapshot, only_uri) == 1);
                const auto facts = snapshot_facts(snapshot, root_uri);
                if (launch == 0)
                    cold = facts;
                INFO(first_difference(cold, facts));
                CHECK(facts == cold);
            }
            for (int launch = 0; launch < 2; ++launch) {
                CAPTURE(launch);
                if (launch == 1)
                    std::filesystem::remove_all(IndexCache::directory_for(project.root()));
                project.write("only.svh", "class only_old; endclass\n");
                Analyzer analyzer;
                project.index(analyzer, files);
                project.write("only.svh", "class only_new; endclass\n");
                analyzer.refresh_changed_extra_files({only_uri});
                analyzer.wait_for_background_index_idle();
                const auto facts = snapshot_facts(analyzer.project_index_snapshot(), root_uri);
                const auto has = [&](std::string_view name) {
                    return std::ranges::any_of(facts, [&](const auto& fact) {
                        return fact.find(name) != std::string::npos;
                    });
                };
                CHECK(has("only_new"));
                CHECK_FALSE(has("only_old"));
            }
        }
    }
}

TEST_CASE("index cache: a file that becomes listed is in the index as if it always was",
          "[index-cache][cold-warm]") {
    for (const bool pkg_first : {true, false}) {
        CAPTURE(pkg_first);
        CacheProject project("newly-listed-" + std::to_string(pkg_first));
        write_listed_include_project(project, pkg_first);
        const auto root_uri = uri_from_path(project.root().string()) + "/";
        const auto launch = [&](const std::vector<std::string>& files) {
            Analyzer analyzer;
            return snapshot_facts(project.index(analyzer, files), root_uri);
        };
        const std::vector<std::string> all{"pkg.sv", "cls.sv", "frag.sv"};
        const auto cold = launch(all);
        std::filesystem::remove_all(IndexCache::directory_for(project.root()));
        launch({"pkg.sv"});
        for (int warm_launch = 0; warm_launch < 2; ++warm_launch) {
            CAPTURE(warm_launch);
            const auto warm = launch(all);
            INFO(first_difference(cold, warm));
            CHECK(warm == cold);
        }
        launch({"pkg.sv"});
        const auto unlisted = launch({"pkg.sv"});
        std::filesystem::remove_all(IndexCache::directory_for(project.root()));
        const auto cold_unlisted = launch({"pkg.sv"});
        INFO(first_difference(cold_unlisted, unlisted));
        CHECK(unlisted == cold_unlisted);
    }
}

TEST_CASE("index cache: files changed on disk leave the index a fresh start has",
          "[index-cache][cold-warm]") {
    // A listed file that a listed package includes, whole or a fragment.
    // Neither saving the package nor changing the file may leave what it was in
    // any shard.
    for (const bool whole : {true, false}) {
        for (const bool pkg_first : {true, false}) {
            CAPTURE(whole, pkg_first);
            CacheProject project("changed-listed-" + std::to_string(whole) +
                                 std::to_string(pkg_first));
            const auto part = [&](const std::string& name) {
                return whole ? "class " + name + "; endclass\n"
                             : "`DECL(" + name + "_v)\nclass " + name + "; endclass\n";
            };
            const auto pkg = [&](const std::string& more) {
                return "`define DECL(n) int n;\npackage p;\n`include \"part.sv\"\n" + more +
                       "endpackage\n";
            };
            project.write("pkg.sv", pkg(""));
            project.write("part.sv", part("first"));
            const std::vector<std::string> files{pkg_first ? "pkg.sv" : "part.sv",
                                                 pkg_first ? "part.sv" : "pkg.sv"};
            const auto root_uri = uri_from_path(project.root().string()) + "/";
            const auto uri = [&](const std::string& file) {
                return uri_from_path((project.root() / file).string());
            };
            Analyzer analyzer;
            project.index(analyzer, files);
            const auto check = [&](const std::string& step) {
                CAPTURE(step);
                analyzer.wait_for_background_index_idle();
                analyzer.wait_for_index_cache_writes_idle();
                const auto facts = snapshot_facts(analyzer.project_index_snapshot(), root_uri);
                std::filesystem::remove_all(IndexCache::directory_for(project.root()));
                Analyzer other;
                const auto fresh = snapshot_facts(project.index(other, files), root_uri);
                INFO(first_difference(fresh, facts));
                CHECK(facts == fresh);
            };
            project.write("pkg.sv", pkg("int more;\n"));
            analyzer.refresh_changed_extra_files({uri("pkg.sv")});
            check("package saved");
            project.write("part.sv", part("second"));
            analyzer.refresh_changed_extra_files({uri("part.sv")});
            check("file changed");
            std::filesystem::remove(project.root() / "part.sv");
            analyzer.refresh_changed_extra_files({}, {uri("part.sv")});
            analyzer.wait_for_background_index_idle();
            CHECK(shards_for(analyzer.project_index_snapshot(), uri("part.sv")) == 0);
            project.write("part.sv", part("third"));
            analyzer.refresh_changed_extra_files({uri("part.sv")});
            check("file back");
        }
    }
}

TEST_CASE("index cache: what a header's change means to other headers is read again",
          "[index-cache][cold-warm]") {
    // part.svh has its macro from macros.svh, through the package that includes
    // both or by itself; whole.svh is a whole file with or without it.
    for (const bool listed : {false, true}) {
        for (const bool by_itself : {false, true}) {
            CAPTURE(listed, by_itself);
            CacheProject project("header-of-header-" + std::to_string(listed) +
                                 std::to_string(by_itself));
            const std::string take = by_itself ? "`include \"macros.svh\"\n" : "";
            const auto macros = [](const std::string& type) {
                return "`ifndef MACROS\n`define MACROS\n`define DECL(n) " + type + "\n`endif\n";
            };
            project.write("macros.svh", macros("int n;"));
            project.write("part.svh", take + "`DECL(part_v)\n");
            project.write("whole.svh", take + "`ifdef DECL\nclass whole; `DECL(f) endclass\n`endif\n");
            project.write("pkg.sv", "`include \"macros.svh\"\npackage p;\n`include \"part.svh\"\n"
                                    "`include \"whole.svh\"\nendpackage\n");
            for (const bool pkg_first : {true, false}) {
                CAPTURE(pkg_first);
                std::vector<std::string> files{"pkg.sv"};
                if (listed)
                    files.insert(pkg_first ? files.end() : files.begin(), {"part.svh", "whole.svh"});
                const auto root_uri = uri_from_path(project.root().string()) + "/";
                project.write("macros.svh", macros("int n;"));
                Analyzer analyzer;
                project.index(analyzer, files);
                for (const std::string type : {"logic n;", "", "byte n;"}) {
                    CAPTURE(type);
                    project.write("macros.svh", macros(type));
                    analyzer.refresh_changed_extra_files(
                        {uri_from_path((project.root() / "macros.svh").string())});
                    analyzer.wait_for_background_index_idle();
                    analyzer.wait_for_index_cache_writes_idle();
                    const auto facts = snapshot_facts(analyzer.project_index_snapshot(), root_uri);
                    std::filesystem::remove_all(IndexCache::directory_for(project.root()));
                    Analyzer other;
                    const auto fresh = snapshot_facts(project.index(other, files), root_uri);
                    INFO(first_difference(fresh, facts));
                    CHECK(facts == fresh);
                }
            }
        }
    }
}

TEST_CASE("index cache: nothing of an unsaved buffer is left when it is closed",
          "[index-cache][cold-warm]") {
    for (const bool listed : {false, true}) {
        for (const bool saved : {false, true}) {
            CAPTURE(listed, saved);
            CacheProject project("closed-unsaved-" + std::to_string(listed) + std::to_string(saved));
            project.write("part.svh", "class part; endclass\n");
            project.write("pkg.sv", "package p;\n`include \"part.svh\"\nendpackage\n");
            std::vector<std::string> files{"pkg.sv"};
            if (listed)
                files.push_back("part.svh");
            const auto root_uri = uri_from_path(project.root().string()) + "/";
            const auto uri = uri_from_path((project.root() / "part.svh").string());
            Analyzer analyzer;
            project.index(analyzer, files);
            analyzer.open(uri, "class part; endclass\n");
            const std::string typed = "class part; endclass\nclass typed; endclass\n";
            analyzer.enqueue_parse(uri, typed);
            REQUIRE(analyzer.get_parsed_state(uri, std::chrono::seconds(10)));
            REQUIRE(analyzer.wait_until_read());
            if (saved) {
                project.write("part.svh", typed);
                analyzer.refresh_changed_extra_files({uri});
                analyzer.wait_for_background_index_idle();
            }
            analyzer.close(uri);
            analyzer.wait_for_background_index_idle();
            analyzer.wait_for_index_cache_writes_idle();
            const auto facts = snapshot_facts(analyzer.project_index_snapshot(), root_uri);
            std::filesystem::remove_all(IndexCache::directory_for(project.root()));
            Analyzer other;
            const auto fresh = snapshot_facts(project.index(other, files), root_uri);
            INFO(first_difference(fresh, facts));
            CHECK(facts == fresh);
        }
    }
}

TEST_CASE("index cache: an unsaved header is not read from the shards", "[index-cache]") {
    // What includes it is closed and its shard is up to date with the disk.
    const bool several = GENERATE(false, true);
    CacheProject project("unsaved-header");
    project.write("part.svh", "class part; endclass\n");
    project.write("pkg.sv", "package p;\n`include \"part.svh\"\nendpackage\n");
    const auto uri = uri_from_path((project.root() / "part.svh").string());
    Analyzer analyzer;
    std::vector<std::string> files{"pkg.sv"};
    for (const std::string other : {"a", "z"})
        if (several) {
            files.push_back(other + ".sv");
            project.write(files.back(),
                          "package " + other + ";\n`include \"part.svh\"\nendpackage\n");
        }
    project.index(analyzer, files);
    for (const std::string name : {"typed", "retyped"}) {
        analyzer.enqueue_parse(uri, "class part; endclass\nclass " + name + "; endclass\n");
        REQUIRE(analyzer.wait_until_read());
        analyzer.wait_for_background_index_idle();
        std::set<std::string> classes;
        for (const auto& shard : analyzer.project_index_snapshot()->shards)
            for (const auto& each : shard.index->classes)
                classes.insert(each.name);
        CHECK(classes == std::set<std::string>{"part", name});
    }
}

TEST_CASE("index cache: a define typed in a header reaches the closed files that include it",
          "[index-cache]") {
    // #450: the header has nothing of its own to index, so only the file that
    // includes it can show the edit, and saving it changes no buffer.
    CacheProject project("unsaved-define");
    project.write("cfg.svh", "// options\n");
    project.write("pkg.sv", "`include \"cfg.svh\"\npackage p;\n`ifdef USE_FRESH\n"
                            "class fresh; endclass\n`endif\nendpackage\n");
    const auto uri = uri_from_path((project.root() / "cfg.svh").string());
    Analyzer analyzer;
    project.index(analyzer, {"pkg.sv"});
    const auto classes_after = [&](const std::string& text) {
        analyzer.enqueue_parse(uri, text);
        REQUIRE(analyzer.wait_until_read());
        analyzer.wait_for_background_index_idle();
        size_t classes = 0;
        for (const auto& shard : analyzer.project_index_snapshot()->shards)
            classes += shard.index->classes.size();
        return classes;
    };
    CHECK(classes_after("`define USE_FRESH\n") == 1);
    CHECK(classes_after("// options\n") == 0);
}

TEST_CASE("index cache: unsaved text goes though no project file includes the buffer",
          "[index-cache]") {
    CacheProject project("closed-unsaved-unlisted");
    project.write("part.svh", "class part; endclass\n");
    project.write("other.sv", "module other; endmodule\n");
    project.write("top.sv", "package p;\n`include \"part.svh\"\nendpackage\n");
    const auto uri = [&](const char* name) {
        return uri_from_path((project.root() / name).string());
    };
    const auto has_typed = [](const Analyzer& analyzer) {
        const auto snapshot = analyzer.project_index_snapshot();
        for (const auto& shard : snapshot->shards)
            for (const auto& each : shard.index->classes)
                if (each.name == "typed")
                    return true;
        return false;
    };
    Analyzer analyzer;
    project.index(analyzer, {"other.sv"});
    analyzer.enqueue_parse(uri("top.sv"), "package p;\n`include \"part.svh\"\nendpackage\n");
    REQUIRE(analyzer.get_parsed_state(uri("top.sv"), std::chrono::seconds(10)));
    analyzer.enqueue_parse(uri("part.svh"), "class part; endclass\n");
    REQUIRE(analyzer.get_parsed_state(uri("part.svh"), std::chrono::seconds(10)));
    analyzer.enqueue_parse(uri("part.svh"), "class part; endclass\nclass typed; endclass\n");
    REQUIRE(analyzer.get_parsed_state(uri("part.svh"), std::chrono::seconds(10)));
    analyzer.wait_for_background_index_idle();
    analyzer.close(uri("part.svh"));
    analyzer.wait_for_background_index_idle();
    CHECK_FALSE(has_typed(analyzer));
}

TEST_CASE("index cache: a listed file read by two workers at once has one shard",
          "[index-cache][cold-warm]") {
    // part.sv's own parse is held until pkg.sv, on another worker, has made the
    // header's shard, and the other way round.
    for (const std::string held : {"part.sv", "pkg.sv"}) {
        CAPTURE(held);
        CacheProject project("two-workers-" + held);
        project.write("pkg.sv", "package p;\n`include \"part.sv\"\nendpackage\n");
        project.write("part.sv", "class part; endclass\n");
        project.write("first.sv", "module first; endmodule\n");
        std::atomic<bool> other_done{false};
        Analyzer analyzer;
        analyzer.set_background_index_hook_for_testing([&](const std::string& path, bool built) {
            if (built && !path.ends_with(held) && !path.ends_with("first.sv"))
                other_done = true;
            // Waits in vain, and briefly, where one worker does everything.
            for (int i = 0; !built && path.ends_with(held) && !other_done && i < 100; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        });
        const auto snapshot = project.index(analyzer, {"first.sv", "part.sv", "pkg.sv"});
        CHECK(shards_for(snapshot, uri_from_path((project.root() / "part.sv").string())) == 1);
    }
}

TEST_CASE("index cache: a header that now hides one only the file's own reading takes",
          "[index-cache][cold-warm]") {
    // The package's reading of part.sv skips the include, but has read h.svh.
    CacheProject project("own-resolution");
    std::filesystem::create_directories(project.root() / "sub");
    project.write("h.svh", "class h_far; endclass\n");
    project.write("pkg.sv", "`include \"h.svh\"\n`define G\npackage p;\n"
                            "`include \"sub/part.sv\"\nendpackage\n");
    project.write("sub/part.sv", "`ifndef G\n`include \"h.svh\"\n`endif\nclass part; endclass\n");
    const std::vector<std::string> files{"pkg.sv", "sub/part.sv"};
    const auto root_uri = uri_from_path(project.root().string()) + "/";
    const auto launch = [&] {
        Analyzer analyzer;
        return snapshot_facts(project.index(analyzer, files), root_uri);
    };
    launch();
    project.write("sub/h.svh", "class h_near; endclass\n");
    const auto warm = launch();
    std::filesystem::remove_all(IndexCache::directory_for(project.root()));
    const auto cold = launch();
    INFO(first_difference(cold, warm));
    CHECK(warm == cold);
}

TEST_CASE("index cache: a fragment's shard goes stale when its package's macro header changes",
          "[index-cache][cold-warm]") {
    // Two packages include one fragment, each defining what it uses in a
    // header of its own.  The fragment's shard, built from one package's
    // tree, was keyed on that package's text but not on its other headers:
    // editing ma.svh between launches kept the old `T_T` for good.  With the
    // fragment listed too, as in the review, and without.
    for (const bool listed : {false, true}) {
        CAPTURE(listed);
        CacheProject project(listed ? "stale-includer-header-listed" : "stale-includer-header");
        project.write("ma.svh", "`define T_T int\n`define FN(n) function void n(); endfunction\n");
        project.write("mb.svh", "`define T_T byte\n`define FN(n) function void n(); endfunction\n");
        project.write("frag.svh", "typedef `T_T val_t;\ntypedef enum {F_A, F_B} fe_t;\n`FN(paint)\n");
        project.write("pa.sv", "`include \"ma.svh\"\npackage pa;\n`include \"frag.svh\"\n"
                               "localparam int PAD_TO_BE_LARGEST_AND_FIRST = 1;\nendpackage\n");
        project.write("pb.sv", "`include \"mb.svh\"\npackage pb;\n`include \"frag.svh\"\nendpackage\n");
        std::vector<std::string> files{"pa.sv", "pb.sv"};
        if (listed)
            files.push_back("frag.svh");
        const auto root_uri = uri_from_path(project.root().string()) + "/";
        const auto launch = [&] {
            Analyzer analyzer;
            return snapshot_facts(project.index(analyzer, files), root_uri);
        };
        launch();
        launch();
        project.write("ma.svh",
                      "`define T_T longint\n`define FN(n) function int n(int q); return 1; endfunction\n");
        for (int warm_launch = 0; warm_launch < 2; ++warm_launch) {
            CAPTURE(warm_launch);
            const auto warm = launch();
            const auto cache = IndexCache::directory_for(project.root());
            const auto kept = project.root() / "kept-cache";
            std::error_code ec;
            std::filesystem::remove_all(kept, ec);
            std::filesystem::rename(cache, kept, ec);
            const auto cold = launch();
            std::filesystem::remove_all(cache, ec);
            std::filesystem::rename(kept, cache, ec);
            INFO(first_difference(cold, warm));
            CHECK(warm == cold);
        }
    }
}
