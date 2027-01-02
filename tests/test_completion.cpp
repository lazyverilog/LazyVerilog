#include "analyzer.hpp"
#include "features/completion.hpp"
#include "project_root.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <slang/parsing/KnownSystemName.h>
#include <slang/parsing/LexerFacts.h>
#include <thread>
#include <vector>

// ── Helpers ───────────────────────────────────────────────────────────────────

static bool has_label(const CompletionList& list, const std::string& lbl) {
    return std::any_of(list.items.begin(), list.items.end(),
                       [&](const lsCompletionItem& it) { return it.label == lbl; });
}

static const lsCompletionItem* find_item(const CompletionList& list, const std::string& lbl) {
    for (const auto& it : list.items)
        if (it.label == lbl) return &it;
    return nullptr;
}

static int index_of_label(const CompletionList& list, const std::string& lbl) {
    for (int i = 0; i < (int)list.items.size(); ++i)
        if (list.items[i].label == lbl) return i;
    return -1;
}

static int count_label(const CompletionList& list, const std::string& lbl) {
    return (int)std::count_if(list.items.begin(), list.items.end(),
                              [&](const lsCompletionItem& it) { return it.label == lbl; });
}

// Return 0-based (line, col) of the first occurrence of needle in text.
static std::pair<int, int> pos_of(const std::string& text, std::string_view needle) {
    const auto off = text.find(needle);
    if (off == std::string::npos) return {0, 0};
    int line = 0, col = 0;
    for (size_t i = 0; i < off; ++i) {
        if (text[i] == '\n') { ++line; col = 0; }
        else ++col;
    }
    return {line, col};
}

static std::pair<int, int> pos_after(const std::string& text, std::string_view needle) {
    auto [line, col] = pos_of(text, needle);
    for (const char ch : needle) {
        if (ch == '\n') {
            ++line;
            col = 0;
        } else {
            ++col;
        }
    }
    return {line, col};
}

static CompletionList complete_at(Analyzer& analyzer,
                                   const std::string& uri, int line, int col,
                                   const DesignConfig& design = {}) {
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);
    auto state = analyzer.get_state(uri);
    REQUIRE(state != nullptr);
    return complete(params, state, analyzer, design);
}

struct SyntheticUvmFixture {
    std::filesystem::path root;
    std::filesystem::path package_file;
    std::filesystem::path macro_header;
    std::vector<std::string> files;
    std::vector<std::string> include_dirs;
};

static void write_text_file(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path);
    REQUIRE(out.good());
    out << text;
    REQUIRE(out.good());
}

static std::filesystem::path write_temp_sv_file(const std::string& name, const std::string& text) {
    auto path = std::filesystem::temp_directory_path() / name;
    write_text_file(path, text);
    return path;
}

static SyntheticUvmFixture make_synthetic_uvm_fixture(std::string_view name) {
    SyntheticUvmFixture setup;
    setup.root = std::filesystem::temp_directory_path() /
                 ("lazyverilog_completion_" + std::string(name));
    std::filesystem::create_directories(setup.root);

    setup.package_file = setup.root / "uvm_pkg.sv";
    setup.macro_header = setup.root / "uvm_macros.svh";

    // These tests intentionally use a tiny synthetic package instead of any
    // repository fixture or downloaded UVM tree.  It contains only the
    // declarations needed to exercise the same completion paths a real UVM
    // installation uses:
    //
    //   - project-indexed package members for `uvm_pkg::...`;
    //   - a parameterized class for `uvm_config_db#(...)::...`; and
    //   - an include-resolved macro header for backtick macro completion.
    //
    // Keeping the fixture local to /tmp makes the tests hermetic while still
    // proving that there is no special hard-coded UVM completion provider.
    write_text_file(setup.package_file,
                    "package uvm_pkg;\n"
                    "  class uvm_object;\n"
                    "  endclass\n"
                    "  class uvm_component extends uvm_object;\n"
                    "  endclass\n"
                    "  class uvm_sequence_item extends uvm_object;\n"
                    "  endclass\n"
                    "  class uvm_env extends uvm_component;\n"
                    "  endclass\n"
                    "  class uvm_phase;\n"
                    "  endclass\n"
                    "  class uvm_config_db #(type T = int);\n"
                    "    static function bit get();\n"
                    "      return 1'b0;\n"
                    "    endfunction\n"
                    "    static function void set();\n"
                    "    endfunction\n"
                    "    static function bit exists();\n"
                    "      return 1'b0;\n"
                    "    endfunction\n"
                    "    static task wait_modified();\n"
                    "    endtask\n"
                    "  endclass\n"
                    "endpackage\n");

    write_text_file(setup.macro_header,
                    "`define uvm_object_utils(T)\n"
                    "`define uvm_component_utils(T)\n"
                    "`define uvm_info(ID, MSG, VERBOSITY)\n"
                    "`define uvm_warning(ID, MSG)\n"
                    "`define uvm_error(ID, MSG)\n"
                    "`define uvm_fatal(ID, MSG)\n");

    setup.files.push_back(std::filesystem::absolute(setup.package_file)
                              .lexically_normal()
                              .string());
    setup.include_dirs.push_back(std::filesystem::absolute(setup.root)
                                     .lexically_normal()
                                     .string());
    return setup;
}

static void configure_synthetic_uvm_index(Analyzer& analyzer, const SyntheticUvmFixture& setup) {
    analyzer.set_include_dirs(setup.include_dirs);
    analyzer.set_extra_files(setup.files);
    analyzer.wait_for_background_index_idle();
}

// ── Tests ─────────────────────────────────────────────────────────────────────

TEST_CASE("completion: keywords present in module-item context", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_kw.sv";
    analyzer.open(uri, "module top;\nendmodule\n");

    auto result = complete_at(analyzer, uri, 1, 0);
    CHECK(has_label(result, "always_ff"));
    CHECK(has_label(result, "assign"));
    CHECK_FALSE(has_label(result, "break"));
}

TEST_CASE("completion: keywords present in general identifier context", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_kw_general.sv";
    analyzer.open(uri, "");

    auto result = complete_at(analyzer, uri, 0, 0);
    CHECK(has_label(result, "module"));
    CHECK(has_label(result, "interface"));
    CHECK(has_label(result, "function"));
    CHECK(has_label(result, "task"));
    CHECK_FALSE(has_label(result, "assign"));
    CHECK_FALSE(has_label(result, "always_comb"));
}

TEST_CASE("completion: keywords are context-aware", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_kw_context.sv";
    const std::string text =
        "module top;\n"
        "    always_comb begin\n"
        "        \n"
        "    end\n"
        "    class packet;\n"
        "        \n"
        "    endclass\n"
        "    covergroup cg;\n"
        "        \n"
        "    endgroup\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto procedural = complete_at(analyzer, uri, 2, 8);
    CHECK(has_label(procedural, "if"));
    CHECK(has_label(procedural, "case"));
    CHECK_FALSE(has_label(procedural, "endmodule"));

    auto cls = complete_at(analyzer, uri, 5, 8);
    CHECK(has_label(cls, "function"));
    CHECK(has_label(cls, "constraint"));
    CHECK_FALSE(has_label(cls, "assign"));
    // Snippets share labels with keywords in the UI.  Class scope must not get
    // module/procedural structural snippets such as always_comb.
    CHECK_FALSE(has_label(cls, "always_comb"));
    CHECK_FALSE(has_label(cls, "always_ff"));
    CHECK_FALSE(has_label(cls, "module"));

    auto covergroup = complete_at(analyzer, uri, 8, 8);
    CHECK(has_label(covergroup, "coverpoint"));
    CHECK(has_label(covergroup, "bins"));
    CHECK_FALSE(has_label(covergroup, "assign"));
    CHECK_FALSE(has_label(covergroup, "always_comb"));
}

TEST_CASE("completion: every reserved word is offered where it can stand", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_reserved.sv";
    const auto words_at = [&](const std::string& before, const std::string& after) {
        analyzer.open(uri, before + after);
        const auto line = std::ranges::count(before, '\n');
        const auto start = before.rfind('\n') + 1;
        return complete_at(analyzer, uri, int(line), int(before.size() - start));
    };
    using slang::parsing::KeywordVersion;
    const auto* table = slang::parsing::LexerFacts::getKeywordTable(KeywordVersion::v1800_2023);
    REQUIRE(table);
    std::set<std::string> missing;
    for (const auto& [word, kind] : *table)
        missing.emplace(word);
    // With a letter typed, for a module has more of them than one list holds.
    for (char letter = 'a'; letter <= 'z'; ++letter)
        for (const auto& [before, after] : std::vector<std::pair<std::string, std::string>>{
                 {"", "\n"},
                 {"module m;\n    ", "\nendmodule\n"},
                 {"module m;\n  initial begin\n    ", "\n  end\nendmodule\n"},
                 {"class c;\n    ", "\nendclass\n"},
                 {"module m;\n  covergroup g;\n    ", "\n  endgroup\nendmodule\n"}})
            for (const auto& item : words_at(before + letter, after).items)
                missing.erase(item.label);
    CHECK(missing == std::set<std::string>{});

    const auto offered = [&](const std::string& before, const std::string& after,
                             const std::string& word) {
        INFO(before + "|" + after);
        CHECK(has_label(words_at(before, after), word));
    };
    offered("class c;\n  c next;\n  function void f();\n    next = n", ";\n  endfunction\nendclass\n", "new");
    offered("class c;\n  c next = n", ";\nendclass\n", "new");
    offered("class c;\n  function void f();\n    if (this == nu", ") return;\n  endfunction\nendclass\n", "null");
    offered("class c;\n  function void f();\n    th", "\n  endfunction\nendclass\n", "this");
    offered("module m (\n  in", "\n);\nendmodule\n", "input");
    offered("module m;\n  logic a, c;\n  always_ff @(pos", "a) c <= a;\nendmodule\n", "posedge");
    offered("module m;\n  logic a, c;\n  assign c = a ins", " {1, 0};\nendmodule\n", "inside");
    offered("module m;\n  initial begin\n    in", "\n  end\nendmodule\n", "int");
    // The word that begins a unit, a block or a statement stands outside of it.
    offered("package", " p;\nendpackage\n", "package");
    offered("module m;\n  initial wait", " (1);\nendmodule\n", "wait");
    offered("module m;\n  initial fore", "ver #1;\nendmodule\n", "forever");
    offered("module m;\n  assert fin", "al (1);\nendmodule\n", "final");
    offered("module m;\n  assert prop", "erty (1);\nendmodule\n", "property");
    offered("class c;\n  extern function new();\nendclass\nfunction c::new();\nendfunction : n",
            "\n", "new");
    // What a macro writes stands where it is called, not at its `define.
    offered("module m;\n`define CHECK assert\n  alw", "\n  initial `CHECK(1);\nendmodule\n", "always_comb");
    // In a branch that is switched off.
    offered("`ifdef OFF\nmodule m;\n  alw", "\nendmodule\n`endif\n", "always_comb");
    offered("`ifdef OFF\nmodule m;\n  initial begin\n    fore", "\n  end\nendmodule\n`endif\n",
            "foreach");
    CHECK_FALSE(has_label(words_at("`ifdef OFF\nmodule m;\n  initial begin\n    al",
                                   "\n  end\nendmodule\n`endif\n"),
                          "always_comb"));
    offered("interface my_if; endinterface\nclass c;\n  task t();\n    virtual my", " v;\n  endtask\nendclass\n", "my_if");
    offered("interface my_if; endinterface\nclass c;\n  function new(virtual my", " v);\n  endfunction\nendclass\n", "my_if");
    // `new` is a word of its own here, and a member after `super.` only.
    CHECK_FALSE(has_label(words_at("class c;\n  c next;\n  function void f();\n    next.n",
                                   ";\n  endfunction\nendclass\n"),
                          "new"));
}

TEST_CASE("completion: an end label is the name of what ends there", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_end_label.sv";
    const auto offers = [&](const std::string& before, const std::string& after) {
        CAPTURE(before);
        std::set<std::string> labels;
        analyzer.open(uri, before + after);
        const auto [line, col] = pos_after(before + after, before);
        for (const auto& item : complete_at(analyzer, uri, line, col).items)
            labels.insert(item.label);
        return labels;
    };
    using Labels = std::set<std::string>;
    const std::string cls = "class c;\n  extern function void configure(int size);\n"
                            "  extern function new();\nendclass\n";
    for (const std::string typed : {"", "c"}) {
        // Of a body outside of its class, whose name is not declared around it.
        CHECK(offers(cls + "function void c::configure(int size);\n  int count;\nendfunction: " +
                         typed,
                     "\n") == Labels{"configure"});
        CHECK(offers("package cp;\n  class cc;\n    task ct();\n    endtask : " + typed,
                     "\n  endclass\nendpackage\n") == Labels{"ct"});
        CHECK(offers("package cp;\n  class cc;\n  endclass : " + typed, "\nendpackage\n") ==
              Labels{"cc"});
        CHECK(offers("package cp;\n  class cc;\n  endclass\nendpackage:" + typed, "\n") ==
              Labels{"cp"});
        CHECK(offers("module cm;\n  if (1) begin : cb\n    wire w;\n  end : " + typed,
                     "\nendmodule\n") == Labels{"cb"});
        CHECK(offers("module cm;\n  initial begin : cb\n    fork : cf\n    join_any : " + typed,
                     "\n  end\nendmodule\n") == Labels{"cf"});
        CHECK(offers("`ifdef OFF\nmodule cm;\nendmodule : " + typed, "\n`endif\n") ==
              Labels{"cm"});
    }
    CHECK(offers(cls + "function c::new();\nendfunction : ", "\n") == Labels{"new"});
    // The item of a case, and a block that has no name.
    CHECK(offers("module m;\n  int end_c, count;\n  always_comb case (1)\n    end_c : c",
                 " = 1;\n  endcase\nendmodule\n")
              .contains("count"));
    CHECK(offers("module m;\n  int count;\n  initial begin\n  end : c", "\nendmodule\n")
              .contains("count"));
}

TEST_CASE("completion: new is the name of a body outside of its class", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_new_body.sv";
    const auto offers_new = [&](const std::string& before, const std::string& after) {
        CAPTURE(before);
        const auto text = "class c;\n  int n;\n  extern function new(int n);\nendclass\n" + before +
                          after;
        analyzer.open(uri, text);
        const auto [line, col] = pos_after(text, before);
        const auto list = complete_at(analyzer, uri, line, col);
        CHECK(has_label(list, "n") == !before.ends_with("new")); // the members are there
        return has_label(list, "new");
    };
    for (const std::string typed : {"", "n", "new"}) {
        CHECK(offers_new("function c::" + typed, "(int n);\nendfunction\n"));
        CHECK(offers_new("function c::" + typed, "\n"));
        CHECK_FALSE(offers_new("module m;\n  c h = c::" + typed, ";\nendmodule\n"));
        CHECK_FALSE(offers_new("function void c::f();\n  c h = c::" + typed, ";\nendfunction\n"));
    }
}

TEST_CASE("completion: the keywords are those of the place while the parse is running",
          "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_reserved_typed.sv";
    const auto type = [&](std::string text, const std::string& after, const std::string& word) {
        analyzer.open(uri, text);
        text.insert(text.find(after) + after.size(), word);
        analyzer.set_parse_paused(true);
        analyzer.enqueue_parse(uri, text);
        REQUIRE(analyzer.get_state(uri)->tree == nullptr);
        auto [line, col] = pos_after(text, after + word);
        auto result = complete_at(analyzer, uri, line, col);
        analyzer.set_parse_paused(false);
        return result;
    };
    const std::string module = "module m;\n  initial begin\n    \n  end\n\n  \nendmodule\n";
    const auto statement = type(module, "begin\n    ", "a");
    CHECK(has_label(statement, "assert"));
    CHECK_FALSE(has_label(statement, "always_comb"));
    CHECK(has_label(type(module, "end\n\n  ", "a"), "always_comb"));
}

TEST_CASE("completion: module defined in same file appears as identifier", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_ident.sv";
    // The module m_alu is defined; cursor placed at identifier position in top
    const std::string text =
        "module m_alu(input logic i_a, output logic o_r);\nendmodule\n"
        "module top;\n"
        "    m\n"   // typing 'm' at col 4
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_of(text, "\n    m\n");
    // Advance to the 'm' character
    auto result = complete_at(analyzer, uri, line + 1, 5);
    CHECK(has_label(result, "m_alu"));
}

TEST_CASE("completion: module-local variables appear as identifiers", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_local_vars.sv";
    const std::string text =
        "module top;\n"
        "    logic [7:0] data23;\n"
        "    logic [7:0] data32;\n"
        "    assign data32 = \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 20);

    CHECK(has_label(result, "data23"));
    CHECK(has_label(result, "data32"));
}

TEST_CASE("completion: identifier visibility respects lexical scope", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_scope_visibility.sv";
    const std::string text =
        "module other;\n"
        "    logic hidden_other;\n"
        "endmodule\n"
        "module top;\n"
        "    logic visible_top;\n"
        "    always_comb begin\n"
        "        logic visible_block;\n"
        "        \n"
        "    end\n"
        "    \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto in_block = complete_at(analyzer, uri, 7, 8);
    CHECK(has_label(in_block, "visible_top"));
    CHECK(has_label(in_block, "visible_block"));
    CHECK_FALSE(has_label(in_block, "hidden_other"));

    auto after_block = complete_at(analyzer, uri, 9, 4);
    CHECK(has_label(after_block, "visible_top"));
    CHECK_FALSE(has_label(after_block, "visible_block"));
    CHECK_FALSE(has_label(after_block, "hidden_other"));
}

TEST_CASE("completion: enum assignment prioritizes matching enum literals", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_enum_rhs.sv";
    const std::string text =
        "typedef enum logic [1:0] {\n"
        "    IDLE,\n"
        "    TRAIN,\n"
        "    DONE\n"
        "} state_t;\n"
        "module top;\n"
        "    state_t state;\n"
        "    logic unrelated;\n"
        "    always_comb begin\n"
        "        state = \n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 9, 16);

    REQUIRE(has_label(result, "IDLE"));
    REQUIRE(has_label(result, "TRAIN"));
    REQUIRE(has_label(result, "DONE"));
    REQUIRE(has_label(result, "unrelated"));

    CHECK(index_of_label(result, "IDLE") < index_of_label(result, "unrelated"));
    CHECK(index_of_label(result, "TRAIN") < index_of_label(result, "unrelated"));
    CHECK(index_of_label(result, "DONE") < index_of_label(result, "unrelated"));
}

TEST_CASE("completion: assignment prioritizes same-type signals", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_same_type_rhs.sv";
    const std::string text =
        "typedef enum logic [1:0] { IDLE, RUN, DONE } state_t;\n"
        "module top;\n"
        "    state_t state, r_state;\n"
        "    logic unrelated;\n"
        "    always_comb begin\n"
        "        state =\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 5, 15);

    REQUIRE(has_label(result, "r_state"));
    REQUIRE(has_label(result, "unrelated"));
    CHECK(index_of_label(result, "r_state") < index_of_label(result, "unrelated"));
}

TEST_CASE("completion: enum nonblocking assignment prioritizes matching enum literals", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_enum_nonblocking_rhs.sv";
    const std::string text =
        "typedef enum logic [1:0] { S_IDLE, S_BUSY, S_DONE } state_t;\n"
        "module top;\n"
        "    state_t state;\n"
        "    logic unrelated;\n"
        "    always_ff @(posedge clk) begin\n"
        "        state <= \n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 5, 17);

    REQUIRE(has_label(result, "S_IDLE"));
    REQUIRE(has_label(result, "S_BUSY"));
    REQUIRE(has_label(result, "S_DONE"));
    REQUIRE(has_label(result, "unrelated"));
    CHECK(index_of_label(result, "S_IDLE") < index_of_label(result, "unrelated"));
    CHECK(index_of_label(result, "S_BUSY") < index_of_label(result, "unrelated"));
    CHECK(index_of_label(result, "S_DONE") < index_of_label(result, "unrelated"));
}

TEST_CASE("completion: nonblocking assignment prioritizes same-type signals", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_same_type_nonblocking_rhs.sv";
    const std::string text =
        "typedef enum logic [1:0] { IDLE, RUN, DONE } state_t;\n"
        "module top;\n"
        "    state_t state, r_state;\n"
        "    int unrelated;\n"
        "    always_ff @(posedge clk) begin\n"
        "        state <=\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 5, 16);

    REQUIRE(has_label(result, "r_state"));
    REQUIRE(has_label(result, "unrelated"));
    CHECK(index_of_label(result, "r_state") < index_of_label(result, "unrelated"));
}

TEST_CASE("completion: what fits an assignment comes first", "[completion]") {
    // `zz_*` sorts behind every keyword and system function: only the type puts it first.
    const auto first = [](const std::string& assignment, const std::string& more = {}) {
        Analyzer analyzer;
        const std::string uri = "file:///tmp/completion_fitting.sv";
        const std::string before =
            "package far; typedef enum {zz_far} st_t; endpackage\n"
            "package near; typedef enum {zz_a, zz_b} st_t; endpackage\n"
            "module other; import far::*; st_t state; endmodule\n"
            "module top; import near::*;\n"
            "  st_t state, zz_next; st_t list [4]; far::st_t away; logic flag;\n"
            "  enum {zz_red, zz_blue} colour; struct {st_t st; logic l;} rec;\n"
            "  typedef struct packed {logic l;} rec_t; rec_t whole, zz_whole;\n" +
            more + "  function void f();\n    ";
        analyzer.open(uri, before + assignment + ";\n  endfunction\nendmodule\n");
        const int line = int(std::count(before.begin(), before.end(), '\n'));
        const auto result =
            complete_at(analyzer, uri, line, 4 + int(assignment.size()));
        std::vector<std::string> labels;
        auto items = result.items;
        std::ranges::sort(items, {}, [](const auto& item) { return *item.sortText; });
        for (const auto& item : items) {
            if (item.label == "state") // fits as well, where it is not what is assigned to
                continue;
            if (!item.label.starts_with("zz_"))
                break;
            labels.push_back(item.label);
        }
        CHECK_FALSE(has_label(result, "zz_far")); // imported elsewhere only
        return labels;
    };
    using Labels = std::vector<std::string>;
    const Labels states{"zz_a", "zz_b", "zz_next"};
    CHECK(first("state = ") == states);
    CHECK(first("state <= ") == states);
    CHECK(first("state = zz_") ==
          Labels{"zz_a", "zz_b", "zz_next", "zz_red", "zz_blue", "zz_whole"});
    CHECK(first("list[2] = ") == states);
    CHECK(first("rec.st = ") == states);
    CHECK(first("state = flag ? ") == states);
    CHECK(first("state = flag ? zz_a : ") == states);
    CHECK(first("colour = ") == Labels{"zz_blue", "zz_red"});
    CHECK(first("whole = ") == Labels{"zz_whole"});
    // Another type, a type without a name, no assignment, one that has ended.
    CHECK(first("away = ").empty());
    CHECK(first("flag = ").empty());
    CHECK(first("list = ").empty());
    CHECK(first("state = zz_a; ").empty());
    CHECK(first("state = zz_a + ").empty());
    // The nearer declaration of that name is of another type.
    CHECK(first("state = ", "  function void g(); logic state; endfunction\n") == states);
}

TEST_CASE("completion: enum assignment respects typed prefix", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_enum_rhs_prefix.sv";
    const std::string text =
        "typedef enum logic [1:0] { IDLE, TRAIN, DONE } state_t;\n"
        "module top;\n"
        "    state_t state;\n"
        "    always_comb begin\n"
        "        state = TR\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 4, 18);

    CHECK(has_label(result, "TRAIN"));
    CHECK(!has_label(result, "IDLE"));
    CHECK(!has_label(result, "DONE"));
}

TEST_CASE("completion: NamedPort context suggests unconnected ports", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport.sv";
    const std::string text =
        "module m_fifo(\n"
        "    input  logic i_clk,\n"
        "    input  logic i_data,\n"
        "    output logic o_data\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    m_fifo u0 (.\n"  // cursor after '.' on this line
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // Line 7: "    m_fifo u0 (."  → col 16 is after the dot
    auto result = complete_at(analyzer, uri, 7, 16);

    CHECK(has_label(result, ".i_clk"));
    CHECK(has_label(result, ".i_data"));
    CHECK(has_label(result, ".o_data"));

    // Should NOT see module-level keywords mixed in as named ports
    CHECK(!has_label(result, "module"));
}

TEST_CASE("completion: NamedPort filters already-connected ports", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport_filter.sv";
    const std::string text =
        "module m_fifo(\n"
        "    input  logic i_clk,\n"
        "    input  logic i_data,\n"
        "    output logic o_data\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    m_fifo u0 (.i_clk(clk), .\n"  // i_clk already connected
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // Col after the trailing dot on line 7
    const std::string needle = ".i_clk(clk), .";
    auto [line, col] = pos_of(text, needle);
    // col points to start of needle; advance to after the trailing '.'
    auto result = complete_at(analyzer, uri, line, col + (int)needle.size());

    CHECK(!has_label(result, ".i_clk")); // already connected — must be absent
    CHECK(has_label(result, ".i_data"));
    CHECK(has_label(result, ".o_data"));
}

TEST_CASE("completion: NamedPort works after previous last connection line", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_after_last_connection.sv";

    // This mirrors editing below the final named-port connection in an instance:
    // the previous line has a complete ".o_data(...)" connection and no
    // trailing comma yet.  Completion context detection should still climb out
    // of the connection expression parentheses, find the enclosing instance
    // port list, and offer any *remaining* unconnected ports.
    const std::string text =
        "module m_dut(\n"
        "    input  logic i_clk,\n"
        "    input  logic address,\n"
        "    input  logic i_data,\n"
        "    output logic o_data,\n"
        "    output logic o_extra\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    m_dut u0 (\n"
        "        .i_clk   (clk),\n"
        "        .address (addr),\n"
        "        .i_data  (data_i),\n"
        "        .o_data  (data_o)\n"
        "        .\n"
        "    );\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 14, 9);

    CHECK(has_label(result, ".o_extra"));
    CHECK(!has_label(result, ".i_clk"));
    CHECK(!has_label(result, ".address"));
    CHECK(!has_label(result, ".i_data"));
    CHECK(!has_label(result, ".o_data"));
}

TEST_CASE("completion: NamedPort returns empty when all ports are connected", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_after_all_connected.sv";

    // If every real port is already connected, named-port completion should be
    // intentionally empty.  This keeps auto-instantiation suggestions focused
    // on missing work instead of offering duplicate connections.
    const std::string text =
        "module memory(\n"
        "    input  logic i_clk,\n"
        "    input  logic address,\n"
        "    input  logic i_data,\n"
        "    output logic o_data\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    memory u_mem3 (\n"
        "        .i_clk   (clk),\n"
        "        .address (addr),\n"
        "        .i_data  (data23),\n"
        "        .o_data  (data32)\n"
        "        .\n"
        "    );\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 13, 9);

    CHECK(result.items.empty());
}

TEST_CASE("completion: NamedPort snippet format", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport_snippet.sv";
    const std::string text =
        "module m_dut(input logic i_clk);\nendmodule\n"
        "module top;\n"
        "    m_dut u0 (.\n"
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 15);
    const auto* item = find_item(result, ".i_clk");
    REQUIRE(item != nullptr);
    REQUIRE(item->insertText.has_value());
    CHECK(*item->insertText == "i_clk(${1:i_clk})");
    REQUIRE(item->insertTextFormat.has_value());
    CHECK(*item->insertTextFormat == lsInsertTextFormat::Snippet);
}

TEST_CASE("completion: NamedPort snippet uses port name placeholder", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport_signal_match.sv";
    const std::string text =
        "module m_dut(input logic i_clk, output logic o_data);\nendmodule\n"
        "module top;\n"
        "    logic clk;\n"
        "    logic data;\n"
        "    m_dut u0 (.\n"
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 5, 15);
    const auto* item = find_item(result, ".i_clk");
    REQUIRE(item != nullptr);
    REQUIRE(item->insertText.has_value());
    CHECK(*item->insertText == "i_clk(${1:i_clk})");
}

TEST_CASE("completion: NamedPort excludes module parameters", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport_no_params.sv";

    // Assumption/regression target:
    //   A bare '.' in the *instance port list* must suggest only ports, even
    //   when the instantiated module has a parameter list.  The SyntaxIndex
    //   stores parameter declarations alongside ports for older features, so
    //   the completion provider must explicitly filter them.
    const std::string text =
        "module m_dut #(\n"
        "    parameter int WIDTH = 8,\n"
        "    localparam int DEPTH = 16\n"
        ") (\n"
        "    input  logic i_clk,\n"
        "    output logic o_data\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    m_dut u0 (.\n"
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 9, 15);

    CHECK(has_label(result, ".i_clk"));
    CHECK(has_label(result, ".o_data"));
    CHECK(!has_label(result, ".WIDTH"));
    CHECK(!has_label(result, ".DEPTH"));
}

TEST_CASE("completion: NamedPort insertText omits typed dot", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_namedport_textedit.sv";
    const std::string text =
        "module m_dut(input logic i_clk);\n"
        "endmodule\n"
        "module top;\n"
        "    m_dut u0 (.\n"
        ");\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 15);
    const auto* item = find_item(result, ".i_clk");
    REQUIRE(item != nullptr);

    // The editor buffer already contains the trigger '.', so insertText must
    // not include another one.  Relying on ordinary word replacement instead
    // of snippet textEdit avoids duplicate dots; the Neovim plugin disables
    // completion popup/preview for lazyverilog buffers so snippet placeholders
    // are only expanded on accept.
    REQUIRE(item->insertText.has_value());
    CHECK(*item->insertText == "i_clk(${1:i_clk})");
    REQUIRE(item->insertTextFormat.has_value());
    CHECK(*item->insertTextFormat == lsInsertTextFormat::Snippet);
    CHECK(!item->textEdit.has_value());
}

TEST_CASE("completion: NamedPort uses cached project index for extra-file module", "[completion]") {
    Analyzer analyzer;

    const auto child_path =
        std::filesystem::temp_directory_path() / "completion_namedport_extra_child.sv";
    {
        std::ofstream out(child_path);
        REQUIRE(out.good());
        out << "module extra_child(input logic clk, output logic done);\n"
               "endmodule\n";
    }
    analyzer.set_extra_files({child_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_namedport_extra_top.sv";
    const std::string text =
        "module top;\n"
        "    extra_child u_child (.\n"
        "    );\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 1, 26);
    CHECK(has_label(result, ".clk"));
    CHECK(has_label(result, ".done"));

    std::filesystem::remove(child_path);
}

TEST_CASE("completion: Parameter context suggests params in #()", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_param.sv";
    const std::string text =
        "module m_mem #(\n"
        "    parameter int W_DEPTH = 256,\n"
        "    parameter int W_WIDTH = 8\n"
        ") (\n"
        "    input logic i_clk\n"
        ");\n"
        "endmodule\n"
        "module top;\n"
        "    m_mem #(.\n"  // cursor after dot inside #()
        ") u0 ();\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // Line 8: "    m_mem #(."  → col 13 is after the dot
    auto result = complete_at(analyzer, uri, 8, 13);

    CHECK(has_label(result, ".W_DEPTH"));
    CHECK(has_label(result, ".W_WIDTH"));
    CHECK(!has_label(result, ".i_clk"));
}

TEST_CASE("completion: Parameter insertText omits typed dot", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_param_textedit.sv";
    const std::string text =
        "module m_dut #(parameter int WIDTH = 8) (input logic i_clk);\n"
        "endmodule\n"
        "module top;\n"
        "    m_dut #(.WI\n"
        ") u0 ();\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // Cursor is after the partially typed ".WI".  Completion clients replace
    // the word prefix ("WI") and leave the already-typed trigger dot in place.
    auto result = complete_at(analyzer, uri, 3, 15);
    const auto* item = find_item(result, ".WIDTH");
    REQUIRE(item != nullptr);
    REQUIRE(item->insertText.has_value());
    CHECK(*item->insertText == "WIDTH(${1:})");
    REQUIRE(item->insertTextFormat.has_value());
    CHECK(*item->insertTextFormat == lsInsertTextFormat::Snippet);
    CHECK(!item->textEdit.has_value());
}

TEST_CASE("completion: Parameter shows default value in detail", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_param_detail.sv";
    const std::string text =
        "module m_buf #(parameter int W_DATA = 32) (input logic i_clk);\n"
        "endmodule\n"
        "module top;\n"
        "    m_buf #(.\n"
        ") u0 ();\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 13);
    const auto* item = find_item(result, ".W_DATA");
    REQUIRE(item != nullptr);
    REQUIRE(item->detail.has_value());
    CHECK(item->detail->find("32") != std::string::npos);
}

TEST_CASE("completion: Macro context returns macro names", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_macro.sv";
    const std::string text =
        "`define MY_WIDTH 32\n"
        "`define MY_FUNC(a, b) ((a) + (b))\n"
        "module top;\n"
        "    logic [`\n"  // cursor after backtick → Macro context
        "endmodule\n";
    analyzer.open(uri, text);

    // Line 3: "    logic [`"  → cursor at col 12 (after backtick)
    auto result = complete_at(analyzer, uri, 3, 12);

    CHECK(has_label(result, "MY_WIDTH"));
    CHECK(has_label(result, "MY_FUNC"));
    // Should not suggest keywords in this context
    CHECK(!has_label(result, "module"));
}

TEST_CASE("completion: Macro function-like gets snippet with params", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_macro_snip.sv";
    const std::string text =
        "`define CLAMP(val, lo, hi) ((val) < (lo) ? (lo) : (val) > (hi) ? (hi) : (val))\n"
        "module top;\n"
        "    logic x = `\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 2, 15);
    const auto* item = find_item(result, "CLAMP");
    REQUIRE(item != nullptr);
    REQUIRE(item->insertText.has_value());
    // Snippet should contain all three param placeholders
    CHECK(item->insertText->find("val") != std::string::npos);
    CHECK(item->insertText->find("lo") != std::string::npos);
    CHECK(item->insertText->find("hi") != std::string::npos);
}

TEST_CASE("completion: macros from extra files do not leak into unrelated files", "[completion]") {
    Analyzer analyzer;

    const auto extra = std::filesystem::temp_directory_path() / "completion_extra_macro.sv";
    {
        std::ofstream out(extra);
        REQUIRE(out.good());
        out << "`define EXTRA_UVM_STYLE_MACRO 1\n"
               "module extra_macro_owner;\n"
               "endmodule\n";
    }
    analyzer.set_extra_files({extra.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_macro_no_leak.sv";
    const std::string text =
        "`define LOCAL_MACRO 1\n"
        "module top;\n"
        "    logic a = `\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 2, 15);

    CHECK(has_label(result, "LOCAL_MACRO"));
    CHECK_FALSE(has_label(result, "EXTRA_UVM_STYLE_MACRO"));
}

TEST_CASE("completion: repeated visible macros are deduplicated", "[completion]") {
    Analyzer analyzer;

    const auto extra = std::filesystem::temp_directory_path() / "completion_duplicate_macro.sv";
    {
        std::ofstream out(extra);
        REQUIRE(out.good());
        out << "`define DUPLICATE_VISIBLE_MACRO 1\n"
               "module duplicate_macro_extra;\n"
               "endmodule\n";
    }
    analyzer.set_extra_files({extra.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_duplicate_macro_current.sv";
    const std::string text =
        "`define DUPLICATE_VISIBLE_MACRO 2\n"
        "module top;\n"
        "    logic a = `\n"
        "    \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto macro_context = complete_at(analyzer, uri, 2, 15);
    CHECK(count_label(macro_context, "DUPLICATE_VISIBLE_MACRO") == 1);

    auto identifier_context = complete_at(analyzer, uri, 3, 4);
    CHECK(count_label(identifier_context, "`DUPLICATE_VISIBLE_MACRO") == 1);
}

TEST_CASE("completion: slang built-in macros are hidden", "[completion]") {
    Analyzer analyzer;

    const std::string uri = "file:///tmp/completion_builtin_macro_hidden.sv";
    analyzer.open(uri,
                  "module top;\n"
                  "    logic a = `\n"
                  "endmodule\n");

    auto without_user_define = complete_at(analyzer, uri, 1, 15);
    CHECK_FALSE(has_label(without_user_define, "SV_COV_ERROR"));
    CHECK_FALSE(has_label(without_user_define, "`SV_COV_ERROR"));
}

TEST_CASE("completion: PackageScope context returns package symbols", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_pkgscope.sv";
    const std::string text =
        "package my_pkg;\n"
        "    typedef logic [7:0] byte_t;\n"
        "    parameter int TIMEOUT = 100;\n"
        "endpackage\n"
        "module top;\n"
        "    my_pkg::\n"  // cursor after '::'
        "endmodule\n";
    analyzer.open(uri, text);

    // Line 5: "    my_pkg::"  → col 12 after '::'
    auto result = complete_at(analyzer, uri, 5, 12);

    CHECK(has_label(result, "byte_t"));
    CHECK(has_label(result, "TIMEOUT"));
}

TEST_CASE("completion: PackageScope context returns package classes", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_pkgscope_class.sv";
    const std::string text =
        "package uvm_pkg;\n"
        "    class uvm_object;\n"
        "    endclass\n"
        "    class uvm_component;\n"
        "    endclass\n"
        "endpackage\n"
        "module top;\n"
        "    uvm_pkg::\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_of(text, "uvm_pkg::");
    auto result = complete_at(analyzer, uri, line, col + (int)std::string("uvm_pkg::").size());

    CHECK(has_label(result, "uvm_object"));
    CHECK(has_label(result, "uvm_component"));
}

TEST_CASE("completion: PackageScope filters symbols by declaring package", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_pkgscope_filter.sv";
    const std::string text =
        "package pkg_a;\n"
        "    typedef enum logic [1:0] { A_IDLE, A_DONE } a_state_t;\n"
        "    class a_object;\n"
        "    endclass\n"
        "    int a_value;\n"
        "endpackage\n"
        "package pkg_b;\n"
        "    typedef logic [7:0] b_byte_t;\n"
        "    class b_object;\n"
        "    endclass\n"
        "    int b_value;\n"
        "endpackage\n"
        "module top;\n"
        "    pkg_a::\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_of(text, "pkg_a::");
    auto result = complete_at(analyzer, uri, line,
                              col + (int)std::string("pkg_a::").size());

    CHECK(has_label(result, "a_state_t"));
    CHECK(has_label(result, "A_IDLE"));
    CHECK(has_label(result, "A_DONE"));
    CHECK(has_label(result, "a_object"));
    CHECK(has_label(result, "a_value"));

    CHECK_FALSE(has_label(result, "b_byte_t"));
    CHECK_FALSE(has_label(result, "b_object"));
    CHECK_FALSE(has_label(result, "b_value"));
}

TEST_CASE("completion: package scope survives opening package definition file", "[completion]") {
    Analyzer analyzer;

    const auto lib = std::filesystem::temp_directory_path() / "completion_pkg_nav_lib.sv";
    const auto use = std::filesystem::temp_directory_path() / "completion_pkg_nav_use.sv";
    const std::string lib_text =
        "package nav_pkg;\n"
        "    typedef logic [7:0] nav_byte_t;\n"
        "    parameter int NAV_WIDTH = 8;\n"
        "endpackage\n";
    const std::string use_text =
        "module top;\n"
        "    initial begin\n"
        "        int value;\n"
        "        value = nav_pkg::\n"
        "    end\n"
        "endmodule\n";

    {
        std::ofstream out(lib);
        REQUIRE(out.good());
        out << lib_text;
    }
    {
        std::ofstream out(use);
        REQUIRE(out.good());
        out << use_text;
    }

    analyzer.set_extra_files({use.string(), lib.string()});
    analyzer.wait_for_background_index_idle();
    const std::string use_uri = uri_from_path(use);
    const std::string lib_uri = uri_from_path(lib);
    analyzer.open(use_uri, use_text);

    auto [line, col] = pos_of(use_text, "nav_pkg::");
    auto before_nav =
        complete_at(analyzer, use_uri, line, col + (int)std::string("nav_pkg::").size());
    CHECK(has_label(before_nav, "nav_byte_t"));
    CHECK(has_label(before_nav, "NAV_WIDTH"));

    // Simulate go-to-definition opening the package file in the editor.  The
    // package file remains in the filelist, but its live open-buffer snapshot
    // should now be used by the shared extra-file snapshot.
    analyzer.open(lib_uri, lib_text);

    auto after_nav =
        complete_at(analyzer, use_uri, line, col + (int)std::string("nav_pkg::").size());
    CHECK(has_label(after_nav, "nav_byte_t"));
    CHECK(has_label(after_nav, "NAV_WIDTH"));

    std::filesystem::remove(lib);
    std::filesystem::remove(use);
}

TEST_CASE("completion: project index shard follows live edits to extra file", "[completion]") {
    Analyzer analyzer;

    const auto lib = std::filesystem::temp_directory_path() / "completion_live_shard_lib.sv";
    const auto use = std::filesystem::temp_directory_path() / "completion_live_shard_use.sv";
    const std::string old_lib_text =
        "package old_live_pkg;\n"
        "    parameter int OLD_VALUE = 1;\n"
        "endpackage\n";
    const std::string new_lib_text =
        "package new_live_pkg;\n"
        "    parameter int NEW_VALUE = 2;\n"
        "endpackage\n";
    const std::string use_text =
        "module top;\n"
        "    new_live_pkg::\n"
        "endmodule\n";

    {
        std::ofstream out(lib);
        REQUIRE(out.good());
        out << old_lib_text;
    }
    {
        std::ofstream out(use);
        REQUIRE(out.good());
        out << use_text;
    }

    analyzer.set_extra_files({use.string(), lib.string()});
    analyzer.wait_for_background_index_idle();
    const std::string use_uri = uri_from_path(use);
    const std::string lib_uri = uri_from_path(lib);
    analyzer.open(use_uri, use_text);

    // Opening/changing the library file replaces only that file's project-index
    // shard.  The stale old_live_pkg symbols from the original disk parse
    // should not survive in project-aware completion.
    analyzer.open(lib_uri, new_lib_text);
    // Replacing a shard republishes the project index asynchronously, after the
    // configured debounce.  Completion answers from the last published snapshot,
    // so querying without waiting races that publish and can still observe the
    // pre-edit shard.
    analyzer.wait_for_background_index_idle();

    auto [line, col] = pos_of(use_text, "new_live_pkg::");
    auto result = complete_at(analyzer, use_uri, line,
                              col + (int)std::string("new_live_pkg::").size());
    CHECK(has_label(result, "NEW_VALUE"));
    CHECK_FALSE(has_label(result, "OLD_VALUE"));

    const std::string stale_query_text =
        "module top;\n"
        "    old_live_pkg::\n"
        "endmodule\n";
    analyzer.change(use_uri, stale_query_text);
    analyzer.wait_for_background_index_idle();
    auto [old_line, old_col] = pos_of(stale_query_text, "old_live_pkg::");
    auto stale_result = complete_at(analyzer, use_uri, old_line,
                                    old_col + (int)std::string("old_live_pkg::").size());
    CHECK_FALSE(has_label(stale_result, "OLD_VALUE"));

    std::filesystem::remove(lib);
    std::filesystem::remove(use);
}

TEST_CASE("completion: repeated live edits to an extra file keep project shards alive",
          "[completion]") {
    // Each open()/change() of a filelist member replaces that file's shard in
    // the analyzer cache and schedules a background republish of the project
    // snapshot.  A completion running in that window may hold the last
    // reference to the previously published snapshot, so it must keep that
    // snapshot alive for as long as it uses raw shard pointers.
    Analyzer analyzer;

    const auto lib = std::filesystem::temp_directory_path() / "completion_shard_lifetime_lib.sv";
    const auto use = std::filesystem::temp_directory_path() / "completion_shard_lifetime_use.sv";
    const std::string use_text =
        "module top;\n"
        "    race_pkg::\n"
        "endmodule\n";

    {
        std::ofstream out(lib);
        REQUIRE(out.good());
        out << "package race_pkg;\n    parameter int RACE_VALUE_0 = 0;\nendpackage\n";
    }
    {
        std::ofstream out(use);
        REQUIRE(out.good());
        out << use_text;
    }

    analyzer.set_extra_files({use.string(), lib.string()});
    analyzer.wait_for_background_index_idle();
    const std::string use_uri = uri_from_path(use);
    const std::string lib_uri = uri_from_path(lib);
    analyzer.open(use_uri, use_text);
    analyzer.open(lib_uri, "package race_pkg;\n    parameter int RACE_VALUE_0 = 0;\nendpackage\n");

    auto [line, col] = pos_of(use_text, "race_pkg::");
    const int query_col = col + (int)std::string("race_pkg::").size();

    for (int i = 1; i <= 50; ++i) {
        const std::string value = "RACE_VALUE_" + std::to_string(i);
        analyzer.change(lib_uri,
                        "package race_pkg;\n    parameter int " + value + " = " +
                            std::to_string(i) + ";\nendpackage\n");
        auto result = complete_at(analyzer, use_uri, line, query_col);
        CHECK(has_label(result, value));
    }

    std::filesystem::remove(lib);
    std::filesystem::remove(use);
}

TEST_CASE("completion: identifier completion requires package import", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_import_filter.sv";
    const std::string text =
        "package pkg_no_import;\n"
        "    class hidden_class;\n"
        "    endclass\n"
        "    typedef enum { H_IDLE, H_DONE } hidden_state_t;\n"
        "endpackage\n"
        "module top_no_import;\n"
        "    \n"
        "endmodule\n"
        "import pkg_no_import::hidden_class;\n"
        "module top_explicit_import;\n"
        "    \n"
        "endmodule\n"
        "import pkg_no_import::*;\n"
        "module top_wildcard_import;\n"
        "    \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto no_import = complete_at(analyzer, uri, 6, 4);
    CHECK(has_label(no_import, "pkg_no_import"));
    CHECK_FALSE(has_label(no_import, "hidden_class"));
    CHECK_FALSE(has_label(no_import, "hidden_state_t"));
    CHECK_FALSE(has_label(no_import, "H_IDLE"));

    auto explicit_import = complete_at(analyzer, uri, 10, 4);
    CHECK(has_label(explicit_import, "hidden_class"));
    CHECK_FALSE(has_label(explicit_import, "hidden_state_t"));
    CHECK_FALSE(has_label(explicit_import, "H_IDLE"));

    auto wildcard_import = complete_at(analyzer, uri, 14, 4);
    CHECK(has_label(wildcard_import, "hidden_class"));
    CHECK(has_label(wildcard_import, "hidden_state_t"));
    CHECK(has_label(wildcard_import, "H_IDLE"));
}

TEST_CASE("completion: an imported package in another open buffer is offered",
          "[completion][imports]") {
    // The import gate in value_visible_in_context() reads ctx.imports.
    // Those come from the current file, and the values being filtered come from
    // the *other open buffer's* shard -- generic identifier completion is
    // deliberately current-file-plus-open-buffers, so a package that is merely
    // on the .f list stays out either way (see the extra-files test below).
    Analyzer analyzer;

    const std::string pkg_uri = "file:///tmp/completion_open_pkg.sv";
    analyzer.open(pkg_uri,
                  "package pkg_open_buffer;\n"
                  "    parameter int OPEN_PARAM = 3;\n"
                  "endpackage\n");

    const std::string uri = "file:///tmp/completion_open_pkg_user.sv";
    analyzer.open(uri,
                  "import pkg_open_buffer::*;\n"
                  "module top_open_pkg;\n"
                  "    \n"
                  "endmodule\n");

    auto result = complete_at(analyzer, uri, 2, 4);

    CHECK(has_label(result, "OPEN_PARAM"));
}

TEST_CASE("completion: a design unit's import reaches its classes and subroutines",
          "[completion][imports]") {
    // The import belongs to the enclosing package/module; the cursor's own
    // scope is a class or subroutine inside it.
    Analyzer analyzer;
    analyzer.open("file:///tmp/completion_probe_pkg.sv",
                  "package probe_pkg;\n"
                  "    parameter int PROBE_PARAM = 3;\n"
                  "    typedef int probe_t;\n"
                  "endpackage\n");
    const auto check = [&](const std::string& text) {
        const std::string uri = "file:///tmp/completion_probe_user.sv";
        analyzer.open(uri, text);
        const auto [line, col] = pos_after(text, "// here\n");
        auto result = complete_at(analyzer, uri, line, col + 8);
        CHECK(has_label(result, "PROBE_PARAM"));
        CHECK(has_label(result, "probe_t"));
    };
    SECTION("class in a package") {
        check("package user_pkg;\n  import probe_pkg::*;\n  class c;\n    function void f();\n"
              "      // here\n        \n    endfunction\n  endclass\nendpackage\n");
    }
    SECTION("class in a module") {
        check("module m;\n  import probe_pkg::*;\n  class c;\n    function void f();\n"
              "      // here\n        \n    endfunction\n  endclass\nendmodule\n");
    }
    SECTION("out-of-block method in a package") {
        check("package user_pkg;\n  import probe_pkg::*;\n  class c;\n"
              "    extern function void f();\n  endclass\n  function void c::f();\n"
              "      // here\n        \n  endfunction\nendpackage\n");
    }
    SECTION("task in a module") {
        check("module m;\n  import probe_pkg::*;\n  task t();\n"
              "      // here\n        \n  endtask\nendmodule\n");
    }
}

TEST_CASE("completion: an import stays inside its design unit on a shared line",
          "[completion][imports]") {
    // Units that share a line are told apart by column, and a unit's end is
    // where the asking file spells it, not inside a macro expansion.
    Analyzer analyzer;
    analyzer.open("file:///tmp/completion_sameline_pkg.sv",
                  "package sameline_pkg;\n"
                  "    parameter int SAMELINE_PARAM = 3;\n"
                  "endpackage\n");
    const auto check = [&](const std::string& text, bool visible) {
        const std::string uri = "file:///tmp/completion_sameline_user.sv";
        analyzer.open(uri, text);
        const auto [line, col] = pos_after(text, "/*here*/");
        auto result = complete_at(analyzer, uri, line, col);
        CHECK(has_label(result, "SAMELINE_PARAM") == visible);
    };
    SECTION("imported in an earlier module") {
        check("module a; import sameline_pkg::*; endmodule module b; /*here*/ endmodule\n",
              false);
    }
    SECTION("imported later in the same module") {
        check("module b; /*here*/ import sameline_pkg::*; endmodule\n", false);
    }
    SECTION("imported in a module ended by a macro") {
        check("`define END endmodule\n"
              "module a; import sameline_pkg::*; `END module b; /*here*/ endmodule\n",
              false);
    }
    SECTION("imported earlier in the same module") {
        check("module b; import sameline_pkg::*; /*here*/ endmodule\n", true);
    }
}

TEST_CASE("completion: an un-imported package in another open buffer stays hidden",
          "[completion][imports]") {
    // The other half: the gate must still filter.  Without an import statement
    // the same open-buffer package must not reach identifier completion, or the
    // fix above would just be "show everything from every open buffer".
    Analyzer analyzer;

    const std::string pkg_uri = "file:///tmp/completion_open_pkg_noimp.sv";
    analyzer.open(pkg_uri,
                  "package pkg_open_noimport;\n"
                  "    parameter int UNIMPORTED_PARAM = 3;\n"
                  "endpackage\n");

    const std::string uri = "file:///tmp/completion_open_pkg_noimp_user.sv";
    analyzer.open(uri,
                  "module top_open_pkg_noimport;\n"
                  "    \n"
                  "endmodule\n");

    auto result = complete_at(analyzer, uri, 1, 4);

    CHECK_FALSE(has_label(result, "UNIMPORTED_PARAM"));
}

TEST_CASE("completion: imports from extra files do not leak into current file", "[completion]") {
    Analyzer analyzer;

    const auto extra = std::filesystem::temp_directory_path() / "completion_extra_import.sv";
    {
        std::ofstream out(extra);
        REQUIRE(out.good());
        out << "package pkg_extra_import;\n"
               "    typedef enum { EXTRA_IDLE, EXTRA_DONE } extra_state_t;\n"
               "    parameter int EXTRA_PARAM = 1;\n"
               "endpackage\n"
               "import pkg_extra_import::*;\n"
               "module extra_import_user;\n"
               "endmodule\n";
    }
    analyzer.set_extra_files({extra.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_import_no_leak.sv";
    const std::string text =
        "module top_no_import;\n"
        "    \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 1, 4);

    // Generic identifier completion is intentionally current-file-only on the
    // hot typing path.  The package can still be reached through explicit
    // package-scope completion (`pkg_extra_import::`), but it should not force
    // project-wide .f index merging for every ordinary identifier request.
    CHECK_FALSE(has_label(result, "pkg_extra_import"));
    CHECK_FALSE(has_label(result, "extra_state_t"));
    CHECK_FALSE(has_label(result, "EXTRA_IDLE"));
    CHECK_FALSE(has_label(result, "EXTRA_PARAM"));
}

TEST_CASE("completion: current file listed in extra files is not duplicated", "[completion]") {
    Analyzer analyzer;

    const auto path = std::filesystem::temp_directory_path() / "completion_no_self_merge.sv";
    const std::string text =
        "module top_no_self_merge;\n"
        "    logic clk;\n"
        "    \n"
        "endmodule\n";
    {
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    }
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = uri_from_path(path);
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 2, 4);

    CHECK(count_label(result, "clk") == 1);
    CHECK(count_label(result, "top_no_self_merge") == 1);
}

TEST_CASE("completion: module names are hidden in procedural context", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_module_context.sv";
    const std::string text =
        "module child_for_inst;\n"
        "endmodule\n"
        "module top;\n"
        "    logic data;\n"
        "    \n"
        "    always_comb begin\n"
        "        data = \n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto module_item = complete_at(analyzer, uri, 4, 4);
    CHECK(has_label(module_item, "child_for_inst"));

    auto procedural = complete_at(analyzer, uri, 6, 15);
    CHECK(has_label(procedural, "data"));
    CHECK_FALSE(has_label(procedural, "child_for_inst"));
}

TEST_CASE("completion: package scope works inside procedural block", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_pkgscope_procedural.sv";
    const std::string text =
        "package uvm_pkg;\n"
        "    class uvm_object;\n"
        "    endclass\n"
        "endpackage\n"
        "module top;\n"
        "    initial begin\n"
        "        uvm_pkg::\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_of(text, "uvm_pkg::");
    auto result = complete_at(analyzer, uri, line, col + (int)std::string("uvm_pkg::").size());

    CHECK(has_label(result, "uvm_object"));
}

TEST_CASE("completion: UVM-like package scope returns indexed symbols", "[completion]") {
    Analyzer analyzer;

    const auto setup = make_synthetic_uvm_fixture("uvm_pkg_scope_basic");
    configure_synthetic_uvm_index(analyzer, setup);

    const std::string uri = "file:///tmp/completion_uvm_pkg_scope_basic.sv";
    const std::string text =
        "module top;\n"
        "    initial begin\n"
        "        uvm_pkg::\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "        uvm_pkg::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "uvm_object"));
    CHECK(has_label(result, "uvm_component"));
}

TEST_CASE("completion: UVM-like macro prefix returns macros from included headers", "[completion]") {
    Analyzer analyzer;

    const auto setup = make_synthetic_uvm_fixture("uvm_macro_prefix");
    configure_synthetic_uvm_index(analyzer, setup);

    const std::string uri = "file:///tmp/completion_uvm_macro_prefix.sv";
    const std::string text =
        "`include \"uvm_macros.svh\"\n"
        "import uvm_pkg::*;\n"
        "class local_item extends uvm_object;\n"
        "  `uvm_\n"
        "endclass\n";
    analyzer.open(uri, text);

    // UVM macros are not package members, so this fixture includes the synthetic
    // UVM macro header explicitly and relies on the synthetic include directory
    // to resolve it.  Completing after a typed backtick prefix must then surface
    // those macros as ordinary macro completions, without mixing in UVM classes.
    auto [line, col] = pos_after(text, "  `uvm_");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "uvm_object_utils"));
    CHECK(has_label(result, "uvm_component_utils"));
    CHECK(has_label(result, "uvm_info"));
    CHECK(has_label(result, "uvm_warning"));
    CHECK(has_label(result, "uvm_error"));
    CHECK(has_label(result, "uvm_fatal"));
    CHECK_FALSE(has_label(result, "uvm_object"));
}

TEST_CASE("completion: UVM-like package scope returns expected package symbols", "[completion]") {
    Analyzer analyzer;

    const auto setup = make_synthetic_uvm_fixture("uvm_pkg_scope_expected");
    configure_synthetic_uvm_index(analyzer, setup);

    const std::string uri = "file:///tmp/completion_uvm_package_scope_expected.sv";
    const std::string text =
        "module top;\n"
        "    initial begin\n"
        "        uvm_pkg::\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "        uvm_pkg::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "uvm_object"));
    CHECK(has_label(result, "uvm_component"));
    CHECK(has_label(result, "uvm_sequence_item"));
    CHECK(has_label(result, "uvm_env"));
    CHECK(has_label(result, "uvm_phase"));
    CHECK(has_label(result, "uvm_config_db"));
}

TEST_CASE("completion: UVM-like parameterized class scope returns static methods", "[completion]") {
    Analyzer analyzer;

    const auto setup = make_synthetic_uvm_fixture("uvm_config_db_static");
    configure_synthetic_uvm_index(analyzer, setup);

    const std::string uri = "file:///tmp/completion_uvm_config_db_static.sv";
    const std::string text =
        "import uvm_pkg::*;\n"
        "module top;\n"
        "    initial begin\n"
        "        uvm_config_db#(uvm_object)::\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // uvm_config_db is a parameterized class in the indexed UVM package.  The
    // completion engine should resolve the package class, ignore the concrete
    // type parameter for lookup purposes, and then return static class methods.
    auto [line, col] = pos_after(text, "        uvm_config_db#(uvm_object)::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "get"));
    CHECK(has_label(result, "set"));
    CHECK(has_label(result, "exists"));
    CHECK(has_label(result, "wait_modified"));
}

TEST_CASE("completion: parameterized class scope returns static methods", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_param_class_scope.sv";
    const std::string text =
        "class uvm_object;\n"
        "endclass\n"
        "class uvm_config_db #(type T = int);\n"
        "    static function bit get(string inst_name);\n"
        "    endfunction\n"
        "    static function void set(string inst_name, T value);\n"
        "    endfunction\n"
        "endclass\n"
        "module top;\n"
        "    initial begin\n"
        "        uvm_config_db#(uvm_object)::\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_of(text, "uvm_config_db#(uvm_object)::");
    auto result = complete_at(analyzer, uri, line, col + (int)std::string("uvm_config_db#(uvm_object)::").size());

    CHECK(has_label(result, "get"));
    CHECK(has_label(result, "set"));
}

TEST_CASE("completion: MemberAccess returns class fields by type name", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member.sv";
    // MemberProvider resolves by the name to the left of '.'.
    // Use the class name itself as the LHS (best-effort, works for type names).
    const std::string text =
        "class pkt;\n"
        "    logic [7:0] addr;\n"
        "    int         data;\n"
        "endclass\n"
        "module top;\n"
        "    pkt.\n"  // 'pkt' is the class type name — MemberProvider looks it up
        "endmodule\n";
    analyzer.open(uri, text);

    // Line 5: "    pkt."  → col 8 (after the dot)
    auto result = complete_at(analyzer, uri, 5, 8);

    CHECK(has_label(result, "addr"));
    CHECK(has_label(result, "data"));
}

TEST_CASE("completion: MemberAccess resolves class variable type", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_var_type.sv";
    const std::string text =
        "class pkt_cfg;\n"
        "    int depth;\n"
        "    function void apply();\n"
        "    endfunction\n"
        "endclass\n"
        "module top;\n"
        "    pkt_cfg cfg;\n"
        "    initial cfg.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 7, 16);

    CHECK(has_label(result, "depth"));
    CHECK(has_label(result, "apply"));
}

// `this` and `super` are the two receivers that are not variables to look up:
// their type is fixed by the enclosing class.  Every UVM phase method opens
// with `super.build_phase(phase);`, so these are among the most frequently
// typed member-access positions in a testbench.
static const std::string kThisSuperText =
    "class base_c;\n"
    "    int base_field;\n"
    "    function void base_only();\n"
    "    endfunction\n"
    "endclass\n"
    "class derived_c extends base_c;\n"
    "    int derived_field;\n"
    "    function void run();\n"
    "        super.\n"
    "    endfunction\n"
    "endclass\n";

TEST_CASE("completion: super. returns the base class members, not the derived ones",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_super_handle.sv";
    analyzer.open(uri, kThisSuperText);

    auto [line, col] = pos_after(kThisSuperText, "        super.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "base_field"));
    CHECK(has_label(result, "base_only"));
    // The whole reason to write `super.` is to reach past the current class,
    // so a member only the derived class declares must not be offered.
    CHECK_FALSE(has_label(result, "derived_field"));
}

TEST_CASE("completion: this. returns the enclosing class members including inherited",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_this_handle.sv";
    std::string text = kThisSuperText;
    const auto at = text.find("        super.");
    REQUIRE(at != std::string::npos);
    text.replace(at, std::string("        super.").size(), "        this.");
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "        this.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "derived_field"));
    CHECK(has_label(result, "run"));
    CHECK(has_label(result, "base_field"));
}

// An out-of-body method (`function void d::build`) sits outside the class
// declaration, but its body is still the class's scope.
TEST_CASE("completion: this. and super. inside an out-of-body method", "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_oob_this_super.sv";
    const std::string text = "class plain_base;\n"
                             "  int pfield;\n"
                             "  virtual function void build(int a);\n"
                             "  endfunction\n"
                             "endclass\n"
                             "class d2 extends plain_base;\n"
                             "  int own;\n"
                             "  extern virtual function void build(int a);\n"
                             "  extern task run();\n"
                             "endclass\n"
                             "function void d2::build(int a);\n"
                             "  this.\n"
                             "  super.\n"
                             "endfunction\n";
    analyzer.open(uri, text);

    auto [tl, tc] = pos_after(text, "  this.");
    auto with_this = complete_at(analyzer, uri, tl, tc);
    CHECK(has_label(with_this, "own"));
    CHECK(has_label(with_this, "run")); // extern prototype
    CHECK(has_label(with_this, "pfield"));

    auto [sl, sc] = pos_after(text, "  super.");
    auto with_super = complete_at(analyzer, uri, sl, sc);
    CHECK(has_label(with_super, "pfield"));
    CHECK(has_label(with_super, "build"));
    CHECK_FALSE(has_label(with_super, "own"));
}

// UVM declares every level of a class hierarchy in its own file, so the
// receiver's class, its base and the base's base are three different shards.
// A shard can only climb the bases it declares itself.
TEST_CASE("completion: member access climbs a hierarchy split across files",
          "[completion][handle]") {
    Analyzer analyzer;
    analyzer.open("file:///tmp/completion_split_root.sv",
                  "class root_c;\n  int root_field;\n  function string get_name(); endfunction\n"
                  "endclass\n");
    analyzer.open("file:///tmp/completion_split_mid.sv",
                  "class mid_c extends root_c;\n  int mid_field;\nendclass\n");
    const std::string uri = "file:///tmp/completion_split_user.sv";
    const std::string text = "class user_c;\n"
                             "  typedef mid_c mid_t;\n"
                             "  mid_c h;\n"
                             "  mid_t alias_h;\n"
                             "  function void f();\n"
                             "    h.\n"
                             "  endfunction\n"
                             "  function void g();\n"
                             "    alias_h.\n"
                             "  endfunction\n"
                             "endclass\n";
    analyzer.open(uri, text);

    auto [hl, hc] = pos_after(text, "    h.");
    auto direct = complete_at(analyzer, uri, hl, hc);
    CHECK(has_label(direct, "mid_field"));
    CHECK(has_label(direct, "root_field"));
    CHECK(has_label(direct, "get_name"));

    // The handle's type is a typedef in this buffer.
    auto [al, ac] = pos_after(text, "    alias_h.");
    auto aliased = complete_at(analyzer, uri, al, ac);
    CHECK(has_label(aliased, "mid_field"));
    CHECK(has_label(aliased, "root_field"));
}

// `mine::agent extends vend::agent`: the base has the class's own name.  Taken
// by that name alone it is the class itself, which never ended.
static const std::string kVendAgent = "package vend;\n"
                                      "class agent;\n  int a;\nendclass\n"
                                      "endpackage\n";
static const std::string kMineAgent = "package mine;\n"
                                      "class agent extends vend::agent;\n"
                                      "  int b;\n"
                                      "  task t(agent x);\n"
                                      "    x.\n"
                                      "  endtask\n"
                                      "  task u();\n"
                                      "    this.\n"
                                      "  endtask\n"
                                      "  task v();\n"
                                      "    super.\n"
                                      "  endtask\n"
                                      "endclass\n"
                                      "endpackage\n";

TEST_CASE("completion: a class extending another package's class of its name keeps its members",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_same_name_base.sv";
    std::string text = kMineAgent;
    std::filesystem::path vend;

    SECTION("both packages in one file") { text = kVendAgent + kMineAgent; }
    SECTION("the base's package after the class") { text = kMineAgent + kVendAgent; }
    SECTION("the base in another open file") {
        analyzer.open("file:///tmp/completion_same_name_vend.sv", kVendAgent);
    }
    SECTION("the base in a closed file") {
        vend = write_temp_sv_file("completion_same_name_vend_closed.sv", kVendAgent);
        analyzer.set_extra_files({vend.string()});
        analyzer.wait_for_background_index_idle();
    }
    analyzer.open(uri, text);

    for (const std::string receiver : {"    x.", "    this."}) {
        INFO("after " << receiver);
        auto [line, col] = pos_after(text, receiver);
        auto result = complete_at(analyzer, uri, line, col);
        CHECK(count_label(result, "a") == 1);
        CHECK(count_label(result, "b") == 1);
        CHECK(count_label(result, "t") == 1);
    }
    auto [line, col] = pos_after(text, "    super.");
    CHECK(has_label(complete_at(analyzer, uri, line, col), "a"));
    if (!vend.empty())
        std::filesystem::remove(vend);
}

// The base is the declaration `extends` names, not every class of that name.
TEST_CASE("completion: a same-named base is the one its package qualifier picks",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_same_name_pick.sv";
    const std::string text = "package other;\nclass agent;\n  int z;\nendclass\nendpackage\n" +
                             kVendAgent +
                             "package mine;\n"
                             "class agent extends vend::agent;\n  int b;\nendclass\n"
                             "class top_agent extends agent;\n  int c;\nendclass\n"
                             "endpackage\n"
                             "module m;\n  mine::top_agent h;\n  initial begin\n    h.\n  end\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "    h.");
    auto result = complete_at(analyzer, uri, line, col);
    CHECK(has_label(result, "a"));
    CHECK(has_label(result, "b"));
    CHECK(has_label(result, "c"));
    CHECK_FALSE(has_label(result, "z"));
}

// Which package an import brings the base from is not decided here, so every
// class of that name still counts, as it did before.
TEST_CASE("completion: an imported base two packages of the file declare keeps its members",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_imported_base.sv";
    const std::string text = "package pa;\nclass cfg;\n  int in_a;\nendclass\nendpackage\n"
                             "package pb;\nclass cfg;\n  int in_b;\nendclass\nendpackage\n"
                             "import pb::*;\n"
                             "class my_cfg extends cfg;\n"
                             "  function void f();\n    this.\n  endfunction\n"
                             "endclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "    this.");
    CHECK(has_label(complete_at(analyzer, uri, line, col), "in_b"));
}

// The usual UVM layout: `mine::agent` extends `vend::agent`, which extends a
// class of a third package.  Every level counts, wherever it is declared.
TEST_CASE("completion: members from above a same-named base come from other files too",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string root = "package r;\nclass root;\n  int rr;\nendclass\nendpackage\n";
    const std::string vend = "package vend;\nclass agent extends r::root;\n  int a;\nendclass\n"
                             "endpackage\n";
    const std::string uri = "file:///tmp/completion_above_same_name.sv";
    std::string text = kMineAgent;
    std::string at = "    x.";
    std::vector<std::string> closed;
    const auto close = [&](const std::string& name, const std::string& code) {
        closed.push_back(write_temp_sv_file("completion_above_" + name + ".sv", code).string());
    };

    SECTION("three open files") {
        analyzer.open("file:///tmp/completion_above_r.sv", root);
        analyzer.open("file:///tmp/completion_above_v.sv", vend);
    }
    SECTION("the other two closed") {
        close("r", root);
        close("v", vend);
    }
    SECTION("the pair in one file, the root closed") {
        text = vend + kMineAgent;
        close("r", root);
    }
    SECTION("the pair in one file, the root open") {
        text = vend + kMineAgent;
        analyzer.open("file:///tmp/completion_above_r.sv", root);
    }
    SECTION("a handle in a test file, all classes closed") {
        text = "module t;\n  mine::agent h;\n  initial begin\n    h.\n  end\nendmodule\n";
        at = "    h.";
        close("r", root);
        close("v", vend);
        close("m", kMineAgent);
    }
    SECTION("an argument in a test file, all classes closed") {
        text = "module t;\n  task f(mine::agent h);\n    h.\n  endtask\nendmodule\n";
        at = "    h.";
        close("r", root);
        close("v", vend);
        close("m", kMineAgent);
    }
    SECTION("this.") {
        at = "    this.";
        close("r", root);
        close("v", vend);
    }
    SECTION("super.") {
        at = "    super.";
        close("r", root);
        close("v", vend);
    }
    if (!closed.empty()) {
        analyzer.set_extra_files(closed);
        analyzer.wait_for_background_index_idle();
    }
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, at);
    const auto result = complete_at(analyzer, uri, line, col);
    CHECK(count_label(result, "rr") == 1);
    CHECK(count_label(result, "a") == 1);
    // `super.` reaches past the class's own members, though its base has its name.
    const int own = at == "    super." ? 0 : 1;
    CHECK(count_label(result, "b") == own);
    CHECK(count_label(result, "t") == own);
    for (const auto& path : closed)
        std::filesystem::remove(path);
}

TEST_CASE("completion: an unqualified base is the one of its own package", "[completion][handle]") {
    // `vend::agent extends base_c`: vend's, not the other package's.
    Analyzer analyzer;
    analyzer.open("file:///tmp/completion_own_base_a.sv",
                  "package other;\nclass base_c;\n  int z;\nendclass\nendpackage\n");
    analyzer.open("file:///tmp/completion_own_base_v.sv",
                  "package vend;\nclass top_c;\n  int tt;\nendclass\n"
                  "class base_c extends top_c;\n  int vb;\nendclass\n"
                  "class agent extends base_c;\n  int a;\nendclass\nendpackage\n");
    const std::string uri = "file:///tmp/completion_own_base_m.sv";
    analyzer.open(uri, kMineAgent);
    auto [line, col] = pos_after(kMineAgent, "    x.");
    const auto result = complete_at(analyzer, uri, line, col);
    for (const char* name : {"tt", "vb", "a", "b", "t"}) {
        INFO(name);
        CHECK(has_label(result, name));
    }
}

TEST_CASE("completion: a handle inherited from a same-named base, after this. and super.",
          "[completion][handle]") {
    const std::string vend = "package vend;\nclass cfg_c;\n  int k;\nendclass\n"
                             "class agent;\n  cfg_c cfg;\n  int a;\nendclass\nendpackage\n";
    for (const bool same_file : {true, false})
        for (const std::string receiver : {"this.cfg.", "super.cfg.", "cfg.", "x.cfg."}) {
            INFO(receiver << " one file: " << same_file);
            Analyzer analyzer;
            const std::string uri = "file:///tmp/completion_inherited_cfg.sv";
            std::string text = "package mine;\nclass agent extends vend::agent;\n  int b;\n"
                               "  task t(agent x);\n    " +
                               receiver + "\n  endtask\nendclass\nendpackage\n";
            if (same_file)
                text = vend + text;
            else
                analyzer.open("file:///tmp/completion_inherited_cfg_v.sv", vend);
            analyzer.open(uri, text);
            auto [line, col] = pos_after(text, "    " + receiver);
            const auto result = complete_at(analyzer, uri, line, col);
            CHECK(has_label(result, "k"));
            CHECK_FALSE(has_label(result, "a"));
        }
}

// The base an unqualified name means: an import counts before the file level.
TEST_CASE("completion: a base class is looked up scope by scope", "[completion][handle]") {
    Analyzer analyzer;
    const std::string pa = "package pa;\nclass cfg;\n  int a;\nendclass\nendpackage\n";
    const std::string z = "class cfg;\n  int z;\nendclass\n";
    const std::string my = "class my extends cfg;\n  int b;\n  task t(my x);\n    x.\n"
                           "  endtask\nendclass\n";
    std::string text;
    bool only_a = true;

    SECTION("a wildcard import") {
        text = z + pa + "package p;\nimport pa::*;\n" + my + "endpackage\n";
    }
    SECTION("an explicit import") {
        text = z + pa + "package p;\nimport pa::cfg;\n" + my + "endpackage\n";
    }
    SECTION("an import in a module header") {
        text = z + pa + "module p import pa::*; ();\n" + my + "endmodule\n";
    }
    SECTION("the imported package in another file") {
        analyzer.open("file:///tmp/completion_scopes_pa.sv", pa);
        text = z + "package p;\nimport pa::cfg;\n" + my + "endpackage\n";
    }
    SECTION("generate blocks") {
        text = "module m;\nif (1) begin : g1\n" + z + "end\nif (1) begin : g2\n"
               "class cfg;\n  int a;\nendclass\n" + my + "end\nendmodule\n";
    }
    SECTION("a generate block and its module") {
        text = "module m;\n" + z + "if (1) begin : g2\nclass cfg;\n  int a;\nendclass\n" + my +
               "end\nendmodule\n";
    }
    SECTION("$unit::") {
        text = "package p;\n" + z + "class my extends $unit::cfg;\n  int b;\n"
               "  task t(my x);\n    x.\n  endtask\nendclass\nendpackage\n";
        text = "class cfg;\n  int a;\nendclass\n" + text;
    }
    SECTION("a class of the enclosing class's own base") {
        only_a = false; // which one is not decided: both count
        text = z + "class o0;\nclass cfg;\n  int a;\nendclass\nendclass\nclass outer extends o0;\n" +
               my + "endclass\n";
    }
    const std::string uri = "file:///tmp/completion_scopes.sv";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "    x.");
    const auto result = complete_at(analyzer, uri, line, col);
    CHECK(has_label(result, "a"));
    CHECK(has_label(result, "b"));
    CHECK(has_label(result, "t"));
    if (only_a)
        CHECK_FALSE(has_label(result, "z"));
}

TEST_CASE("completion: a base at file level is found from inside a package",
          "[completion][handle]") {
    Analyzer analyzer;
    std::string text;
    SECTION("$unit:: past the package's own class of that name") {
        analyzer.open("file:///tmp/completion_unit_u.sv",
                      "class cfg extends p::top_c;\n  int a;\nendclass\n");
        text = "package p;\nclass top_c;\n  int k;\nendclass\nclass cfg extends $unit::cfg;\n";
    }
    SECTION("before a package nobody imports") {
        // `q` sorts before the file-level class and is as near.
        analyzer.open("file:///tmp/completion_unit_a.sv",
                      "package q;\nclass base_c;\n  int z;\nendclass\nendpackage\n");
        analyzer.open("file:///tmp/completion_unit_b.sv",
                      "class base_c extends top_c;\n  int a;\nendclass\n"
                      "class top_c;\n  int k;\nendclass\n");
        analyzer.open("file:///tmp/completion_unit_v.sv",
                      "package vend;\nclass cfg extends base_c;\n  int v;\nendclass\nendpackage\n");
        text = "package p;\nclass cfg extends vend::cfg;\n";
    }
    text += "  int b;\n  task t(cfg x);\n    x.\n  endtask\nendclass\nendpackage\n";
    const std::string uri = "file:///tmp/completion_unit.sv";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "    x.");
    const auto result = complete_at(analyzer, uri, line, col);
    CHECK(has_label(result, "k"));
    CHECK(has_label(result, "a"));
    CHECK(has_label(result, "b"));
}

// What stands before `::` does not declare the class itself: where it comes from
// is not followed, so a class of that name in the file still counts.
TEST_CASE("completion: a base whose qualifier only passes it on keeps its members",
          "[completion][handle]") {
    std::string text;
    SECTION("a package that exports another's") {
        text = "package p1;\nclass base;\n  int a;\nendclass\nendpackage\n"
               "package p2;\nimport p1::*;\nexport p1::*;\nendpackage\n"
               "package p3;\nclass d extends p2::base;\n";
    }
    SECTION("a class that inherits it") {
        text = "class o0;\nclass in;\n  int a;\nendclass\nendclass\n"
               "class outer extends o0;\nendclass\npackage p3;\nclass d extends outer::in;\n";
    }
    SECTION("a typedef of the class that declares it") {
        text = "class o0 #(int W = 1);\nclass in;\n  int a;\nendclass\nendclass\n"
               "typedef o0 #(2) o2;\npackage p3;\nclass d extends o2::in;\n";
    }
    text += "  int b;\n  task t(d x);\n    x.\n  endtask\nendclass\nendpackage\n";

    Analyzer analyzer;
    const auto file = write_temp_sv_file("completion_passed_on.sv", text);
    analyzer.set_extra_files({file.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(file);
    analyzer.open(uri, text);
    analyzer.wait_for_background_index_idle();

    auto [line, col] = pos_after(text, "    x.");
    const auto result = complete_at(analyzer, uri, line, col);
    CHECK(count_label(result, "a") == 1);
    CHECK(count_label(result, "b") == 1);
    CHECK(count_label(result, "t") == 1);
    std::filesystem::remove(file);
}

// `this.k.` where `k` has no members to offer must not list the class instead.
TEST_CASE("completion: a hop after this. or super. that is no handle offers nothing",
          "[completion][handle]") {
    const std::string members = "  int marker;\n  rand int r;\n"
                                "  constraint legal_c { r > 0; }\n"
                                "  covergroup cg;\n    coverpoint r;\n  endgroup\n"
                                "  function int fn();\n  endfunction\n";
    const auto expect_nothing = [&](const std::string& base, const std::string& text,
                                    const std::string& typed) {
        INFO("after " << typed << (base.empty() ? ", one file" : ", two files"));
        Analyzer analyzer;
        std::vector<std::filesystem::path> files;
        const auto list = [&](const std::string& name, const std::string& code) {
            files.push_back(write_temp_sv_file("completion_hop_" + name + ".sv", code));
        };
        if (!base.empty())
            list("base", base);
        list("user", text);
        std::vector<std::string> names;
        for (const auto& file : files)
            names.push_back(file.string());
        analyzer.set_extra_files(names);
        analyzer.wait_for_background_index_idle();
        const std::string uri = uri_from_path(files.back());
        analyzer.open(uri, text);
        analyzer.wait_for_background_index_idle();
        auto [line, col] = pos_after(text, typed);
        const auto result = complete_at(analyzer, uri, line, col);
        CHECK(result.items.empty());
        for (const auto& file : files)
            std::filesystem::remove(file);
    };
    const auto method = [](const std::string& use) {
        return "  function void f();\n    " + use + "\n  endfunction\nendclass\n";
    };
    const std::string base = "class base_c;\n" + members + "endclass\n";
    const std::string derived = "class user_c extends base_c;\n  int own;\n";

    for (const std::string x : {"legal_c", "cg", "fn", "typo"}) {
        expect_nothing("", "class user_c;\n" + members + method("this." + x + "."),
                       "this." + x + ".");
        for (const std::string handle : {"this.", "super."}) {
            const std::string typed = handle + x + ".";
            expect_nothing("", base + derived + method(typed), typed);
            expect_nothing(base, derived + method(typed), typed);
        }
    }
    // As written in OpenTitan's sequences.
    expect_nothing("", "class user_c;\n" + members + method("this.legal_c.constraint_mode(0);"),
                   "this.legal_c.");
    // No base: neither a list nor keywords.
    expect_nothing("", "class user_c;\n" + members + method("super.typo."), "super.typo.");
    expect_nothing("", "class user_c;\n" + members + method("super."), "super.");
}

namespace {

/// Labels offered after @p typed in @p asked, a file of the project like
/// @p files.
CompletionList complete_in_project(const std::vector<std::string>& files, const std::string& asked,
                                   const std::string& typed) {
    Analyzer analyzer;
    std::vector<std::string> paths;
    for (const auto& code : files)
        paths.push_back(write_temp_sv_file("completion_project_" + std::to_string(paths.size()) +
                                               ".sv",
                                           code)
                            .string());
    const auto file = write_temp_sv_file("completion_project_asked.sv", asked);
    paths.push_back(file.string());
    analyzer.set_extra_files(paths);
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(file);
    analyzer.open(uri, asked);
    analyzer.wait_for_background_index_idle();
    auto [line, col] = pos_after(asked, typed);
    auto result = complete_at(analyzer, uri, line, col);
    for (const auto& path : paths)
        std::filesystem::remove(path);
    return result;
}

const std::string kRootPackage = "package r;\nclass root;\n  int rr;\nendclass\nendpackage\n";

} // namespace

TEST_CASE("completion: a listed file's own index entry adds no other class of the base's name",
          "[completion][handle]") {
    const auto result = complete_in_project(
        {},
        "class cfg;\n  int z;\nendclass\npackage pa;\nclass cfg;\n  int a;\nendclass\nendpackage\n"
        "package p;\nimport pa::*;\nclass my extends cfg;\n  int b;\n  task t(my x);\n    x.\n"
        "  endtask\nendclass\nendpackage\n",
        "    x.");
    CHECK(has_label(result, "a"));
    CHECK(has_label(result, "b"));
    CHECK_FALSE(has_label(result, "z"));
}

TEST_CASE("completion: super. in a listed file past a base of the class's own name",
          "[completion][handle]") {
    const auto result = complete_in_project({kVendAgent}, kMineAgent, "    super.");
    CHECK(has_label(result, "a"));
    CHECK_FALSE(has_label(result, "b"));
    CHECK_FALSE(has_label(result, "t"));
}

TEST_CASE("completion: the package written for an argument picks its class", "[completion][handle]") {
    // Two agents; only zz's has a base, in a third file.
    const std::string task = "task f(zz::agent h);\n    h.\nendtask\n";
    std::string text;
    SECTION("in a module") { text = "module t;\n" + task + "endmodule\n"; }
    SECTION("at file level") { text = task; }
    const auto result = complete_in_project(
        {"package aa;\nclass agent;\n  int a;\nendclass\nendpackage\n", kRootPackage,
         "package zz;\nclass agent extends r::root;\n  int z;\nendclass\nendpackage\n"},
        text, "    h.");
    CHECK(has_label(result, "z"));
    CHECK(has_label(result, "rr"));
}

TEST_CASE("completion: an inherited field's type is read where the field is declared",
          "[completion][handle]") {
    // `cfg_c cfg;` of vend::agent is vend's cfg_c, though mine has one too.
    const auto result = complete_in_project(
        {kRootPackage, "package vend;\nclass cfg_c extends r::root;\n  int k;\nendclass\n"
                       "class agent;\n  cfg_c cfg;\nendclass\nendpackage\n"},
        "package mine;\nclass cfg_c;\n  int own;\nendclass\n"
        "class my_agent extends vend::agent;\n  task t();\n    cfg.\n  endtask\nendclass\n"
        "endpackage\n",
        "    cfg.");
    CHECK(has_label(result, "k"));
    CHECK(has_label(result, "rr"));
}

TEST_CASE("completion: an explicit import counts before a wildcard in another file",
          "[completion][handle]") {
    const auto result = complete_in_project(
        {"package qa;\nclass cfg;\n  int a;\nendclass\nendpackage\n", kRootPackage,
         "package qb;\nclass cfg extends r::root;\n  int c;\nendclass\nendpackage\n",
         "package p;\nimport qa::*;\nimport qb::cfg;\nclass my extends cfg;\n  int b;\nendclass\n"
         "endpackage\n"},
        "module t;\n  p::my h;\n  initial begin\n    h.\n  end\nendmodule\n", "    h.");
    CHECK(has_label(result, "b"));
    CHECK(has_label(result, "c"));
    CHECK(has_label(result, "rr"));
}

// Broken code, not a reason to recurse for ever.
TEST_CASE("completion: a cycle of base classes ends", "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_base_cycle.sv";
    std::string text;

    SECTION("a class extends itself") {
        text = "class x_c extends x_c;\n  int one;\n  int two;\n  x_c h;\n"
               "  function void f();\n    h.\n  endfunction\nendclass\n";
    }
    SECTION("two classes extend each other") {
        text = "class x_c extends y_c;\n  int one;\n  x_c h;\n"
               "  function void f();\n    h.\n  endfunction\nendclass\n"
               "class y_c extends x_c;\n  int two;\nendclass\n";
    }
    SECTION("two packages' classes of one name extend each other") {
        text = "package pa;\nclass x_c extends pb::x_c;\n  int one;\n  x_c h;\n"
               "  function void f();\n    h.\n  endfunction\nendclass\nendpackage\n"
               "package pb;\nclass x_c extends pa::x_c;\n  int two;\nendclass\nendpackage\n";
    }
    SECTION("the same in two files") {
        text = "package pa;\nclass x_c extends pb::x_c;\n  int one;\n  x_c h;\n"
               "  function void f();\n    h.\n  endfunction\nendclass\nendpackage\n";
        analyzer.open("file:///tmp/completion_base_cycle_b.sv",
                      "package pb;\nclass x_c extends pa::x_c;\n  int two;\nendclass\nendpackage\n");
    }
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "    h.");
    auto result = complete_at(analyzer, uri, line, col);
    CHECK(count_label(result, "one") == 1);
    CHECK(count_label(result, "two") == 1);
}

// Two projects each declare `mid_c`, with different bases.  The climb takes the
// `mid_c` nearest the asking file -- ranked, not filtered -- in both directions.
TEST_CASE("completion: a split hierarchy climbs the asking project's same-name class",
          "[completion][handle][module-proximity]") {
    namespace fs = std::filesystem;
    auto root = fs::temp_directory_path() / "lazyverilog-completion-split-rank";
    fs::remove_all(root);
    const auto write = [&](const std::string& relative, const std::string& text) {
        const auto path = root / relative;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        return fs::canonical(path);
    };
    write("chip_a/lazyverilog.toml", "[design]\n");
    write("chip_b/lazyverilog.toml", "[design]\n");
    std::vector<std::string> files;
    for (const std::string chip : {"a", "b"}) {
        files.push_back(write("chip_" + chip + "/mid.sv",
                              "class mid_c extends root_" + chip + ";\nendclass\n").string());
        files.push_back(write("chip_" + chip + "/root.sv",
                              "class root_" + chip + ";\n  int " + chip + "_field;\nendclass\n")
                            .string());
    }

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files(files);
    analyzer.wait_for_background_index_idle();

    const std::string text = "class user_c;\n  mid_c h;\n  function void f();\n    h.\n"
                             "  endfunction\nendclass\n";
    auto [line, col] = pos_after(text, "    h.");
    for (const std::string chip : {"a", "b"}) {
        const auto uri = uri_from_path(write("chip_" + chip + "/user.sv", text));
        analyzer.open(uri, text);
        auto result = complete_at(analyzer, uri, line, col);
        INFO("asking from chip_" << chip);
        CHECK(has_label(result, chip + "_field"));
        CHECK_FALSE(has_label(result, (chip == "a" ? "b" : "a") + std::string("_field")));
        analyzer.close(uri);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// The editor sends completion right behind the didChange that typed the `.`,
// while the reparse that change started is still running.  The parse worker is
// held so the request really lands in that window, then released while the
// request waits.  The budget is far longer than the release delay, so the
// outcome does not depend on scheduling.
static lsTextDocumentPositionParams completion_params_after(const std::string& uri,
                                                            const std::string& text,
                                                            const std::string& needle) {
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    auto [line, col] = pos_after(text, needle);
    params.position = lsPosition(line, col);
    return params;
}

TEST_CASE("completion: a member access typed just now waits for its parse",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_edit_in_flight.sv";
    const std::string before = "class item_c;\n  int max_len;\nendclass\n"
                               "module top;\n  item_c p;\n  initial begin\n  end\nendmodule\n";
    analyzer.open(uri, before);
    std::string after = before;
    after.insert(after.find("  end\n"), "    p.\n");
    const auto params = completion_params_after(uri, after, "    p.");

    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, after);
    REQUIRE(analyzer.get_state(uri)->tree == nullptr);
    std::thread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        analyzer.set_parse_paused(false);
    });

    auto state = completion_document_state(analyzer, params, std::chrono::seconds(30));
    release.join();
    REQUIRE(state != nullptr);
    CHECK(state->tree != nullptr);
    CHECK(state->text == after);

    auto result = complete(params, state, analyzer, DesignConfig{});
    CHECK(has_label(result, "max_len"));
    CHECK_FALSE(has_label(result, "module"));
}

// nvim-cmp asks on every identifier keystroke and requests are answered one at
// a time: an identifier context must answer from the placeholder at once.  The
// parse stays held for the whole call, so a wait would sit out the budget.
TEST_CASE("completion: plain identifier typing does not wait for the parse",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_edit_identifier.sv";
    const std::string before = "module top;\n  int max_len;\nendmodule\n";
    analyzer.open(uri, before);
    std::string after = before;
    after.insert(after.find("endmodule"), "  ma\n");
    const auto params = completion_params_after(uri, after, "  ma");

    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, after);
    const auto start = std::chrono::steady_clock::now();
    auto state = completion_document_state(analyzer, params, std::chrono::seconds(30));
    const auto waited = std::chrono::steady_clock::now() - start;
    analyzer.set_parse_paused(false);
    REQUIRE(state != nullptr);
    CHECK(state->tree == nullptr);
    CHECK(state->text == after);
    CHECK(waited < std::chrono::seconds(10));
}

// A parse that does not land in time must not answer from the previous text:
// it does not have the `.` the user just typed.
TEST_CASE("completion: an edit whose parse is late answers from the current text",
          "[completion][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_edit_late_parse.sv";
    analyzer.open(uri, "module top;\nendmodule\n");
    const std::string after = "module top;\n  x.\nendmodule\n";
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, after);
    auto state = completion_document_state(analyzer, completion_params_after(uri, after, "  x."),
                                           std::chrono::milliseconds(10));
    analyzer.set_parse_paused(false);
    REQUIRE(state != nullptr);
    CHECK(state->text == after);
}

TEST_CASE("completion: MemberAccess resolves typedef struct variable type", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_struct_var_type.sv";
    const std::string text =
        "typedef struct packed {\n"
        "    logic [7:0] addr;\n"
        "    logic       valid;\n"
        "} packet_t;\n"
        "module top;\n"
        "    packet_t pkt;\n"
        "    initial pkt.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 6, 16);

    CHECK(has_label(result, "addr"));
    CHECK(has_label(result, "valid"));
}

TEST_CASE("completion: MemberAccess includes inherited class members", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_inherited.sv";
    const std::string text =
        "class base_cfg;\n"
        "    int base_depth;\n"
        "    function void base_apply();\n"
        "    endfunction\n"
        "endclass\n"
        "class child_cfg extends base_cfg;\n"
        "    int child_depth;\n"
        "endclass\n"
        "module top;\n"
        "    child_cfg cfg;\n"
        "    initial cfg.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 10, 16);
    CHECK(has_label(result, "base_depth"));
    CHECK(has_label(result, "base_apply"));
    CHECK(has_label(result, "child_depth"));
}

TEST_CASE("completion: MemberAccess inherits through a qualified parameterized base",
          "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_inherited_qualified.sv";
    // The `extends` clause is indexed verbatim, so a package qualifier and
    // parameter overrides must not hide the base class members.
    const std::string text =
        "package cfg_pkg;\n"
        "    class base_cfg #(int W = 8);\n"
        "        int base_depth;\n"
        "    endclass\n"
        "endpackage\n"
        "class child_cfg extends cfg_pkg::base_cfg #(16);\n"
        "    int child_depth;\n"
        "endclass\n"
        "module top;\n"
        "    child_cfg cfg;\n"
        "    initial cfg.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 10, 16);
    CHECK(has_label(result, "base_depth"));
    CHECK(has_label(result, "child_depth"));
}

TEST_CASE("completion: MemberAccess resolves a package-qualified declared type",
          "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_qualified_decl.sv";
    // The qualifier sits on the variable declaration rather than on an
    // `extends` clause, so the receiver's type must survive qualification.
    const std::string text =
        "package cfg_pkg;\n"
        "    class base_cfg #(int W = 8);\n"
        "        int base_depth;\n"
        "    endclass\n"
        "endpackage\n"
        "module top;\n"
        "    cfg_pkg::base_cfg #(16) cfg;\n"
        "    initial cfg.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 7, 16);
    CHECK(has_label(result, "base_depth"));
}

TEST_CASE("completion: MemberAccess includes interface signals and modports", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_interface.sv";
    const std::string text =
        "interface bus_if;\n"
        "    logic valid;\n"
        "    logic ready;\n"
        "    modport master(output valid, input ready);\n"
        "endinterface\n"
        "module top;\n"
        "    bus_if bus();\n"
        "    initial bus.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 7, 16);
    CHECK(has_label(result, "valid"));
    CHECK(has_label(result, "ready"));
    CHECK(has_label(result, "master"));
}

TEST_CASE("completion: MemberAccess resolves a virtual-interface class field",
          "[completion]") {
    // A `virtual` interface handle field's DataTypeSyntax text includes the
    // `virtual` keyword ahead of the interface name (`virtual bus_if`), and
    // the field itself is filed under ClassEntry.fields rather than
    // index.values.  Both had to be handled for member access on the field
    // from within one of the class's own methods to resolve at all -- the
    // same shape as a UVM component reading a virtual interface out of
    // uvm_config_db and then accessing it from a later method.
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_virtual_iface_field.sv";
    const std::string text =
        "interface bus_if;\n"
        "    logic valid;\n"
        "    logic ready;\n"
        "endinterface\n"
        "class driver;\n"
        "    virtual bus_if vif;\n"
        "    function void run();\n"
        "        vif.\n"
        "    endfunction\n"
        "endclass\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 7, 12);
    CHECK(has_label(result, "valid"));
    CHECK(has_label(result, "ready"));
}

TEST_CASE("completion: clocking block and its clockvars through a closed interface",
          "[completion][clocking]") {
    // The interface lives in a closed file, so only its shard can say that
    // `drv_cb` is a clocking block and which signals it declares.
    const auto iface = write_temp_sv_file("completion_clocking_iface.sv",
                                          "interface cb_bus_if (input logic clk);\n"
                                          "  logic valid;\n"
                                          "  logic ready;\n"
                                          "  clocking drv_cb @(posedge clk);\n"
                                          "    output valid;\n"
                                          "    input  ready;\n"
                                          "  endclocking\n"
                                          "endinterface\n");
    Analyzer analyzer;
    analyzer.set_extra_files({iface.string()});
    analyzer.wait_for_background_index_idle();

    // One incomplete access per buffer: a bare `vif.` line would parse
    // together with the next one.
    const auto user = [](const std::string& access) {
        return "class cb_driver;\n"
               "  virtual cb_bus_if vif;\n"
               "  task run();\n"
               "    " + access + "\n"
               "  endtask\n"
               "endclass\n";
    };
    const std::string uri = "file:///tmp/completion_clocking_user.sv";
    analyzer.open(uri, user("vif."));
    auto members = complete_at(analyzer, uri, 3, 8);
    CHECK(has_label(members, "drv_cb"));
    CHECK(has_label(members, "valid"));

    const std::string uri2 = "file:///tmp/completion_clocking_user2.sv";
    analyzer.open(uri2, user("vif.drv_cb."));
    auto clockvars = complete_at(analyzer, uri2, 3, 15);
    CHECK(has_label(clockvars, "ready"));
    CHECK(has_label(clockvars, "valid"));
    CHECK_FALSE(has_label(clockvars, "drv_cb"));

    std::filesystem::remove(iface);
}

TEST_CASE("completion: EventControl suggests local signals", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_event_control.sv";
    const std::string text =
        "module top;\n"
        "    logic clk;\n"
        "    logic rst_n;\n"
        "    always_ff @(posedge \n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 24);

    CHECK(has_label(result, "clk"));
    CHECK(has_label(result, "rst_n"));
}

TEST_CASE("completion: a parenthesis in a comment closes no event control", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_event_control_comment.sv";
    // $display is offered where any name may stand, and not in an event control.
    const auto offers_display = [&](const std::string& line) {
        analyzer.open(uri, "module top;\n    logic clk;\n" + line + "\nendmodule\n");
        const auto result = complete_at(analyzer, uri, 2, int(line.size()));
        CHECK(has_label(result, "clk"));
        return has_label(result, "$display");
    };
    CHECK(offers_display("    initial x = (1 + "));
    CHECK_FALSE(offers_display("    always @(posedge clk or "));
    CHECK_FALSE(offers_display("    always @(posedge clk /* (a) ) */ or "));
    CHECK_FALSE(offers_display("    always @(f(\"\"\"a\" )\"\"\") or "));
    CHECK(offers_display("    always /* @( */ x = 1 + "));
}

TEST_CASE("completion: a system name is offered wherever a value or a statement stands",
          "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_system_names.sv";
    const auto at = [&](const std::string& before, const std::string& line,
                        const std::string& after) {
        analyzer.open(uri, before + line + after);
        return complete_at(analyzer, uri, int(std::ranges::count(before, '\n')), int(line.size()));
    };
    const std::string module = "module top #(parameter N = 4) (input logic [7:0] d);\n";
    const auto end = "\nendmodule\n";

    for (const std::string line :
         {"    localparam int W = $cl", "    logic [$cl", "    assign x = $cl",
          "    initial x = $cl", "    if ($cl", "    child #(.W($cl"}) {
        INFO(line);
        const auto result = at(module, line, end);
        REQUIRE(result.items.size() > 0);
        const auto& best = result.items.front();
        CHECK(best.label == "$clog2");
        // The `$` that is typed is replaced too.
        REQUIRE(best.textEdit);
        CHECK(best.textEdit->newText == "$clog2");
        CHECK(best.textEdit->range.start.character == int(line.size()) - 3);
        CHECK(best.textEdit->range.end.character == int(line.size()));
    }
    CHECK(has_label(at("class c;\n", "    constraint k { $count", " }\nendclass\n"), "$countones"));

    // `$` offers nothing else, and each is one that slang knows.
    const auto all = at(module, "    localparam int W = $", end);
    CHECK(all.items.size() > 100);
    for (const auto& item : all.items) {
        INFO(item.label);
        CHECK(slang::parsing::parseKnownSystemName(item.label) !=
              slang::parsing::KnownSystemName::Unknown);
    }

    // With nothing typed the keywords and the names in scope come first.
    const auto blank = at(module, "    initial if (", end);
    const auto place = [&](std::string_view label) {
        return std::ranges::find(blank.items, label, &lsCompletionItem::label) -
               blank.items.begin();
    };
    CHECK(place("inside") < place("$bits"));
    CHECK(place("d") < place("$bits"));
    CHECK(place("$bits") < long(blank.items.size()));
}

TEST_CASE("completion: new offers what is in reach, a class as it is written", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_new_expr.sv";
    const std::string text =
        "class pkt_cfg;\n"
        "endclass\n"
        "module top;\n"
        "    initial begin\n"
        "        automatic pkt_cfg cfg = new \n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    // A handle to copy, or a class whose typed constructor is called: no `pkt_cfg::new`
    // behind a `new` that is written.
    auto result = complete_at(analyzer, uri, 4, 36);
    CHECK(has_label(result, "pkt_cfg"));
    for (const auto& item : result.items)
        CHECK_FALSE((item.insertText && item.insertText->find("::new") != std::string::npos));
}

// A base class almost never lives in the file that extends it — a child in the
// live buffer extending a base in a closed filelist file is the ordinary shape
// of UVM and of any layered testbench.  Generic identifier completion
// deliberately stays local (see "avoids extra-file modules" below), so
// `extends` has to be its own context that consults the project index, the way
// `new` and `pkg::` already do.
TEST_CASE("completion: extends offers a base class from a closed project file", "[completion]") {
    const auto base_path =
        std::filesystem::temp_directory_path() / "completion_extends_base.sv";
    {
        std::ofstream out(base_path);
        REQUIRE(out.good());
        out << "class lib_base_cfg;\n    int depth;\nendclass\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({base_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_extends_child.sv";
    const std::string text = "class child_cfg extends lib_base_cfg\nendclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "extends lib_base_cfg");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "lib_base_cfg"));

    std::filesystem::remove(base_path);
}

TEST_CASE("completion: extends still offers a base class from the same file", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_extends_local.sv";
    const std::string text =
        "class local_base;\n"
        "    int depth;\n"
        "endclass\n"
        "class local_child extends local_base\n"
        "endclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "extends local_base");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "local_base"));
}

// Only a class name is legal after `extends`, so the modules and keywords that
// generic identifier completion offers would be pure noise here.
TEST_CASE("completion: extends offers neither modules nor keywords", "[completion]") {
    const auto extra_path =
        std::filesystem::temp_directory_path() / "completion_extends_module.sv";
    {
        std::ofstream out(extra_path);
        REQUIRE(out.good());
        out << "module m_extends_adder(input logic i_a);\nendmodule\n"
               "class ext_only_cfg;\nendclass\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_extends_noise.sv";
    const std::string text = "class noise_child extends \nendclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "extends ");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "ext_only_cfg"));
    CHECK_FALSE(has_label(result, "m_extends_adder"));
    CHECK_FALSE(has_label(result, "always_comb"));
    CHECK_FALSE(has_label(result, "endclass"));
}

TEST_CASE("completion: implements offers an interface class from a closed project file",
          "[completion]") {
    const auto proto_path =
        std::filesystem::temp_directory_path() / "completion_implements_proto.sv";
    {
        std::ofstream out(proto_path);
        REQUIRE(out.good());
        out << "interface class lib_proto_if;\n"
               "    pure virtual function void run();\n"
               "endclass\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({proto_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_implements_child.sv";
    const std::string text = "class impl_cfg implements lib_proto_if\nendclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "implements lib_proto_if");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "lib_proto_if"));

    std::filesystem::remove(proto_path);
}

// A qualified base is a more precise question than "some class somewhere", and
// PackageScope already answers it.  Pin that `extends` detection does not steal
// the qualified spelling away from it.
TEST_CASE("completion: a qualified extends base still resolves through package scope",
          "[completion]") {
    const auto pkg_path =
        std::filesystem::temp_directory_path() / "completion_extends_pkg.sv";
    {
        std::ofstream out(pkg_path);
        REQUIRE(out.good());
        out << "package base_cfg_pkg;\n"
               "  class pkg_base_cfg;\n"
               "    int depth;\n"
               "  endclass\n"
               "endpackage\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_extends_qualified.sv";
    const std::string text = "class qual_child extends base_cfg_pkg::\nendclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "extends base_cfg_pkg::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "pkg_base_cfg"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: snippet items included in identifier context", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_snippet.sv";
    analyzer.open(uri, "module top;\n    al\nendmodule\n");

    auto result = complete_at(analyzer, uri, 1, 6);

    // Structural snippets should appear
    CHECK(has_label(result, "always_ff"));
    CHECK(has_label(result, "always_comb"));
}

TEST_CASE("completion: degradation never returns empty for identifier context", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_degrade.sv";
    // Malformed file — should still return keywords
    analyzer.open(uri, "xyzzy blorp (\n");

    auto result = complete_at(analyzer, uri, 0, 0);
    CHECK(!result.items.empty());
}

TEST_CASE("completion: generic identifier completion avoids extra-file modules", "[completion]") {
    const auto extra_path =
        std::filesystem::temp_directory_path() / "completion_scope_extra.sv";
    {
        std::ofstream out(extra_path);
        out << "module m_extra_adder(input logic i_a);\nendmodule\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({extra_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_scope_local.sv";
    // m_local_adder declared in the open document
    const std::string text =
        "module m_local_adder(input logic i_a);\nendmodule\n"
        "module top;\n"
        "    m\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 3, 5);

    // Generic identifier completion should stay local.  Extra-file modules are
    // used by narrower project-wide contexts such as named-port completion, not
    // by every ordinary identifier popup while typing on HPC/shared filesystems.
    REQUIRE(has_label(result, "m_local_adder"));
    CHECK_FALSE(has_label(result, "m_extra_adder"));

    std::filesystem::remove(extra_path);
}

TEST_CASE("completion: `include offers svh from extra files", "[completion]") {
    const auto header_path =
        std::filesystem::temp_directory_path() / "my_params.svh";
    {
        std::ofstream out(header_path);
        out << "// header\n";
    }

    Analyzer analyzer;
    analyzer.set_extra_files({header_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_file.sv";
    // `include " triggers IncludeFile context
    const std::string text = "module top;\nendmodule\n`include \"\n";
    analyzer.open(uri, text);

    // Line 2: "`include \""  → col 10 (after the quote)
    auto result = complete_at(analyzer, uri, 2, 10);

    CHECK(has_label(result, "my_params.svh"));
    // .sv files should NOT appear (only .svh/.vh)
    CHECK(!has_label(result, "completion_file.sv"));

    std::filesystem::remove(header_path);
}

TEST_CASE("completion: `include offers the filelist's own header extensions",
          "[completion]") {
    // #215: [design].header_extensions decides what `include completion offers.
    const auto dir = std::filesystem::temp_directory_path() / "lv_completion_header_ext";
    std::filesystem::create_directories(dir);
    const auto custom = dir / "regs.vinc";
    const auto standard = dir / "defs.svh";
    for (const auto& path : {custom, standard})
        std::ofstream(path) << "// header\n";

    Analyzer analyzer;
    analyzer.set_extra_files({custom.string(), standard.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_header_ext.sv";
    analyzer.open(uri, "module top;\nendmodule\n`include \"\n");

    const auto defaults = complete_at(analyzer, uri, 2, 10);
    CHECK(has_label(defaults, "defs.svh"));
    CHECK_FALSE(has_label(defaults, "regs.vinc"));

    DesignConfig design;
    design.header_extensions = {".vinc"};
    const auto configured = complete_at(analyzer, uri, 2, 10, design);
    CHECK(has_label(configured, "regs.vinc"));
    CHECK_FALSE(has_label(configured, "defs.svh"));

    std::filesystem::remove_all(dir);
}

// ── Member access across the open-buffer / project-shard boundary ─────────────

// One package holding the shapes a UVM-style testbench inherits from: a base
// class with an extern method, a class used as a handle type, and a base class
// that owns a handle its subclasses use.
static const std::string kPackageClassLibraryFixture = R"(package tb_pkg;
    class base_obj;
        int base_field;
        extern virtual function void base_method();
    endclass

    class phase_obj;
        extern virtual function void raise_objection();
        function void inline_method();
        endfunction
    endclass

    class driver_base extends base_obj;
        phase_obj port_handle;
    endclass
endpackage
)";

TEST_CASE("completion: inherited members come from a base class in an imported package",
          "[completion][class]") {
    Analyzer analyzer;
    const auto pkg_path =
        write_temp_sv_file("lazyverilog_completion_pkg_class_lib.sv", kPackageClassLibraryFixture);
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_pkg_inherited.sv";
    const std::string text = "import tb_pkg::*;\n"
                             "class my_drv extends base_obj;\n"
                             "    int own_field;\n"
                             "endclass\n"
                             "module top;\n"
                             "    my_drv drv;\n"
                             "    initial drv.own_field = 0;\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "drv.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "own_field"));
    // The base class is declared in the package file, so it is only reachable
    // through the project shard.
    CHECK(has_label(result, "base_field"));
    // ...and it is declared extern, the style UVM uses almost everywhere.
    CHECK(has_label(result, "base_method"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: a subroutine argument typed by a package class offers its members",
          "[completion][class]") {
    Analyzer analyzer;
    const auto pkg_path =
        write_temp_sv_file("lazyverilog_completion_pkg_class_arg.sv", kPackageClassLibraryFixture);
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_pkg_arg.sv";
    const std::string text = "import tb_pkg::*;\n"
                             "class my_drv;\n"
                             "    task run(phase_obj arg_phase);\n"
                             "        arg_phase.inline_method();\n"
                             "    endtask\n"
                             "endclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "arg_phase.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "inline_method"));
    CHECK(has_label(result, "raise_objection"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: an inherited field resolves its own declared type",
          "[completion][class]") {
    Analyzer analyzer;
    const auto pkg_path =
        write_temp_sv_file("lazyverilog_completion_pkg_class_field.sv", kPackageClassLibraryFixture);
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_pkg_inherited_field.sv";
    // `port_handle` is declared by driver_base, which the current file does not
    // contain, so its type is only knowable through the project shard.
    const std::string text = "import tb_pkg::*;\n"
                             "class my_drv extends driver_base;\n"
                             "    task run();\n"
                             "        port_handle.inline_method();\n"
                             "    endtask\n"
                             "endclass\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "port_handle.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "inline_method"));
    CHECK(has_label(result, "raise_objection"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: member access inside a macro argument keeps its context",
          "[completion][macro]") {
    Analyzer analyzer;

    const std::string uri = "file:///tmp/completion_macro_arg_member.sv";
    const std::string text = "`define LOG(MSG) $display(MSG)\n"
                             "class item;\n"
                             "    int addr;\n"
                             "    int data;\n"
                             "endclass\n"
                             "module top;\n"
                             "    item it;\n"
                             "    initial `LOG($sformatf(\"%0d\", it.addr));\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "it.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "addr"));
    CHECK(has_label(result, "data"));
    // A macro argument must not degrade into the generic identifier list.
    CHECK_FALSE(has_label(result, "top"));
}

TEST_CASE("completion: a macro-generated typedef works as a scope", "[completion][macro]") {
    Analyzer analyzer;

    const std::string uri = "file:///tmp/completion_macro_typedef_scope.sv";
    // The shape `uvm_object_utils` expands to: a typedef, generated by a macro,
    // naming a parameterized class whose static members are what users call.
    const std::string text = "`define UTILS(T) typedef registry #(T) type_id;\n"
                             "class registry #(type T = int);\n"
                             "    static function T create();\n"
                             "    endfunction\n"
                             "    static function void set_override();\n"
                             "    endfunction\n"
                             "endclass\n"
                             "class my_item;\n"
                             "    `UTILS(my_item)\n"
                             "endclass\n"
                             "module top;\n"
                             "    initial my_item::type_id::create();\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "my_item::type_id::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "create"));
    CHECK(has_label(result, "set_override"));
}

TEST_CASE("completion: a class-scoped typedef in a closed file works as a scope",
          "[completion]") {
    const auto pkg_path = write_temp_sv_file("lazyverilog_completion_closed_type_id.sv",
                                             "package type_pkg;\n"
                                             "    class registry #(type T = int);\n"
                                             "        static function T create();\n"
                                             "        endfunction\n"
                                             "        static function void set_override();\n"
                                             "        endfunction\n"
                                             "    endclass\n"
                                             "    class my_item;\n"
                                             "        typedef registry #(my_item) type_id;\n"
                                             "    endclass\n"
                                             "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    // The package file stays closed, so both the typedef and the class it names
    // are reachable only through SyntaxIndex shards.
    const std::string uri = "file:///tmp/completion_closed_type_id_use.sv";
    const std::string text = "import type_pkg::*;\n"
                             "module top;\n"
                             "    initial my_item::type_id::create();\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "my_item::type_id::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "create"));
    CHECK(has_label(result, "set_override"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: a class-scoped typedef resolves under its own qualifier",
          "[completion]") {
    // Every class declares a typedef named `type_id`; only the qualifier says
    // which one `type_id::` means.
    const auto pkg_path = write_temp_sv_file("lazyverilog_completion_type_id_qualifier.sv",
                                             "package type_pkg;\n"
                                             "    class reg_a #(type T = int);\n"
                                             "        static function void from_a();\n"
                                             "        endfunction\n"
                                             "    endclass\n"
                                             "    class reg_b #(type T = int);\n"
                                             "        static function void from_b();\n"
                                             "        endfunction\n"
                                             "    endclass\n"
                                             "    class item_a;\n"
                                             "        typedef reg_a #(item_a) type_id;\n"
                                             "    endclass\n"
                                             "    class item_b;\n"
                                             "        typedef reg_b #(item_b) type_id;\n"
                                             "    endclass\n"
                                             "endpackage\n");

    Analyzer analyzer;
    analyzer.set_extra_files({pkg_path.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri = "file:///tmp/completion_type_id_qualifier_use.sv";
    const std::string text = "import type_pkg::*;\n"
                             "module top;\n"
                             "    initial item_b::type_id::from_b();\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "item_b::type_id::");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "from_b"));
    CHECK_FALSE(has_label(result, "from_a"));

    std::filesystem::remove(pkg_path);
}

TEST_CASE("completion: class scope offers typedefs declared in the class body",
          "[completion]") {
    Analyzer analyzer;
    const auto header = write_temp_sv_file("completion_class_typedef_macros.svh",
                                           "`define CT_UTILS(T) \\\n"
                                           "    typedef registry_of #(T) type_id; \\\n"
                                           "    static function type_id get_type(); \\\n"
                                           "    endfunction\n");
    analyzer.set_include_dirs({std::filesystem::temp_directory_path().string()});

    // `type_id` is declared by a macro body, the way UVM's factory macros do
    // it, and is reached as `owner::type_id` just like the static method beside
    // it.
    const std::string uri =
        uri_from_path(std::filesystem::temp_directory_path() / "completion_class_typedef.sv");
    const std::string text = "`include \"completion_class_typedef_macros.svh\"\n"
                             "class item_c;\n"
                             "    int payload;\n"
                             "    `CT_UTILS(item_c)\n"
                             "endclass\n"
                             "module top;\n"
                             "    initial handle = item_c::\n"
                             "endmodule\n";
    analyzer.open(uri, text);

    auto result = complete_at(analyzer, uri, 6,
                              (int)std::string("    initial handle = item_c::").size());
    CHECK(has_label(result, "get_type"));
    const auto* type_id = find_item(result, "type_id");
    REQUIRE(type_id != nullptr);

    std::filesystem::remove(header);
}

TEST_CASE("completion: MemberAccess follows a nested struct chain", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_nested_struct.sv";
    const std::string text =
        "typedef struct packed {\n"
        "    logic       q;\n"
        "    logic       qe;\n"
        "} field_t;\n"
        "typedef struct packed {\n"
        "    field_t     parity_en;\n"
        "    field_t     nco;\n"
        "} ctrl_t;\n"
        "typedef struct packed {\n"
        "    ctrl_t      ctrl;\n"
        "    field_t     wdata;\n"
        "} reg2hw_t;\n"
        "module top;\n"
        "    reg2hw_t reg2hw;\n"
        "    initial reg2hw.ctrl.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "reg2hw.ctrl.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "parity_en"));
    CHECK(has_label(result, "nco"));
    // The receiver is `ctrl`, not `reg2hw`: the outer struct's own fields must
    // not leak into a depth-2 completion.
    CHECK_FALSE(has_label(result, "wdata"));
}

TEST_CASE("completion: MemberAccess follows a three-deep struct chain", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_nested_struct_deep.sv";
    const std::string text =
        "typedef struct packed {\n"
        "    logic       q;\n"
        "    logic       qe;\n"
        "} field_t;\n"
        "typedef struct packed {\n"
        "    field_t     parity_en;\n"
        "} ctrl_t;\n"
        "typedef struct packed {\n"
        "    ctrl_t      ctrl;\n"
        "} reg2hw_t;\n"
        "module top;\n"
        "    reg2hw_t reg2hw;\n"
        "    initial reg2hw.ctrl.parity_en.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "reg2hw.ctrl.parity_en.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "q"));
    CHECK(has_label(result, "qe"));
    CHECK_FALSE(has_label(result, "ctrl"));
}

TEST_CASE("completion: MemberAccess chain starts after a package qualifier", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_nested_qualified.sv";
    // `cfg_pkg::outer_cfg` is a scope qualification followed by a declared
    // value, so the chain must restart at `cfg` rather than treat it as a field
    // of `cfg_pkg`.  A hop also has to work when it lands on a class property
    // rather than a struct field.
    const std::string text =
        "package cfg_pkg;\n"
        "    class inner_cfg;\n"
        "        int inner_depth;\n"
        "    endclass\n"
        "    class outer_cfg;\n"
        "        inner_cfg inner;\n"
        "    endclass\n"
        "endpackage\n"
        "module top;\n"
        "    cfg_pkg::outer_cfg cfg;\n"
        "    initial cfg.inner.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "cfg.inner.");
    auto result = complete_at(analyzer, uri, line, col);

    CHECK(has_label(result, "inner_depth"));
    CHECK_FALSE(has_label(result, "inner"));
}

TEST_CASE("completion: MemberAccess chain with an unresolvable hop stays empty", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_member_nested_unknown.sv";
    const std::string text =
        "typedef struct packed {\n"
        "    logic       q;\n"
        "} field_t;\n"
        "typedef struct packed {\n"
        "    field_t     inner;\n"
        "} outer_t;\n"
        "module top;\n"
        "    outer_t cfg;\n"
        "    initial cfg.nosuch.\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "cfg.nosuch.");
    auto result = complete_at(analyzer, uri, line, col);

    // Degrade to nothing rather than offering the receiver's own fields.
    CHECK_FALSE(has_label(result, "inner"));
    CHECK_FALSE(has_label(result, "q"));
}

// An `include` whose header contributes tokens used to redirect the "which
// buffer is the document" question at the header, because that answer was taken
// from the first token of the parsed tree.  Every token the user actually typed
// then looked foreign, the `.` before the cursor was never found, and member
// access degraded to the plain scope list — for the whole file, including types
// declared in the file itself.
TEST_CASE("completion: member access survives an include above the first declaration",
          "[completion]") {
    Analyzer analyzer;

    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-completion-include";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    write_text_file(dir / "decls.svh",
                    "typedef struct packed {\n"
                    "    logic [5:0] hh;\n"
                    "    logic [5:0] ll;\n"
                    "} hdr_t;\n");
    analyzer.set_include_dirs({dir.string()});

    const std::string uri = uri_from_path(dir / "includer.sv");
    const std::string text =
        "`include \"decls.svh\"\n"
        "typedef struct packed {\n"
        "    logic [2:0] p;\n"
        "    logic [2:0] q;\n"
        "} same_t;\n"
        "module includer;\n"
        "    same_t sm;\n"
        "    hdr_t  hs;\n"
        "    initial begin\n"
        "        sm.\n"
        "    end\n"
        "endmodule\n";
    analyzer.open(uri, text);

    auto [line, col] = pos_after(text, "sm.");
    auto result = complete_at(analyzer, uri, line, col);

    // The struct declared in this very file must complete even though the file
    // opens with an include that carries declarations of its own.
    CHECK(has_label(result, "p"));
    CHECK(has_label(result, "q"));

    std::filesystem::remove_all(dir);
}

// ── Class scope: inherited names, type parameters, project macros ─────────────

namespace {

/// A scratch tree under the temp directory, removed again on scope exit.
struct ScratchTree {
    std::filesystem::path root;
    explicit ScratchTree(const std::string& name)
        : root(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(root);
    }
    ~ScratchTree() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    std::string write(const std::string& relative, const std::string& text) const {
        const auto path = root / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        return std::filesystem::canonical(path).string();
    }
};

/// Index @p files as the project and wait for the snapshot.
void index_project(Analyzer& analyzer, const std::vector<std::string>& files) {
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files(files);
    analyzer.wait_for_background_index_idle();
}

// An out-of-block method of a class whose bases live in closed project files.
const std::string kSplitUser = "class user_c extends mid_c;\n"
                               "  int own_field;\n"
                               "  extern function void f();\n"
                               "endclass\n"
                               "function void user_c::f();\n"
                               "  int local_v;\n"
                               "  \n"
                               "endfunction\n";

} // namespace

TEST_CASE("completion: a bare identifier in a method offers inherited members",
          "[completion][inherited]") {
    ScratchTree tree("lazyverilog-completion-bare-inherited");
    tree.write("lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("root.sv", "class root_c;\n  int root_field;\n"
                              "  function string get_name(); endfunction\nendclass\n"),
        tree.write("mid.sv", "class mid_c extends root_c;\n  int mid_field;\nendclass\n")};
    Analyzer analyzer;
    index_project(analyzer, files);
    const auto uri = uri_from_path(tree.write("user.sv", kSplitUser));
    analyzer.open(uri, kSplitUser);

    auto [line, col] = pos_after(kSplitUser, "  int local_v;\n  ");
    auto all = complete_at(analyzer, uri, line, col);
    for (const char* name : {"own_field", "local_v", "mid_field", "root_field", "get_name"})
        CHECK(has_label(all, name));
    // Own names and locals first, then each base level, nearest first.
    CHECK(index_of_label(all, "own_field") < index_of_label(all, "mid_field"));
    CHECK(index_of_label(all, "local_v") < index_of_label(all, "mid_field"));
    CHECK(index_of_label(all, "mid_field") < index_of_label(all, "root_field"));

    // Typed after the last parse: answered from the placeholder, which has no
    // tree, so the previous parse supplies the class the cursor is in.
    std::string typed = kSplitUser;
    typed.insert(typed.find("  \nendfunction") + 2, "get_n");
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, typed);
    REQUIRE(analyzer.get_state(uri)->tree == nullptr);
    auto [tl, tc] = pos_after(typed, "  get_n");
    auto partial = complete_at(analyzer, uri, tl, tc);
    analyzer.set_parse_paused(false);
    CHECK(has_label(partial, "get_name"));
}

TEST_CASE("completion: a bare identifier climbs through a specialization typedef base",
          "[completion][inherited]") {
    ScratchTree tree("lazyverilog-completion-bare-typedef");
    tree.write("lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("base.sv", "class drv_base #(type T = int);\n  int base_field;\n"
                              "  function void base_fn(); endfunction\nendclass\n"
                              "typedef drv_base #(int) base_t;\n"
                              "class mid_c extends base_t;\n  int mid_field;\nendclass\n"),
        tree.write("pa.sv", "package pa;\n  class pbase #(type T = int);\n"
                            "    int pkg_field;\n  endclass\n"
                            "  typedef pbase #(int) pbase_t;\nendpackage\n")};
    Analyzer analyzer;
    index_project(analyzer, files);
    const auto ask = [&](const std::string& file, const std::string& base) {
        std::string text = kSplitUser;
        text.replace(text.find("mid_c"), 5, base);
        const auto uri = uri_from_path(tree.write(file, text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "  int local_v;\n  ");
        auto result = complete_at(analyzer, uri, line, col);
        analyzer.close(uri);
        return result;
    };

    SECTION("the typedef is the direct base, in a closed file") {
        auto result = ask("user_direct.sv", "base_t");
        CHECK(has_label(result, "base_field"));
        CHECK(has_label(result, "base_fn"));
        CHECK(index_of_label(result, "own_field") < index_of_label(result, "base_field"));
    }
    SECTION("a closed base extends the typedef") {
        auto result = ask("user_mid.sv", "mid_c");
        CHECK(has_label(result, "mid_field"));
        CHECK(has_label(result, "base_field"));
        CHECK(index_of_label(result, "mid_field") < index_of_label(result, "base_field"));
    }
    SECTION("a package-qualified typedef") {
        auto result = ask("user_pkg.sv", "pa::pbase_t");
        CHECK(has_label(result, "pkg_field"));
    }
    SECTION("the typedef and its class are in the open buffer") {
        const std::string text = "class lbase #(type T = int);\n  int live_field;\nendclass\n"
                                 "typedef lbase #(int) lbase_t;\n" +
                                 [&] {
                                     std::string user = kSplitUser;
                                     user.replace(user.find("mid_c"), 5, "lbase_t");
                                     return user;
                                 }();
        const auto uri = uri_from_path(tree.write("user_live.sv", text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "  int local_v;\n  ");
        CHECK(has_label(complete_at(analyzer, uri, line, col), "live_field"));
    }
}

TEST_CASE("completion: a bare identifier climbs the asking project's same-name base",
          "[completion][inherited][module-proximity]") {
    ScratchTree tree("lazyverilog-completion-bare-rank");
    std::vector<std::string> files;
    for (const std::string chip : {"a", "b"}) {
        tree.write("chip_" + chip + "/lazyverilog.toml", "[design]\n");
        files.push_back(tree.write("chip_" + chip + "/mid.sv",
                                   "class mid_c extends root_" + chip + ";\nendclass\n"));
        files.push_back(tree.write("chip_" + chip + "/root.sv", "class root_" + chip +
                                                                    ";\n  int " + chip +
                                                                    "_field;\nendclass\n"));
    }
    Analyzer analyzer;
    index_project(analyzer, files);
    auto [line, col] = pos_after(kSplitUser, "  int local_v;\n  ");
    for (const std::string chip : {"a", "b"}) {
        const auto uri = uri_from_path(tree.write("chip_" + chip + "/user.sv", kSplitUser));
        analyzer.open(uri, kSplitUser);
        auto result = complete_at(analyzer, uri, line, col);
        INFO("asking from chip_" << chip);
        CHECK(has_label(result, chip + "_field"));
        CHECK_FALSE(has_label(result, (chip == "a" ? "b" : "a") + std::string("_field")));
        analyzer.close(uri);
    }
}

TEST_CASE("completion: an inherited handle typed by a base parameter takes the actual",
          "[completion][inherited]") {
    Analyzer analyzer;
    analyzer.open("file:///tmp/completion_param_base.sv",
                  "class drv_base #(type REQ = int, type RSP = REQ);\n"
                  "  REQ req;\n  RSP rsp;\nendclass\n");
    analyzer.open("file:///tmp/completion_param_items.sv",
                  "class item_c;\n  int addr;\nendclass\n"
                  "class other_c;\n  int other_f;\nendclass\n");

    const auto complete_in = [&](const std::string& uri, const std::string& extends,
                                 const std::string& receiver) {
        const std::string text = "class my_drv extends " + extends + ";\n"
                                 "  function void f();\n    " + receiver + "\n"
                                 "  endfunction\nendclass\n";
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "    " + receiver);
        return complete_at(analyzer, uri, line, col);
    };
    // Positional: REQ is item_c, and RSP's default `REQ` follows it.
    CHECK(has_label(complete_in("file:///tmp/completion_param_pos.sv",
                                "drv_base #(item_c)", "req."), "addr"));
    CHECK(has_label(complete_in("file:///tmp/completion_param_pos2.sv",
                                "drv_base #(item_c)", "rsp."), "addr"));
    // Named: only RSP is set; REQ keeps its default.
    auto named = "drv_base #(.RSP(other_c))";
    CHECK(has_label(complete_in("file:///tmp/completion_param_named.sv", named, "rsp."),
                    "other_f"));
    CHECK_FALSE(has_label(complete_in("file:///tmp/completion_param_named2.sv", named, "req."),
                          "addr"));
    // No actuals: the defaults.
    analyzer.open("file:///tmp/completion_param_dflt_base.sv",
                  "class seq_base #(type T = item_c);\n  T item;\nendclass\n");
    CHECK(has_label(complete_in("file:///tmp/completion_param_dflt.sv", "seq_base", "item."),
                    "addr"));

    // Forwarded: the argument names the subclass's own parameter, same name or not.
    for (const std::string param : {"REQ", "ITEM_T"}) {
        INFO("forwarding " << param);
        const std::string text = "class fwd_drv #(type " + param + " = item_c) extends drv_base #(" +
                                 param + ");\n  function void f();\n    req.\n"
                                 "  endfunction\nendclass\n";
        const std::string uri = "file:///tmp/completion_param_fwd_" + param + ".sv";
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "    req.");
        CHECK(has_label(complete_at(analyzer, uri, line, col), "addr"));
    }
}

// OpenTitan's shape, every class in its own closed file: uart_driver extends
// dv_base_driver #(uart_item, ...), which forwards to uvm_driver #(.REQ(ITEM_T)).
TEST_CASE("completion: a type parameter follows the forwarding chain across files",
          "[completion][inherited]") {
    ScratchTree tree("lazyverilog-completion-param-chain");
    tree.write("lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("uvm/uvm_driver.svh", "class uvm_driver #(type REQ = int, type RSP = REQ);\n"
                                         "  REQ req;\n  RSP rsp;\nendclass\n"),
        tree.write("dv/dv_base_driver.sv",
                   "class dv_base_driver #(type ITEM_T = int, type CFG_T = int,\n"
                   "                       type RSP_ITEM_T = ITEM_T)\n"
                   "  extends uvm_driver #(.REQ(ITEM_T), .RSP(RSP_ITEM_T));\nendclass\n"),
        tree.write("dv/mid_driver.sv", "class mid_driver #(type REQ = int)\n"
                                       "  extends dv_base_driver #(REQ);\nendclass\n"),
        tree.write("agent/my_item.sv", "class my_item;\n  int addr;\nendclass\n"
                                       "class my_cfg;\n  int cfg_f;\nendclass\n"),
        tree.write("agent/my_pkg.sv", "typedef dv_base_driver #(my_item, my_cfg) base_t;\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    int n = 0;
    const auto complete_in = [&](const std::string& decls, const std::string& receiver) {
        const std::string text = decls + "  function void f();\n    " + receiver + "\n"
                                 "  endfunction\nendclass\n";
        const auto uri = uri_from_path(tree.write("agent/d" + std::to_string(n++) + ".sv", text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "    " + receiver);
        return complete_at(analyzer, uri, line, col);
    };
    // Two steps: ITEM_T is my_item, REQ is ITEM_T; RSP via RSP_ITEM_T's default.
    const std::string two = "class d extends dv_base_driver #(my_item, my_cfg);\n";
    CHECK(has_label(complete_in(two, "req."), "addr"));
    CHECK(has_label(complete_in(two, "rsp."), "addr"));
    // Three steps, one forwarding a same-name parameter.
    CHECK(has_label(complete_in("class d extends mid_driver #(my_item);\n", "req."), "addr"));
    // No actuals: the defaults all the way up.
    CHECK_FALSE(has_label(complete_in("class d extends dv_base_driver;\n", "req."), "addr"));
    // A specialization typedef in place of the class.
    CHECK(has_label(complete_in("class d extends base_t;\n", "req."), "addr"));
    // A handle of a specialized type, written out or through the typedef.
    CHECK(has_label(complete_in("class t;\n  dv_base_driver #(my_item, my_cfg) h;\n", "h.req."),
                    "addr"));
    CHECK(has_label(complete_in("class t;\n  base_t h;\n", "h.req."), "addr"));
    CHECK_FALSE(has_label(complete_in("class t;\n  dv_base_driver h;\n", "h.req."), "addr"));
}

TEST_CASE("completion: a package-qualified base picks that package's typedef",
          "[completion][inherited]") {
    ScratchTree tree("lazyverilog-completion-param-package");
    tree.write("lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("drv_base.sv", "class drv_base #(type REQ = int);\n  REQ req;\nendclass\n"),
        tree.write("a/p.sv", "package pa;\n  class req_c;\n    int req_field;\n  endclass\n"
                             "  typedef drv_base #(req_c) base_t;\nendpackage\n"),
        tree.write("b/p.sv", "package pb;\n  class rsp_c;\n    int rsp_field;\n  endclass\n"
                             "  typedef drv_base #(rsp_c) base_t;\nendpackage\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    int n = 0;
    const auto complete_in = [&](const std::string& base) {
        const std::string text = "class d extends " + base +
                                 ";\n  function void f();\n    req.\n  endfunction\nendclass\n";
        // b/ is nearer pb's typedef: only the qualifier can pick pa's.
        const auto uri = uri_from_path(tree.write("b/ask" + std::to_string(n++) + ".sv", text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "    req.");
        return complete_at(analyzer, uri, line, col);
    };
    auto qualified = complete_in("pa::base_t");
    CHECK(has_label(qualified, "req_field"));
    CHECK_FALSE(has_label(qualified, "rsp_field"));
    auto other = complete_in("pb::base_t");
    CHECK(has_label(other, "rsp_field"));
    CHECK_FALSE(has_label(other, "req_field"));
}

// A chain cut before the declaring class gives no answer rather than the
// default: an argument in it may have set the parameter.
TEST_CASE("completion: a parameter is handed down a long chain of bases",
          "[completion][inherited]") {
    ScratchTree tree("lazyverilog-completion-param-cut");
    tree.write("lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("drv_base.sv", "class drv_base #(type REQ = dflt_c);\n  REQ req;\nendclass\n"),
        tree.write("items.sv", "class item_c;\n  int addr;\nendclass\n"
                               "class dflt_c;\n  int dflt_f;\nendclass\n"),
        tree.write("holder.sv", "class holder;\n  typedef drv_base #(item_c) inner_t;\nendclass\n"),
        tree.write("fwd0.sv", "class fwd0 #(type T = int) extends drv_base #(T);\nendclass\n")};
    for (int i = 1; i < 10; ++i)
        files.push_back(tree.write("fwd" + std::to_string(i) + ".sv",
                                   "class fwd" + std::to_string(i) + " #(type T = int) extends fwd" +
                                       std::to_string(i - 1) + " #(T);\nendclass\n"));
    Analyzer analyzer;
    index_project(analyzer, files);

    int n = 0;
    const auto complete_in = [&](const std::string& base) {
        const std::string text = "class d extends " + base +
                                 ";\n  function void f();\n    req.\n  endfunction\nendclass\n";
        const auto uri = uri_from_path(tree.write("ask" + std::to_string(n++) + ".sv", text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "    req.");
        return complete_at(analyzer, uri, line, col);
    };
    CHECK(has_label(complete_in("fwd5 #(item_c)"), "addr"));
    auto deep = complete_in("fwd9 #(item_c)");
    CHECK(has_label(deep, "addr"));
    CHECK_FALSE(has_label(deep, "dflt_f"));
    const auto scoped = complete_in("holder::inner_t");
    CHECK(has_label(scoped, "addr"));
    CHECK_FALSE(has_label(scoped, "dflt_f"));
    // No argument anywhere: the default is the answer.
    CHECK(has_label(complete_in("drv_base"), "dflt_f"));
}

TEST_CASE("completion: backtick offers the asking project's macros only",
          "[completion][macro]") {
    ScratchTree tree("lazyverilog-completion-project-macros");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    std::vector<std::string> files{
        tree.write("chip_a/inc/a_defs.svh", "`define A_MACRO 1\n`define A_FN(x) (x)\n"),
        tree.write("chip_b/b_defs.svh", "`define B_MACRO 1\n"),
        tree.write("loose/loose_defs.svh", "`define LOOSE_MACRO 1\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  initial x = `\nendmodule\n";
    auto [line, col] = pos_after(text, "x = `");
    const auto uri = uri_from_path(tree.write("chip_a/rtl/m.sv", text));
    analyzer.open(uri, text);
    auto result = complete_at(analyzer, uri, line, col);
    CHECK(has_label(result, "A_MACRO"));
    CHECK(has_label(result, "A_FN"));
    CHECK_FALSE(has_label(result, "B_MACRO"));
    CHECK_FALSE(has_label(result, "LOOSE_MACRO"));

    // A file in no project keeps only what its own includes reach.
    const auto loose = uri_from_path(tree.write("loose/m.sv", text));
    analyzer.open(loose, text);
    auto alone = complete_at(analyzer, loose, line, col);
    CHECK_FALSE(has_label(alone, "A_MACRO"));
    CHECK_FALSE(has_label(alone, "LOOSE_MACRO"));
}

TEST_CASE("completion: a project with many macros sends the best and says it is incomplete",
          "[completion][macro]") {
    ScratchTree tree("lazyverilog-completion-macro-cap");
    tree.write("lazyverilog.toml", "[design]\n");
    std::string defs;
    for (int i = 0; i < 500; ++i)
        defs += "`define GEN_MACRO_" + std::to_string(i) + " " + std::to_string(i) + "\n";
    std::vector<std::string> files{tree.write("inc/defs.svh", defs)};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  initial x = `GEN_MACRO_42\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    analyzer.open(uri, text);
    auto [bl, bc] = pos_after(text, "x = `");
    auto all = complete_at(analyzer, uri, bl, bc);
    CHECK(all.isIncomplete);
    CHECK(all.items.size() <= 200);
    // A longer prefix narrows it to what fits, best match first.
    auto [nl, nc] = pos_after(text, "x = `GEN_MACRO_42");
    auto narrow = complete_at(analyzer, uri, nl, nc);
    CHECK_FALSE(narrow.isIncomplete);
    REQUIRE(!narrow.items.empty());
    CHECK(narrow.items.front().label == "GEN_MACRO_42");
}

// More than the cap start with the prefix: the best of those, shortest first
// then by name, whatever the prefix's case -- the same as scoring every macro.
TEST_CASE("completion: a capped macro prefix sends the best prefix matches",
          "[completion][macro]") {
    ScratchTree tree("lazyverilog-completion-macro-prefix-index");
    tree.write("lazyverilog.toml", "[design]\n");
    std::string defs = "`define G_E_N_MACRO_FUZZY 1\n`define AAA_FIRST 1\n";
    for (int i = 0; i < 500; ++i)
        defs += "`define GEN_MACRO_" + std::to_string(i) + " " + std::to_string(i) + "\n";
    std::vector<std::string> files{tree.write("inc/defs.svh", defs)};
    Analyzer analyzer;
    index_project(analyzer, files);

    std::set<std::string> best; // 0-9, 10-99, then 100-199 by name
    for (int i = 0; i < 200; ++i)
        best.insert("GEN_MACRO_" + std::to_string(i));
    for (const std::string prefix : {"GEN_MACRO_", "gen_macro_", "Gen"}) {
        const std::string text = "module m;\n  initial x = `" + prefix + "\nendmodule\n";
        const auto uri = uri_from_path(tree.write("m.sv", text));
        analyzer.open(uri, text);
        auto [line, col] = pos_after(text, "x = `" + prefix);
        auto result = complete_at(analyzer, uri, line, col);
        analyzer.close(uri);
        INFO("prefix " << prefix);
        CHECK(result.isIncomplete);
        std::set<std::string> labels;
        for (const auto& item : result.items)
            labels.insert(item.label);
        CHECK(labels == best);
    }

    // No prefix: every macro scores alike, so the first by name.
    const std::string text = "module m;\n  initial x = `\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    analyzer.open(uri, text);
    auto [line, col] = pos_after(text, "x = `");
    auto result = complete_at(analyzer, uri, line, col);
    CHECK(result.isIncomplete);
    CHECK(has_label(result, "AAA_FIRST"));
    CHECK_FALSE(has_label(result, "G_E_N_MACRO_FUZZY")); // last by name
    CHECK_FALSE(has_label(result, "GEN_MACRO_99")); // 202nd by name
}

// Includers' shards record the macros of every header they include, so one name
// shows up in many shards: copies must not fill the cap.
TEST_CASE("completion: project macros count each name once against the cap",
          "[completion][macro]") {
    ScratchTree tree("lazyverilog-completion-macro-dupes");
    tree.write("lazyverilog.toml", "[design]\n");
    std::string defs;
    for (int i = 0; i < 150; ++i)
        defs += "`define DUP_MACRO_" + std::to_string(i) + " " + std::to_string(i) + "\n";
    std::vector<std::string> files{tree.write("a/defs.svh", defs), tree.write("b/defs.svh", defs),
                                   tree.write("c/defs.svh", defs)};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  initial x = `DUP\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    analyzer.open(uri, text);
    auto [line, col] = pos_after(text, "x = `DUP");
    auto result = complete_at(analyzer, uri, line, col);
    CHECK_FALSE(result.isIncomplete);
    CHECK(result.items.size() == 150);
    CHECK(count_label(result, "DUP_MACRO_7") == 1);
}

namespace {

/// Completing a bare identifier in a method of a class five levels deep, in a
/// project of @p classes unrelated closed class files.
struct InheritedProject {
    ScratchTree tree;
    Analyzer analyzer;
    std::string uri;
    int line = 0, col = 0, publishes = 0;

    explicit InheritedProject(int classes)
        : tree("lazyverilog-completion-inherited-scaling-" + std::to_string(classes)) {
        tree.write("lazyverilog.toml", "[design]\n");
        std::vector<std::string> files;
        files.push_back(tree.write("lvl0.sv", "class lvl0;\n  int f0;\nendclass\n"));
        for (int i = 1; i < 5; ++i)
            files.push_back(tree.write("lvl" + std::to_string(i) + ".sv",
                                       "class lvl" + std::to_string(i) + " extends lvl" +
                                           std::to_string(i - 1) + ";\n  int f" +
                                           std::to_string(i) + ";\nendclass\n"));
        for (int i = 0; i < classes; ++i)
            files.push_back(tree.write("other/c" + std::to_string(i) + ".sv",
                                       "class other_" + std::to_string(i) + ";\n  int g" +
                                           std::to_string(i) + ";\nendclass\n"));
        index_project(analyzer, files);
        const std::string text = "class user_c extends lvl4;\n  function void f();\n    f\n"
                                 "  endfunction\nendclass\n";
        uri = uri_from_path(tree.write("user.sv", text));
        analyzer.open(uri, text);
        std::tie(line, col) = pos_after(text, "    f");
        (void)cost(1); // fills the snapshot's cache
    }

    double cost(int times) {
        return scaling::cost([&] {
            for (int k = 0; k < times; ++k)
                REQUIRE(has_label(complete_at(analyzer, uri, line, col), "f0"));
        });
    }
    /// A changed listed file republishes the snapshot, dropping its cache.
    double cost_after_publish() {
        const auto before = analyzer.project_index_snapshot();
        const auto changed =
            tree.write("other/c0.sv", "class other_0;\n  int g" +
                                          std::to_string(1000 + publishes++) + ";\nendclass\n");
        analyzer.refresh_changed_extra_files({uri_from_path(changed)});
        analyzer.wait_for_background_index_idle();
        REQUIRE(analyzer.project_index_snapshot() != before);
        return cost(1);
    }
};

} // namespace

TEST_CASE("completion: inherited identifier cost does not grow with project size",
          "[completion][inherited][scaling]") {
    InheritedProject small(40);
    InheritedProject large(2560); // 64x the closed class files
    // Answered from the names of the project (`ProjectNames`), which the
    // publish reads again in the background: ~1 either way.
    scaling::check(
        "inherited completion", 2.0, 1, [&] { return small.cost(20); },
        [&] { return large.cost(20); });
    // One request, the first to touch those names, right after a publish went
    // through the whole project: what the CPU still has cached shrinks with the
    // project, so 1.1 to 2.2.  Reading the names on the request is 12 to 37.
    scaling::check(
        "inherited completion after a publish", 5.0, 1, [&] { return small.cost_after_publish(); },
        [&] { return large.cost_after_publish(); });
}

namespace {

/// Completing `` `FIXED_ `` and a bare `` ` `` in a project of @p macros
/// macros (300 `FIXED_*` in one header, the rest `M_*` over eight).  The open
/// includer includes the fixed-size header, and the asking file none: what an
/// open file's includes reach is offered from its live tree, linear in them by
/// design.
struct MacroProject {
    ScratchTree tree;
    Analyzer analyzer;
    const std::string includer = "`include \"../inc/fixed.svh\"\nmodule inc_user;\nendmodule\n";
    std::string includer_uri, uri;
    std::pair<int, int> fixed_at, bare_at;
    int edits = 0;

    explicit MacroProject(int macros)
        : tree("lazyverilog-completion-macro-scaling-" + std::to_string(macros)) {
        tree.write("lazyverilog.toml", "[design]\n");
        std::vector<std::string> files;
        std::string fixed, defs[8];
        for (int i = 0; i < macros; ++i)
            (i < 300 ? fixed : defs[i % 8]) +=
                std::string("`define ") + (i < 300 ? "FIXED_" : "M_") + std::to_string(i) + " 1\n";
        files.push_back(tree.write("inc/fixed.svh", fixed));
        for (int f = 0; f < 8; ++f)
            files.push_back(tree.write("inc/defs" + std::to_string(f) + ".svh", defs[f]));
        files.push_back(tree.write("rtl/other.sv", "module other;\nendmodule\n"));
        files.push_back(tree.write("rtl/inc_user.sv", includer));
        includer_uri = uri_from_path(files.back());
        index_project(analyzer, files);
        analyzer.open(includer_uri, includer);
        const std::string text = "module m;\n  initial x = `FIXED_;\n  initial y = `\nendmodule\n";
        uri = uri_from_path(tree.write("m.sv", text));
        analyzer.open(uri, text);
        fixed_at = pos_after(text, "x = `FIXED_");
        bare_at = pos_after(text, "y = `");
        (void)cost(1); // fills the snapshot's cache
    }

    double cost(int times) {
        return scaling::cost([&] {
            for (int k = 0; k < times; ++k) {
                const auto fixed =
                    complete_at(analyzer, uri, fixed_at.first, fixed_at.second);
                const auto bare = complete_at(analyzer, uri, bare_at.first, bare_at.second);
                REQUIRE(fixed.isIncomplete);
                REQUIRE(has_label(fixed, "FIXED_8"));
                REQUIRE(bare.isIncomplete);
            }
        });
    }
    /// The first answer after @p change republished the project's snapshot.
    double cost_after(const std::function<void()>& change) {
        // What a new snapshot reuses is kept for one analyzer, and the other
        // project's answer took it.
        (void)cost(1);
        const auto before = analyzer.project_index_snapshot();
        change();
        analyzer.wait_for_background_index_idle();
        for (int wait = 0; wait < 5000 && analyzer.project_index_snapshot() == before; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(analyzer.project_index_snapshot() != before);
        return cost(1);
    }
    /// A file that defines no macro changed.
    double cost_after_publish() {
        return cost_after([&] {
            const auto changed =
                tree.write("rtl/other.sv",
                           "module other;\n  wire w" + std::to_string(edits++) + ";\nendmodule\n");
            analyzer.refresh_changed_extra_files({uri_from_path(changed)});
        });
    }
    /// A listed, open file changed that includes a header, whose shard records
    /// the header's macros.
    double cost_after_edit() {
        return cost_after([&] {
            analyzer.change(includer_uri, includer + "// edit " + std::to_string(edits++) + "\n");
        });
    }
};

} // namespace

TEST_CASE("completion: backtick cost does not grow with the project's macro count",
          "[completion][macro][scaling]") {
    MacroProject small(2000);
    MacroProject large(32000); // 16x the macros
    // A binary search in the sorted names, kept across a re-publish whose
    // macro shards hold the same macros: ~1 either way.  Scoring every macro
    // is ~4-5 (the request's fixed cost hides the rest of 16), re-collecting
    // them per snapshot ~9, re-sorting them after the includer's edit ~10.
    scaling::check(
        "macro completion", 3.0, 1, [&] { return small.cost(20); }, [&] { return large.cost(20); });
    scaling::check(
        "macro completion after a publish", 4.0, 1, [&] { return small.cost_after_publish(); },
        [&] { return large.cost_after_publish(); });
    scaling::check(
        "macro completion after an edit", 4.0, 1, [&] { return small.cost_after_edit(); },
        [&] { return large.cost_after_edit(); });
}

// ── `include "…" files (#214) ─────────────────────────────────────────────────

namespace {

const std::string kIncludeLine = "`include \"";

/// Complete at the end of `include "<typed> in a fresh buffer at @p path, with
/// @p after following the cursor on the same line.
CompletionList complete_include(Analyzer& analyzer,
                                const std::string& path, const std::string& typed = "",
                                const DesignConfig& design = {}, const std::string& after = "") {
    const std::string uri = uri_from_path(path);
    const std::string text = kIncludeLine + typed + after + "\nmodule top;\nendmodule\n";
    analyzer.open(uri, text);
    const int col = static_cast<int>(kIncludeLine.size() + typed.size());
    return complete_at(analyzer, uri, 0, col, design);
}

const lsCompletionItem* include_item(const CompletionList& list, const std::string& label) {
    const auto* item = find_item(list, label);
    if (item) {
        REQUIRE(item->textEdit);
        REQUIRE(item->sortText);
    }
    return item;
}

} // namespace

TEST_CASE("completion: `include offers the file's directory and its +incdir+",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-dirs");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/local.svh", "");
    tree.write("rtl/agent.sv", "");
    tree.write("inc/defs.svh", "");
    tree.write("inc/sub/deep.vh", "");
    tree.write("inc/notes.txt", "");
    tree.write("inc/.hidden.svh", "");

    Analyzer analyzer;
    analyzer.set_include_dirs({(tree.root / "inc").string()});

    const auto all = complete_include(analyzer, top);
    const auto* local = include_item(all, "local.svh");
    const auto* defs = include_item(all, "defs.svh"); // reachable only through +incdir+
    const auto* agent = include_item(all, "agent.sv");
    const auto* sub = include_item(all, "sub/");
    REQUIRE(local);
    REQUIRE(defs);
    REQUIRE(agent);
    REQUIRE(sub);
    CHECK_FALSE(has_label(all, "notes.txt"));
    CHECK_FALSE(has_label(all, ".hidden.svh"));
    CHECK_FALSE(has_label(all, "deep.vh")); // one level deep
    CHECK(defs->textEdit->newText == "defs.svh\"");
    CHECK(defs->textEdit->range.start.character == static_cast<int>(kIncludeLine.size()));
    // Headers, then directories, then sources -- in the list and for the client.
    CHECK(index_of_label(all, "defs.svh") < index_of_label(all, "sub/"));
    CHECK(index_of_label(all, "sub/") < index_of_label(all, "agent.sv"));
    CHECK(*defs->sortText < *sub->sortText);
    CHECK(*sub->sortText < *agent->sortText);
    CHECK(sub->kind == lsCompletionItemKind::Folder);
    CHECK(sub->textEdit->newText == "sub/");
    REQUIRE(sub->command);
    CHECK(sub->command->command == "editor.action.triggerSuggest");

    // "sub/" lists that subdirectory of each base; the edit replaces it all.
    const auto inside = complete_include(analyzer, top, "sub/");
    const auto* deep = include_item(inside, "deep.vh");
    REQUIRE(deep);
    CHECK(deep->textEdit->newText == "sub/deep.vh\"");
    CHECK(deep->textEdit->range.start.character == static_cast<int>(kIncludeLine.size()));
    CHECK(*deep->filterText == "sub/deep.vh");
    CHECK_FALSE(has_label(inside, "defs.svh"));

    // A typed name narrows the list.
    const auto typed = complete_include(analyzer, top, "de");
    CHECK(has_label(typed, "defs.svh"));
    CHECK_FALSE(has_label(typed, "local.svh"));
}

TEST_CASE("completion: `include keeps the first of two equal paths", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-dedupe");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/defs.svh", "");
    const auto incdir_copy = tree.write("inc/defs.svh", "");

    Analyzer analyzer;
    analyzer.set_include_dirs({(tree.root / "inc").string()});
    analyzer.set_extra_files({incdir_copy});
    analyzer.wait_for_background_index_idle();

    CHECK(count_label(complete_include(analyzer, top), "defs.svh") == 1);
}

TEST_CASE("completion: `include uses the project's own extensions", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-ext");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("inc/regs.vinc", "");
    tree.write("inc/defs.svh", "");
    tree.write("inc/agent.sv", "");

    Analyzer analyzer;
    analyzer.set_include_dirs({(tree.root / "inc").string()});

    DesignConfig design;
    design.header_extensions = {".vinc"};
    const auto list = complete_include(analyzer, top, "", design);
    CHECK(has_label(list, "regs.vinc"));
    CHECK_FALSE(has_label(list, "defs.svh"));
    CHECK(index_of_label(list, "regs.vinc") < index_of_label(list, "agent.sv"));
}

TEST_CASE("completion: `include does not offer another project's filelist headers",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-projects");
    tree.write("a/lazyverilog.toml", "[design]\n");
    tree.write("b/lazyverilog.toml", "[design]\n");
    const auto own = tree.write("a/hdr/own.svh", "");
    const auto other = tree.write("b/hdr/other.svh", "");
    const auto shared = tree.write("shared/common.svh", "");
    const auto top = tree.write("a/top.sv", "");

    Analyzer analyzer;
    index_project(analyzer, {own, other, shared});

    const auto list = complete_include(analyzer, top);
    CHECK(has_label(list, "own.svh"));
    CHECK(has_label(list, "common.svh")); // under no project: admitted
    CHECK_FALSE(has_label(list, "other.svh"));
}

TEST_CASE("completion: `include listings follow watcher creates and deletes",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-watch");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("inc/old.svh", "");
    // As the server holds them: the +incdir+ as configured, the event's path
    // normalized (didChangeWatchedFiles).
    const auto inc = tree.root / "inc";

    Analyzer analyzer;
    analyzer.set_include_dirs({inc.string()});
    REQUIRE(has_label(complete_include(analyzer, top), "old.svh"));

    // Cached: a file appearing on disk is not seen until the watcher says so.
    tree.write("inc/new.svh", "");
    CHECK_FALSE(has_label(complete_include(analyzer, top), "new.svh"));
    invalidate_include_dir_listing(normalize_filesystem_path(inc / "new.svh").parent_path());
    CHECK(has_label(complete_include(analyzer, top), "new.svh"));

    std::filesystem::remove(inc / "old.svh");
    invalidate_include_dir_listing(normalize_filesystem_path(inc / "old.svh").parent_path());
    const auto after = complete_include(analyzer, top);
    CHECK_FALSE(has_label(after, "old.svh"));
    CHECK(has_label(after, "new.svh"));
}

TEST_CASE("completion: `include skips a directory over the entry cap",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-cap");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("small/kept.svh", "");
    std::filesystem::create_directories(tree.root / "big");
    for (int i = 0; i <= 2500; ++i) // one past the cap
        std::ofstream(tree.root / "big" / ("h" + std::to_string(i) + ".svh"));

    Analyzer analyzer;
    analyzer.set_include_dirs({(tree.root / "big").string(), (tree.root / "small").string()});
    const auto list = complete_include(analyzer, top);
    CHECK(has_label(list, "kept.svh"));
    CHECK_FALSE(has_label(list, "h0.svh")); // skipped whole, not truncated
}


TEST_CASE("completion: `include replaces through an auto-closed quote", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-quote");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/defs.svh", "");
    tree.write("rtl/sub/deep.vh", "");
    const int col = static_cast<int>(kIncludeLine.size());

    Analyzer analyzer;
    // `include "|" -- the editor closed the quote: a file consumes it, a folder
    // keeps it for what is completed inside.
    const auto closed = complete_include(analyzer, top, "", {}, "\"");
    const auto* defs = include_item(closed, "defs.svh");
    const auto* sub = include_item(closed, "sub/");
    REQUIRE(defs);
    REQUIRE(sub);
    CHECK(defs->textEdit->newText == "defs.svh\"");
    CHECK(defs->textEdit->range.start.character == col);
    CHECK(defs->textEdit->range.end.character == col + 1);
    CHECK(sub->textEdit->newText == "sub/");
    CHECK(sub->textEdit->range.end.character == col);

    // `include "|old.svh" -- the rest of the old path goes too.
    const auto editing = complete_include(analyzer, top, "", {}, "old.svh\"");
    defs = include_item(editing, "defs.svh");
    sub = include_item(editing, "sub/");
    REQUIRE(defs);
    REQUIRE(sub);
    CHECK(defs->textEdit->range.end.character == col + 8);
    CHECK(sub->textEdit->range.end.character == col + 7);

    // No closing quote on the line: nothing past the cursor is replaced.
    const auto open = complete_include(analyzer, top, "", {}, " // note");
    defs = include_item(open, "defs.svh");
    REQUIRE(defs);
    CHECK(defs->textEdit->range.end.character == col);
}

TEST_CASE("completion: `include does not offer a nested project's filelist headers",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-nested");
    tree.write("a/lazyverilog.toml", "[design]\n");
    tree.write("a/sub/lazyverilog.toml", "[design]\n");
    const auto own = tree.write("a/hdr/own.svh", "");
    const auto nested = tree.write("a/sub/hdr/nested.svh", "");
    const auto top = tree.write("a/top.sv", "");

    Analyzer analyzer;
    index_project(analyzer, {own, nested});

    const auto list = complete_include(analyzer, top);
    CHECK(has_label(list, "own.svh"));
    CHECK_FALSE(has_label(list, "nested.svh")); // under a/, but a/sub's own
}

TEST_CASE("completion: a `include \"../dir/\" listing follows the watcher", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-dotdot");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("common/a.svh", "");

    Analyzer analyzer;
    REQUIRE(has_label(complete_include(analyzer, top, "../common/"), "a.svh"));
    REQUIRE(has_label(complete_include(analyzer, top, "./../common/"), "a.svh"));
    tree.write("common/b.svh", "");
    invalidate_include_dir_listing(
        normalize_filesystem_path(tree.root / "common" / "b.svh").parent_path());
    CHECK(has_label(complete_include(analyzer, top, "../common/"), "b.svh"));
    CHECK(has_label(complete_include(analyzer, top, "./../common/"), "b.svh"));
}

TEST_CASE("completion: `include listings follow didOpen and didSave of a file they lack",
          "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-open");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/old.svh", "");

    Analyzer analyzer;
    REQUIRE(has_label(complete_include(analyzer, top), "old.svh"));

    // A file the listing has: nothing is dropped, nothing listed again.
    note_include_dir_file(uri_from_path(tree.root / "rtl" / "old.svh"));
    const size_t listed = include_dir_listing_count();
    REQUIRE(has_label(complete_include(analyzer, top), "old.svh"));
    CHECK(include_dir_listing_count() == listed);

    // One it lacks (created with no watcher event): its directory is listed again.
    const auto fresh = tree.write("rtl/fresh.svh", "");
    CHECK_FALSE(has_label(complete_include(analyzer, top), "fresh.svh"));
    note_include_dir_file(uri_from_path(fresh));
    CHECK(has_label(complete_include(analyzer, top), "fresh.svh"));
}

TEST_CASE("completion: `include context looks back a bounded distance", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-bounded");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/defs.svh", "");

    Analyzer analyzer;
    CHECK(has_label(complete_include(analyzer, top, "de"), "defs.svh"));
    // Past the scan window the quote is not seen: no directory listing.
    CHECK_FALSE(has_label(complete_include(analyzer, top, std::string(600, 'x')),
                          "defs.svh"));
}

#ifdef _WIN32
TEST_CASE("completion: `include accepts a backslash on Windows", "[completion][include]") {
    ScratchTree tree("lazyverilog-completion-include-backslash");
    const auto top = tree.write("rtl/top.sv", "");
    tree.write("rtl/sub/deep.vh", "");

    Analyzer analyzer;
    const auto list = complete_include(analyzer, top, "sub\\");
    const auto* deep = include_item(list, "deep.vh");
    REQUIRE(deep);
    CHECK(deep->textEdit->newText == "sub\\deep.vh\"");
}
#endif

// `include "defs. -- a '.' that is a path, not a member access.
TEST_CASE("completion: a '.' in an `include path does not wait for the parse",
          "[completion][include][handle]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_include_dot.sv";
    analyzer.open(uri, "module top;\nendmodule\n");
    const std::string after = "`include \"defs.\nmodule top;\nendmodule\n";
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, after);
    const auto start = std::chrono::steady_clock::now();
    auto state = completion_document_state(analyzer, completion_params_after(uri, after,
                                                                             "`include \"defs."),
                                           std::chrono::seconds(30));
    const auto waited = std::chrono::steady_clock::now() - start;
    analyzer.set_parse_paused(false);
    REQUIRE(state != nullptr);
    CHECK(state->tree == nullptr);
    CHECK(waited < std::chrono::seconds(10));
}

namespace {

/// @p headers headers spread over @p dirs +incdir+ directories.
struct IncludeProject {
    ScratchTree tree;
    Analyzer analyzer;
    std::string top;
    size_t items;

    IncludeProject(int dirs, int headers)
        : tree("lazyverilog-include-scaling-" + std::to_string(dirs)),
          top(tree.write("rtl/top.sv", "")),
          items(headers + 1) { // and top.sv itself, from its own directory
        std::vector<std::string> incdirs;
        for (int d = 0; d < dirs; ++d)
            incdirs.push_back((tree.root / ("inc" + std::to_string(d))).string());
        for (int h = 0; h < headers; ++h)
            tree.write("inc" + std::to_string(h % dirs) + "/h" + std::to_string(h) + ".svh", "");
        analyzer.set_include_dirs(incdirs);
        // The first completion lists the directories.
        REQUIRE(complete_include(analyzer, top).items.size() == items);
    }

    double cost() {
        return scaling::cost([&] {
            for (int k = 0; k < 10; ++k)
                REQUIRE(complete_at(analyzer, uri_from_path(top), 0,
                                    static_cast<int>(kIncludeLine.size()))
                            .items.size() == items);
        });
    }
};

} // namespace

TEST_CASE("completion: warm `include cost does not grow with the +incdir+ count",
          "[completion][include][scaling]") {
    // The same 256 headers, in one directory or spread over 256.
    IncludeProject one(1, 256);
    IncludeProject many(256, 256);
    const size_t listed = include_dir_listing_count();
    // A key and a cache lookup per directory.  The key is a joined string;
    // made with std::filesystem::path it fails this (include_dir_key()).
    scaling::check(
        "`include completion", 3, 1, [&] { return one.cost(); }, [&] { return many.cost(); });
    // And no directory is listed again, which a ratio near the limit could hide.
    CHECK(include_dir_listing_count() == listed);
}

// ── What stands behind a dot is what the resolver says ──────────────────────

namespace {
struct Case {
    const char* what;
    std::vector<std::pair<std::string, std::string>> files; ///< listed, and closed
    std::string text;                                       ///< `|` is the cursor
    std::vector<std::string> offered, not_offered;
};
void check_offered(const std::vector<Case>& cases);
} // namespace

TEST_CASE("completion: after a dot or `::`", "[completion][members]") {
    check_offered({
        {"interface class base",
         {},
         R"(interface class ia; pure virtual function void fa(); endclass
interface class ib extends ia; pure virtual function void fb(); endclass
module m; ib h; initial h.|; endmodule)",
         {"fa", "fb"},
         {}},
        {"typedef base named like a class",
         {{"p.sv", R"(package p; class base; int right_f; endclass endpackage
)"}, {"q.sv", R"(package q; class base_t; int wrong_f; endclass endpackage
)"}},
         R"(package r; typedef p::base base_t; class c extends base_t; endclass
class d; c h; function void f(); h.| endfunction endclass endpackage)",
         {"right_f"},
         {"wrong_f"}},
        {"wildcard + same-name file class",
         {{"p.sv", R"(package p; class item; int far_f; endclass endpackage
)"}},
         R"(package r; import p::*; class item; int near_f; endclass
class d; item h; function void f(); h.| endfunction endclass endpackage)",
         {"near_f"},
         {"far_f"}},
        {"nested class base",
         {},
         R"(class outer; class inner; int in_f; endclass class deep extends inner; int dp_f; endclass deep h; function void f(); h.| endfunction endclass)",
         {"in_f", "dp_f"},
         {}},
        {"queue handle",
         {},
         R"(class it; int el_f; endclass class c; it q[$]; function void f(); q.| endfunction endclass)",
         {"push_back", "size"},
         {"el_f"}},
        {"array handle",
         {},
         R"(class it; int el_f; endclass class c; it a[4]; function void f(); a.| endfunction endclass)",
         {"size"},
         {"el_f"}},
        {"array indexed",
         {},
         R"(class it; int el_f; endclass class c; it a[4]; function void f(); a[1].| endfunction endclass)",
         {"el_f"},
         {}},
        {"super same-named base",
         {{"p.sv", R"(package p; class drv; int base_f; endclass endpackage
)"}},
         R"(package r; class drv extends p::drv; int own_f; function void f(); super.| endfunction endclass endpackage)",
         {"base_f"},
         {"own_f"}},
        {"call result",
         {},
         R"(class it; int el_f; endclass class c; function it get(); return null; endfunction function void f(); get().| endfunction endclass)",
         {"el_f"},
         {}},
        {"generic nested base",
         {},
         R"(class act; int a_f; endclass class o #(type T=act); class n extends T; int n_f; endclass endclass class c extends o#(act)::n; function void f(); this.| endfunction endclass)",
         {"a_f", "n_f"},
         {}},
        {"type param given",
         {},
         R"(class act; int a_f; endclass class box #(type T=int); T v; endclass module m; box #(act) b; initial b.v.|; endmodule)",
         {"a_f"},
         {}},
        {"a base that is a parameter, which the class gives itself",
         {},
         R"(class top_c; int t_f; endclass
class seq_c #(type BASE = top_c) extends BASE; typedef seq_c #(BASE) this_t; int s_f;
function void f(); | endfunction endclass)",
         {"t_f", "s_f"},
         {}},
        {"type param given to a module by an instance",
         {{"t.sv", "module t; typedef struct packed { logic r_ready; } req_t; req_t r;\n"
                   "  fifo #(.axi_req_t(req_t)) u (.o(r)); endmodule\n"}},
         R"(module fifo #(parameter type axi_req_t = logic) (output axi_req_t o); assign o.|; endmodule)",
         {"r_ready"},
         {}},
        {"type param of a module that nothing instantiates",
         {{"t.sv", "module t; typedef struct packed { logic r_ready; } req_t; endmodule\n"}},
         R"(module fifo #(parameter type req_t = logic) (output req_t o); assign o.|; endmodule)",
         {"r_ready"},
         {}},
        {"member of a member of one",
         {{"t.sv", "module t #(parameter type b_t = logic);\n"
                   "  typedef struct packed { b_t b; } rsp_t; endmodule\n"},
          {"u.sv", "module u; typedef struct packed { logic b_id; } b_t; endmodule\n"}},
         R"(module fifo #(parameter type rsp_t = logic) (input rsp_t i, output o); assign o = i.b.|; endmodule)",
         {"b_id"},
         {}},
        {"type param given one without members",
         {{"t.sv", "module t; typedef struct packed { logic r_ready; } req_t; logic r;\n"
                   "  fifo #(.req_t(logic)) u (.o(r)); endmodule\n"}},
         R"(module fifo #(parameter type req_t = logic) (output req_t o); assign o.|; endmodule)",
         {},
         {"r_ready"}},
        {"static scope",
         {},
         R"(class c; static int s_f; static function c get(); return null; endfunction int i_f; endclass module m; initial c::get().|; endmodule)",
         {"i_f"},
         {}},
        {"this. before a line of super.",
         {},
         R"(class b; int b_f; endclass class c extends b; int c_f; function void f();
 this.|
 super.f();
 endfunction endclass)",
         {"b_f", "c_f"},
         {}},
        {"a member of a package, exported",
         {{"p.sv", R"(package p; class deep_c; endclass int deep_v; endpackage
)"}, {"q.sv", R"(package q; import p::*; export p::*; class near_c; endclass endpackage
)"}},
         R"(module m; q::| endmodule)",
         {"near_c", "deep_c", "deep_v"},
         {}},
        {"a static member of a class",
         {},
         R"(class c; static int s_f; typedef int t_t; endclass module m; initial c::|; endmodule)",
         {"s_f", "t_t"},
         {}},
        {"a handle through a virtual interface",
         {},
         R"(interface bus_if; logic sig; modport drv(input sig); endinterface class c; virtual bus_if vif; function void f(); vif.| endfunction endclass)",
         {"sig", "drv"},
         {}},
        {"a word that is being written",
         {},
         R"(class it; int el_f; endclass class c; it h; function void f(); h.e| endfunction endclass)",
         {"el_f"},
         {}},
        {"by itself, a base of the class's own name",
         {{"p.sv", R"(package p; class drv; int base_f; endclass endpackage
)"}},
         R"(package r; class drv extends p::drv; int own_f; function void f(); | endfunction endclass endpackage)",
         {"own_f", "base_f"},
         {}},
        {"by itself, a base that is a nested class",
         {},
         R"(class outer; class inner; int in_f; endclass class deep extends inner; int dp_f; function void f(); | endfunction endclass endclass)",
         {"in_f", "dp_f"},
         {}},
        {"by itself, a typedef base named like another class",
         {{"p.sv", R"(package p; class base; int right_f; endclass endpackage
)"}, {"q.sv", R"(package q; class base_t; int wrong_f; endclass endpackage
)"}},
         R"(package r; typedef p::base base_t; class c extends base_t; function void f(); | endfunction endclass endpackage)",
         {"right_f"},
         {"wrong_f"}},
        {"by itself, in a body outside of the class",
         {{"p.sv", R"(class base; int base_f; endclass
)"}},
         R"(class c extends base; int own_f; extern function void f(); endclass
function void c::f(); | endfunction)",
         {"own_f", "base_f"},
         {}},
        {"by itself, what is inherited through a base's parameter",
         {{"p.sv", R"(class act; int a_f; endclass class o #(type T=act); class n extends T; int n_f; endclass endclass
)"}},
         R"(class c extends o#(act)::n; function void f(); | endfunction endclass)",
         {"a_f", "n_f"},
         {}},
        {"a directive behind the dot",
         {{"m.svh", "`define SAY(X) begin int s_l; $display(X); end\n"}},
         R"(`include "m.svh"
class it; int el_f; endclass
class c; it h; function void f();
 h.|
 `SAY("x")
 endfunction endclass)",
         {"el_f"},
         {"s_l"}},
        {"a branch behind the dot",
         {},
         R"(class it; int el_f; endclass
class c; it h; int z; function void f();
 h.|
`ifndef OFF
 z = 1;
`endif
 endfunction endclass)",
         {"el_f"},
         {"z"}},
        {"a name on the next line, before which a member is typed",
         {},
         R"(class it; int el_f; endclass
class c; it h; int z; function void f();
 h.e|
 z = 1;
 endfunction endclass)",
         {"el_f"},
         {"z"}},
        {"the package of a property's type",
         {{"p.sv", "package p; typedef int t_t; class pc; endclass endpackage\n"}},
         R"(class k; p::| x; endclass)",
         {"t_t", "pc"},
         {"x"}},
        {"the package of a random property's type",
         {{"p.sv", "package p; typedef int t_t; class pc; endclass endpackage\n"}},
         R"(class k; rand p::| x; endclass)",
         {"t_t", "pc"},
         {"x"}},
        {"an import being written",
         {{"p.sv", "package p; typedef int t_t; class pc; endclass endpackage\n"}},
         R"(module m; import p::|; endmodule)",
         {"t_t", "pc"},
         {}},
        {"a virtual interface through a modport",
         {{"i.sv", "interface bus; logic req, gnt; modport mp(input req, output gnt); endinterface\n"}},
         R"(class k; virtual bus.mp v; function void f(); v.|; endfunction endclass)",
         {"req", "gnt"},
         {}},
        {"a file that begins with a macro",
         {{"b.sv", "class base; int el_f; endclass\n"}},
         R"(`define D typedef int tt;
`D
class c extends base; int own_f; function void f(); | endfunction endclass)",
         {"el_f", "own_f"},
         {}},
        {"a body outside its class, in a file that begins with a macro",
         {{"b.sv", "class base; int el_f; endclass\n"}},
         R"(`define D typedef int tt;
`D
class c extends base; int own_f; extern function void f(); endclass
function void c::f(); | endfunction)",
         {"el_f", "own_f"},
         {}},
        {"a base whose argument is a macro of another file",
         {{"defs.sv", "`define XW 8\n"}, {"b.sv", "class base; int el_f; endclass class pb #(int W=1) extends base; endclass\n"}},
         R"(class c extends pb #(`XW); function void f(); | endfunction endclass)",
         {"el_f"},
         {}},
        {"a file that `include`s a class where the cursor is",
         {{"far.svh", "class far;\n  int far_f;\n  int far_g;\n  int far_h;\n  int far_i;\n  int far_j;\n  int far_k;\n  int far_l;\nendclass\n"}, {"b.sv", "class base; int el_f; endclass\n"}},
         R"(class c extends base; int o; function void f(); int a; int b; | endfunction endclass
`include "far.svh"
)",
         {"el_f"},
         {"far_f"}},
        {"two classes of one name in a file",
         {},
         R"(package p1; class base; int a_f; endclass class c extends base; int a_g; endclass endpackage
package p2; class base; int el_f; endclass class c extends base; int own_f; function void f(); | endfunction endclass endpackage)",
         {"el_f", "own_f"},
         {"a_f", "a_g"}},
        {"a class in a class of its name",
         {},
         R"(class base; int el_f; endclass class c extends base; int xo_1; class c extends base; int xo_2; endclass function void f(); | endfunction endclass)",
         {"el_f", "xo_1"},
         {"xo_2"}},
        {"a class of a package, for a property's type",
         {{"p.sv", "package p; class pc; typedef int in_t; endclass endpackage\n"}},
         R"(class c;
 p::pc::|
 int y; endclass)",
         {"in_t"},
         {"pc"}},
        {"a class with arguments, for a property's type",
         {{"p.sv", "class db #(type T = int); typedef T elem_t; endclass class x; endclass\n"}},
         R"(class c;
 db#(x)::|
 int y; endclass)",
         {"elem_t"},
         {}},
        {"a constructor outside its class",
         {{"b.sv", "class base; int el_f; function new(string n); endfunction endclass\n"}},
         R"(class c extends base; int own_f; extern function new(string n); endclass
function c::new(string n); super.new(n); | endfunction)",
         {"el_f", "own_f"},
         {}},
        {"a constructor outside its class, with nothing in it",
         {{"b.sv", "class base; int el_f; function new(string n); endfunction endclass\n"}},
         R"(class c extends base; int own_f; extern function new(); endclass
function c::new(); | endfunction)",
         {"el_f", "own_f"},
         {}},
        {"a constructor of a class in a class",
         {{"b.sv", "class base; int el_f; function new(string n); endfunction endclass\n"}},
         R"(class o; class c extends base; int own_f; extern function new(string n); endclass endclass
function o::c::new(string n); | endfunction)",
         {"el_f", "own_f"},
         {}},
        {"a class in one of two generate blocks",
         {{"b.sv", "class base; int el_f; endclass class base2; int b2_f; endclass\n"}},
         R"(module m;
if (1) begin : g class c extends base; function void f(); | endfunction endclass end
else begin : h class c extends base2; endclass end
endmodule)",
         {"el_f"},
         {"b2_f"}},
        {"an element, where the parser reads no declaration",
         {{"b.sv", "class B; int b_f; endclass class A; B c; endclass class Y; int y_f; endclass class X; Y c; endclass\n"}},
         R"(class k;
 X arr[2]; A i;
 arr[i].c.|
 int y;
endclass)",
         {},
         {"b_f"}},
        {"a comment before the next statement",
         {},
         R"(class it; int el_f; endclass class c; it h; int z; function void f(); h.| // z
 /* a */ z = 1; endfunction endclass)",
         {"el_f"},
         {"z"}},
    });
}

// ── A name with nothing before it is what the resolver finds there ──────────

TEST_CASE("completion: what is in scope", "[completion][members]") {
    check_offered({
        {"everything a module declares",
         {},
         R"(module m #(parameter int W_p = 1) (input logic clk_i, output logic [3:0] q_o);
localparam int L_p = 2; wire net_w; genvar g_i; typedef enum {E_a, E_b} e_t;
function int f_f(int fa); return fa; endfunction
task t_t(); endtask
sub u_sub();
assign q_o = |;
logic later_l;
endmodule
module sub; logic in_sub; endmodule)",
         {"W_p", "clk_i", "q_o", "L_p", "net_w", "g_i", "e_t", "E_a", "f_f", "t_t", "u_sub", "m",
          "sub", "later_l"},
         {"fa", "in_sub"}},
        {"ports that are declared behind the header",
         {},
         R"(module m(a_i, b_o); parameter P_p = 1; input [3:0] a_i; output reg b_o;
always @* b_o = |; endmodule)",
         {"a_i", "b_o", "P_p"},
         {}},
        {"a local before the cursor, and none behind it",
         {},
         R"(module m; task t(input int arg_i); int one_l; begin int in_l; end | begin end endtask
initial begin int other_l; end endmodule)",
         {"arg_i", "one_l", "t"},
         {"in_l", "other_l"}},
        {"a local that is declared further down",
         {},
         R"(module m; initial begin int one_l; one_l = |; end
initial begin int a; a = 1; begin int late_l; end end endmodule)",
         {"one_l"},
         {"late_l"}},
        {"a generate block, and what is around it",
         {},
         R"(module m; logic out_l; if (1) begin : g logic in_l; assign in_l = |; end
else begin : h logic not_l; end endmodule)",
         {"out_l", "in_l", "g"},
         {"not_l"}},
        {"a package that is imported, of a closed file",
         {{"p.sv", "package p; typedef logic t_t; localparam int C_p = 1; function int f_f(); "
                   "endfunction endpackage\n"},
          {"q.sv", "package q; localparam int D_p = 1, E_p = 2; endpackage\n"},
          {"r.sv", "package r; localparam int R_p = 1; endpackage\n"}},
         R"(module m import p::*; (input t_t a_i); import q::D_p; assign x = |; endmodule)",
         {"t_t", "C_p", "f_f", "D_p", "a_i"},
         {"E_p", "R_p"}},
        {"an import behind the cursor",
         {{"p.sv", "package p; localparam int C_p = 1; endpackage\n"}},
         R"(module m; logic a_l; assign a_l = |; import p::*; endmodule)",
         {"a_l"},
         {"C_p"}},
        {"what a package imports, and does not hand on",
         {{"p.sv", "package p; localparam int C_p = 1; endpackage\n"},
          {"q.sv", "package q; import p::*; localparam int D_p = 1; endpackage\n"}},
         R"(module m; import q::*; assign x = |; endmodule)",
         {"D_p"},
         {"C_p"}},
        {"an event control",
         {{"p.sv", "package p; logic far_l; endpackage\n"}},
         R"(module m(input logic clk_i); parameter P_p = 1; typedef logic t_t; event ev_e;
always @(|) ; endmodule)",
         {"clk_i", "ev_e"},
         {"P_p", "t_t", "m", "far_l", "always_ff"}},
        {"a block in a class's method, and what is around the class",
         {},
         R"(package p; localparam int C_p = 1; class b; int b_f; endclass
class c #(int W_p = 1) extends b; rand int r_f; constraint k_c { r_f > 0; }
function void f(int a_i); foreach (q[i_i]) begin | end endfunction endclass endpackage)",
         {"C_p", "b_f", "W_p", "r_f", "a_i", "i_i", "f", "c", "b"},
         {"k_c"}},
        {"a file that is `include`d in a package",
         {{"p.sv", "package p; localparam int C_p = 1; `include \"asks.sv\"\nendpackage\n"}},
         R"(class c; int c_f; function void f(); | endfunction endclass)",
         {"C_p", "c_f", "c"},
         {}},
        {"the value of a struct's member, in the scope around",
         {},
         R"(module m; typedef struct packed {logic s_f;} s_t; s_t s_l; assign s_l = '{s_f: |}; endmodule)",
         {"s_l", "s_t"},
         {}},
        {"an argument of a macro's call",
         {{"m.svh", "`define SAY(X) $display(X);\n"}},
         R"(`include "m.svh"
module m; initial begin int one_l; `SAY(one_l + |) end endmodule)",
         {"one_l"},
         {}},
    });
}

TEST_CASE("completion: the nearest name comes first, with its type", "[completion][members]") {
    ScratchTree tree("lazyverilog-completion-nearest");
    tree.write("lazyverilog.toml", "[design]\n");
    const auto package = tree.write(
        "p.sv", "package p; localparam int sig_far = 1; localparam int sig_own = 2; endpackage\n");
    const std::string text = "module m import p::*; (input logic [3:0] sig_port);\n"
                             "logic sig_own;\n"
                             "initial begin\n"
                             "  int sig_z_local;\n"
                             "  x = sig_\n"
                             "end\n"
                             "endmodule\n";
    const auto asks = tree.write("asks.sv", text);
    Analyzer analyzer;
    index_project(analyzer, {package, asks});
    const auto uri = uri_from_path(asks);
    analyzer.open(uri, text);
    const auto list = complete_at(analyzer, uri, 4, 10);
    CHECK(index_of_label(list, "sig_z_local") == 0);
    CHECK(index_of_label(list, "sig_port") < index_of_label(list, "sig_far"));
    CHECK(count_label(list, "sig_own") == 1);
    const auto detail = [&](const std::string& name) {
        const auto* item = find_item(list, name);
        return item && item->detail ? *item->detail : std::string{};
    };
    CHECK(detail("sig_port") == "input logic [3:0]");
    CHECK(detail("sig_own") == "logic");
    CHECK(detail("sig_far") == "int");
}

TEST_CASE("completion: another project's open buffer adds no name", "[completion][project-root]") {
    ScratchTree tree("lazyverilog-completion-projects");
    std::vector<std::string> files;
    for (const std::string p : {"a", "b"}) {
        tree.write(p + "/lazyverilog.toml", "[design]\nvcode = \"files.f\"\n");
        files.push_back(tree.write(p + "/one.sv", "module " + p + "_one; endmodule\n"));
        files.push_back(tree.write(p + "/two.sv", "module " + p + "_two;\n  \nendmodule\n"));
    }
    Analyzer analyzer;
    index_project(analyzer, files);
    for (const auto& file : files)
        analyzer.open(uri_from_path(file), *read_file_text_optional(file));
    const auto list = complete_at(analyzer, uri_from_path(files[1]), 1, 2);
    CHECK(has_label(list, "a_one"));
    CHECK_FALSE(has_label(list, "b_one"));
    CHECK_FALSE(has_label(list, "b_two"));
}

namespace {
void check_offered(const std::vector<Case>& cases) {
    for (const auto& each : cases) {
        CAPTURE(each.what);
        ScratchTree tree("lazyverilog-completion-members");
        tree.write("lazyverilog.toml", "[design]\n");
        std::vector<std::string> files;
        for (const auto& [name, text] : each.files)
            files.push_back(tree.write(name, text));
        auto text = each.text;
        const auto cursor = text.find('|');
        text.erase(cursor, 1);
        const auto line = std::count(text.begin(), text.begin() + long(cursor), '\n');
        const auto start = line == 0 ? 0 : text.rfind('\n', cursor - 1) + 1;
        files.push_back(tree.write("asks.sv", text));
        Analyzer analyzer;
        index_project(analyzer, files);
        const auto uri = uri_from_path(files.back());
        analyzer.open(uri, text);
        const auto result = complete_at(analyzer, uri, int(line), int(cursor - start));
        for (const auto& name : each.offered) {
            CAPTURE(name);
            CHECK(count_label(result, name) == 1);
        }
        for (const auto& name : each.not_offered) {
            CAPTURE(name);
            CHECK_FALSE(has_label(result, name));
        }
    }
}
} // namespace

TEST_CASE("completion: names follow each edit of a listed file", "[completion]") {
    // Most edits only change the inside of a module, and the rest of the project is not put
    // together again for them: what does change for the others has to get there all the same.
    ScratchTree tree("lazyverilog-completion-edits");
    tree.write("lazyverilog.toml", "[design]\n");
    const auto pkg = tree.write("pkg.sv", "package pk; typedef enum {ONE, TWO} st_t; endpackage\n");
    const auto sub = tree.write("sub.sv", "module sub(input logic d); endmodule\n");
    const auto top = tree.write("top.sv", "module top; endmodule\n");
    Analyzer analyzer;
    index_project(analyzer, {pkg, sub, top});
    const auto pkg_uri = uri_from_path(pkg), sub_uri = uri_from_path(sub), uri = uri_from_path(top);
    analyzer.open(pkg_uri, "package pk; typedef enum {ONE, TWO} st_t; endpackage\n");
    analyzer.open(sub_uri, "module sub(input logic d); endmodule\n");
    const auto edit = [&](const std::string& of, const std::string& text) {
        analyzer.change(of, text);
        analyzer.wait_for_background_index_idle();
    };
    const auto offered = [&](const std::string& text, const std::string& behind) {
        analyzer.open(uri, text);
        analyzer.wait_for_background_index_idle();
        const auto [line, col] = pos_after(text, behind);
        return complete_at(analyzer, uri, line, col);
    };
    const std::string use = "module top; import pk::*; logic zz; sub u_sub(.";
    const std::string text = use + "d(zz));\n  always_comb zz = \nendmodule\n";

    auto list = offered(text, "comb zz = ");
    CHECK(has_label(list, "ONE"));
    CHECK_FALSE(has_label(list, "THREE"));
    edit(pkg_uri, "package pk; typedef enum {ONE, THREE} st_t; int aa; endpackage\n");
    list = offered(text, "comb zz = ");
    CHECK(has_label(list, "THREE"));
    CHECK(has_label(list, "aa"));
    CHECK_FALSE(has_label(list, "TWO"));
    // The package goes by another name, and back.
    edit(pkg_uri, "package other; typedef enum {ONE, THREE} st_t; endpackage\n");
    CHECK_FALSE(has_label(offered(text, "comb zz = "), "THREE"));
    edit(pkg_uri, "package pk; typedef enum {FOUR} st_t; endpackage\n");
    CHECK(has_label(offered(text, "comb zz = "), "FOUR"));
    // A module more, before the one that there is.
    edit(sub_uri, "module a; endmodule\nmodule sub(input logic d, e); endmodule\n");
    const auto at = analyzer.definition_of(uri, 0, int(use.find("sub u_sub")));
    REQUIRE(at);
    CHECK(at->uri == sub_uri);
    CHECK(at->line == 1);
    // A local name before the cursor, and the same with it gone.
    const std::string more = "module top;\n  logic aaa;\n  assign aaa = \nendmodule\n";
    CHECK(has_label(offered(more, "assign aaa = "), "aaa"));
    CHECK_FALSE(has_label(offered("module top;\n  assign aaa = \nendmodule\n", "assign aaa = "),
                          "aaa"));
}

TEST_CASE("completion: what is declared outside of any unit follows $unit::", "[completion]") {
    Analyzer analyzer;
    const std::string uri = "file:///tmp/completion_unit_scope.sv";
    const std::string text = "int unit_v;\nmodule t;\n  int own;\n  initial own = $unit::;\nendmodule\n";
    analyzer.open(uri, text);
    const auto [line, col] = pos_after(text, "$unit::");
    const auto result = complete_at(analyzer, uri, line, col);
    CHECK(has_label(result, "unit_v"));
    CHECK_FALSE(has_label(result, "own"));
}

TEST_CASE("completion: after a dot in text that the parse did not read", "[completion]") {
    Analyzer analyzer;
    analyzer.open("file:///tmp/unread_lib.sv", R"(package q; localparam int P_A = 1; endpackage
interface i_f; logic v_i; endinterface
module sub(input logic s_i); endmodule
)");
    const std::string uri = "file:///tmp/unread_top.sv";
    const auto offers = [&](const std::string& text, const std::string& after) {
        CAPTURE(text, after);
        analyzer.open(uri, text);
        const auto params = completion_params_after(uri, text, after);
        const auto state = completion_document_state(analyzer, params);
        std::set<std::string> labels;
        for (const auto& item : complete(params, state, analyzer, DesignConfig{}).items)
            labels.insert(item.label);
        return labels;
    };
    using Labels = std::set<std::string>;

    SECTION("a branch that is off") {
        for (const std::string open :
             {"`ifdef NO\n", "`ifdef NO\n`elsif NOR\n", "`ifndef NO\n`else\n",
              "`ifdef NO\n`ifdef NOR\n`endif\n"}) {
            const auto text = "module t;\n  typedef struct {logic g1; logic g2;} g_t;\n"
                              "  g_t g; i_f ii();\n" +
                              open +
                              "  assign a = q::P;\n  assign b = g. ;\n  assign c = ii.v_i;\n"
                              "  sub u (.s_i(1));\n`endif\nendmodule\n";
            CHECK(offers(text, "= q::P") == Labels{"P_A"});
            CHECK(offers(text, "= g.") == Labels{"g1", "g2"});
            CHECK(offers(text, "= ii.") == Labels{"v_i"});
            CHECK(offers(text, "sub u (.") == Labels{".s_i"});
        }
    }
    SECTION("with what the same configuration declares elsewhere") {
        const std::string text = "module t(\n`ifdef NO\n  i_f ii,\n`endif\n  input c);\n"
                                 "`ifndef NO\n  i_g ii();\n`else\n  assign a = ii.v_i;\n`endif\n"
                                 "`ifndef NO\n  assign b = ii. ;\n`endif\nendmodule\n"
                                 "interface i_g; logic v_g; endinterface\n";
        CHECK(offers(text, "a = ii.") == Labels{"v_i"});
        CHECK(offers(text, "b = ii.") == Labels{"v_g"});
    }
    SECTION("the text of a macro") {
        const std::string text = "`define ONE(x) q:: + x\n"
                                 "`define TWO(x) \\\n  case (x) \\\n    q::P_A: begin end \\\n"
                                 "  endcase\n";
        CHECK(offers(text, "ONE(x) q::") == Labels{"P_A"});
        CHECK(offers(text, "    q::") == Labels{"P_A"});
        CHECK(offers("`ifdef NO\n" + text + "`endif\n", "    q::") == Labels{"P_A"});
        // The default of a parameter.
        for (const std::string rest : {"", "|q::P_A", "), B=(q::P_A"})
            CHECK(offers("`define M(V, L=\"\", A=(q::P" + rest + ")) \\\n  f(V, L, A);\n", "A=(q::P") ==
                  Labels{"P_A"});
        // Around it what only a macro has: `` and `".
        CHECK(offers("`define REG(T) \\\n  static bit m_``T = q::P(`\"T`\", `\"`\\`\"T`\\`\"`\");\n",
                     "T = q::") == Labels{"P_A"});
        CHECK(offers("`define REG(T) T``_x = a``T``_b + `T``_c + q::P;\n", "+ q::") ==
              Labels{"P_A"});
    }
    SECTION("an argument that the macro drops") {
        const std::string head = "`define NOP(n, x, c = `CLK)\n`define USE(n, x) assign n = x;\n"
                                 "module t;\n  typedef struct {logic g1; logic g2;} g_t;\n"
                                 "  g_t g; i_f ii(); logic w;\n";
        for (const std::string macro : {"NOP", "NOBODY"}) {
            const auto call = "  `" + macro + "(A, w == g.g1 |=> ##1 $rose(g.g2) &&\n"
                              "      ii.v_i == q::P_A)\n";
            const auto inner = "  `" + macro + "(B, `USE(w, g.g1))\n  `USE(w, `" + macro +
                               "(C, ii.v_i))\n";
            for (const std::string around : {"", "`ifdef NO\n"}) {
                const auto text = head + around + call + inner + (around.empty() ? "" : "`endif\n") +
                                  "  initial begin\n    `" + macro + "(D, g.g2);\n  end\nendmodule\n";
                CHECK(offers(text, "w == g.") == Labels{"g1", "g2"});
                CHECK(offers(text, "$rose(g.") == Labels{"g1", "g2"});
                CHECK(offers(text, "      ii.") == Labels{"v_i"});
                CHECK(offers(text, "== q::") == Labels{"P_A"});
                CHECK(offers(text, "(w, g.") == Labels{"g1", "g2"});
                CHECK(offers(text, "(C, ii.") == Labels{"v_i"});
                CHECK(offers(text, "(D, g.") == Labels{"g1", "g2"});
            }
            // As it is typed, the end is not there yet.
            CHECK(offers(head + "  `" + macro + "(A, g.\nendmodule\n", "(A, g.") ==
                  Labels{"g1", "g2"});
        }
        CHECK(offers(head + "  `USE(w, g.)\nendmodule\n", "(w, g.") == Labels{"g1", "g2"});
        // What a macro declares is no argument that it drops.
        CHECK(offers("`define TD(n) typedef logic n;\nmodule t;\n  `TD(chan_t)\nendmodule\n", "TD(chan")
                  .contains("chan_t"));
        // Of an element, and between the members of a class.
        CHECK(offers(head + "  g_t h [4][2];\n  `NOP(A, h[w[0]][1].g1)\nendmodule\n", "[1].") ==
              Labels{"g1", "g2"});
        CHECK(offers("`define NOP(x)\nclass c;\n  struct {logic g1;} g;\n  `NOP(g.)\nendclass\n",
                     "(g.") == Labels{"g1"});
        // The text of a macro that calls another.
        CHECK(offers("`define NOP(x)\n`define ALL(x) `NOP(q::P + x)\n", "NOP(q::") ==
              Labels{"P_A"});
    }
}

TEST_CASE("completion: the arguments of a call and the parameters of a class, by name",
          "[completion]") {
    using Labels = std::set<std::string>;
    const std::string head =
        "class c #(type T = int, int WID = 3);\n  static int z;\n  localparam L = 1;\n"
        "  function new(int size, int seed = 0); endfunction\n"
        "  function void init(int cycles, int pc, bit zip); endfunction\nendclass\n"
        "module sub #(parameter DEPTH = 1) (input logic d, input logic en);\nendmodule\n"
        "module t;\n  function automatic int f(int alpha, int beta = 1); return alpha; endfunction\n"
        "  c h; logic pc_x;\n";
    const auto offers = [&](const std::string& body, std::string_view behind) {
        Analyzer analyzer;
        const std::string uri = "file:///named_arguments.sv";
        const auto text = head + body + "\nendmodule\n";
        analyzer.open(uri, text);
        const auto params = completion_params_after(uri, text, std::string(behind));
        const auto state = completion_document_state(analyzer, params);
        Labels labels;
        for (const auto& item : complete(params, state, analyzer, DesignConfig{}).items)
            labels.insert(item.label);
        return labels;
    };
    const Labels init{".cycles", ".pc", ".zip"};
    CHECK(offers("  initial h.init(.cycles(1), .pc(2));", "init(.") == init);
    CHECK(offers("  initial h.init(.cycles(1), .pc(2));", "1), .pc") == Labels{".pc"});
    CHECK(offers("  initial h.init(.cycles(1), .zip(2));", "1), .") == Labels{".pc", ".zip"});
    CHECK(offers("  initial h = new(.size(1));", "new(.") == Labels{".size", ".seed"});
    CHECK(offers("  assign pc_x = f(.alpha(1), .beta(2));", "1), .") == Labels{".beta"});
    // As it is typed.
    CHECK(offers("  initial begin\n    h.init(.);\n  end", "init(.") == init);
    CHECK(offers("  initial begin\n    h.init(.\n  end", "init(.") == init);
    CHECK(offers("  initial begin\n    h.init(.cycles(1), .);\n  end", "1), .") ==
          Labels{".pc", ".zip"});
    CHECK(offers("  initial begin\n    h.init(.z);\n  end", "init(.z") == Labels{".zip"});
    // Of lists in each other, the one around the dot.
    CHECK(offers("  sub u (.d(f(.alpha(1))), .en(1));", "f(.") == Labels{".alpha", ".beta"});
    CHECK(offers("  sub u (.d(f(.alpha(1))), .en(1));", "))), .") == Labels{".en"});
    CHECK(offers("  sub #(.DEPTH(f(.alpha(1)))) u ();", "f(.") == Labels{".alpha", ".beta"});
    CHECK(offers("  sub #(.DEPTH(2)) u ();", "#(.") == Labels{".DEPTH"});
    // A class has no localparam that is given.
    CHECK(offers("  c #(.T(bit), .WID(1)) k;", "#(.") == Labels{".T", ".WID"});
    CHECK(offers("  initial c #(.T(bit), .WID(1))::z = 1;", "bit), .") == Labels{".WID"});
    // Nobody knows what is called.
    CHECK(offers("  initial nobody(.a(1));", "nobody(.").empty());
    // An argument of a macro that drops it.
    CHECK(offers("  initial `NOBODY(f(.alpha(1)));", "f(.") == Labels{".alpha", ".beta"});
}

TEST_CASE("completion: the methods the language gives an enum and a string", "[completion]") {
    using Labels = std::set<std::string>;
    Analyzer analyzer;
    const std::string uri = "file:///value_methods.sv";
    const std::string text = "module t;\n  typedef enum {A, B} e_t;\n  e_t e; e_t many[3]; string s; int i;\n"
                             "  initial begin\n    i = e.num();\n    i = s.len();\n    i = i.x;\n"
                             "    i = many.size();\n  end\nendmodule\n";
    analyzer.open(uri, text);
    const auto offers = [&](std::string_view behind) {
        const auto [line, col] = pos_after(text, behind);
        Labels labels;
        for (const auto& item : complete_at(analyzer, uri, line, col).items)
            labels.insert(item.label);
        return labels;
    };
    CHECK(offers("= e.") == Labels{"first", "last", "next", "prev", "num", "name"});
    CHECK(offers("= s.").contains("toupper"));
    CHECK_FALSE(offers("= s.").contains("push_back"));
    CHECK(offers("= i.").empty());
    CHECK(offers("many.").contains("size"));
}
