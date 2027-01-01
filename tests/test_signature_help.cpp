// Signature help for `new(`, `super.new(`, `handle.method(` and
// `C::type_id::create(` (#66).
//
// Fixtures mark each cursor the way tools/signature_help_smoke.py's do:
//
//   /*@<n>|<label>*/   the label shown and the active parameter
//   /*@none*/          nothing shown
//
// Markers are removed before the text is opened.  Every one is asked twice: with
// the call as written, and with the rest of its statement deleted, which is what
// the buffer holds while the call is being typed.
#include "analyzer.hpp"
#include "features/rename.hpp"
#include "features/signature_help.hpp"
#include "string_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <tuple>

namespace {

namespace fs = std::filesystem;

struct Probe {
    size_t offset;
    std::string expected; // "<active>|<label>" or "none"
};

struct Fixture {
    std::string text;
    std::vector<Probe> probes;
};

Fixture parse_fixture(const std::string& marked) {
    Fixture f;
    size_t at = 0;
    for (size_t open; (open = marked.find("/*@", at)) != std::string::npos;) {
        const size_t close = marked.find("*/", open);
        REQUIRE(close != std::string::npos);
        f.text += marked.substr(at, open - at);
        f.probes.push_back({f.text.size(), marked.substr(open + 3, close - open - 3)});
        at = close + 2;
    }
    f.text += marked.substr(at);
    REQUIRE(!f.probes.empty());
    return f;
}

using Files = std::vector<std::pair<std::string, std::string>>;

/// Files of one test, in a directory of its own.
struct ClosedFiles {
    fs::path dir;
    std::vector<std::string> paths;

    explicit ClosedFiles(const Files& files) {
        static std::atomic<int> serial{0};
        dir = fs::temp_directory_path() /
              ("lv_sighelp_" + std::to_string(std::chrono::steady_clock::now()
                                                  .time_since_epoch()
                                                  .count()) +
               "_" + std::to_string(serial++));
        for (const auto& [name, text] : files) {
            const auto path = dir / name;
            fs::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << text;
            paths.push_back(path.string());
        }
    }
    ~ClosedFiles() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::string help_at(const Analyzer& analyzer, const std::string& uri, const std::string& text,
                    size_t offset) {
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    const size_t line_start = text.rfind('\n', offset ? offset - 1 : 0);
    const size_t start = offset == 0 || line_start == std::string::npos ? 0 : line_start + 1;
    params.position =
        lsPosition((int)std::count(text.begin(), text.begin() + (long)offset, '\n'),
                   lsp_column_from_byte_offset(text, start, offset));
    const auto help = provide_signature_help(analyzer, params);
    if (!help || help->signatures.empty())
        return "none";
    return std::to_string(help->activeParameter.value_or(0)) + "|" + help->signatures[0].label;
}

/// Asks @p marked's markers against @p analyzer.
void check_open(Analyzer& analyzer, const std::string& marked,
                const std::string& uri = "file:///tmp/lv_sighelp/tb.sv") {
    const auto f = parse_fixture(marked);
    analyzer.open(uri, f.text);
    for (const auto& probe : f.probes) {
        INFO("as written: " << f.text.substr(probe.offset > 60 ? probe.offset - 60 : 0, 100));
        CHECK(help_at(analyzer, uri, f.text, probe.offset) == probe.expected);
    }
    for (const auto& probe : f.probes) {
        const size_t end = f.text.find(';', probe.offset);
        if (end == std::string::npos)
            continue;
        const auto typed = f.text.substr(0, probe.offset) + f.text.substr(end + 1);
        analyzer.change(uri, typed);
        INFO("half-typed: " << typed.substr(probe.offset > 60 ? probe.offset - 60 : 0, 100));
        CHECK(help_at(analyzer, uri, typed, probe.offset) == probe.expected);
    }
}

void check(const std::string& marked) {
    Analyzer analyzer;
    check_open(analyzer, marked);
}

void check_with(const std::vector<std::pair<std::string, std::string>>& files,
                const std::string& marked) {
    const ClosedFiles closed(files);
    Analyzer analyzer;
    analyzer.set_extra_files(closed.paths);
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, marked, uri_from_path((closed.dir / "tb.sv").string()));
}

/// Go-to-definition and rename over @p files, of which all but the ones named in
/// @p closed are open.  A marker stands in front of the name it is about:
///
///   /*D*/   the declaration
///   /*d*/   a use: its definition is D, and renaming it renames D and every d
///
/// Uses are asked about in open files only.
void check_navigation(const Files& files, const std::set<std::string>& closed = {}) {
    using Place = std::tuple<std::string, int, int>;
    Files texts;
    std::vector<std::vector<size_t>> offsets(files.size());
    std::vector<size_t> declaration(files.size(), std::string::npos);
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& marked = files[i].second;
        std::string text;
        for (size_t at = 0; at < marked.size();) {
            if (marked.compare(at, 5, "/*D*/") == 0 || marked.compare(at, 5, "/*d*/") == 0) {
                (marked[at + 2] == 'D' ? declaration[i] : offsets[i].emplace_back()) = text.size();
                at += 5;
            } else {
                text += marked[at++];
            }
        }
        texts.emplace_back(files[i].first, std::move(text));
    }

    const ClosedFiles on_disk(texts);
    std::vector<std::string> uris;
    for (const auto& path : on_disk.paths)
        uris.push_back(uri_from_path(path));
    const auto place = [&](size_t file, size_t offset) {
        const auto& text = texts[file].second;
        const size_t start = text.rfind('\n', offset) + 1; // npos + 1 is 0
        return Place{uris[file],
                     (int)std::count(text.begin(), text.begin() + (long)offset, '\n'),
                     (int)(offset - start)};
    };
    std::optional<Place> declared;
    std::set<Place> everywhere;
    std::vector<Place> uses;
    for (size_t i = 0; i < files.size(); ++i) {
        if (declaration[i] != std::string::npos)
            everywhere.insert(declared.emplace(place(i, declaration[i])));
        for (const size_t offset : offsets[i]) {
            everywhere.insert(place(i, offset));
            if (!closed.contains(files[i].first))
                uses.push_back(place(i, offset));
        }
    }
    REQUIRE(declared.has_value());
    REQUIRE(!uses.empty());

    Analyzer analyzer;
    analyzer.set_extra_files(on_disk.paths);
    analyzer.wait_for_background_index_idle();
    for (size_t i = 0; i < files.size(); ++i)
        if (!closed.contains(files[i].first))
            analyzer.open(uris[i], texts[i].second);

    const auto shown = [](const Place& p) {
        return std::get<0>(p).substr(std::get<0>(p).rfind('/') + 1) + ":" +
               std::to_string(std::get<1>(p)) + ":" + std::to_string(std::get<2>(p));
    };
    for (const auto& use : uses) {
        const auto& [uri, line, col] = use;
        INFO("asked at " << shown(use) << " in\n" << texts.back().second);
        const auto found = analyzer.definition_of(uri, line, col);
        CHECK((found ? shown({found->uri, found->line, found->col}) : "none") == shown(*declared));

        TextDocumentRename::Params params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        params.newName = "renamed";
        std::set<std::string> renamed, wanted;
        const auto edit = provide_rename(analyzer, params);
        if (edit.changes)
            for (const auto& [edited, edits] : *edit.changes)
                for (const auto& e : edits)
                    renamed.insert(shown({edited, e.range.start.line, e.range.start.character}));
        for (const auto& p : everywhere)
            wanted.insert(shown(p));
        CHECK(renamed == wanted);
    }
}

} // namespace

// ── new() through the assignment target ──────────────────────────────────────

TEST_CASE("signature help: new() takes the declared type of the variable it is assigned to",
          "[signature]") {
    check(R"(
class alpha_c; function new(string alpha_arg); endfunction endclass
class beta_c;  function new(int beta_arg, bit on = 1); endfunction endclass
module top;
    beta_c handle;
    alpha_c other;
    initial begin
        handle = new(/*@0|new(int beta_arg, bit on = 1)*/3, /*@1|new(int beta_arg, bit on = 1)*/0);
        other = new(/*@0|new(string alpha_arg)*/"a");
        handle <= new(/*@0|new(int beta_arg, bit on = 1)*/3);
        handle = (new(/*@0|new(int beta_arg, bit on = 1)*/3));
        handle = new  (  /*@0|new(int beta_arg, bit on = 1)*/3);
    end
endmodule
)");
}

TEST_CASE("signature help: new() in a declaration's initializer", "[signature]") {
    check(R"(
package p;
    class cfg_c #(type T = int); function new(string name, T seed); endfunction endclass
    class item_c; function new(int id); endfunction endclass
    item_c g_item = new(/*@0|new(int id)*/1);
endpackage
class holder_c;
    static p::item_c inst = new(/*@0|new(int id)*/1);
    protected p::cfg_c #(byte) cfg = new("cfg", /*@1|new(string name, T seed)*/8'h0);
    task run();
        automatic p::item_c a = new(/*@0|new(int id)*/1), b = new(/*@0|new(int id)*/2);
    endtask
endclass
module top;
    p::item_c m = new(/*@0|new(int id)*/1);
    initial begin
        p::item_c l = new(/*@0|new(int id)*/1);
        for (p::item_c i = new(/*@0|new(int id)*/1); i != null; i = null) ;
    end
endmodule
)");
}

TEST_CASE("signature help: new() assigned to a property path or an element", "[signature]") {
    check(R"(
class drv_c;  function new(string drv_name); endfunction endclass
class agent_c;
    drv_c drv;
    drv_c lanes[4];
    function new(int agent_id); endfunction
endclass
typedef struct { drv_c d; int n; } pair_t;
class env_c;
    agent_c agent;
    agent_c agents[];
    agent_c by_name[string];
    drv_c drv_q[$];
    static drv_c shared;
    pair_t pair;
    function new(string name);
        drv_c agent;
        agent = new(/*@0|new(string drv_name)*/"local");
        this.agent = new(/*@0|new(int agent_id)*/1);
        this.agent.drv = new(/*@0|new(string drv_name)*/"d");
        this.agent.lanes[2] = new(/*@0|new(string drv_name)*/"d");
        agents = new[4];
        foreach (agents[i]) agents[i] = new(/*@0|new(int agent_id)*/i);
        agents[f(1, 2)].drv = new(/*@0|new(string drv_name)*/"d");
        by_name["a.b(c"] = new(/*@0|new(int agent_id)*/1);
        by_name[name].lanes[0] = new(/*@0|new(string drv_name)*/"d");
        drv_q[$] = new(/*@0|new(string drv_name)*/"d");
        env_c::shared = new(/*@0|new(string drv_name)*/"d");
        pair.d = new(/*@0|new(string drv_name)*/"d");
    endfunction
endclass
)");
}

TEST_CASE("signature help: a method of an element, a field or a static handle", "[signature]") {
    check(R"(
package p;
    class drv_c; function new(string drv_name); endfunction
        task go(int drv_x); endtask endclass
    drv_c pkg_drv;
endpackage
class other_c; task go(string other_x); endtask endclass
class agent_c;
    p::drv_c drv; p::drv_c lanes[4]; static p::drv_c shared; static agent_c peer;
    function agent_c self(); return this; endfunction
    task go(bit agent_x); endtask
endclass
class env_c;
    agent_c agents[$];
    agent_c by_name[string];
    other_c drv, shared, pkg_drv;
    task run(int i);
        agents[i].go(/*@0|task go(bit agent_x)*/1);
        this.agents[i].go(/*@0|task go(bit agent_x)*/1);
        agents[i].drv.go(/*@0|task go(int drv_x)*/1);
        agents[i].lanes[2].go(/*@0|task go(int drv_x)*/1);
        by_name["a"].drv.go(/*@0|task go(int drv_x)*/1);
        agent_c::shared.go(/*@0|task go(int drv_x)*/1);
        agent_c::peer.drv.go(/*@0|task go(int drv_x)*/1);
        p::pkg_drv.go(/*@0|task go(int drv_x)*/1);
        p::missing.go(/*@none*/1);
        agents[i].self().drv.go(/*@0|task go(int drv_x)*/1);
        drv.go(/*@0|task go(string other_x)*/"o");
    endtask
endclass
module top;
    agent_c a[2];
    initial begin
        a[0].go(/*@0|task go(bit agent_x)*/1);
        a[0].drv.go(/*@0|task go(int drv_x)*/1);
    end
endmodule
)");
}

TEST_CASE("signature help: a handle declared by a for loop", "[signature]") {
    check(R"(
class other_c; function new(string other_arg); endfunction endclass
class node_c;
    function new(int id); endfunction
    function node_c step(int by); return this; endfunction
endclass
class walker_c;
    other_c n;
    node_c head;
    function void walk();
        for (node_c n = head; n != null; n = n.step(/*@0|function node_c step(int by)*/1)) begin
            node_c inner;
            inner = new(/*@0|new(int id)*/1);
            n = new(/*@0|new(int id)*/1);
        end
        for (node_c m = new(/*@0|new(int id)*/1); m != null; m = null) m.step(1);
        n = new(/*@0|new(string other_arg)*/"o");
    endfunction
endclass
)");
}

// UVM keeps its phase graph in arrays indexed by a handle.
TEST_CASE("signature help: a foreach variable has the array's index type", "[signature]") {
    check(R"(
class other_c; function void go(string other_x); endfunction endclass
class phase_c;
    typedef bit edges_t[phase_c];
    edges_t succs;
    int grid[string][phase_c];
    phase_c list[$];
    other_c succ, i;
    extern function void walk(edges_t formal);
    function void go(int by); endfunction
    function void inside();
        foreach (succs[succ]) succ.go(/*@0|go(int by)*/1);
        foreach (grid[name, p]) begin p.go(/*@0|go(int by)*/1); name.go(/*@none*/1); end
        foreach (list[i]) begin i.go(/*@none*/1); list[i].go(/*@0|go(int by)*/1); end
        foreach (unknown[u]) u.go(/*@none*/1);
        succ.go(/*@0|go(string other_x)*/"o");
    endfunction
endclass
function void phase_c::walk(edges_t formal);
    edges_t mine;
    foreach (mine[m]) m.go(/*@0|go(int by)*/1);
    foreach (formal[f]) f.go(/*@0|go(int by)*/1);
    foreach (succs[s]) s.go(/*@0|go(int by)*/1);
endfunction
)");
}

TEST_CASE("signature help: strings, defaults and scopes in a type's arguments", "[signature]") {
    check(R"(
package p;
    class drv_c; function new(string drv_name); endfunction endclass
    class plain_c; function new(int plain_arg); endfunction endclass
endpackage
import p::*;
class box_c #(string NAME = "x", type T = plain_c);
    typedef plain_c plain_t;
    T item;
    static T shared;
endclass
class open_c #(type T);
    T item;
    function void f(); item = new(/*@none*/1); endfunction
endclass
module top;
    box_c #("a\",(b", drv_c) b;
    box_c #(.NAME("n")) d;
    box_c #("n", drv_c)::plain_t t;
    initial begin
        b.item = new(/*@0|new(string drv_name)*/"d");
        d.item = new(/*@0|new(int plain_arg)*/1);
        t = new(/*@0|new(int plain_arg)*/1);
        box_c #("n")::shared = new(/*@0|new(int plain_arg)*/1);
        #(/*@none*/5) b = null;
    end
endmodule
)");
}

// shortcut: a package's `parameter type` is only in closed files' shards.
TEST_CASE("signature help: a closed package's parameter type", "[signature]") {
    check_with(Files{{"p.sv", R"(package p;
    class plain_c; function new(int plain_arg); endfunction endclass
    parameter type item_t = plain_c;
endpackage
)"}},
               R"(
module top;
    import p::*;
    item_t i;
    initial i = new(/*@0|new(int plain_arg)*/1);
endmodule
)");
}

TEST_CASE("signature help: a position past the end of the file shows nothing", "[signature]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lv_sighelp/short.sv";
    analyzer.open(uri, "module top; initial f(");
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(9, 0);
    CHECK_FALSE(provide_signature_help(analyzer, params));
}

TEST_CASE("signature help: new() returned from a function takes its return type", "[signature]") {
    check(R"(
class item_c;
    function new(int id); endfunction
    static function item_c make(); return new(/*@0|new(int id)*/1); endfunction
    extern static function item_c make2();
    static function item_c make3(); make3 = new(/*@0|new(int id)*/1); endfunction
    extern static function item_c make4();
    static function void nothing(); return new(/*@none*/1); endfunction
endclass
function item_c item_c::make4();
    make4 = new(/*@0|new(int id)*/1);
endfunction
function item_c item_c::make2();
    return new(/*@0|new(int id)*/1);
endfunction
)");
}

TEST_CASE("signature help: a typed constructor call names its class", "[signature]") {
    check(R"(
package p;
    class base_c; function new(int base_arg); endfunction endclass
    class leaf_c #(int W = 8) extends base_c;
        function new(string leaf_arg); super.new(/*@0|new(int base_arg)*/1); endfunction
    endclass
    typedef leaf_c #(4) leaf4_t;
endpackage
import p::*;
module top;
    base_c b;
    initial begin
        b = leaf_c::new(/*@0|new(string leaf_arg)*/"x");
        b = leaf_c #(16)::new(/*@0|new(string leaf_arg)*/"x");
        b = p::leaf_c #(16)::new(/*@0|new(string leaf_arg)*/"x");
        b = leaf4_t::new(/*@0|new(string leaf_arg)*/"x");
        b = missing_c::new(/*@none*/"x");
    end
endmodule
)");
}

// ── Which class the declared type means ──────────────────────────────────────

TEST_CASE("signature help: new() follows typedefs to the class", "[signature]") {
    check(R"(
package p;
    class fifo_c #(type T = int, int N = 4); function new(string name, int depth = N); endfunction endclass
    typedef fifo_c #(byte, 16) byte_fifo_t;
    typedef byte_fifo_t alias_t;
    typedef byte_fifo_t fifo_q_t[$];
endpackage
class scoped_c;
    typedef p::byte_fifo_t mine_t;
    mine_t m;
    function void f(); m = new(/*@0|new(string name, int depth = N)*/"m"); endfunction
endclass
class child_c extends scoped_c;
    mine_t n;
    function void g(); n = new(/*@0|new(string name, int depth = N)*/"n"); endfunction
endclass
module top;
    import p::*;
    alias_t a;
    p::fifo_q_t q;
    scoped_c::mine_t s;
    initial begin
        a = new(/*@0|new(string name, int depth = N)*/"a");
        q[0] = new(/*@0|new(string name, int depth = N)*/"q");
        s = new("s", /*@1|new(string name, int depth = N)*/3);
    end
endmodule
)");
}

TEST_CASE("signature help: a typedef of the same name in an unrelated class is not used",
          "[signature]") {
    check(R"(
class a_c; function new(string a_arg); endfunction endclass
class b_c; function new(int b_arg); endfunction endclass
class one_c;
    typedef a_c this_type;
    this_type h;
    function void f(); h = new(/*@0|new(string a_arg)*/"x"); endfunction
endclass
class two_c;
    typedef b_c this_type;
    this_type h;
    function void f(); h = new(/*@0|new(int b_arg)*/1); endfunction
endclass
class three_c;
    this_type h;
    function void f(); h = new(/*@none*/1); endfunction
endclass
)");
}

TEST_CASE("signature help: a type parameter stands for the argument it was given", "[signature]") {
    check(R"(
class item_c; function new(string item_arg); endfunction endclass
class my_item_c extends item_c; function new(int my_arg); super.new("i"); endfunction endclass
class driver_c #(type REQ = item_c, type RSP = REQ);
    REQ req;
    RSP rsp;
    function void f(); req = new(/*@0|new(string item_arg)*/"x"); endfunction
endclass
class mid_c #(type T = item_c, int N = 1) extends driver_c #(T);
endclass
class my_drv_c extends driver_c #(my_item_c);
    function void g();
        req = new(/*@0|new(int my_arg)*/1);
        rsp = new(/*@0|new(int my_arg)*/1);
    endfunction
endclass
class named_c extends mid_c #(.N(3), .T(my_item_c));
    function void g(); req = new(/*@0|new(int my_arg)*/1); endfunction
endclass
class plain_c extends driver_c;
    function void g(); req = new(/*@0|new(string item_arg)*/"x"); endfunction
endclass
class scalar_c #(type T = int);
    T t;
    function void g(); t = new(/*@none*/1); endfunction
endclass
module top #(parameter type M = my_item_c);
    driver_c #(my_item_c) d;
    M m;
    initial begin
        d.req = new(/*@0|new(int my_arg)*/1);
        m = new(/*@0|new(int my_arg)*/1);
    end
endmodule
module other #(parameter type T = item_c); endmodule
)");
}

TEST_CASE("signature help: a package qualifier picks between same-named classes", "[signature]") {
    const std::string pa = R"(package pa;
    class drv; function new(string pa_name); endfunction function void go(int pa_x); endfunction endclass
endpackage
)";
    const std::string pb = R"(package pb;
    class drv; function new(int pb_id); endfunction function void go(int pb_x); endfunction endclass
    class use_c;
        drv d;
        function void f(); d = new(/*@0|new(int pb_id)*/1); d.go(/*@0|go(int pb_x)*/1); endfunction
    endclass
endpackage
)";
    const std::string top = R"(
module top;
    pa::drv a; pb::drv b; pc::drv c;
    initial begin
        a = new(/*@0|new(string pa_name)*/"a");
        b = new(/*@0|new(int pb_id)*/1);
        c = new(/*@none*/1);
        a.go(/*@0|go(int pa_x)*/1);
        b.go(/*@0|go(int pb_x)*/1);
        c.go(/*@none*/1);
    end
endmodule
module imports_b;
    import pb::*;
    drv d;
    initial begin
        d = new(/*@0|new(int pb_id)*/1);
        d.go(/*@0|go(int pb_x)*/1);
    end
endmodule
)";
    SECTION("in one file") { check(pa + pb + top); }
    SECTION("in closed files") {
        check_with({{"pa.sv", pa}, {"pb.sv", parse_fixture(pb).text}}, top);
    }
}

TEST_CASE("signature help: a nested class is the one its outer class declares", "[signature]") {
    check(R"(
class list_c;
    class node_c; function new(int list_value); endfunction endclass
    node_c head;
    function void push(int v); head = new(/*@0|new(int list_value)*/v); endfunction
endclass
class tree_c;
    class node_c;
        node_c left;
        function new(string tree_key);
            left = new(/*@0|new(string tree_key)*/"l");
        endfunction
    endclass
    node_c root;
    function void add(string k); root = new(/*@0|new(string tree_key)*/k); endfunction
endclass
module top;
    tree_c::node_c n;
    initial n = new(/*@0|new(string tree_key)*/"k");
endmodule
)");
}

TEST_CASE("signature help: extern constructors and out-of-body methods", "[signature]") {
    check(R"(
package p;
    class base_c; extern function new(string name = "base", int id = 0); endclass
    class part_c; function new(bit [3:0] part_arg); endfunction endclass
    class env_c extends base_c;
        part_c part;
        base_c other;
        extern function new(string name);
        extern task build(part_c formal);
    endclass
    function base_c::new(string name = "base", int id = 0); endfunction
    function env_c::new(string name);
        super.new(name, /*@1|new(string name = "base", int id = 0)*/3);
        part = new(/*@0|new(bit [3:0] part_arg)*/4'h1);
        this.other = new(/*@0|new(string name = "base", int id = 0)*/"o");
    endfunction
    task env_c::build(part_c formal);
        base_c part;
        part = new(/*@0|new(string name = "base", int id = 0)*/"o");
        this.part = new(/*@0|new(bit [3:0] part_arg)*/4'h1);
        formal = new(/*@0|new(bit [3:0] part_arg)*/4'h1);
    endtask
endpackage
)");
}

TEST_CASE("signature help: a local or a formal belongs to its own subroutine", "[signature]") {
    check(R"(
class one_c; function new(int one_new); endfunction function void put(int one_arg); endfunction endclass
class two_c; function new(string two_new); endfunction function void put(string two_arg); endfunction endclass
class locals_c;
    function void a();
        one_c h;
        h = new(/*@0|new(int one_new)*/1);
        h.put(/*@0|put(int one_arg)*/1);
        begin
            two_c h;
            h.put(/*@0|put(string two_arg)*/"s");
        end
        h.put(/*@0|put(int one_arg)*/1);
    endfunction
    function void b();
        two_c h;
        h = new(/*@0|new(string two_new)*/"s");
        h.put(/*@0|put(string two_arg)*/"s");
    endfunction
    function void c(one_c p);
        p.put(/*@0|put(int one_arg)*/1);
    endfunction
    function void d(two_c p);
        p.put(/*@0|put(string two_arg)*/"s");
    endfunction
    function void e();
        one_c q;
        q.put(/*@0|put(int one_arg)*/1);
        this.q.put(/*@0|put(string two_arg)*/"s");
    endfunction
    function void f();
        q.put(/*@0|put(string two_arg)*/"s");
        h.put(/*@none*/1);
    endfunction
    two_c q;
endclass
)");
}

TEST_CASE("signature help: a class property shadows a package variable of the same name",
          "[signature]") {
    check(R"(
package p;
    class one_c; function new(int one_new); endfunction endclass
    class two_c; function new(string two_new); endfunction endclass
    one_c cfg;
    class use_c;
        two_c cfg;
        function void f(); cfg = new(/*@0|new(string two_new)*/"s"); endfunction
    endclass
    class free_c;
        function void f(); cfg = new(/*@0|new(int one_new)*/1); endfunction
    endclass
endpackage
one_c unit_h;
module top;
    p::two_c h;
    initial begin
        p::cfg = new(/*@0|new(int one_new)*/1);
        unit_h = new(/*@0|new(int one_new)*/1);
    end
endmodule
)");
}

// ── Nothing is shown rather than a guess ─────────────────────────────────────

TEST_CASE("signature help: a call whose class is unknown shows nothing", "[signature]") {
    check(R"(
class only_c;
    function new(int own); endfunction
    function void put(int mine); endfunction
    function only_c get(); return this; endfunction
endclass
class orphan_c extends missing_lib_c;
    function new(int own);
        super.new(/*@none*/own);
        super.put(/*@none*/own);
        cfg = new(/*@none*/1);
    endfunction
    function void put(int mine);
        mystery.put(/*@none*/1);
        this.mystery.put(/*@none*/1);
        get().put(/*@none*/1);
    endfunction
endclass
module top;
    missing_t m;
    int n;
    mailbox #(only_c) mb;
    semaphore sem;
    only_c known;
    task put(int module_arg); endtask
    task module_task(int module_arg); endtask
    initial begin
        undeclared = new(/*@none*/1);
        m = new(/*@none*/1);
        n = new(/*@none*/1);
        mb = new(/*@none*/8);
        sem = new(/*@none*/1);
        m.put(/*@none*/1);
        known.missing(/*@none*/1);
        known.nofield.put(/*@none*/1);
        known.nofield = new(/*@none*/1);
        f(new(/*@none*/1));
        put(/*@0|task put(int module_arg)*/1); // the module's own, not a class's
        module_task(/*@0|task module_task(int module_arg)*/1);
    end
endmodule
)");
}

// LRM 8.7: a class without a constructor gets one that takes no arguments, so
// an ancestor's formals would describe a call that does not compile.
TEST_CASE("signature help: a class without a constructor does not borrow an ancestor's",
          "[signature]") {
    check(R"(
class top_c; function new(string gp); endfunction endclass
class mid_c extends top_c("m"); endclass
class leaf_c extends mid_c;
    mid_c m;
    function new(); super.new(/*@none*/); m = new(/*@none*/); endfunction
endclass
)");
}

TEST_CASE("signature help: a base named by a typedef or a type parameter", "[signature]") {
    check(R"(
class base_c #(type T = int);
    T payload;
    function new(string base_arg); endfunction
    task start(int prio); endtask
endclass
typedef base_c #(byte) base_t;
class a_c extends base_t;
    function new(); super.new(/*@0|new(string base_arg)*/"a"); endfunction
endclass
class seq_c #(type BASE = base_c #(int)) extends BASE;
    function new(); super.new(/*@0|new(string base_arg)*/"a"); endfunction
endclass
module top;
    a_c a; seq_c s;
    initial begin
        a.start(/*@0|task start(int prio)*/1);
        s.start(/*@0|task start(int prio)*/1);
    end
endmodule
)");
}

// UVM's TLM ports are declared this way: every token of the constructor comes
// from the macro's body, and the invocation is no name for it.
TEST_CASE("signature help: a constructor written by a macro", "[signature]") {
    check(R"(
`define PORT_COMMON(TYPE_NAME) \
  function new(string name, int max_size = 1); endfunction \
  virtual function string get_type_name(); return TYPE_NAME; endfunction
class port_c;
    `PORT_COMMON("port_c")
endclass
class sub_port_c extends port_c;
    function new(); super.new(/*@0|new(string name, int max_size = 1)*/"p"); endfunction
endclass
module top;
    port_c p;
    initial p = new(/*@0|new(string name, int max_size = 1)*/"p");
endmodule
)");
}

// A circular alias or hierarchy is broken code, not a reason to hang.
TEST_CASE("signature help: circular typedefs and bases terminate", "[signature]") {
    check(R"(
typedef loop_b loop_a;
typedef loop_a loop_b;
class x_c extends y_c; function void f(); super.new(/*@none*/1); g.h(/*@none*/1); endfunction endclass
class y_c extends x_c; endclass
module top;
    loop_a a; x_c x;
    initial begin
        a = new(/*@none*/1);
        x.nothing(/*@none*/1);
    end
endmodule
)");
}

// ── Reading the call being typed ─────────────────────────────────────────────

TEST_CASE("signature help: strings, comments and brackets do not end or split a call",
          "[signature]") {
    check(R"(
class c; function new(string name, int id, bit on); endfunction
    function void m(int a, int b, int d); endfunction endclass
module top;
    c h;
    initial begin
        h = new("a, (b\" ,", /*@1|new(string name, int id, bit on)*/1, 0);
        h = new({"a", ",", "b"}, /*@1|new(string name, int id, bit on)*/1, 0);
        h = new($sformatf("%0d,%0d", 1, 2), /*@1|new(string name, int id, bit on)*/1, 0);
        h = new("x", // the id, (not the name
                /*@1|new(string name, int id, bit on)*/1, 0);
        h = new("x" /* a, b) */, /*@1|new(string name, int id, bit on)*/1, 0);
        h.m({1, 2, /*@0|m(int a, int b, int d)*/3}, 4, 5);
        h.m(1, (2 + /*@1|m(int a, int b, int d)*/3), 5);
        h.m(1, arr[2, /*@1|m(int a, int b, int d)*/3], 5);
        h.m(1, int'(/*@1|m(int a, int b, int d)*/3), 5);
        h.m(.a(1), .d(/*@2|m(int a, int b, int d)*/3), .b(5));
        h.m(1, 2, 3); /*@none*/
        h.m(1, 2 ;
        n = /*@none*/3;
    end
endmodule
)");
}

TEST_CASE("signature help: a call spread over lines", "[signature]") {
    const std::string text = R"(
class c; function new(string name, int id, bit on); endfunction
    function void m(int a, int b, int d); endfunction
    static function void s(int s0, int s1); endfunction endclass
module top;
    c h;
    initial begin
        h = new(
            "name",
            /*@1|new(string name, int id, bit on)*/1,
            /*@2|new(string name, int id, bit on)*/0);
        /* 한글 */ h.m(
            1, // first
            /*@1|m(int a, int b, int d)*/2,
            3);
        h
          .m(1, /*@1|m(int a, int b, int d)*/2, 3);
        h =
          new
          (/*@0|new(string name, int id, bit on)*/"n", 1, 0);
        c::s(
            1, /*@1|s(int s0, int s1)*/2);
        c::
          s(1, /*@1|s(int s0, int s1)*/2);
    end
endmodule
)";
    SECTION("LF") { check(text); }
    SECTION("CRLF") {
        std::string crlf;
        for (const char ch : text)
            crlf += ch == '\n' ? std::string("\r\n") : std::string(1, ch);
        check(crlf);
    }
}

TEST_CASE("signature help: new() inside code that does not parse", "[signature]") {
    SECTION("a statement before it is unfinished") {
        check(R"(
class c; function new(string name); endfunction endclass
class u;
    c h;
    function void f();
        if (h == null
        h = new(/*@0|new(string name)*/"x");
    endfunction
endclass
)");
    }
    SECTION("the subroutine and class are not closed") {
        check("class c; function new(string name); endfunction endclass\n"
              "class u;\n    c h;\n    function void f();\n"
              "        h = new(/*@0|new(string name)*/");
    }
    SECTION("a missing endclass before it") {
        check(R"(
class c; function new(string name); endfunction endclass
class broken; int x = ;
    function void g( endfunction
class u;
    c h;
    function void f(); h = new(/*@0|new(string name)*/"x"); endfunction
endclass
)");
    }
    SECTION("no text at all after the name") {
        check("/*@none*/");
        check("new(/*@none*/");
        check("x = new(/*@none*/");
        check("function new(/*@none*/");
    }
}

// The constructor's own declaration is not a call.
TEST_CASE("signature help: declaring new() shows nothing", "[signature]") {
    check(R"(
class c; function new(string name, /*@none*/int id); endfunction endclass
)");
}

// ── Closed files ─────────────────────────────────────────────────────────────

namespace {
// The shapes uvm-core uses, small enough to read: headers included into a
// package, constructors and registries written by macros, a proxy per class.
const std::vector<std::pair<std::string, std::string>> kMiniUvm = {
    {"src/macros.svh", R"(`define UVM_IMP_COMMON(MASK,TYPE_NAME,IMP) \
  local IMP m_imp; \
  function new (string name, IMP imp); \
    super.new (name, imp, UVM_IMPLEMENTATION, 1, 1); \
    m_imp = imp; \
  endfunction \
  virtual function string get_type_name(); return TYPE_NAME; endfunction
`define uvm_component_utils(T) \
  typedef uvm_component_registry #(T, `"T`") type_id; \
  static function type_id get_type(); return type_id::get(); endfunction
`define uvm_object_utils(T) \
  typedef uvm_object_registry #(T, `"T`") type_id; \
  static function type_id get_type(); return type_id::get(); endfunction \
  function uvm_object create (string name=""); T tmp = new(name); return tmp; endfunction
)"},
    {"src/base.svh", R"(class uvm_object;
  extern function new (string name="");
  virtual function uvm_object create (string name=""); return null; endfunction
endclass
function uvm_object::new (string name=""); endfunction
class uvm_component extends uvm_object;
  extern function new (string name, uvm_component parent);
endclass
function uvm_component::new (string name, uvm_component parent); super.new(name); endfunction
class uvm_component_registry #(type T=uvm_component, string Tname="<unknown>");
  static function T create(string name, uvm_component parent, string contxt="");
    T obj; obj = new(name, parent); return obj;
  endfunction
endclass
class uvm_object_registry #(type T=uvm_object, string Tname="<unknown>");
  static function T create (string name="", uvm_component parent=null, string contxt=""); return null; endfunction
endclass
)"},
    {"src/tlm.svh", R"(virtual class uvm_port_base #(type IF=uvm_object) extends IF;
  typedef uvm_port_base #(IF) this_type;
  function new (string name, uvm_component parent, int port_type, int min_size=0, int max_size=1); endfunction
  virtual function void connect (this_type provider); endfunction
endclass
class uvm_blocking_put_imp #(type T=int, type IMP=int) extends uvm_port_base #(uvm_object);
  `UVM_IMP_COMMON(1,"uvm_blocking_put_imp",IMP)
endclass
class uvm_analysis_port # (type T = int) extends uvm_port_base # (uvm_object);
  function new (string name, uvm_component parent); super.new (name, parent, 0); endfunction
  function void write (input T t); endfunction
endclass
)"},
    {"src/uvm_pkg.sv", R"(`include "macros.svh"
package uvm_pkg;
  typedef enum { UVM_IMPLEMENTATION } uvm_port_type_e;
  `include "base.svh"
  `include "tlm.svh"
endpackage
)"}};

const std::string kUvmTestbench = R"(
`include "macros.svh"
import uvm_pkg::*;
class cfg_c extends uvm_object;
  `uvm_object_utils(cfg_c)
  function new(string name = "cfg_c"); super.new(/*@0|new(string name = "")*/name); endfunction
endclass
class driver_c extends uvm_component;
  `uvm_component_utils(driver_c)
  uvm_blocking_put_imp #(cfg_c, driver_c) put_export;
  uvm_analysis_port #(cfg_c) taps[$];
  function new(string name, uvm_component parent);
    super.new(name, /*@1|new(string name, uvm_component parent)*/parent);
    put_export = new(/*@0|new(string name, IMP imp)*/"put_export", this);
    taps[0] = new("tap", /*@1|new(string name, uvm_component parent)*/this);
    taps[0].write(/*@0|write(input T t)*/null);
  endfunction
endclass
class env_c extends uvm_component;
  cfg_c cfg;
  driver_c drv;
  function void build();
    cfg = new(/*@0|new(string name = "cfg_c")*/"cfg");
    void'(cfg.create(/*@0|function uvm_object create(string name = "")*/"c"));
    cfg = cfg_c::type_id::create(/*@0|function T create(string name = "", uvm_component parent = null, string contxt = "")*/"cfg");
    drv = driver_c::type_id::create("drv", /*@1|function T create(string name, uvm_component parent, string contxt = "")*/this);
    drv = driver_c::type_id::no_such(/*@none*/"drv", this);
    drv = missing_c::type_id::create(/*@none*/"drv", this);
  endfunction
endclass
)";
} // namespace

TEST_CASE("signature help: constructors in a closed UVM-style library", "[signature]") {
    const ClosedFiles closed(kMiniUvm);
    Analyzer analyzer;
    analyzer.set_extra_files({closed.paths.back()});
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, kUvmTestbench,
               uri_from_path((closed.dir / "src" / "tb.sv").string()));
}

// The class lives in another open buffer the filelist does not carry, and that
// buffer is newer than anything on disk.
TEST_CASE("signature help: new() of a class in another open buffer", "[signature]") {
    Analyzer analyzer;
    const std::string lib = "file:///tmp/lv_sighelp/lib.sv";
    analyzer.open(lib, "class lib_c; function new(int first); endfunction endclass\n");
    check_open(analyzer, "module top; lib_c h; initial h = new(/*@0|new(int first)*/1); endmodule\n");
    analyzer.change(lib, "\n\nclass lib_c; function new(int a, int after); endfunction endclass\n");
    check_open(analyzer,
               "module top; lib_c h; initial h = new(/*@0|new(int a, int after)*/1); endmodule\n");
}

TEST_CASE("signature help: new() of a closed file's class follows an edit of that file",
          "[signature]") {
    const ClosedFiles closed(
        Files{{"lib.sv", "class lib_c; function new(int first); endfunction endclass\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files(closed.paths);
    analyzer.wait_for_background_index_idle();
    const auto tb = uri_from_path((closed.dir / "tb.sv").string());
    const std::string call = "module top; lib_c h; initial h = new(/*@0|";
    check_open(analyzer, call + "new(int first)*/1); endmodule\n", tb);
    // The edit's snapshot is not published before the questions are answered.
    analyzer.set_project_index_publish_debounce_ms(60000);
    analyzer.open(uri_from_path(closed.paths[0]),
                  "\n\nclass lib_c; function new(int a, int after); endfunction endclass\n");
    check_open(analyzer, call + "new(int a, int after)*/1); endmodule\n", tb);
}

// ── What go-to-definition shares with it ─────────────────────────────────────

TEST_CASE("definition: a local handle resolves to its own subroutine's declaration",
          "[definition]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lv_sighelp/scope.sv";
    analyzer.open(uri, "class one_c; function void put(); endfunction endclass\n"
                       "class two_c; function void put(); endfunction endclass\n"
                       "class u;\n"
                       "function void a(); one_c h;\n"
                       "h.put(); endfunction\n"
                       "function void b(); two_c h;\n"
                       "h.put(); endfunction\n"
                       "endclass\n");
    const auto a = analyzer.definition_of(uri, 4, 3);
    REQUIRE(a.has_value());
    CHECK(a->line == 0);
    const auto b = analyzer.definition_of(uri, 6, 3);
    REQUIRE(b.has_value());
    CHECK(b->line == 1);
}

// ── A class extending the same-named class of another package ────────────────

namespace {

const std::string kVendor = R"(package vend;
class cfg_c;
  bit active;
  function void load(string cfg_path); endfunction
endclass
class seqr_c; function void start(int prio); endfunction endclass
class comp_c; seqr_c root_sqr; function void report(int comp_id); endfunction endclass
class agent extends comp_c;
  cfg_c cfg;
  seqr_c sqrs[4];
  function new(string vend_name, int vend_id); endfunction
  virtual function void build(int vend_phase); endfunction
endclass
endpackage
)";

/// Nothing here is the vendor's but the base, and the decoys have its names.
const std::string kMine = R"(package mine;
class decoy_c;
  bit active;
  function void start(int decoy_prio); endfunction
  function void load(int decoy_path); endfunction
endclass
class agent extends vend::agent;
  bit active;
  function new(string name);
    super.new(/*@0|new(string vend_name, int vend_id)*/name, 1);
  endfunction
  virtual function void build(int my_phase);
    super.build(/*@0|build(int vend_phase)*/1);
    cfg = new(/*@none*/);
    cfg.load(/*@0|load(string cfg_path)*/"a");
    this.cfg.load(/*@0|load(string cfg_path)*/"a");
    sqrs[0].start(/*@0|start(int prio)*/1);
    root_sqr.start(/*@0|start(int prio)*/1);
    this.report(/*@0|report(int comp_id)*/1);
  endfunction
endclass
class sub_agent extends agent;
  function new(string name);
    super.new(/*@0|new(string name)*/name);
  endfunction
  virtual function void build(int sub_phase);
    super.build(/*@0|build(int my_phase)*/1);
    cfg.load(/*@0|load(string cfg_path)*/"a");
    root_sqr.start(/*@0|start(int prio)*/1);
  endfunction
endclass
endpackage
)";

} // namespace

TEST_CASE("signature help: a class extending another package's class of its own name",
          "[signature]") {
    SECTION("both packages in one file") {
        check(kVendor + kMine);
    }
    SECTION("the base's file closed") {
        check_with({{"vend.sv", kVendor}}, kMine);
    }
    SECTION("the base's file open") {
        Analyzer analyzer;
        analyzer.open("file:///tmp/lv_sighelp/vend.sv", kVendor);
        check_open(analyzer, kMine);
    }
    SECTION("a third package has the name too") {
        check_with({{"a_other.sv", "package other;\nclass agent;\n"
                                   "  function void report(int other_id); endfunction\n"
                                   "  function void build(int other_phase); endfunction\n"
                                   "endclass\nendpackage\n"},
                    {"vend.sv", kVendor}},
                   kMine);
    }
}

TEST_CASE("signature help: an inherited field's type is the one of the base's package",
          "[signature]") {
    // `mine` wraps both classes of `vend`; the base's `cfg` is still vend's.
    const std::string vendor = "package vend;\n"
                               "class cfg_c; function void load(int vend_arg); endfunction endclass\n"
                               "class agent; cfg_c cfg; endclass\n"
                               "endpackage\n";
    const std::string mine = R"(package mine;
class cfg_c extends vend::cfg_c; function void load(int my_arg); endfunction endclass
class agent extends vend::agent;
  cfg_c own;
  function void f();
    cfg.load(/*@0|load(int vend_arg)*/1);
    own.load(/*@0|load(int my_arg)*/1);
  endfunction
endclass
endpackage
)";
    SECTION("one file") {
        check(vendor + mine);
    }
    SECTION("two files") {
        check_with({{"vend.sv", vendor}}, mine);
    }
}

TEST_CASE("signature help, definition: a field of a class two packages declare",
          "[signature][definition]") {
    // The first file has the name too; the import says which `cfg` it is.
    const std::string lib = "class xa; function new(string a_new); endfunction "
                            "function void go(int a_go); endfunction endclass\n"
                            "class xb; function new(int b_new); endfunction\n"
                            "  function void /*D*/go(int b_go); endfunction\n"
                            "endclass\n";
    const std::string a = "package a_pkg; class cfg; xa h; endclass endpackage\n";
    const std::string b = "package b_pkg; class cfg; xb h; endclass endpackage\n";
    auto plain = lib;
    plain.erase(plain.find("/*D*/"), 5);
    check_with({{"a.sv", a}, {"b.sv", b}, {"lib.sv", plain}}, R"(
module tb; import b_pkg::*;
  cfg c; b_pkg::cfg d; a_pkg::cfg e;
  initial begin
    c.h.go(/*@0|go(int b_go)*/1);
    c.h = new(/*@0|new(int b_new)*/1);
    d.h.go(/*@0|go(int b_go)*/1);
    e.h.go(/*@0|go(int a_go)*/1);
    e.h = new(/*@0|new(string a_new)*/"");
  end
endmodule
)");
    check_navigation({{"a.sv", a},
                      {"b.sv", b},
                      {"lib.sv", lib},
                      {"tb.sv", "module tb; import b_pkg::*;\n"
                                "  cfg c; initial c.h./*d*/go(1);\n"
                                "endmodule\n"}},
                     {"a.sv", "b.sv", "lib.sv"});
}

TEST_CASE("definition, rename: a field inherited from another package's class of the same name",
          "[definition][rename]") {
    const std::string vendor = "package vend;\n"
                               "class cfg_c; bit /*D*/active; endclass\n"
                               "class agent; cfg_c cfg; endclass\n"
                               "endpackage\n";
    // `active` of the class itself is another variable, and stays.
    const std::string mine = "package mine;\n"
                             "class agent extends vend::agent;\n"
                             "  bit active;\n"
                             "  task t(); if (cfg./*d*/active) active = 1; endtask\n"
                             "  task u(); this.cfg./*d*/active = 0; endtask\n"
                             "endclass\n"
                             "class sub_agent extends agent;\n"
                             "  task v(); if (cfg./*d*/active) active = 1; endtask\n"
                             "endclass\n"
                             "endpackage\n";
    SECTION("both packages in one file") {
        check_navigation({{"both.sv", vendor + mine}});
    }
    SECTION("the base's file open") {
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}});
    }
    SECTION("the base's file closed") {
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}}, {"vend.sv"});
    }
}

TEST_CASE("rename: a class's own field leaves the same-named field of a handle alone",
          "[rename]") {
    const std::string vendor = "package vend;\n"
                               "class cfg_c; bit active; endclass\n"
                               "class agent; cfg_c cfg; endclass\n"
                               "endpackage\n";
    for (const std::string own : {"agent", "my_agent"}) {
        const std::string mine = "package mine;\n"
                                 "class " + own + " extends vend::agent;\n"
                                 "  bit /*D*/active;\n"
                                 "  task t(); if (cfg.active) /*d*/active = 1; endtask\n"
                                 "  task u(); this.cfg.active = this./*d*/active; endtask\n"
                                 "endclass\n"
                                 "endpackage\n";
        check_navigation({{"both.sv", vendor + mine}});
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}});
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}}, {"vend.sv"});
    }
}

TEST_CASE("definition, rename: a virtual interface inherited from a class of the same name",
          "[definition][rename]") {
    const std::string vendor = "interface bus_if; logic /*D*/valid; endinterface\n"
                               "package vend;\n"
                               "class driver; virtual bus_if vif; endclass\n"
                               "endpackage\n";
    const std::string mine = "package mine;\n"
                             "class driver extends vend::driver;\n"
                             "  bit valid;\n"
                             "  task t(); vif./*d*/valid = 1; valid = 0; endtask\n"
                             "endclass\n"
                             "endpackage\n";
    SECTION("both in one file") {
        check_navigation({{"both.sv", vendor + mine}});
    }
    SECTION("the base's file open") {
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}});
    }
    SECTION("the base's file closed") {
        check_navigation({{"vend.sv", vendor}, {"mine.sv", mine}}, {"vend.sv"});
    }
}

TEST_CASE("definition, signature help: an inheritance cycle through same-named classes ends",
          "[definition][signature]") {
    const std::string text = R"(package pa;
class agent extends pb::agent; function void f(); super.go(/*@none*/1); gone.go(/*@none*/1); endfunction endclass
endpackage
package pb;
class agent extends pa::agent; function void g(); this.go(/*@none*/1); endfunction endclass
class self extends pb::self; function void h(); super.go(/*@none*/1); gone.go(/*@none*/1); endfunction endclass
endpackage
)";
    check(text);
    Analyzer analyzer;
    const std::string uri = "file:///tmp/lv_sighelp/cycle.sv";
    const auto fixture = parse_fixture(text);
    analyzer.open(uri, fixture.text);
    for (const auto& probe : fixture.probes) {
        const size_t start = fixture.text.rfind('\n', probe.offset) + 1;
        const int line = (int)std::count(fixture.text.begin(),
                                         fixture.text.begin() + (long)probe.offset, '\n');
        CHECK(!analyzer.definition_of(uri, line, (int)(probe.offset - start) - 3).has_value());
    }
}

// ── The rest of what review of #66 found ─────────────────────────────────────

TEST_CASE("signature help: new() of a covergroup shows nothing though a base has its name",
          "[signature]") {
    check(R"(
class base_c; base_c cg; function new(string base_arg); endfunction endclass
class cov_c extends base_c;
    covergroup cg (int width); endgroup
    function new();
        super.new(/*@0|new(string base_arg)*/"");
        cg = new(/*@none*/3);
        this.cg = new(/*@none*/3);
    endfunction
endclass
)");
}

TEST_CASE("definition, rename: a member of an element of an array of handles",
          "[definition][rename]") {
    // The block's own `lock` is what the bare name finds.
    const std::string lib = "class sub_c; int /*D*/depth; endclass\n"
                            "class mem_c; sub_c sub; sub_c subs[$]; endclass\n";
    const std::string use = "class block_c;\n"
                            "  sub_c direct[4]; mem_c mems[string];\n"
                            "  int depth;\n"
                            "  extern function void g();\n"
                            "  function void f();\n"
                            "    direct[0]./*d*/depth = depth;\n"
                            "    this.direct[1]./*d*/depth = 1;\n"
                            "    foreach (mems[i]) mems[i].sub./*d*/depth = 1;\n"
                            "    foreach (mems[i]) mems[i].subs[0]./*d*/depth = 1;\n"
                            "  endfunction\n"
                            "endclass\n"
                            "function void block_c::g();\n"
                            "  foreach (direct[i]) direct[i]./*d*/depth = 1;\n"
                            "endfunction\n";
    SECTION("one file") {
        check_navigation({{"both.sv", lib + use}});
    }
    SECTION("the class's file open") {
        check_navigation({{"lib.sv", lib}, {"use.sv", use}});
    }
    SECTION("the class's file closed") {
        check_navigation({{"lib.sv", lib}, {"use.sv", use}}, {"lib.sv"});
    }
}

TEST_CASE("signature help: a plain call is of the function its imports and scopes give",
          "[signature]") {
    const std::string p1 = R"(package p1;
    function automatic int crc(int p1_a); return p1_a; endfunction
endpackage
)";
    const std::string p2 = R"(package p2;
    function automatic int crc(byte p2_a, byte p2_b); return p2_a; endfunction
    task send(input int p2_t); endtask
endpackage
)";
    const std::string top = R"(
module wild;
    import p2::*;
    int x;
    initial begin
        x = crc(1, /*@1|function int crc(byte p2_a, byte p2_b)*/2);
        send(/*@0|task send(input int p2_t)*/1);
    end
endmodule
module named;
    import p1::crc;
    int x;
    initial x = crc(/*@0|function int crc(int p1_a)*/1);
endmodule
module own;
    import p2::*;
    function automatic int crc(int own_a); return own_a; endfunction
    int x;
    initial x = crc(/*@0|function int crc(int own_a)*/1);
endmodule
module without;
    int x;
    initial x = crc(/*@none*/1);
endmodule
)";
    SECTION("in one file") { check(p1 + p2 + top); }
    SECTION("in closed files") { check_with({{"p1.sv", p1}, {"p2.sv", p2}}, top); }
}

TEST_CASE("signature help: a comma in a string of several quotes parts no arguments",
          "[signature]") {
    check(R"(module t;
    function void three(input string s, int n, int k); endfunction
    initial begin
        three("""a" b, c, d""", /*@1|three(input string s, int n, int k)*/1, 2);
        three("""a, "b"
            c, (d""", 1, /*@2|three(input string s, int n, int k)*/2);
        three("a b, c", /*@1|three(input string s, int n, int k)*/1, 2);
    end
endmodule
)");
}
