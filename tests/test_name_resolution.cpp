// The name graphs of files and what the resolver says a name means, without a
// server around them.  See docs/dev/name-resolution.md.
#include "name_graph.hpp"
#include "name_resolver.hpp"

#include <catch2/catch_test_macros.hpp>
#include <slang/syntax/SyntaxTree.h>

#include <cctype>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace {

using Place = std::tuple<std::string, int, int>; // file, 1-based line, 0-based column

/// Sources in which `name@x` says that this `name` is the one called x; the mark
/// is taken out.  Every place of x must be found from its declaration, and
/// nothing else of the name.
void check_names(std::map<std::string, std::string> sources) {
    std::map<std::string, std::set<Place>> marked;
    std::vector<names::File> files;
    for (auto& [name, source] : sources) {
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
                marked[label].emplace(name, line, word);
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
        files.push_back({name, name, graphs.front().graph});
    }
    // Known by the file's name, whatever the graph calls a text without a path.
    const names::Project project(std::move(files));
    names::Resolver resolver(project);
    for (const auto& [label, places] : marked) {
        INFO("the one called " << label);
        std::vector<names::DeclRef> target;
        for (uint32_t shard = 0; shard < project.shards().size(); ++shard) {
            const auto& graph = project.graph(shard);
            for (uint32_t i = 0; i < graph.decls.size(); ++i)
                if (places.contains(
                        {project.file(shard).uri, graph.decls[i].line, graph.decls[i].col}))
                    target.push_back({shard, i});
        }
        REQUIRE_FALSE(target.empty());
        const auto found = resolver.references({target.front()});
        CHECK(found.doubts.empty());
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
    const names::Project project({{"a.sv", "a.sv", graphs.front().graph}});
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
