// Runs per conditional-compilation branch selection
// (src/features/formatter_branches.hpp).

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>

#include "config.hpp"
#include "features/formatter.hpp"
#include "features/formatter_branches.hpp"
#include "features/formatter_lexer.hpp"
#include "scaling.hpp"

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

TEST_CASE("branch runs: a chain open at end of file is closed there", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);          // branch A, and the empty branch
    CHECK(runs[0][at(t, "assign")]);
    CHECK_FALSE(runs[1][at(t, "assign")]);
    CHECK(runs[1][at(t, "endmodule")] == false); // inside the open chain
}

TEST_CASE("branch runs: a stray `endif is a plain directive line", "[formatter][branch-runs]") {
    const auto t = collect("module m;\nassign a = 1;\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0][at(t, "`endif")]);
    CHECK(runs[0][at(t, "endmodule")]);
}

TEST_CASE("branch runs: a stray `else is a plain directive line", "[formatter][branch-runs]") {
    const auto t = collect("module m;\nassign a = 1;\n`else\nassign b = 1;\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0][at(t, "`else")]);
    CHECK(runs[0][at(t, "b")]);
}

TEST_CASE("branch runs: a second `else starts one more branch", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n`else\nassign b = 1;\n`else\nassign c = 1;\n"
                           "`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 3);
    for (const char* name : {"a", "b", "c"}) {
        int in = 0;
        for (const auto& r : runs)
            in += r[at(t, name)] ? 1 : 0;
        CHECK(in == 1);
    }
}

TEST_CASE("branch runs: any number of selections gets a run each", "[formatter][branch-runs]") {
    // Five chains nested in each other's `else: 2^5 index combinations, six
    // different selections (the innermost `ifdef, or the `else at one of the
    // five levels).  No cap: every selection is laid out.
    std::string src = "module m;\n";
    for (int i = 0; i < 5; ++i)
        src += "`ifdef A" + std::to_string(i) + "\nassign a" + std::to_string(i) + " = 1;\n`else\n";
    for (int i = 0; i < 5; ++i)
        src += "assign z" + std::to_string(i) + " = 1;\n`endif\n";
    src += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).size() == 6);

    // Eight levels deep, two branches each: 2^8 = 256 index combinations.
    std::string deep = "module m;\n";
    for (int i = 0; i < 8; ++i)
        deep += "`ifdef D" + std::to_string(i) + "\nassign d" + std::to_string(i) + " = 1;\n";
    for (int i = 0; i < 8; ++i)
        deep += "`else\nassign e" + std::to_string(i) + " = 1;\n`endif\n";
    deep += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(deep)).size() == 9);

    // Thirty levels: 2^30 index combinations would never finish; only the
    // 31 selections a run can reach are enumerated.
    std::string deeper = "module m;\n";
    for (int i = 0; i < 30; ++i)
        deeper += "`ifdef D" + std::to_string(i) + "\nassign d" + std::to_string(i) + " = 1;\n";
    for (int i = 0; i < 30; ++i)
        deeper += "`else\nassign e" + std::to_string(i) + " = 1;\n`endif\n";
    deeper += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(deeper)).size() == 31);
}

TEST_CASE("branch runs: a chain with fewer branches than its level does not repeat runs",
          "[formatter][branch-runs]") {
    // Level i + 1 holds a three-way chain (`ifdef/`elsif/`else) beside a
    // two-way one, so its index runs to 2, and the two-way chain takes its
    // `else for index 1 and 2 alike.  Stepping both would walk the nesting
    // under that `else twice per level: 3 * 2^22 steps for 67 runs.  Each
    // level gives three runs (one per three-way branch) and the innermost
    // `else one more.
    const int k = 22;
    std::string src = "module m;\n";
    for (int i = 0; i < k; ++i) {
        const std::string n = std::to_string(i);
        src += "`ifdef A" + n + "\n`ifdef X" + n + "\nassign a = 1;\n`elsif Y" + n +
               "\nassign b = 1;\n`else\nassign c = 1;\n`endif\n`else\n";
    }
    src += "assign z = 1;\n";
    for (int i = 0; i < k; ++i)
        src += "`endif\n";
    src += "endmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).size() == 3 * k + 1);
}

TEST_CASE("branch runs: a format-off region inside a branch keeps the chain's runs", "[formatter][branch-runs]") {
    // The region is one token of its branch, like any other.
    CHECK(svfmt::branch_runs(collect("module m;\n`ifdef A\n// verilog_format: off\nassign  a  = 1;\n"
                                     "// verilog_format: on\n`else\nassign a = 2;\n`endif\nendmodule\n"))
              .size() == 2);
}

TEST_CASE("branch runs: a format-off region that hides a chain's `else acts as that `else", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n// verilog_format: off\n"
                           "`else\nassign  a  = 2;\n// verilog_format: on\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);
    size_t region = 0;
    for (size_t i = 0; i < t.size(); ++i)
        if (svfmt::is_passthrough(t[i]))
            region = i;
    CHECK(runs[0][region]);              // a directive is in every run of its chain
    CHECK(runs[1][region]);
    CHECK(runs[0][at(t, "assign")]);
    CHECK_FALSE(runs[1][at(t, "assign")]);
}

TEST_CASE("branch runs: a format-off region holding a whole chain keeps the runs", "[formatter][branch-runs]") {
    // `ifdef B ... `endif inside the region opens and closes there.
    CHECK(svfmt::branch_runs(collect("module m;\n`ifdef A\n// verilog_format: off\n`ifdef B\nassign  b = 1;\n"
                                     "`endif\n// verilog_format: on\n`else\nassign a = 2;\n`endif\nendmodule\n"))
              .size() == 2);
}

TEST_CASE("branch runs: a resolved directive restores no state", "[formatter][branch-runs]") {
    // Run 0 of `always_ff @(posedge clk or` / `ifdef A posedge rst)` /
    // `else negedge rst_n)` / `endif begin`: the `else branch is gone, and
    // `begin` follows the `)` that closed the event list.
    FormatOptions opts;
    auto t = svfmt::TokenCollector("module m;\nalways_ff @(posedge clk or\n`ifdef A\nposedge rst)\n`else\n`endif\n"
                                   "begin\nq <= d;\nend\nendmodule\n",
                                   opts)
                 .collect();
    for (auto& tok : t)
        if (svfmt::is_conditional_preprocessor_directive(tok))
            tok.lex.branch_resolved = true;
    svfmt::run_format_passes(t, opts);
    const std::string out = svfmt::render_tokens(t);
    INFO("formatted:\n" << out);
    CHECK(out.find("`endif\n  begin\n    q <= d;\n  end\n") != std::string::npos);
}

namespace {

std::string format_twice(const std::string& src, const FormatOptions& opts = FormatOptions{}) {
    const std::string once = format_source(src, opts);
    INFO("formatted:\n" << once);
    CHECK(format_source(once, opts) == once);
    return once;
}

// One layout run over the whole stream, its conditional directives resolved
// (as inside a branch run): the layout without any branch selection.
std::string one_run(const std::string& src, const FormatOptions& opts = FormatOptions{}) {
    auto t = svfmt::TokenCollector(src, opts).collect();
    for (auto& tok : t)
        if (svfmt::is_conditional_preprocessor_directive(tok))
            tok.lex.branch_resolved = true;
    svfmt::run_format_passes(t, opts);
    return svfmt::render_tokens(t);
}

} // namespace

TEST_CASE("branch runs: open chains at end of file keep the indent before them", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\ninitial begin\n`ifdef A\nif (a) begin\nx=1;\n`ifdef B\n"
                                         "if (b) begin\ny=1;\nend\nendmodule\n");
    CHECK(out.find("\n  initial begin\n`ifdef A\n    if (a) begin\n") != std::string::npos);
    CHECK(out.find("\n      x = 1;\n") != std::string::npos);
}

TEST_CASE("branch runs: a stray `elsif is a plain directive line", "[formatter][branch-runs]") {
    const auto t = collect("module m;\nassign a = 1;\n`elsif B\nassign b = 1;\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0][at(t, "`elsif B")]);
    CHECK(runs[0][at(t, "b")]);
}

TEST_CASE("branch runs: a region hiding `endif then `ifdef closes one chain and opens another", "[formatter][branch-runs]") {
    const std::string src = "module m;\n`ifdef A\nassign a=1;\n// verilog_format: off\n`endif\n`ifdef B\n"
                            "// verilog_format: on\nassign b=1;\n`endif\nendmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).size() == 2);
    const std::string out = format_twice(src);
    CHECK(out.find("  assign a = 1;\n") != std::string::npos);
    CHECK(out.find("  assign b = 1;\n") != std::string::npos);
}

TEST_CASE("branch runs: a block header in each branch shares one body", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\n`ifdef A\nalways_ff @(posedge clk) begin\n`else\n"
                                         "always_ff @(negedge clk) begin\n`endif\nq <= d;\nend\nendmodule\n");
    CHECK(out == "module m;\n`ifdef A\n  always_ff @(posedge clk) begin\n`else\n"
                 "  always_ff @(negedge clk) begin\n`endif\n    q <= d;\n  end\nendmodule\n");
}

TEST_CASE("branch runs: a block comment in a later branch moves with its first line", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\n`ifdef A\nassign a = 1;\n`else\n      /* first\n"
                                         "         second */\nassign a = 2;\n`endif\nendmodule\n");
    CHECK(out.find("`else\n  /* first\n     second */\n  assign a = 2;\n") != std::string::npos);
}

TEST_CASE("branch runs: an include guard formats as one run did", "[formatter][branch-runs]") {
    const std::string src = "`ifndef X_SVH\n`define X_SVH\nmodule m;\nassign a = b;\nendmodule\n`endif\n";
    CHECK(format_twice(src) == one_run(src));
}

TEST_CASE("branch runs: git conflict markers format as branches", "[formatter][branch-runs]") {
    const std::string out =
        format_twice("module m;\n<<<<<<< HEAD\nassign a = 1;\n=======\nassign a = 2;\n>>>>>>> x\nendmodule\n");
    CHECK(out.find("\n  assign a = 1;\n") != std::string::npos);
    CHECK(out.find("\n  assign a = 2;\n") != std::string::npos);
}

TEST_CASE("branch runs: a format-off region inside a chain formats as a single resolved run does", "[formatter][branch-runs]") {
    const std::string src = "module m;\n`ifdef A\nassign a = 1;\n// verilog_format: off\n`else\n"
                            "assign  a  = 2;\n// verilog_format: on\n`endif\nendmodule\n";
    CHECK(format_twice(src) == one_run(src));
}

TEST_CASE("branch runs: every branch of an `elsif chain with a nested chain is laid out", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\ninitial begin\n`ifdef A\nx = 1;\n`elsif B\n`ifdef C\ny = 1;\n"
                                         "`endif\n`else\nz = 1;\n`endif\nend\nendmodule\n");
    CHECK(out.find("\n    x = 1;\n") != std::string::npos);
    CHECK(out.find("\n    y = 1;\n") != std::string::npos);
    CHECK(out.find("\n    z = 1;\n") != std::string::npos);
}

TEST_CASE("branch runs: a call list split by a chain is stable", "[formatter][branch-runs]") {
    // Run 0 owns `(`, `a` and `b`; run 1 owns `long_d`.  The mixed layout is
    // accepted; it must be stable and keep the tokens.
    FormatOptions opts;
    opts.function_call.layout = "hanging";
    opts.column_limit = 40;
    format_twice("module m;\ninitial f(a, b,\n`ifdef X\nc\n`else\nlong_argument_name_d_number_one\n`endif\n);\n"
                 "endmodule\n",
                 opts);
}

TEST_CASE("branch runs: a comment after `else stays on its line", "[formatter][branch-runs]") {
    // `else is in run 0 too, but it is followed by its comment only in run 1:
    // the gap after it is decided where the comment is.
    const std::string out = format_twice("module m;\n`ifdef A // 64bit\nassign a = 1;\n`else // 32bit\n"
                                         "assign a = 2;\n`endif // A\nendmodule\n");
    CHECK(out == "module m;\n`ifdef A // 64bit\n  assign a = 1;\n`else // 32bit\n  assign a = 2;\n`endif // A\n"
                 "endmodule\n");
}

TEST_CASE("branch runs: a continuation line moves with the line it continues", "[formatter][branch-runs]") {
    // Run 1 pairs `else of B with the empty branch of A, so there `y = a +`
    // is not under `if (x)` and stands two columns left of where run 0, which
    // owns it, puts it.  `c +` continues it (under `a`) and moves with it.
    const std::string out = format_twice("module m;\n  always_comb begin\n`ifdef A\n    if (x)\n`endif\n"
                                         "    y = a +\n`ifdef B\n     b +\n`else\n     c +\n`endif\n     d;\n"
                                         "  end\nendmodule\n");
    CHECK(out.find("      y = a +\n`ifdef B\n          b +\n`else\n          c +\n`endif\n          d;\n") !=
          std::string::npos);
}

TEST_CASE("branch runs: a call a chain splits breaks in every run", "[formatter][branch-runs]") {
    // The short branch fits on the line and the long one does not; each run
    // decides alone, so a directive among the arguments breaks the call, as
    // one among a function's formals does.
    FormatOptions opts;
    opts.column_limit = 60;
    const std::string out = format_twice("module m;\n  assign y = fn(aa, bb,\n`ifdef Z\n     d, e,\n`else\n"
                                         "     dddddddddddddddddddddddddddddddddd, eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee,\n"
                                         "`endif\n     ff);\nendmodule\n",
                                         opts);
    CHECK(out == "module m;\n  assign y = fn(\n               aa,\n               bb,\n`ifdef Z\n               d,\n"
                 "               e,\n`else\n               dddddddddddddddddddddddddddddddddd,\n"
                 "               eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee,\n`endif\n               ff\n"
                 "             );\nendmodule\n");
}

TEST_CASE("branch runs: a statement after a chain keeps its own indent", "[formatter][branch-runs]") {
    // `y = 1;` is under `if (x)` in run 0 only; `q = 1;` starts a statement of
    // its own and does not move with it.
    const std::string out = format_twice("module m;\n  always_comb begin\n`ifdef A\n    if (x)\n`endif\n"
                                         "    y = 1;\n`ifdef B\n    p = 1;\n`else\n    q = 1;\n`endif\n  end\nendmodule\n");
    CHECK(out.find("`ifdef B\n    p = 1;\n`else\n    q = 1;\n`endif\n") != std::string::npos);
}

TEST_CASE("branch runs: stepping only what a run reaches finds every selection", "[formatter][branch-runs]") {
    // Random nestings: `ifdef/`ifndef, `elsif, chains with and without
    // `else, siblings at one level with different branch counts.  The runs
    // found must be exactly those every index combination gives.
    std::mt19937 rng(12345);
    std::function<std::string(int)> body = [&](int depth) {
        std::string s;
        const int items = 1 + static_cast<int>(rng() % 3);
        for (int i = 0; i < items; ++i) {
            if (depth < 4 && rng() % 2 == 0) {
                s += (rng() % 2 ? "`ifdef A" : "`ifndef A") + std::to_string(rng() % 100) + "\n" + body(depth + 1);
                const int elsifs = static_cast<int>(rng() % 3);
                for (int e = 0; e < elsifs; ++e)
                    s += "`elsif B" + std::to_string(rng() % 100) + "\n" + body(depth + 1);
                if (rng() % 2)
                    s += "`else\n" + body(depth + 1);
                s += "`endif\n";
            } else {
                s += "assign x" + std::to_string(rng() % 1000) + " = 1;\n";
            }
        }
        return s;
    };
    for (int round = 0; round < 300; ++round) {
        const std::string src = "module m;\n" + body(0) + "endmodule\n";
        auto t = collect(src);
        auto fast = svfmt::branch_runs(t);
        auto all = svfmt::branch_runs(t, true);
        std::sort(fast.begin(), fast.end());
        std::sort(all.begin(), all.end());
        CAPTURE(src);
        CHECK(fast == all);
    }
}

TEST_CASE("branch runs: a format-off region leaves the rest of the file to its runs", "[formatter][branch-runs]") {
    // The region in `ifdef X stays as written; the event list below is laid
    // out per branch: both edges after the `(`, `begin` under `always_ff`.
    const std::string out = format_twice("module m;\n`ifdef X\n// verilog_format: off\nassign   a=1;\n"
                                         "// verilog_format: on\n`endif\nalways_ff @(posedge clk or\n"
                                         "`ifdef ASYNC_HIGH\nposedge rst)\n`else\nnegedge rst_n)\n`endif\n"
                                         "begin\nq <= d;\nend\nendmodule\n");
    INFO(out);
    CHECK(out.find("\nassign   a=1;\n") != std::string::npos);
    CHECK(out.find("\n              posedge rst)\n") != std::string::npos);
    CHECK(out.find("\n              negedge rst_n)\n") != std::string::npos);
    CHECK(out.find("\n  begin\n    q <= d;\n  end\n") != std::string::npos);
}

TEST_CASE("branch runs: the formatted part of a branch with a format-off region is laid out", "[formatter][branch-runs]") {
    // Only the region stays as written; the rest of its branch, and the
    // other branch, are formatted.
    const std::string out = format_twice("module m;\ninitial begin\n`ifdef H\n// verilog_format: off\n"
                                         "x  =1;\n// verilog_format: on\nif (a)\nb=2;\n`else\nif (c)\nd=3;\n"
                                         "`endif\nend\nendmodule\n");
    INFO(out);
    CHECK(out.find("\nx  =1;\n") != std::string::npos);
    CHECK(out.find("\n    if (a)\n      b = 2;\n") != std::string::npos);
    CHECK(out.find("\n    if (c)\n      d = 3;\n") != std::string::npos);
}

TEST_CASE("branch runs: a hidden `else in a nested chain leaves the outer indent alone", "[formatter][branch-runs]") {
    // The region hides the inner `else, so the runs would pair two `begin`s
    // with one `end` and carry the extra level to the end of the file.
    const std::string src = "module m;\ninitial begin\n`ifdef A\n`ifdef B\nif (a) begin\n// verilog_format: off\n"
                            "`else\n// verilog_format: on\nif (b) begin\n`endif\nx=1;\nend\n`else\nif (c) begin\n"
                            "w=1;\nend\n`endif\ny=2;\nend\nendmodule\n";
    const std::string out = format_twice(src);
    INFO(out);
    CHECK(out.find("\n    y = 2;\n  end\nendmodule\n") != std::string::npos);
}

TEST_CASE("branch runs: an `ifdef left open at the end keeps the indent before it", "[formatter][branch-runs]") {
    const std::string src = "module m;\ninitial begin\n`ifdef X\nif (a)\n`else\nif (b)\n`endif\nq = 1;\nr = 2;\nend\n"
                            "`ifdef Y\nendmodule\n";
    const std::string out = format_twice(src);
    CHECK(out.find("`ifdef X\n    if (a)\n`else\n    if (b)\n`endif\n      q = 1;\n    r = 2;\n") != std::string::npos);
}

TEST_CASE("branch runs: a stray `endif leaves the rest of the file alone", "[formatter][branch-runs]") {
    const std::string with = format_twice("module m;\n`endif\ninitial begin\nx = 1;\nend\nendmodule\n");
    const std::string without = format_twice("module m;\ninitial begin\nx = 1;\nend\nendmodule\n");
    CHECK(with == "module m;\n`endif\n" + without.substr(std::string("module m;\n").size()));
}

TEST_CASE("branch runs: a second `else formats every branch", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\n`ifdef A\nassign a=1;\n`else\nassign b=1;\n`else\nassign c=1;\n"
                                         "`endif\nendmodule\n");
    CHECK(out.find("  assign a = 1;\n") != std::string::npos);
    CHECK(out.find("  assign b = 1;\n") != std::string::npos);
    CHECK(out.find("  assign c = 1;\n") != std::string::npos);
}

TEST_CASE("branch runs: a do-while around configured block macros formats as without a chain", "[formatter][branch-runs]") {
    // A guard: SyntaxPass runs again on the merged stream, which holds the
    // branch runs' MacroPass output.  It already passed when that re-run read
    // the output (the stale DoWhileWhile reached no pass that reads it);
    // "annotator: facts never read what a later pass wrote" checks the facts.
    FormatOptions opts;
    opts.macros.block_begin_like = {"MY_BEGIN"};
    opts.macros.block_end_like = {"MY_END"};
    opts.macros.statement_like = {"MY_STMT"};
    const std::string body = "module m;\ninitial begin\ndo `MY_BEGIN\nx = 1;\ny = 2;\n`MY_END while (c);\n"
                             "do `MY_STMT(x) while (c);\ndo x++; while (c);\nend\nendmodule\n";
    const std::string without = format_twice(body, opts);
    const std::string with = format_twice("`ifdef X\n`endif\n" + body, opts);
    CHECK(with == "`ifdef X\n`endif\n" + without);
}

TEST_CASE("branch runs: merged facts are the owning run's facts", "[formatter][branch-runs]") {
    // AlignPass and BlankLinePass read the merged stream, which holds every
    // branch at once.  A token's non-index facts there are its owning run's
    // (the run its layout came from), not facts recomputed over all branches.
    const std::vector<std::string> inputs = {
        // An `ifdef splitting an if/else.
        // Run 0 owns `y = 2;`, a statement of its own there; with all
        // branches seen it is the else's body.
        "module m;\nalways_comb begin\n`ifdef A\nx = 1;\n`else\nif (a)\nx = 2;\nelse\n`endif\ny = 2;\nz = 3;\n"
        "end\nendmodule\n",
        // One splitting an event list.
        "module m;\nalways @(posedge clk\n`ifdef ASYNC\nor negedge rst_n\n`endif\n) begin\nq <= d;\nend\n"
        "endmodule\n",
        // A case item in one branch only.
        // Run 0 owns `x = 2;`, which has no label there.
        "module m;\nalways_comb begin\ncase (s)\n`ifdef B\n0: x = 1;\n`else\n1:\n`endif\nx = 2;\n"
        "default: x = 3;\nendcase\nend\nendmodule\n",
        // A port list with a directive.
        "module m (\ninput a,\n`ifdef X\ninput b,\n`else\ninput logic [1:0] b,\n`endif\noutput c\n);\n"
        "assign c = a;\nendmodule\n",
        // A `{` in each branch, one `}` after the chain: with all branches
        // seen, the brace depth stays one too deep for the rest of the file.
        "module m;\n`ifdef DSIM\nint q[] = {\n`else\nconst int q[] = {\n`endif\n1, 2};\n"
        "assign x = {a, b};\nendmodule\n",
    };
    for (const std::string& src : inputs) {
        INFO(src);
        FormatOptions opts;
        svfmt::TokenStream tokens = collect(src);
        const std::vector<std::vector<bool>> runs = svfmt::branch_runs(tokens);
        REQUIRE_FALSE(runs.empty());
        const std::vector<size_t> owner = svfmt::branch_run_owners(tokens, runs);
        std::vector<svfmt::TokenStream> laid_out;
        svfmt::format_tokens(tokens, opts, &laid_out);
        REQUIRE(laid_out.size() == runs.size());
        size_t item_first = svfmt::npos;
        for (size_t i = 0; i < tokens.size(); ++i) {
            const size_t r = owner[i];
            REQUIRE(r < runs.size());
            const size_t k = static_cast<size_t>(std::count(runs[r].begin(), runs[r].begin() + i, true));
            const svfmt::Tok& m = tokens[i];
            const svfmt::Tok& o = laid_out[r][k];
            INFO("token " << i << " `" << m.lex.text << "` run " << r);
            REQUIRE(o.lex.text == m.lex.text);
            const auto& ms = m.immutable.syntax;
            const auto& os = o.immutable.syntax;
            CHECK(ms.role == os.role);
            CHECK(ms.bracket == os.bracket);
            CHECK(ms.starts_item == os.starts_item);
            CHECK(ms.item_kind == os.item_kind);
            CHECK(ms.item_level == os.item_level);
            CHECK(ms.block_level == os.block_level);
            CHECK(ms.in_outer_unit == os.in_outer_unit);
            CHECK(ms.in_clocking_block == os.in_clocking_block);
            CHECK(ms.in_property_expr == os.in_property_expr);
            CHECK(ms.in_production == os.in_production);
            CHECK(ms.in_expression_bracket == os.in_expression_bracket);
            CHECK(ms.in_covergroup == os.in_covergroup);
            CHECK(ms.in_modport == os.in_modport);
            CHECK(ms.paren_depth == os.paren_depth);
            CHECK(ms.bracket_depth == os.bracket_depth);
            CHECK(ms.brace_depth == os.brace_depth);
            // item_first follows from the copied starts; no merged consumer
            // reads item_parent.
            if (ms.starts_item)
                item_first = i;
            CHECK(ms.item_first == item_first);
            CHECK(ms.item_parent == svfmt::npos);
        }
    }
}

namespace {

// `depth` chains, each inside the one before.
std::string nested_chains(int depth) {
    std::string text;
    for (int i = 0; i < depth; ++i)
        text += "`ifdef A" + std::to_string(i) + "\n";
    for (int i = 0; i < depth; ++i)
        text += "`endif\n";
    return text;
}

} // namespace

TEST_CASE("branch runs: a token costs the same however deep its chain is", "[formatter][branch-runs][scaling]") {
    // As many tokens and as many runs, in one chain with many branches.
    constexpr int kChains = 1000;
    std::string wide = "`ifdef A\n";
    for (int i = 1; i < kChains; ++i)
        wide += ";\n`elsif A" + std::to_string(i) + "\n";
    wide += "`endif\n";
    const svfmt::TokenStream one = collect(wide), deep = collect(nested_chains(kChains));
    REQUIRE(one.size() == deep.size());
    REQUIRE(svfmt::branch_runs(one).size() == svfmt::branch_runs(deep).size());
    const auto runs_of = [](const svfmt::TokenStream& tokens) {
        return [&] { return scaling::cost([&] { svfmt::branch_runs(tokens); }); };
    };
    scaling::check("branch runs of nested chains", 2.5, 1, runs_of(one), runs_of(deep));
}

TEST_CASE("branch runs: only a run that owns a token is laid out", "[formatter][branch-runs]") {
    // Run 0 has every token; each other one leaves out an inner chain.
    svfmt::TokenStream tokens = collect(nested_chains(5));
    std::vector<svfmt::TokenStream> laid_out;
    svfmt::format_tokens(tokens, FormatOptions{}, &laid_out);
    REQUIRE(laid_out.size() == 5);
    for (size_t r = 0; r < laid_out.size(); ++r)
        CHECK(laid_out[r].empty() == (r > 0));

    // The log says how many it leaves out.
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_runs_left_out";
    std::filesystem::remove_all(dir);
    FormatOptions opts;
    opts.log_path = dir.string();
    format_source(nested_chains(5), opts);
    std::ifstream log(dir / "02_runs_left_out.log");
    std::string line;
    std::getline(log, line);
    CHECK(line.starts_with("4 of 5 runs are not laid out"));
    CHECK(std::filesystem::exists(dir / "02_run0_tokens.log"));
    CHECK_FALSE(std::filesystem::exists(dir / "02_run1_tokens.log"));
    log.close();
    std::filesystem::remove_all(dir);
}

TEST_CASE("branch runs: nested chains cost what chains side by side do", "[formatter][branch-runs][scaling]") {
    // The runs of nested chains without `else, all but the first, own nothing.
    constexpr int kChains = 100;
    std::string beside;
    for (int i = 0; i < kChains; ++i)
        beside += "`ifdef A" + std::to_string(i) + "\n`endif\n";
    std::string module = "module m;\n";
    for (int i = 0; i < 500; ++i)
        module += "assign y" + std::to_string(i) + " = a & b;\n";
    module += "endmodule\n";
    const svfmt::TokenStream flat = collect(beside + module), deep = collect(nested_chains(kChains) + module);
    REQUIRE(flat.size() == deep.size());
    const auto formatting = [](const svfmt::TokenStream& input) {
        return [&] {
            svfmt::TokenStream tokens = input;
            return scaling::cost([&] { svfmt::format_tokens(tokens, FormatOptions{}); });
        };
    };
    scaling::check("formatting nested chains", 4.0, 1, formatting(flat), formatting(deep));
}
