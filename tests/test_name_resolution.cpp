// The name graphs of files and what the resolver says a name means, without a
// server around them.  See docs/dev/name-resolution.md.
#include "name_graph.hpp"
#include "name_resolver.hpp"
#include "scaling.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <slang/syntax/SyntaxTree.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace {

using Place = std::tuple<std::string, int, int>; // file, 1-based line, 0-based column

/// Sources in which `name@x` says that this `name` is the one called x; the mark
/// is taken out.
struct Marked {
    std::map<std::string, std::set<Place>> places;
    std::vector<names::File> files;

    explicit Marked(const std::map<std::string, std::string>& sources) {
        for (const auto& [name, source] : sources) {
            std::string text;
            int line = 1, col = 0, word = 0;
            const auto is_word = [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
            };
            for (size_t i = 0; i < source.size(); ++i) {
                const char c = source[i];
                if (c == '@' && i > 0 && is_word(source[i - 1]) && i + 1 < source.size() &&
                    is_word(source[i + 1])) {
                    std::string label;
                    while (i + 1 < source.size() && is_word(source[i + 1]))
                        label += source[++i];
                    places[label].emplace(name, line, word);
                    continue;
                }
                if (is_word(c) && (text.empty() || !is_word(text.back())))
                    word = col;
                text += c;
                ++col;
                if (c == '\n') {
                    ++line;
                    col = 0;
                }
            }
            const auto tree = slang::syntax::SyntaxTree::fromText(text, std::string_view(name));
            REQUIRE(tree != nullptr);
            auto graphs = names::build(*tree);
            REQUIRE(graphs.size() == 1);
            // Known by the file's name, whatever the graph calls a text without a path.
            files.push_back({name, graphs.front().graph});
        }
    }
};

names::Resolver::References references_of(const names::Project& project, names::Resolver& resolver,
                                          const std::set<Place>& places) {
    for (uint32_t shard = 0; shard < project.shards().size(); ++shard) {
        const auto& graph = project.graph(shard);
        for (uint32_t i = 0; i < graph.decls.size(); ++i)
            if (places.contains({project.file(shard).uri, graph.decls[i].line, graph.decls[i].col}))
                return resolver.references({{shard, i}});
    }
    FAIL("nothing is declared there");
    return {};
}

/// Every place of each mark must be found from its declaration, and nothing else
/// of the name.
void check_names(const std::map<std::string, std::string>& sources) {
    Marked marked(sources);
    const names::Project project(std::move(marked.files));
    names::Resolver resolver(project);
    for (const auto& [label, places] : marked.places) {
        INFO("the one called " << label);
        const auto found = references_of(project, resolver, places);
        for (const auto& doubt : found.doubts)
            FAIL_CHECK("line " << (doubt.use ? doubt.use->line : 0) << ": " << doubt.why);
        std::set<Place> at;
        for (const auto& each : found.places)
            at.emplace(project.file(each.shard).uri, each.use ? each.use->line : each.decl->line,
                       each.use ? each.use->col : each.decl->col);
        for (const auto& decl : found.family)
            at.emplace(project.file(decl.shard).uri, project.decl(decl).line,
                       project.decl(decl).col);
        CHECK(at == places);
    }
}

/// `name@x` is declared once, and `name@doubt` can be it or something else.
void check_doubt(const std::map<std::string, std::string>& sources) {
    Marked marked(sources);
    const names::Project project(std::move(marked.files));
    names::Resolver resolver(project);
    const auto found = references_of(project, resolver, marked.places.at("x"));
    std::set<Place> at;
    for (const auto& doubt : found.doubts)
        at.emplace(project.file(doubt.shard).uri, doubt.use->line, doubt.use->col);
    for (const auto& [file, line, col] : at)
        UNSCOPED_INFO("in doubt: " << line << ":" << col);
    CHECK(at == marked.places["doubt"]);
}

} // namespace

TEST_CASE("names: a port and a parameter are of their module", "[names]") {
    check_names({{"a.sv", R"(
module memory@m #(parameter WIDTH@mw = 8) (input logic clk@mc);
endmodule
module uart@u #(parameter WIDTH@uw = 8) (input logic clk@uc);
endmodule
module top(input logic clk@tc);
    memory@m #(.WIDTH@mw(16)) u_mem(.clk@mc(clk@tc));
    uart@u   #(.WIDTH@uw(32)) u_uart(.clk@uc(clk@tc));
endmodule
)"}});
}

TEST_CASE("names: packages, classes, typedefs and modules each have their own", "[names]") {
    check_names({{"a.sv", R"(
package p1;
    parameter int WIDTH@w1 = 8;
    typedef logic [WIDTH@w1-1:0] data_t@t1;
    class packet@c1;
        bit valid@v1;
        function bit is_valid(); return valid@v1; endfunction
    endclass
endpackage
package p2;
    parameter int WIDTH@w2 = 16;
    typedef logic [WIDTH@w2-1:0] data_t@t2;
    class packet@c2;
        bit valid@v2;
    endclass
endpackage
)"},
                 {"b.sv", R"(
module top_a;
    logic state@sa;
    p1::data_t@t1 d;
    p2::packet@c2 q;
    assign state@sa = q.valid@v2;
    logic [p1::WIDTH@w1-1:0] data;
endmodule
module top_b;
    import p1::*;
    logic state@sb;
    data_t@t1 d;
    packet@c1 q;
    assign state@sb = q.valid@v1;
endmodule
)"}});
}

TEST_CASE("names: a struct's fields are of the struct", "[names]") {
    check_names({{"a.sv", R"(
typedef struct { logic [7:0] addr@a1; logic valid@v1; } one_t@o;
typedef struct { logic [7:0] addr@a2; one_t@o inner@i; } two_t;
module m;
    one_t@o a;
    two_t b;
    assign a.addr@a1 = b.inner@i.addr@a1 + b.addr@a2;
    assign a.valid@v1 = b.inner@i.valid@v1;
endmodule
)"}});
}

TEST_CASE("names: a member comes from the base class that declares it", "[names]") {
    check_names({{"a.sv", R"(
class base #(type T@t = int);
    T@t item@i;
    virtual function void run@r(int n@n); item@i = n@n; endfunction
endclass
class item_c;
    int id@id;
endclass
)"},
                 {"b.sv", R"(
class child extends base #(item_c);
    int id@other;
    virtual function void run@r(int n@cn);
        super.run@r(n@cn);
        item@i.id@id = id@other;
    endfunction
endclass
)"}});
}

TEST_CASE("names: an inner declaration hides an outer one", "[names]") {
    check_names({{"a.sv", R"(
module m;
    int i@o;
    initial begin
        i@o = 1;
        for (int i@l = 0; i@l < 4; i@l++) begin
            int k@k = i@l;
            k@k++;
        end
        i@o = 2;
    end
endmodule
)"}});
}

TEST_CASE("names: a name two packages give is not one of them by chance", "[names]") {
    const auto tree = slang::syntax::SyntaxTree::fromText(R"(
package p1; typedef logic [7:0] data_t; endpackage
package p2; typedef logic [15:0] data_t; endpackage
module top;
    data_t value;
endmodule
)");
    const auto graphs = names::build(*tree);
    REQUIRE(graphs.size() == 1);
    const names::Project project({{"a.sv", graphs.front().graph}});
    names::Resolver resolver(project);
    const auto& graph = project.graph(0);
    const auto [begin, end] = graph.used(graph.find("data_t"));
    REQUIRE(end - begin == 1);
    CHECK(resolver.resolve(0, *begin).decls.empty());
}

TEST_CASE("names: imports, and packages that export them", "[names]") {
    check_names({{"a.sv", R"(
package low; int one@o; int two@t; int three@h; endpackage
package mid; import low::one@o; import low::*; export low::one@o; int three@mh; endpackage
package all; import low::*; export low::*; int unused = two@t; endpackage
package not_exported; import low::*; int x = two@t; endpackage
module m;
    int a = mid::one@o + all::two@t;
endmodule
module n;
    import mid::*;
    int a = one@o + three@mh;
endmodule
module late;
    int three@l;
    initial begin
        automatic int b = three@l;
        import low::three@h;
        b = three@h;
    end
endmodule
)"}});
}

TEST_CASE("names: a class declared before it is written", "[names]") {
    check_names({{"a.sv", R"(
package p;
    typedef class later@c;
    typedef later@c alias_t@a;
    class user;
        later@c h;
        alias_t@a k;
        function int f(); return h.id@i + k.id@i; endfunction
    endclass
    class later@c;
        int id@i;
    endclass
endpackage
)"}});
}

TEST_CASE("names: bind writes names of the module it goes into", "[names]") {
    check_names({{"a.sv", R"(
module dut(input logic clk@d);
    logic busy@b;
endmodule
module checks(input logic clk@k, input logic seen@s);
endmodule
module top;
    logic clk@t, busy;
    dut u(.clk@d(clk@t));
endmodule
bind dut checks c(.clk@k(clk@d), .seen@s(busy@b));
)"}});
}

TEST_CASE("names: a modport and the signals it lists", "[names]") {
    check_names({{"a.sv", R"(
interface bus(input logic clk@k);
    logic req@r, gnt@g;
    logic [3:0] data@d;
    function automatic int count@f(); return 1; endfunction
    modport master@m (output req@r, input gnt@g, .low@l(data@d[1:0]), import count@f);
    modport slave@s (input req@r, output gnt@g, input clk@k);
endinterface
module a(bus.master@m b);
    assign b.req@r = b.gnt@g & b.low@l[0];
    int n = b.count@f();
endmodule
module any(bus b);
    assign b.low@l[1] = 0;
endmodule
module c(bus.slave@s b);
    always @(posedge b.clk@k) b.gnt@g <= b.req@r;
endmodule
module top;
    logic clk;
    bus i(.clk@k(clk));
    a u(.b(i.master@m));
    c v(.b(i));
    virtual bus.slave@s h;
    initial h.gnt@g = i.req@r;
    any w(.b(i.master@m));
endmodule
)"}});
}

TEST_CASE("names: what the methods of a queue give back", "[names]") {
    check_names({{"a.sv", R"(
package p;
class item;
    int id@i;
endclass
class other;
    int id@o;
endclass
class c;
    item q[$];
    other id@m[$];
    item by_name[string];
    item grid[2][3];
    function void f();
        item found[$];
        int at[$];
        int sum;
        sum = q.pop_front().id@i + id@m.pop_back().id@o;
        found = q.find(x) with (x.id@i == 1);
        found = q.find_first with (item.id@i == 1);
        at = q.find_index(x) with (x.id@i == 2);
        sum = q.sum(each) with (each.id@i);
        q.push_back(found[0]);
        sum = by_name["a"].id@i + grid[0][1].id@i;
        foreach (q[n]) sum += q[n].id@i;
        foreach (grid[a, b]) sum += grid[a][b].id@i;
        q.sort(y) with (y.id@i);
    endfunction
endclass
endpackage
)"}});
}

TEST_CASE("names: a method that is given back an object, a cast and new", "[names]") {
    check_names({{"a.sv", R"(
package p;
class item;
    int id@i;
    static item one@s;
    static function item get@g(); return one@s; endfunction
    function item self@f(); return this; endfunction
    function new(int id@a = 0); this.id@i = id@a; endfunction
endclass
typedef item item_t;
class c;
    function int f();
        item h = new(.id@a(3));
        item_t k = item::get@g();
        f = item::get@g().self@f().id@i + item_t::one@s.id@i + h.self@f().id@i + k.id@i;
    endfunction
endclass
endpackage
)"}});
}

TEST_CASE("names: ports declared apart from the header", "[names]") {
    check_names({{"a.sv", R"(
module leaf(a@a, b@b, .outer@o(c));
    parameter WIDTH@w = 4;
    input [WIDTH@w-1:0] a@a;
    output b@b;
    input c;
    reg b@b;
    always @* b@b = a@a[0] & c;
endmodule
module top;
    wire a, b;
    leaf #(.WIDTH@w(4)) u(.a@a({4{a}}), .b@b(b), .outer@o(a));
    defparam u.WIDTH@w = 4;
endmodule
)"}});
}

TEST_CASE("names: the label at the end of a loop's generate block", "[names]") {
    check_names({{"a.sv", R"(
module m;
    genvar i@i;
    for (genvar g@g = 0; g@g < 2; g@g++) begin : lane@l
        for (i@i = 0; i@i < 2; i@i++) begin : bit_@b
            logic q@q;
        end : bit_@b
        assign bit_@b[0].q@q = 1;
    end : lane@l
    assign lane@l[1].bit_@b[0].q@q = 1;
endmodule
)"}});
}

TEST_CASE("names: generate blocks, by their labels", "[names]") {
    check_names({{"a.sv", R"(
module m #(parameter P@p = 1);
    if (P@p == 1) begin : one@g
        logic q@q;
    end : one@g
    else begin : two@h
        logic q@r;
    end
    case (P@p)
        1: begin : c1@c logic z@z; end
        default: begin : c2 logic z; end
    endcase
    for (genvar i@i = 0; i@i < 2; i@i++) begin : loop@l
        logic q@s;
        assign q@s = i@i[0];
    end
    assign one@g.q@q = loop@l[0].q@s;
    initial $display(m.c1@c.z@z);
endmodule
module top;
    m u@u();
    initial $display(u@u.one@g.q@q, top.u@u.loop@l[1].q@s);
endmodule
)"}});
}

TEST_CASE("names: covergroups, their points and what they are given", "[names]") {
    check_names({{"a.sv", R"(
package p;
class item; int kind@k; endclass
class c;
    int kind@f, len@l;
    covergroup cg@g with function sample(item it@a, int len@s);
        kind@p: coverpoint it@a.kind@k { bins low@b = {0}; bins high = {1}; }
        long@o: coverpoint len@s;
        both: cross kind@p, long@o { ignore_bins x = binsof(kind@p.low@b); }
        mine: coverpoint kind@f;
    endgroup
    function new(); cg@g = new; endfunction
    function void f(item it);
        cg@g.sample(it, .len@s(len@l));
    endfunction
endclass
endpackage
)"}});
}

TEST_CASE("names: enums, nested structs and patterns", "[names]") {
    check_names({{"a.sv", R"(
package p;
    typedef enum logic [1:0] { IDLE@i, BUSY@b } state_t@s;
    typedef struct packed { state_t@s state@f; union packed { logic [1:0] raw@w; state_t@s st; } u@u; } reg_t@r;
endpackage
module m;
    import p::*;
    reg_t@r r = '{state@f: IDLE@i, u@u: 2'b0};
    reg_t@r list[2];
    state_t@s state@v;
    always_comb begin
        state@v = r.state@f;
        case (state@v)
            IDLE@i: list[1].u@u.raw@w = 1;
            p::BUSY@b: list[0].state@f = state_t@s'(1);
        endcase
    end
endmodule
)"}});
}

TEST_CASE("names: constraints and randomize", "[names]") {
    check_names({{"a.sv", R"(
package p;
class item;
    rand int len@l, id@d;
    constraint tiny@c { len@l < 4; soft id@d == 0; if (len@l == 1) id@d != 2; }
    extern constraint apart@e;
endclass
constraint item::apart@e { id@d > 0; }
class c;
    int len@m;
    item it@t;
    function void f(int id@a);
        void'(it@t.randomize() with { len@l == local::len@m; id@d == local::id@a; });
        it@t.tiny@c.constraint_mode(0);
        it@t.len@l.rand_mode(0);
    endfunction
endclass
endpackage
)"}});
}

TEST_CASE("names: properties, sequences and clocking blocks", "[names]") {
    check_names({{"a.sv", R"(
module m(input logic clk@c, a@a);
    sequence seq@s(x@x); x@x ##1 a@a; endsequence
    property prop@p(x@y, int n@n = 1); @(posedge clk@c) x@y |-> seq@s(x@y); endproperty
    check@k: assert property (prop@p(a@a, .n@n(2)));
    logic d@d;
    clocking cb@b @(posedge clk@c);
        input d@d;
        output late@l = d@d;
    endclocking
    initial begin cb@b.late@l <= cb@b.d@d; end
    let sum@m(u@u, v = 1) = u@u + v;
    int t = sum@m(a@a);
endmodule
)"}});
}

TEST_CASE("names: a parameter that is a type", "[names]") {
    check_names({{"a.sv", R"(
package p;
class a_t; int id@a; int only@o; endclass
class b_t; int id@b; endclass
class box #(type T@t = a_t, int N@n = 1);
    typedef T@t mine@m;
    T@t held@h;
    mine@m more[N@n];
endclass
class u;
    box #(a_t) one;
    box #(.T@t(b_t), .N@n(2)) two;
    box #(b_t)::mine@m three;
    function int f(); return one.held@h.id@a + two.held@h.id@b + two.more[0].id@b + three.id@b; endfunction
endclass
endpackage
module gen #(parameter type D@d = logic, parameter D@d INIT@i = 0) (output D@d q);
    initial q = INIT@i;
endmodule
module top; int q; gen #(.D@d(int), .INIT@i(3)) g(.q(q)); endmodule
)"}});
}

TEST_CASE("names: a member of something a class outside the project declares", "[names]") {
    // `req` comes from `lib_driver`, which can make it of what it is given.
    check_doubt({{"a.sv", R"(
package p;
class my_item; int addr@x; endclass
class other; int addr; endclass
class my_drv extends lib_driver #(my_item);
    lib_fifo #(lib_pair #(my_item)) fifo;
    other o;
    task run(); req.addr@doubt = 1; this.req.addr@doubt = 1; super.req.addr@doubt = 1; endtask
    task get(); fifo.head().addr@doubt = 1; o.addr = 2; endtask
endclass
endpackage
)"}});
    // It is not given an `other`, so that is not in doubt.
    check_names({{"a.sv", R"(
package p;
class my_item; int addr; endclass
class other; int addr@o; endclass
class my_drv extends lib_driver #(my_item);
    other o;
    task run(); req.addr = 1; o.addr@o = 2; endtask
endclass
endpackage
)"}});
}

TEST_CASE("names: a member that nothing declares", "[names]") {
    check_doubt({{"a.sv", R"(
module leaf; logic d@x; endmodule
interface bus; logic q; endinterface
module top; bus b(); assign b.d@doubt = 1; endmodule
)"}});
}

TEST_CASE("names: a type an instance is given", "[names]") {
    check_names({{"a.sv", R"(
package p;
    typedef struct packed { logic v@rv; logic [3:0] d; } req_t;
    typedef struct packed { logic v@sv; } rsp_t;
    class item; int m@m; endclass
    class box #(type T = int);
        T t;
        function void f(); t.m@m = 1; endfunction
    endclass
endpackage
module leaf #(parameter type T@T = logic) (input T@T i@i, output logic o);
    assign o = i@i.v@rv;
endmodule
module holder #(parameter type U = int);
    p::box #(U) b;
    initial b.t.m@m = 2;
endmodule
module top;
    p::req_t r;
    p::rsp_t s;
    logic a;
    leaf #(.T@T(p::req_t)) u(.i@i(r), .o(a));
    holder #(p::item) h();
    initial begin a = r.v@rv; a = s.v@sv; a = u.i@i.v@rv; end
endmodule
)"}});
    // Nothing gives `T` a type that has a `v`.
    check_names({{"a.sv", R"(
package p; typedef struct packed { logic v@v; } req_t; endpackage
module leaf #(parameter type T = logic) (input T i, output logic o); assign o = i.v; endmodule
)"}});
}

TEST_CASE("names: up from an instance", "[names]") {
    check_names({{"a.sv", R"(
module dut_t; logic x@x; if (1) begin : g@g logic y@y; end endmodule
)"},
                 {"mon.sv", R"(
module mon; initial $display(dut@d.x@x, dut@d.g@g.y@y, tb@tb.dut@d.x@x, $root.tb@tb.dut@d.x@x); endmodule
)"},
                 {"tb.sv", R"(
module tb@tb; dut_t dut@d(); mon m(); endmodule
)"}});
}

TEST_CASE("names: this in a randomize with", "[names]") {
    check_names({{"a.sv", R"(
class Item; rand int addr@i; endclass
class Seq;
    int addr@s;
    function void go(Item it);
        void'(it.randomize() with { this.addr@i < 5; addr@i > local::addr@s; });
        void'(it.randomize() with { addr@i > local::this.addr@s; });
        this.addr@s = 1;
    endfunction
endclass
)"}});
}

TEST_CASE("names: a path through a subroutine", "[names]") {
    check_names({{"a.sv", R"(
package p; typedef struct packed { logic v@v; } s_t; endpackage
module leaf;
    function automatic p::s_t f@f(int arg@a);
        static int loc@l;
        loc@l = arg@a;
        f@f.v@v = 1;
    endfunction
    task t@t(); static int n@n; n@n = 1; endtask
    initial t@t.n@n = 2;
endmodule
module top;
    leaf u();
    initial $display(u.f@f.loc@l, u.f@f.arg@a, u.f@f(1).v@v, u.t@t.n@n);
endmodule
)"}});
}

TEST_CASE("names: a package that exports all it imports", "[names]") {
    check_names({{"a.sv", R"(
package a; function int f@f(); return 1; endfunction endpackage
package b; import a::*; export *::*; function int g(); return f@f(); endfunction endpackage
module top; import b::*; int x = f@f(); int y = b::f@f(); endmodule
)"}});
}

TEST_CASE("names: generate alternatives of one name", "[names]") {
    check_names({{"a.sv", R"(
module sub; logic s@s; endmodule
module m #(parameter P = 0)(input logic a, output logic y);
    if (P) begin : g@g logic t@t; sub u@u(); assign t@t = a; end
    else   begin : g@g logic t@t; sub u@u(); assign t@t = ~a; end
    assign y = g@g.t@t & g@g.u@u.s@s;
endmodule
)"}});
}

TEST_CASE("names: a field through a clocking variable", "[names]") {
    check_names({{"a.sv", R"(
package p; typedef struct packed { logic valid@v; } req_t; endpackage
interface bus(input logic clk);
    p::req_t req@r;
    clocking cb @(posedge clk); output req@r; endclocking
endinterface
module m(bus b); initial b.cb.req@r.valid@v <= 1; endmodule
)"}});
}

TEST_CASE("names: attributes", "[names]") {
    check_names({{"a.sv", R"(
module m #(parameter P@p = "block")(input logic keep@k);
    (* ram_style = P@p, keep *) logic w;
    (* mark = P@p *) wire n;
    (* keep = P@p *) sub #(1) u(.a(keep@k));
    always_comb (* full_case = P@p *) case (keep@k) default: w = 1; endcase
endmodule
)"}});
}

TEST_CASE("names: a type parameter of a virtual interface", "[names]") {
    check_names({{"a.sv", R"(
package p; typedef struct packed { logic v@v; } s_t; endpackage
interface bus #(type T = logic); T d@d; endinterface
class c; virtual bus #(p::s_t) vif; function void f(); vif.d@d.v@v = 1; endfunction endclass
)"}});
}

TEST_CASE("names: a file edited in place leaves the rest as it is put together", "[names]") {
    const std::map<std::string, std::string> sources{
        {"m.sv", "module m; logic b; endmodule\ninterface i; logic c; endinterface\n"},
        {"p.sv", "package p; typedef int t; endpackage\nimport p::*;\n"},
        {"u.sv", "module u; m x(); i y(); endmodule\nmodule m; endmodule\n"}};
    const auto [edit, same] = GENERATE(table<std::string, bool>({
        // `a` is before the module in the order of the names.
        {"module m; logic a, b; endmodule\ninterface i; logic c; endinterface\n", true},
        {"\n\nmodule m; endmodule\ninterface i; endinterface\n", true},
        {"module m; if (1) begin : g end endmodule\ninterface i; endinterface\n", false},
        {"module m; endmodule\nmodule a; endmodule\ninterface i; endinterface\n", false},
        {"module n; endmodule\ninterface i; endinterface\n", false},
        {"import p::*;\nmodule m; endmodule\ninterface i; endinterface\n", false},
        {"module m; endmodule\n", false},
    }));
    CAPTURE(edit);
    const names::Project before(Marked(sources).files);
    auto now = sources;
    now["m.sv"] = edit;
    auto files = before.files(); // the others with the graphs that they had
    files[0].graph = Marked(now).files[0].graph;
    CHECK(names::same_outline(*files[0].graph, before.graph(0)) == same);

    const names::Project edited(files, before), whole(files);
    const auto placed = [](const names::Project& project) {
        std::vector<std::tuple<uint32_t, uint32_t, names::Id>> result;
        for (const auto& shard : project.shards())
            result.emplace_back(shard.file, shard.by, shard.scope);
        return result;
    };
    CHECK(placed(edited) == placed(whole));
    CHECK(std::ranges::equal(edited.interfaces(), whole.interfaces()));
    CHECK(std::ranges::equal(edited.unit_imports(), whole.unit_imports()));
    for (const auto* name : {"m", "i", "p", "u", "a", "n", "b", "g"}) {
        CAPTURE(name);
        CHECK(edited.unit(name) == whole.unit(name));
        for (const auto& ref : edited.unit(name))
            CHECK(edited.name(ref) == name);
    }
}

TEST_CASE("names: an edit in place costs little of what the project does", "[names][scaling]") {
    std::map<std::string, std::string> sources;
    for (int i = 0; i < 2000; ++i) {
        const auto n = std::to_string(i);
        sources["/project/rtl/block_" + n + ".sv"] =
            "module block_" + n + "; logic a; endmodule\npackage p_" + n + "; endpackage\n";
    }
    const names::Project before(Marked(sources).files);
    auto files = before.files();
    files[0].graph = Marked({{"m.sv", "module block_0; logic a, b; endmodule\n"
                                      "package p_0; endpackage\n"}})
                         .files[0]
                         .graph;
    // Only the list of the files is copied: 0.05 to 0.15.
    scaling::check(
        "names, an edit in place", 0.4, 1,
        [&] { return scaling::cost([&] { REQUIRE(names::Project(files).shards().size() == 2000); }); },
        [&] {
            return scaling::cost(
                [&] { REQUIRE(names::Project(files, before).shards().size() == 2000); });
        });
}
