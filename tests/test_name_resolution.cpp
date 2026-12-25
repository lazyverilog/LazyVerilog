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
