#include "analyzer.hpp"
#include "config.hpp"
#include "features/code_action.hpp"
#include "features/macro_role.hpp"
#include "project_root.hpp"
#include "string_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <toml++/toml.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>

// ── Body -> role ──────────────────────────────────────────────────────────────

TEST_CASE("macro role: a body ending in ; is statement_terminator_like", "[macro-role]") {
    CHECK(macro_role_for_body(";", false) == "statement_terminator_like");
    CHECK(macro_role_for_body("1;", false) == "statement_terminator_like");
    CHECK(macro_role_for_body("$display(\"x\");  // done", false) ==
          "statement_terminator_like");
    CHECK(macro_role_for_body("x <= 0; /* reset */", false) == "statement_terminator_like");
}

TEST_CASE("macro role: a statement or block is statement_like", "[macro-role]") {
    CHECK(macro_role_for_body("begin a = 1; b = 2; end", false) == "statement_like");
    CHECK(macro_role_for_body("if (x) y = 1;", true) == "statement_like");
    CHECK(macro_role_for_body("for (int i = 0; i < 4; i++) a[i] = 0;", false) ==
          "statement_like");
    CHECK(macro_role_for_body("case (s) 0: a = 1; default: a = 0; endcase", true) ==
          "statement_like");
    CHECK(macro_role_for_body("fork a(); b(); join", false) == "statement_like");
    // A body that continues over lines as the define writes it.
    CHECK(macro_role_for_body("begin \\\n  a = 1; \\\nend", false) == "statement_like");
}

TEST_CASE("macro role: an expression is object_like_expr or function_like_expr",
          "[macro-role]") {
    CHECK(macro_role_for_body("8", false) == "object_like_expr");
    CHECK(macro_role_for_body("(WIDTH - 1)", false) == "object_like_expr");
    CHECK(macro_role_for_body("((a) < (b) ? (a) : (b))", true) == "function_like_expr");
    CHECK(macro_role_for_body("$clog2(x)  // bits", true) == "function_like_expr");
}

TEST_CASE("macro role: a body that maps to no role", "[macro-role]") {
    CHECK_FALSE(macro_role_for_body("", false));
    CHECK_FALSE(macro_role_for_body("// only a comment", false));
    CHECK_FALSE(macro_role_for_body("a = 1; b", false));           // `;` inside, not at the end
    CHECK_FALSE(macro_role_for_body("logic [7:0]", false));        // a declaration head
    CHECK_FALSE(macro_role_for_body("a +", false));                // an expression cut short
    CHECK_FALSE(macro_role_for_body("(a", false));                 // unbalanced
    CHECK_FALSE(macro_role_for_body("begin a = 1;", false));       // a block left open
}

TEST_CASE("macro role: a body that is another macro's call takes that macro's role",
          "[macro-role]") {
    MacroOptions macros; // the built-ins: uvm_info is statement_like
    CHECK(macro_role_for_body("`uvm_info(\"TAG\", m, UVM_LOW)", true, macros) == "statement_like");
    CHECK(macro_role_for_body("`uvm_error(\"TAG\", m) // wrapped", true, macros) ==
          "statement_like");
    // What may sit between a macro's name and its arguments is no gap.
    CHECK(macro_role_for_body("`uvm_info (\"T\", m, UVM_LOW)", true, macros) == "statement_like");
    CHECK(macro_role_for_body("`uvm_info\t(\"T\", m, UVM_LOW)", true, macros) == "statement_like");
    CHECK(macro_role_for_body("`uvm_info/*c*/(\"T\", m, UVM_LOW)", true, macros) ==
          "statement_like");
    CHECK(macro_role_for_body("`uvm_info // c\\\n  (\"T\", m, UVM_LOW)", true, macros) ==
          "statement_like");
    CHECK(macro_role_for_body("`uvm_info \\\n  (\"T\", m, UVM_LOW)", true, macros) ==
          "statement_like");
    CHECK(macro_role_for_body("`uvm_info \\\r\n  (\"T\", m, UVM_LOW)", true, macros) ==
          "statement_like");
    // An inner macro with no role: the wrapper cannot be told apart from it.
    CHECK_FALSE(macro_role_for_body("`B", false, macros));
    CHECK_FALSE(macro_role_for_body("`B(x, (y))", true, macros));
    macros.object_like_expr.push_back("B");
    CHECK(macro_role_for_body("`B", false, macros) == "object_like_expr");
    CHECK(macro_role_for_body("`B(x, (y)) /* c */", true, macros) == "object_like_expr");
    // More code after the usage: the body is classified as any other.
    macros.function_like_expr.push_back("ASSERT_EXPR");
    CHECK(macro_role_for_body("`ASSERT_EXPR(x);", true, macros) == "statement_terminator_like");
    CHECK(macro_role_for_body("`B foo();", false, macros) == "statement_terminator_like");
    CHECK(macro_role_for_body("`B(x) + 1", true, macros) == "function_like_expr");
    // Only flagged whitespace_sensitive: still no role to take.
    macros.whitespace_sensitive.push_back("RAW");
    CHECK_FALSE(macro_role_for_body("`RAW(a  b)", true, macros));
}

TEST_CASE("macro role: strings, block labels and assignment patterns", "[macro-role]") {
    // A `;` inside a string is no statement end.
    CHECK(macro_role_for_body("$sformatf(\"a;b\")", false) == "object_like_expr");
    CHECK(macro_role_for_body("$display(\"a;b\");", false) == "statement_terminator_like");
    CHECK(macro_role_for_body("$sformatf(\"\"\"a\";b\"\"\")", false) == "object_like_expr");
    // A block's end label.
    CHECK(macro_role_for_body("begin : blk a = 1; end : blk", false) == "statement_like");
    CHECK(macro_role_for_body("fork a(); join_none : f", false) == "statement_like");
    // `default` in an assignment pattern is no statement keyword.
    CHECK(macro_role_for_body("'{default: 0}", false) == "object_like_expr");
    CHECK_FALSE(macro_role_for_body("default: 0", false));
}

TEST_CASE("macro role: a macro listed in any role, or as whitespace_sensitive, is configured",
          "[macro-role]") {
    MacroOptions macros;
    CHECK(macro_role_configured(macros, "uvm_info")); // built-in
    CHECK_FALSE(macro_role_configured(macros, "FOO"));
    macros.statement_terminator_like.push_back("`FOO");
    CHECK(macro_role_configured(macros, "FOO"));
    macros.whitespace_sensitive.push_back("BAR");
    CHECK(macro_role_configured(macros, "BAR"));
}

// ── The lazyverilog.toml edit ─────────────────────────────────────────────────

namespace {

std::string applied(const std::string& toml, const MacroTomlInsertion& ins) {
    return toml.substr(0, ins.offset) + ins.text + toml.substr(ins.offset);
}

std::vector<std::string> role_names(const std::string& toml, const std::string& role) {
    std::vector<std::string> out;
    auto parsed = toml::parse(toml);
    if (auto arr = parsed["format"]["macros"][role].as_array())
        for (const auto& v : *arr)
            if (auto s = v.value<std::string>())
                out.push_back(*s);
    return out;
}

} // namespace

TEST_CASE("macro role toml: a file without [format.macros] gets the section", "[macro-role]") {
    const std::string toml = "# project\n[design]\nvcode = \"x.f\" # filelist\n";
    auto ins = macro_role_toml_insertion(toml, "statement_terminator_like", "FOO");
    REQUIRE(ins);
    CHECK(applied(toml, *ins) == "# project\n[design]\nvcode = \"x.f\" # filelist\n"
                               "\n[format.macros]\nstatement_terminator_like = [\"FOO\"]\n");

    // No newline at the end of the file.
    const std::string bare = "[design]";
    auto ins2 = macro_role_toml_insertion(bare, "object_like_expr", "W");
    REQUIRE(ins2);
    CHECK(applied(bare, *ins2) == "[design]\n\n[format.macros]\nobject_like_expr = [\"W\"]\n");
}

TEST_CASE("macro role toml: an existing array gets the name appended", "[macro-role]") {
    const std::string one_line = "[format.macros]\n"
                                 "statement_like = [\"A\", \"B\"] # mine\n"
                                 "[lint]\n";
    auto ins = macro_role_toml_insertion(one_line, "statement_like", "FOO");
    REQUIRE(ins);
    CHECK(applied(one_line, *ins) == "[format.macros]\n"
                                   "statement_like = [\"A\", \"B\", \"FOO\"] # mine\n"
                                   "[lint]\n");

    const std::string multi = "[format.macros]\n"
                              "statement_like = [\n"
                              "  \"A\", # first\n"
                              "  \"B\",\n"
                              "]\n";
    auto ins2 = macro_role_toml_insertion(multi, "statement_like", "FOO");
    REQUIRE(ins2);
    CHECK(role_names(applied(multi, *ins2), "statement_like") ==
          std::vector<std::string>{"A", "B", "FOO"});
    CHECK(applied(multi, *ins2).starts_with("[format.macros]\nstatement_like = [\n  \"A\", # first\n"));

    const std::string empty = "[format.macros]\nobject_like_expr = []\n";
    auto ins3 = macro_role_toml_insertion(empty, "object_like_expr", "W");
    REQUIRE(ins3);
    CHECK(applied(empty, *ins3) == "[format.macros]\nobject_like_expr = [\"W\"]\n");
}

TEST_CASE("macro role toml: the section without the role gets the key", "[macro-role]") {
    const std::string toml = "[format]\nindent_size = 4\n\n[format.macros] # roles\n"
                             "statement_like = [\"A\"]\n\n[lint]\n";
    auto ins = macro_role_toml_insertion(toml, "statement_terminator_like", "FOO");
    REQUIRE(ins);
    const auto after = applied(toml, *ins);
    CHECK(after == "[format]\nindent_size = 4\n\n[format.macros] # roles\n"
                   "statement_terminator_like = [\"FOO\"]\n"
                   "statement_like = [\"A\"]\n\n[lint]\n");
}

TEST_CASE("macro role toml: a CRLF file keeps its line endings", "[macro-role]") {
    const std::string fresh = "[design]\r\nvcode = \"x.f\"\r\n";
    auto ins = macro_role_toml_insertion(fresh, "statement_like", "FOO");
    REQUIRE(ins);
    CHECK(applied(fresh, *ins) == "[design]\r\nvcode = \"x.f\"\r\n"
                                  "\r\n[format.macros]\r\nstatement_like = [\"FOO\"]\r\n");

    const std::string section = "[format.macros]\r\nstatement_like = [\"A\"]\r\n";
    auto ins2 = macro_role_toml_insertion(section, "object_like_expr", "W");
    REQUIRE(ins2);
    CHECK(applied(section, *ins2) ==
          "[format.macros]\r\nobject_like_expr = [\"W\"]\r\nstatement_like = [\"A\"]\r\n");

    const std::string multi = "[format.macros]\r\nstatement_like = [\r\n  \"A\",\r\n]\r\n";
    auto ins3 = macro_role_toml_insertion(multi, "statement_like", "FOO");
    REQUIRE(ins3);
    CHECK(applied(multi, *ins3) == "[format.macros]\r\nstatement_like = [\r\n  \"A\", \"FOO\",\r\n]\r\n");
}

TEST_CASE("macro role toml: a file it cannot edit cleanly gets no edit", "[macro-role]") {
    // Not TOML.
    CHECK_FALSE(macro_role_toml_insertion("[design\n", "statement_like", "FOO"));
    // The macros table written another way than a [format.macros] header.
    CHECK_FALSE(macro_role_toml_insertion("[format]\nmacros.statement_like = [\"A\"]\n",
                                          "statement_like", "FOO"));
    CHECK_FALSE(macro_role_toml_insertion("[format]\nmacros = { statement_like = [\"A\"] }\n",
                                          "statement_like", "FOO"));
}

// ── The code action ───────────────────────────────────────────────────────────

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

void index_project(Analyzer& analyzer, const std::vector<std::string>& files) {
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files(files);
    analyzer.wait_for_background_index_idle();
}

std::vector<CodeAction> actions_at(const Analyzer& analyzer, const Config& config,
                                   const std::string& uri, const std::string& text,
                                   std::string_view after) {
    const size_t at = text.find(after);
    REQUIRE(at != std::string::npos);
    const size_t offset = at + after.size();
    const auto head = std::string_view(text).substr(0, offset);
    const int line = (int)std::count(head.begin(), head.end(), '\n');
    const size_t line_start = head.rfind('\n') == std::string_view::npos ? 0 : head.rfind('\n') + 1;
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = lsPosition(line, (int)(offset - line_start));
    params.range.end = params.range.start;
    return provide_code_actions(analyzer, config, params);
}

const CodeAction* find_register(const std::vector<CodeAction>& actions) {
    for (const auto& a : actions)
        if (a.title.starts_with("Register "))
            return &a;
    return nullptr;
}

/// The text @p action's edit makes of @p toml_path's @p toml.
std::string edited(const CodeAction& action, const std::string& toml_path,
                   const std::string& toml) {
    REQUIRE(action.edit);
    REQUIRE(action.edit->changes);
    REQUIRE(action.edit->changes->size() == 1);
    const auto& [uri, edits] = *action.edit->changes->begin();
    CHECK(uri == uri_from_path(toml_path));
    REQUIRE(edits.size() == 1);
    const auto& e = edits[0];
    CHECK(e.range.start.line == e.range.end.line);
    CHECK(e.range.start.character == e.range.end.character);
    size_t pos = 0;
    for (int l = 0; l < e.range.start.line; ++l)
        pos = toml.find('\n', pos) + 1;
    pos += e.range.start.character;
    return toml.substr(0, pos) + e.newText + toml.substr(pos);
}

} // namespace

TEST_CASE("macro role action: registers a macro whose define ends in ; (new section)",
          "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-new-section");
    const std::string toml = "# chip\n[design]\n";
    const auto toml_path = tree.write("lazyverilog.toml", toml);
    std::vector<std::string> files{tree.write("inc/defs.svh", "`define FOO 1;\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  initial begin\n    x = `FOO\n    y = 2;\n  end\nendmodule\n";
    const auto uri = uri_from_path(tree.write("rtl/m.sv", text));
    analyzer.open(uri, text);

    const Config config = load_config(tree.root);
    auto actions = actions_at(analyzer, config, uri, text, "x = `F");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register FOO as statement_terminator_like in lazyverilog.toml");
    const std::string after =
        "# chip\n[design]\n\n[format.macros]\nstatement_terminator_like = [\"FOO\"]\n";
    CHECK(edited(*action, toml_path, toml) == after);
    // The client saves the toml after the edit when the buffer holds exactly
    // the text the edit was computed for (it had no unsaved changes), so the
    // config reloads and a second accept is computed from the new file.
    REQUIRE(action->command.has_value());
    CHECK(action->command->command == "lazyverilog.macroRoleRegistered");
    REQUIRE(action->command->arguments.has_value());
    REQUIRE(action->command->arguments->size() == 2);
    std::string arg_uri, arg_text;
    lsp::Any uri_arg = (*action->command->arguments)[0];
    lsp::Any text_arg = (*action->command->arguments)[1];
    uri_arg.Get(arg_uri);
    text_arg.Get(arg_text);
    CHECK(arg_uri == uri_from_path(toml_path));
    CHECK(arg_text == after);
}

TEST_CASE("macro role action: appends to the existing array", "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-append");
    const std::string toml = "[format.macros]\nstatement_like = [\"CHECK\"] # ours\n";
    const auto toml_path = tree.write("lazyverilog.toml", toml);
    const std::string text = "`define CLR(r) begin r <= '0; end\n"
                             "module m;\n  always_ff @(posedge clk) `CLR(q)\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    Analyzer analyzer;
    index_project(analyzer, {});
    analyzer.open(uri, text);

    const Config config = load_config(tree.root);
    auto actions = actions_at(analyzer, config, uri, text, ") `C");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register CLR as statement_like in lazyverilog.toml");
    CHECK(edited(*action, toml_path, toml) ==
          "[format.macros]\nstatement_like = [\"CHECK\", \"CLR\"] # ours\n");
}

TEST_CASE("macro role action: not offered when the macro is registered, unknown, "
          "ambiguous or has no toml",
          "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-refusals");
    tree.write("chip/lazyverilog.toml",
               "[format.macros]\nwhitespace_sensitive = [\"RAW\"]\nobject_like_expr = [\"W\"]\n");
    std::vector<std::string> files{
        tree.write("chip/inc/a.svh", "`define TWO 1;\n`define RAW 3\n`define W 8\n`define ONE 1;\n"),
        tree.write("chip/inc/b.svh", "`define TWO 2\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  assign a = `W;\n  assign b = `RAW;\n"
                             "  assign c = `TWO;\n  assign d = `NOPE;\n  assign e = `ONE\nendmodule\n";
    const auto uri = uri_from_path(tree.write("chip/rtl/m.sv", text));
    analyzer.open(uri, text);
    const Config config = load_config(tree.root / "chip");

    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "a = `"))); // listed
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "b = `"))); // ws-sensitive
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "c = `"))); // disagree
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "d = `"))); // undefined
    // The same project's one-definition macro is offered.
    CHECK(find_register(actions_at(analyzer, config, uri, text, "e = `")));

    // No lazyverilog.toml governs the file: never create one.
    const std::string loose_text = "`define LOOSE 1;\nmodule m;\n  initial x = `LOOSE\nendmodule\n";
    const auto loose = uri_from_path(tree.write("loose/m.sv", loose_text));
    analyzer.open(loose, loose_text);
    CHECK_FALSE(find_register(actions_at(analyzer, Config{}, loose, loose_text, "x = `")));
}

TEST_CASE("macro role action: a define continued over lines maps by its whole body",
          "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-multiline");
    const std::string toml = "[format.macros]\n";
    const auto toml_path = tree.write("lazyverilog.toml", toml);
    const std::string text = "`define CLR(r) begin \\\n  r <= '0; // clear \\\nend\n"
                             "module m;\n  always_ff @(posedge clk) `CLR(q)\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    Analyzer analyzer;
    index_project(analyzer, {});
    analyzer.open(uri, text);

    const Config config = load_config(tree.root);
    const auto actions = actions_at(analyzer, config, uri, text, ") `CLR");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register CLR as statement_like in lazyverilog.toml");
    CHECK(edited(*action, toml_path, toml) == "[format.macros]\nstatement_like = [\"CLR\"]\n");
}

TEST_CASE("macro role action: a wrapper of a built-in macro is offered its role", "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-wrapper");
    const std::string toml = "[design]\n";
    const auto toml_path = tree.write("lazyverilog.toml", toml);
    const std::string text = "`define MY_INFO(m) `uvm_info(\"TAG\", m, UVM_LOW)\n"
                             "`define MY_SPACED(m) `uvm_info \\\n    (\"TAG\", m, UVM_LOW)\n"
                             "`define MY_ALIAS `NOBODY\n"
                             "class c;\n  task run();\n    `MY_INFO(\"hi\")\n"
                             "    `MY_SPACED(\"hi\")\n    `MY_ALIAS\n"
                             "  endtask\nendclass\n";
    const auto uri = uri_from_path(tree.write("c.sv", text));
    Analyzer analyzer;
    index_project(analyzer, {});
    analyzer.open(uri, text);

    const Config config = load_config(tree.root);
    const auto actions = actions_at(analyzer, config, uri, text, "    `MY_I");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register MY_INFO as statement_like in lazyverilog.toml");
    CHECK(edited(*action, toml_path, toml) ==
          "[design]\n\n[format.macros]\nstatement_like = [\"MY_INFO\"]\n");
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "    `MY_A")));
    const auto spaced_actions = actions_at(analyzer, config, uri, text, "    `MY_S");
    const auto* spaced = find_register(spaced_actions);
    REQUIRE(spaced);
    CHECK(spaced->title == "Register MY_SPACED as statement_like in lazyverilog.toml");
}

TEST_CASE("macro role action: a wrapper followed by more code is classified by its body",
          "[macro-role]") {
    // The reviewer's w0/w1 shape: CHECK wraps an expression macro and adds `;`.
    ScratchTree tree("lazyverilog-macro-role-wrapper-more");
    const std::string toml = "[format.macros]\nfunction_like_expr = [\"ASSERT_EXPR\"]\n";
    tree.write("lazyverilog.toml", toml);
    const std::string text = "`define CHECK(x) `ASSERT_EXPR(x);\n"
                             "module m;\n  initial begin\n    `CHECK(a)\n    y = 1;\n  end\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    Analyzer analyzer;
    index_project(analyzer, {});
    analyzer.open(uri, text);
    const auto actions = actions_at(analyzer, load_config(tree.root), uri, text, "    `CH");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register CHECK as statement_terminator_like in lazyverilog.toml");
}

TEST_CASE("macro role action: another project's definition does not count", "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-other-project");
    const std::string toml = "[design]\n";
    tree.write("chip_a/lazyverilog.toml", toml);
    tree.write("chip_b/lazyverilog.toml", toml);
    std::vector<std::string> files{tree.write("chip_a/inc/a.svh", "`define SHARED 1;\n"),
                                   tree.write("chip_b/inc/b.svh", "`define SHARED 2\n")};
    Analyzer analyzer;
    index_project(analyzer, files);

    const std::string text = "module m;\n  initial x = `SHARED\nendmodule\n";
    const auto uri = uri_from_path(tree.write("chip_a/rtl/m.sv", text));
    analyzer.open(uri, text);
    const auto actions =
        actions_at(analyzer, load_config(tree.root / "chip_a"), uri, text, "x = `");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register SHARED as statement_terminator_like in lazyverilog.toml");
}

TEST_CASE("macro role action: an open buffer's define is read over its file on disk",
          "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-open-buffer");
    tree.write("lazyverilog.toml", "[design]\n");
    const auto header = tree.write("inc/live.svh", "`define LIVE 1\n");
    Analyzer analyzer;
    index_project(analyzer, {header});
    // Edited, not saved: the define now ends in `;`.  The publish that would
    // put the buffer into the snapshot is held back, as it is between
    // keystrokes.
    analyzer.set_project_index_publish_debounce_ms(60'000);
    analyzer.open(uri_from_path(header), "`define LIVE 1;\n");
    // What the skip of files read live is for: the published snapshot still
    // holds the header as on disk, whose `1` maps to object_like_expr.  Read
    // too, it would make the definitions disagree and refuse the action.
    bool stale_published = false;
    if (const auto snapshot = analyzer.project_index_snapshot())
        for (const auto& shard : snapshot->shards)
            if (shard.index)
                for (const auto& mac : shard.index->macros)
                    if (mac.name == "LIVE" && mac.body.find(';') == std::string::npos)
                        stale_published = true;
    REQUIRE(stale_published);

    const std::string text = "module m;\n  initial x = `LIVE\nendmodule\n";
    const auto uri = uri_from_path(tree.write("rtl/m.sv", text));
    analyzer.open(uri, text);
    const auto actions = actions_at(analyzer, load_config(tree.root), uri, text, "x = `");
    const auto* action = find_register(actions);
    REQUIRE(action);
    CHECK(action->title == "Register LIVE as statement_terminator_like in lazyverilog.toml");
}

TEST_CASE("macro role action: an implicit project is not offered one, as config_for() serves it "
          "no config",
          "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-implicit");
    const std::string text = "`define FOO 1;\nmodule m;\n  initial x = `FOO\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    auto resolver = std::make_shared<ProjectRootResolver>();
    resolver->set_implicit_roots({std::filesystem::canonical(tree.root)});
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.open(uri, text);
    // The resolver has the file in the implicit project; a toml written now is
    // not seen until it looks again, and config_for() serves the defaults.
    CHECK_FALSE(find_register(actions_at(analyzer, Config{}, uri, text, "x = `")));
    tree.write("lazyverilog.toml", "[design]\n");
    CHECK_FALSE(find_register(actions_at(analyzer, Config{}, uri, text, "x = `")));

    // The control: the same setup with the toml there before the resolver
    // looks is an explicit project, and is offered the action.
    ScratchTree explicit_tree("lazyverilog-macro-role-implicit-control");
    explicit_tree.write("lazyverilog.toml", "[design]\n");
    const auto explicit_uri = uri_from_path(explicit_tree.write("m.sv", text));
    auto explicit_resolver = std::make_shared<ProjectRootResolver>();
    explicit_resolver->set_implicit_roots({std::filesystem::canonical(explicit_tree.root)});
    Analyzer explicit_analyzer;
    explicit_analyzer.set_project_index_publish_debounce_ms(0);
    explicit_analyzer.set_project_root_resolver(explicit_resolver);
    explicit_analyzer.open(explicit_uri, text);
    CHECK(find_register(actions_at(explicit_analyzer, load_config(explicit_tree.root), explicit_uri,
                                   text, "x = `")));
}

TEST_CASE("macro role action: a macro name inside a comment is not a usage", "[macro-role]") {
    ScratchTree tree("lazyverilog-macro-role-comment");
    tree.write("lazyverilog.toml", "[design]\n");
    const std::string text = "`define FOO 1;\nmodule m;\n  // x = `FOO\n  /* y = `FOO */\n"
                             "  initial z = `FOO\nendmodule\n";
    const auto uri = uri_from_path(tree.write("m.sv", text));
    Analyzer analyzer;
    index_project(analyzer, {});
    analyzer.open(uri, text);
    const Config config = load_config(tree.root);
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "x = `")));
    CHECK_FALSE(find_register(actions_at(analyzer, config, uri, text, "y = `")));
    CHECK(find_register(actions_at(analyzer, config, uri, text, "z = `")));
}
