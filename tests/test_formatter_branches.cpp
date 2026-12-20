// Runs per conditional-compilation branch selection
// (src/features/formatter_branches.hpp).

#include <catch2/catch_test_macros.hpp>

#include "config.hpp"
#include "features/formatter.hpp"
#include "features/formatter_branches.hpp"
#include "features/formatter_lexer.hpp"

#include <string>
#include <vector>

namespace {

svfmt::TokenStream collect(const std::string& src) {
    FormatOptions opts;
    return svfmt::TokenCollector(src, opts).collect();
}

// The index of the first token whose text is `text`.
size_t at(const svfmt::TokenStream& t, const std::string& text) {
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].lex.text == text)
            return i;
    FAIL("no token " << text);
    return 0;
}

} // namespace

TEST_CASE("branch runs: a file without a conditional directive takes one run", "[formatter][branch-runs]") {
    CHECK(svfmt::branch_runs(collect("module m;\n  assign a = b;\nendmodule\n")).empty());
}

TEST_CASE("branch runs: an `ifdef with `else takes two runs, one branch each", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n`else\nassign b = 2;\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);
    const size_t a = at(t, "a"), b = at(t, "b");
    CHECK(runs[0][a]);
    CHECK_FALSE(runs[0][b]);
    CHECK_FALSE(runs[1][a]);
    CHECK(runs[1][b]);
    for (const std::string d : {"`ifdef", "`else", "`endif"})
        for (size_t i = 0; i < t.size(); ++i)
            if (t[i].lex.is_directive && t[i].lex.text.rfind(d, 0) == 0) {
                CHECK(runs[0][i]);
                CHECK(runs[1][i]);
            }
    CHECK(runs[0][at(t, "module")]);
    CHECK(runs[1][at(t, "endmodule")]);
}

TEST_CASE("branch runs: an `ifdef without `else has an empty second branch", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);
    CHECK(runs[0][at(t, "a")]);
    CHECK_FALSE(runs[1][at(t, "a")]);
}

TEST_CASE("branch runs: sequential chains share their runs", "[formatter][branch-runs]") {
    std::string src = "module m;\n";
    for (int i = 0; i < 20; ++i)
        src += "`ifdef A" + std::to_string(i) + "\nassign a = 1;\n`else\nassign b = 2;\n`endif\n";
    src += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).size() == 2);
}

TEST_CASE("branch runs: every branch of a nested chain is in some run", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\n`ifdef B\nassign b = 1;\n`else\nassign c = 1;\n`endif\n"
                           "`else\nassign d = 1;\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 3);
    const size_t b = at(t, "b"), c = at(t, "c"), d = at(t, "d");
    bool saw_b = false, saw_c = false, saw_d = false;
    for (const auto& r : runs) {
        CHECK(int(r[b]) + int(r[c]) + int(r[d]) == 1);
        saw_b = saw_b || r[b];
        saw_c = saw_c || r[c];
        saw_d = saw_d || r[d];
    }
    CHECK((saw_b && saw_c && saw_d));
}

TEST_CASE("branch runs: improper nesting takes one run", "[formatter][branch-runs]") {
    CHECK(svfmt::branch_runs(collect("module m;\nassign a = 1;\n`endif\nendmodule\n")).empty());
    CHECK(svfmt::branch_runs(collect("module m;\n`ifdef A\nassign a = 1;\nendmodule\n")).empty());
}

TEST_CASE("branch runs: more than 16 runs takes one run", "[formatter][branch-runs]") {
    std::string src = "module m;\n";
    for (int i = 0; i < 5; ++i)
        src += "`ifdef A" + std::to_string(i) + "\nassign a" + std::to_string(i) + " = 1;\n`else\n";
    for (int i = 0; i < 5; ++i)
        src += "assign z" + std::to_string(i) + " = 1;\n`endif\n";
    src += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).empty());
}

TEST_CASE("branch runs: a format-off region inside a chain takes one run", "[formatter][branch-runs]") {
    CHECK(svfmt::branch_runs(collect("module m;\n`ifdef A\nassign a = 1;\n// verilog_format: off\n`else\n"
                                     "assign  a  = 2;\n// verilog_format: on\n`endif\nendmodule\n"))
              .empty());
}
