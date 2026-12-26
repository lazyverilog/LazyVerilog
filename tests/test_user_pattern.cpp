// The patterns a user writes in lazyverilog.toml: the format markers, the lint
// name patterns and AutoFF's register pattern (src/user_pattern.hpp).

#include "analyzer.hpp"
#include "features/autoff.hpp"
#include "features/folding_range.hpp"
#include "features/formatter.hpp"
#include "features/lint.hpp"
#include "small_stack.hpp"
#include "user_pattern.hpp"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace {

const std::string kUri = "file:///tmp/lazyverilog_user_pattern.sv";

std::shared_ptr<const DocumentState> parsed(Analyzer& analyzer, const std::string& text) {
    analyzer.open(kUri, text);
    auto state = analyzer.get_state(kUri);
    REQUIRE(state);
    REQUIRE(state->tree);
    return state;
}

std::vector<ParseDiagInfo> lint_signals(const std::string& text, const std::string& pattern) {
    Analyzer analyzer;
    const auto state = parsed(analyzer, text);
    LintConfig cfg;
    cfg.naming.enable = true;
    cfg.naming.signal_pattern = pattern;
    return run_lint(*state, cfg);
}

std::string flop_of(const std::string& source, const std::string& reg) {
    return "module top;\nlogic " + source + ", " + reg +
           ";\nalways_ff @(posedge clk or negedge rst_n) begin\n"
           "    if (!rst_n) begin\n    end else begin\n    end\nend\nendmodule\n";
}

/// On many `a` the engine gives up on it.
const std::string kExpensive = "(a*)*c";

bool is_marker(const std::string& pattern, const std::string& comment) {
    const auto compiled = UserPattern::compile(pattern, UserPattern::Case::Insensitive);
    REQUIRE(compiled);
    return compiled->search(comment) == UserPattern::Answer::Yes;
}

} // namespace

TEST_CASE("user pattern: a comment of any length is looked at", "[user-pattern][formatter]") {
    const std::string blanks(200000, ' ');
    const std::string text = "module m;\n//" + blanks + "x\n//" + blanks +
                             "verilog_format: off\nassign  a  = b;\n// verilog_format: on\n"
                             "assign  a  = b;\nendmodule\n";
    std::string out;
    on_small_stack([&] { out = format_source(text, FormatOptions{}); });
    CHECK(out.find("\nassign  a  = b;\n// verilog_format: on\n") != std::string::npos);
    CHECK(out.find("assign a = b;") != std::string::npos);

    Analyzer analyzer;
    analyzer.open(kUri, text);
    FoldingRangeRequestParams params;
    params.textDocument.uri.raw_uri_ = kUri;
    size_t folds = 0;
    on_small_stack([&] { folds = provide_folding_range(analyzer, params).size(); });
    CHECK(folds > 0);
}

TEST_CASE("user pattern: a name of any length is linted", "[user-pattern][lint]") {
    const std::string name = "s_" + std::string(100000, 'a');
    const std::string text = "module m;\nlogic " + name + ";\nlogic x" + name + ";\nendmodule\n";
    size_t found = 0;
    on_small_stack([&] { found = lint_signals(text, "^s_.*$").size(); });
    CHECK(found == 1);
}

TEST_CASE("user pattern: a name of any length is paired by AutoFF", "[user-pattern][autoff]") {
    const std::string name(100000, 'a');
    Analyzer analyzer;
    const auto state = parsed(analyzer, flop_of(name, "r_" + name));
    AutoffResult one, all;
    on_small_stack([&] {
        one = preview_autoff(*state, 1, "^r_.*$");
        all = preview_autoff_all(*state, "^r_.*$");
    });
    CHECK(one.pairs.size() == 1);
    CHECK(all.pairs.size() == 1);
}

TEST_CASE("user pattern: the default format markers", "[user-pattern][formatter]") {
    const FormatOptions opts;
    const auto off = [&](const std::string& c) {
        INFO(c);
        CHECK_FALSE(is_marker(opts.format_on_comment_pattern, c));
        return is_marker(opts.format_off_comment_pattern, c);
    };
    for (const char* comment :
         {"// verilog_format: off", "//verilog_format:off", "//\t verilog-format \t:\t off",
          "// VERILOG_Format: OFF", "// verilog_format: off, why", "// verilog_format: off\r",
          "// see // verilog_format: off", "/* // verilog_format: off */", "//\nverilog_format: off",
          "//\xc2\xa0 // verilog_format: off \xed\x95\x9c", "// verilog_format:\v\foff"})
        CHECK(off(comment));
    for (const char* comment :
         {"", "//", "// verilog format: off", "// verilog__format: off", "// verilog_format off",
          "// verilog_format: offs", "// verilog_format: off_", "// verilog_format: of",
          "/* verilog_format: off */", "/ verilog_format: off", "// x verilog_format: off",
          "//\xc2\xa0verilog_format: off"})
        CHECK_FALSE(off(comment));
    CHECK(is_marker(opts.format_on_comment_pattern, "// verilog_format: on"));
    CHECK_FALSE(is_marker(opts.format_on_comment_pattern, "// verilog_format: only"));
}

TEST_CASE("user pattern: ECMAScript syntax over the whole text", "[user-pattern]") {
    using enum UserPattern::Answer;
    const auto match = [](const std::string& pattern, const std::string& text) {
        const auto compiled = UserPattern::compile(pattern);
        REQUIRE(compiled);
        return compiled->match(text);
    };
    CHECK(match("^(?!q_)\\w+$", "a_q") == Yes);
    CHECK(match("^(?!q_)\\w+$", "q_a") == No);
    CHECK(match("(\\w+)_\\1", "ab_ab") == Yes);
    CHECK(match("(\\w+)_\\1", "ab_ac") == No);
    CHECK(match("[[:upper:]][[:upper:]\\d_]{2,}", "AB_1") == Yes);
    CHECK(match("m_.*", "M_a") == No);
    // `.`, `^` and `$` do not work per line.
    CHECK(match("a.b", "a\nb") == No);
    CHECK(UserPattern::compile("^b")->search("a\nb") == No);
    CHECK(UserPattern::compile("a$")->search("a\nb") == No);
}

TEST_CASE("user pattern: an invalid one", "[user-pattern]") {
    CHECK(UserPattern::compile("") == nullptr);
    CHECK(UserPattern::compile("(a") == nullptr);

    // The formatter looks for its text,
    FormatOptions opts;
    opts.format_off_comment_pattern = "fmt(off";
    CHECK(format_source("module m;\n// fmt(off\nassign  a  = b;\nendmodule\n", opts)
              .find("assign  a  = b;") != std::string::npos);
    // lint leaves the rule out,
    CHECK(lint_signals("module m;\nlogic a;\nendmodule\n", "(a").empty());
    // and AutoFF says so.
    Analyzer analyzer;
    const auto state = parsed(analyzer, flop_of("a", "r_a"));
    for (const auto& result : {autoff(*state, 1, "(a"), autoff_all(*state, "(a"),
                               preview_autoff(*state, 1, "(a"), preview_autoff_all(*state, "(a")}) {
        CHECK(result.has_error);
        CHECK(result.error == "AutoFF: invalid register_pattern '(a'");
    }
}

TEST_CASE("user pattern: one that takes too long", "[user-pattern]") {
    const std::string name(1000, 'a');
    const auto pattern = UserPattern::compile(kExpensive);
    REQUIRE(pattern);
    REQUIRE(pattern->search(name) == UserPattern::Answer::TooExpensive);
    REQUIRE(pattern->match(name) == UserPattern::Answer::TooExpensive);

    // The formatter looks for its text: this comment has none, the next one has.
    FormatOptions opts;
    opts.format_off_comment_pattern = kExpensive;
    const auto kept = [&](const std::string& comment) {
        return format_source("module m;\n// " + comment + "\nassign  a  = b;\nendmodule\n", opts)
                   .find("assign  a  = b;") != std::string::npos;
    };
    CHECK_FALSE(kept(name));
    CHECK(kept(name + " " + kExpensive));

    // lint says nothing of that name, and still finds the others,
    const auto found = lint_signals("module m;\nlogic " + name + ";\nlogic b;\nendmodule\n", kExpensive);
    REQUIRE(found.size() == 1);
    CHECK(found[0].message.find("'b'") != std::string::npos);

    // and AutoFF pairs nothing.
    Analyzer analyzer;
    const auto state = parsed(analyzer, flop_of(name, "r_a"));
    for (const auto& result :
         {autoff(*state, 1, kExpensive), autoff_all(*state, kExpensive),
          preview_autoff(*state, 1, kExpensive), preview_autoff_all(*state, kExpensive)}) {
        CHECK(result.has_error);
        CHECK(result.error == "AutoFF: register_pattern takes too long to match a name");
        CHECK(result.edits.empty());
        CHECK(result.pairs.empty());
    }
}

TEST_CASE("user pattern: src/ has no std::regex", "[user-pattern]") {
    // Its call depth grows with the text it is matched against.
    namespace fs = std::filesystem;
    size_t files = 0;
    for (const auto& entry : fs::recursive_directory_iterator(fs::path(LAZYVERILOG_SOURCE_DIR) / "src")) {
        if (entry.path().extension() != ".cpp" && entry.path().extension() != ".hpp")
            continue;
        ++files;
        std::ifstream in(entry.path());
        std::stringstream text;
        text << in.rdbuf();
        INFO(entry.path().string());
        CHECK(text.str().find("#include <regex>") == std::string::npos);
        if (entry.path().filename() != "user_pattern.cpp")
            CHECK(text.str().find("boost/regex") == std::string::npos);
    }
    CHECK(files > 50);
}
