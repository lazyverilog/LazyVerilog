// A rename edits every use of a symbol, or says why it does not.  Each case
// marks in the source what has to change, applies the edits, and has slang
// elaborate the result.
#include "scaling.hpp"
#include "unread_names.hpp"
#include "analyzer.hpp"
#include "features/references.hpp"
#include "features/rename.hpp"
#include "string_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <thread>

#include <slang/ast/Compilation.h>
#include <slang/diagnostics/DiagnosticEngine.h>
#include <slang/parsing/Preprocessor.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>
#include <slang/util/Bag.h>

namespace {
namespace fs = std::filesystem;

/// A use that has to be renamed is written `<name>`.
constexpr char kOpen = '\x01', kClose = '\x02';

struct Source {
    std::string name;
    std::string text;            ///< without the marks
    std::vector<size_t> marks;   ///< offsets of the marked names
    bool listed;                 ///< in the filelist, or only `include`d
};

struct Project {
    fs::path dir;
    std::string symbol;
    std::vector<Source> files;
    /// Macros of a library, which slang is told of and the server is not.
    std::vector<std::string> library;
    /// Its design units, likewise.
    std::string outside;
    /// slang reads each file with the macros of those before it.
    bool carries_macros{false};

    /// @p files are (name, text) with `<symbol>` marked; an `.svh` is not listed.
    Project(std::string name, const std::vector<std::pair<std::string, std::string>>& sources)
        : symbol(std::move(name)) {
        dir = fs::temp_directory_path() /
              ("lv_rename_complete_" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
        dir = fs::canonical(dir);
        const std::string mark = "<" + symbol + ">";
        for (const auto& [file, marked] : sources) {
            Source source{file, {}, {}, !file.ends_with(".svh")};
            for (size_t at = 0; at < marked.size();) {
                if (marked.compare(at, mark.size(), mark) == 0) {
                    source.marks.push_back(source.text.size());
                    source.text += symbol;
                    at += mark.size();
                } else {
                    source.text += marked[at++];
                }
            }
            fs::create_directories((dir / file).parent_path());
            std::ofstream(dir / file, std::ios::binary) << source.text;
            files.push_back(std::move(source));
        }
    }
    ~Project() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    const Source& file(const std::string& name) const {
        return *std::ranges::find(files, name, &Source::name);
    }
    std::string uri(const std::string& file) const { return uri_from_path(dir / file); }

    static lsPosition position(const std::string& text, size_t offset) {
        const auto line = std::count(text.begin(), text.begin() + offset, '\n');
        const auto end = text.rfind('\n', offset ? offset - 1 : 0);
        const auto start = end == std::string::npos ? 0 : end + 1;
        return lsPosition((int)line, lsp_column_width(std::string_view(text).substr(start, offset - start)));
    }

    /// The files in the filelist, and @p open of them (or all) in buffers.
    /// @p reopened: every file was opened and closed before.
    void load(Analyzer& analyzer, const std::string& asking, bool all_open,
              bool reopened = false) const {
        analyzer.set_project_index_publish_debounce_ms(0);
        std::vector<std::string> paths;
        for (const auto& file : files)
            if (file.listed)
                paths.push_back((dir / file.name).string());
        analyzer.set_extra_files(paths);
        analyzer.wait_for_background_index_idle();
        for (const auto& file : files)
            if (reopened) {
                analyzer.open(uri(file.name), file.text);
                analyzer.get_parsed_state(uri(file.name), std::chrono::seconds(10));
                analyzer.wait_for_background_index_idle();
                analyzer.close(uri(file.name));
                analyzer.wait_for_background_index_idle();
            }
        for (const auto& file : files)
            if (all_open || file.name == asking)
                analyzer.open(uri(file.name), file.text);
        analyzer.wait_for_background_index_idle();
        analyzer.reparse_open_headers_missing_includer();
        for (const auto& file : files)
            if (all_open || file.name == asking)
                analyzer.get_parsed_state(uri(file.name), std::chrono::seconds(10));
        analyzer.wait_for_background_index_idle();
    }

    /// @p edit applied to the files; what changed is what was marked.
    std::map<std::string, std::string> apply(const lsWorkspaceEdit& edit) const {
        std::map<std::string, std::string> result;
        REQUIRE(edit.changes.has_value());
        size_t used = 0;
        for (const auto& file : files) {
            auto text = file.text;
            const auto it = edit.changes->find(uri(file.name));
            if (it != edit.changes->end()) {
                ++used;
                std::map<size_t, const lsTextEdit*, std::greater<>> at;
                for (const auto& e : it->second)
                    at.emplace(lsp_position_to_byte_offset(text, e.range.start.line,
                                                           e.range.start.character),
                               &e);
                CHECK(at.size() == it->second.size());
                for (const auto& [offset, e] : at)
                    text.replace(offset, e->range.end.character - e->range.start.character,
                                 e->newText);
            }
            result[file.name] = std::move(text);
        }
        CHECK(used == edit.changes->size());
        return result;
    }

    /// The files with every marked name replaced.
    std::map<std::string, std::string> expected(const std::string& new_name) const {
        std::map<std::string, std::string> result;
        for (const auto& file : files) {
            auto text = file.text;
            for (auto it = file.marks.rbegin(); it != file.marks.rend(); ++it)
                text.replace(*it, symbol.size(), new_name);
            result[file.name] = std::move(text);
        }
        return result;
    }

    /// slang's errors for @p texts, compiled as one unit per listed file.
    std::string errors(const std::map<std::string, std::string>& texts) const {
        slang::SourceManager sm;
        const auto out = dir / "applied";
        for (const auto& [name, text] : texts) {
            fs::create_directories((out / name).parent_path());
            std::ofstream(out / name, std::ios::binary) << text;
        }
        slang::ast::Compilation compilation;
        slang::parsing::PreprocessorOptions macros;
        macros.predefines = library;
        slang::syntax::SyntaxTree::MacroList carried;
        if (!outside.empty())
            compilation.addSyntaxTree(
                slang::syntax::SyntaxTree::fromText(outside, sm, "outside", "outside.sv"));
        for (const auto& file : files)
            if (file.listed) {
                auto buffer = sm.readSource((out / file.name).string(), nullptr);
                REQUIRE(buffer.has_value());
                auto tree = slang::syntax::SyntaxTree::fromBuffer(*buffer, sm, slang::Bag(macros),
                                                                  carried);
                compilation.addSyntaxTree(tree);
                if (carries_macros)
                    carried = tree->getDefinedMacros();
            }
        std::string text;
        for (const auto& diag : compilation.getAllDiagnostics())
            if (diag.isError())
                text += std::string(slang::toString(diag.code)) + "\n";
        fs::remove_all(out);
        return text;
    }
};

TextDocumentRename::Params rename_params(const std::string& uri, lsPosition at) {
    TextDocumentRename::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = at;
    params.newName = "renamed_one";
    return params;
}

lsTextDocumentPositionParams position_params(const std::string& uri, lsPosition at) {
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = at;
    return params;
}

/// From every marked name, with only its file open and with all of them:
/// exactly the marked names change, and slang still takes the result.
/// @p from names the one file to ask from, when a definition is not found from
/// the others.
void check_complete(const Project& project, const std::string& from = {}, bool reopened = false) {
    REQUIRE(project.errors(project.expected(project.symbol)) == "");
    const auto expected = project.expected("renamed_one");
    REQUIRE(project.errors(expected) == "");
    for (const bool all_open : {false, true})
        for (const auto& file : project.files) {
            if (file.marks.empty() || (!from.empty() && file.name != from))
                continue;
            Analyzer analyzer;
            project.load(analyzer, file.name, all_open, reopened);
            for (const auto offset : file.marks) {
                const auto at = Project::position(file.text, offset);
                CAPTURE(all_open, file.name, at.line, at.character);
                CHECK(prepare_rename(analyzer, position_params(project.uri(file.name), at)));
                const auto result =
                    project.apply(provide_rename(analyzer, rename_params(project.uri(file.name), at)));
                for (const auto& [name, text] : result)
                    CHECK(text == expected.at(name));
                TextDocumentReferences::Params refs;
                refs.textDocument.uri.raw_uri_ = project.uri(file.name);
                refs.position = at;
                size_t marked = 0;
                for (const auto& f : project.files)
                    marked += f.marks.size();
                CHECK(provide_references(analyzer, refs).size() == marked);
            }
        }
}

/// From every marked name: refused, by prepareRename too, with @p why.
void check_refused(const Project& project, const std::string& why) {
    REQUIRE(std::ranges::any_of(project.files, [](const auto& each) { return !each.marks.empty(); }));
    REQUIRE(project.errors(project.expected(project.symbol)) == "");
    for (const bool all_open : {false, true})
        for (const auto& file : project.files) {
            if (file.marks.empty())
                continue;
            Analyzer analyzer;
            project.load(analyzer, file.name, all_open);
            for (const auto offset : file.marks) {
                const auto at = Project::position(file.text, offset);
                CAPTURE(all_open, file.name, at.line, at.character);
                CHECK_THROWS_WITH(
                    prepare_rename(analyzer, position_params(project.uri(file.name), at)),
                    Catch::Matchers::ContainsSubstring(why));
                CHECK_THROWS_WITH(
                    provide_rename(analyzer, rename_params(project.uri(file.name), at)),
                    Catch::Matchers::ContainsSubstring(why));
            }
        }
}

/// The places that the rename of @p symbol from its first mark, which is in the first of
/// @p files, changes, as "file:line "; or "refused".  @p typed: one of the files, which has
/// its text in a buffer alone.
std::string renamed_from_first(const std::string& symbol,
                               const std::vector<std::pair<std::string, std::string>>& files,
                               const std::string& typed = {}, const std::string& before = {}) {
    const Project project(symbol, files);
    const auto& file = project.files.front();
    Analyzer analyzer;
    if (!typed.empty()) // on the disk is another text than in the buffer
        std::ofstream(project.dir / typed)
            << (before.empty() ? "// before\n" + project.file(typed).text : before);
    project.load(analyzer, file.name, false);
    if (!typed.empty()) {
        analyzer.enqueue_parse(project.uri(typed), project.file(typed).text);
        REQUIRE(analyzer.wait_until_read());
    }
    const auto at = Project::position(file.text, file.marks.front());
    std::string refusal, places;
    for (const auto& place : analyzer.rename_locations(project.uri(file.name), at.line,
                                                       at.character, "other", refusal))
        places += fs::path(path_from_file_uri(place.uri)).filename().string() + ":" +
                  std::to_string(place.line + 1) + " ";
    return refusal.empty() ? places : "refused";
}

/// From every marked name: changed everywhere or refused, never the one without
/// the other.
void check_complete_or_refused(const Project& project) {
    REQUIRE(project.errors(project.expected("renamed_one")) == "");
    for (const bool all_open : {false, true})
        for (const auto& file : project.files)
            for (const auto offset : file.marks) {
                Analyzer analyzer;
                project.load(analyzer, file.name, all_open);
                const auto at = Project::position(file.text, offset);
                CAPTURE(all_open, file.name, at.line);
                try {
                    const auto edit =
                        provide_rename(analyzer, rename_params(project.uri(file.name), at));
                    for (const auto& [name, text] : project.apply(edit))
                        CHECK(text == project.expected("renamed_one").at(name));
                } catch (const RenameRefused& refused) {
                    CHECK(std::string(refused.what()).find(project.symbol) != std::string::npos);
                }
            }
}

} // namespace

TEST_CASE("rename complete: a static method through every way to write its class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "make",
        {{"lib_pkg.sv", "package lib_pkg;\n`include \"factory.svh\"\nendpackage\n"},
         {"factory.svh", "class factory #(int W = 8);\n"
                         "  static function int <make>(int a); return a + W; endfunction\n"
                         "  static function int twice(int a); return <make>(a) + <make>(a); endfunction\n"
                         "endclass\n"
                         "class plain;\n"
                         "  static function int make(int a); return a; endfunction\n"
                         "endclass\n"},
         {"use_pkg.sv", "package use_pkg;\nimport lib_pkg::*;\n`include \"use.svh\"\nendpackage\n"},
         {"use.svh", "typedef factory #(4) f4_t;\n"
                     "class wide extends factory #(16);\n"
                     "  function int inherited(); return <make>(1) + super.<make>(2) + this.<make>(3); endfunction\n"
                     "endclass\n"
                     "class user;\n"
                     "  function int all();\n"
                     "    wide w = new;\n"
                     "    all = factory#(3)::<make>(1) + factory#()::<make>(1) + f4_t::<make>(2) + wide::<make>(3);\n"
                     "    all += lib_pkg::factory#(5)::<make>(4) + w.<make>(5);\n"
                     "    all += plain::make(1) + lib_pkg::plain::make(2);\n"
                     "  endfunction\n"
                     "endclass\n"},
         {"top.sv", "module top;\n  import use_pkg::*;\n  wide w;\n"
                    "  initial begin\n    int make;\n    w = new;\n"
                    "    make = wide::<make>(1) + lib_pkg::factory#(2)::<make>(2) + w.<make>(3);\n"
                    "  end\nendmodule\n"}}));
}

TEST_CASE("rename complete: a virtual method, its overrides and calls through handles",
          "[rename][rename-complete]") {
    check_complete(Project(
        "drive",
        {{"base_pkg.sv", "package base_pkg;\n`include \"drv.svh\"\nendpackage\n"},
         {"drv.svh", "class drv;\n  extern virtual function int <drive>(int n);\nendclass\n"
                     "function int drv::<drive>(int n);\n  return n;\nendfunction\n"
                     "class agent;\n  drv d;\n  drv many[4];\n"
                     "  function drv get(); return d; endfunction\nendclass\n"},
         {"ext_pkg.sv", "package ext_pkg;\nimport base_pkg::*;\n`include \"ext.svh\"\nendpackage\n"},
         {"ext.svh", "class fast extends drv;\n"
                     "  virtual function int <drive>(int n); return super.<drive>(n) + 1; endfunction\n"
                     "endclass\n"
                     "class faster extends fast;\n"
                     "  virtual function int <drive>(int n); return super.<drive>(n) + 1; endfunction\n"
                     "endclass\n"
                     "class car;\n  function int drive(int n); return n; endfunction\nendclass\n"
                     "class env;\n  agent a;\n  car c;\n"
                     "  function int run();\n"
                     "    run = a.d.<drive>(1);\n    run += a.many[2].<drive>(2);\n"
                     "   \n    run += c.drive(4);\n"
                     "  endfunction\nendclass\n"}}));
}

TEST_CASE("rename complete: a method that is not virtual, hidden by one of its name",
          "[rename][rename-complete]") {
    const auto classes = [](const std::string& above, const std::string& below) {
        return Project("size", {{"a_pkg.sv", "package a_pkg;\n"
                                             "class above;\n"
                                             "  function int " + above + "(); return 1; endfunction\n"
                                             "endclass\n"
                                             "class below extends above;\n"
                                             "  function int " + below + "(); return super." + above +
                                                 "() + 1; endfunction\n"
                                             "endclass\nendpackage\n"},
                                {"b.sv", "module b;\n  import a_pkg::*;\n  above a;\n  below c;\n"
                                         "  initial begin\n    c = new;\n    a = c;\n"
                                         "    $display(a." + above + "(), c." + below + "());\n"
                                         "  end\nendmodule\n"}});
    };
    check_complete(classes("<size>", "size"));
    check_complete(classes("size", "<size>"));
}

TEST_CASE("rename complete: two packages with a class of the same name",
          "[rename][rename-complete]") {
    check_complete(Project(
        "go",
        {{"a_pkg.sv", "package a_pkg;\nclass agent;\n"
                      "  static function int <go>(int a); return a; endfunction\n"
                      "  function int me(); return <go>(1); endfunction\nendclass\nendpackage\n"},
         {"b_pkg.sv", "package b_pkg;\nclass agent;\n"
                      "  static function int go(int b); return b; endfunction\n"
                      "  function int me(); return go(1); endfunction\nendclass\nendpackage\n"},
         {"use_pkg.sv", "package use_pkg;\nimport a_pkg::*;\n"
                        "class user;\n  agent mine;\n  b_pkg::agent other;\n"
                        "  function int all();\n"
                        "    return agent::<go>(1) + a_pkg::agent::<go>(2) + b_pkg::agent::go(3) + mine.<go>(4) + other.go(5);\n"
                        "  endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: what a class or a package holds besides methods",
          "[rename][rename-complete]") {
    SECTION("an enum member of a class") {
        check_complete(Project(
            "OVERFLOW",
            {{"i_pkg.sv", "package i_pkg;\n`include \"instr.svh\"\nendpackage\n"},
             {"instr.svh", "class instr;\n  typedef enum {NORMAL, <OVERFLOW>} kind_e;\n  kind_e kind = <OVERFLOW>;\nendclass\n"},
             {"u_pkg.sv", "package u_pkg;\nimport i_pkg::*;\nclass cov;\n"
                          "  function bit f(instr i); return i.kind == instr::<OVERFLOW> || i.kind == i_pkg::instr::<OVERFLOW>; endfunction\n"
                          "endclass\nendpackage\n"}}));
    }
    SECTION("a parameter of a package in an included file") {
        check_complete(Project(
            "support_pmp",
            {{"i_pkg.sv", "package i_pkg;\n`include \"setting.svh\"\n"
                          "class gen; function bit f(); return <support_pmp>; endfunction endclass\nendpackage\n"},
             {"setting.svh", "parameter bit <support_pmp> = 0;\n"},
             {"u_pkg.sv", "package u_pkg;\nclass cov;\n"
                          "  function bit f(); return !i_pkg::<support_pmp>; endfunction\n"
                          "endclass\nendpackage\n"}}));
    }
}

TEST_CASE("rename complete: refused when a macro's body writes the name",
          "[rename][rename-complete]") {
    check_refused(Project("send",
                          {{"p.sv", "`define SEND(h) h.send(1)\npackage p;\nclass d;\n"
                                    "  function void <send>(int n); endfunction\nendclass\n"
                                    "class u;\n  d h;\n  function void f(); `SEND(h); h.<send>(2); endfunction\n"
                                    "endclass\nendpackage\n"}}),
                  "SEND");
}

TEST_CASE("rename complete: a method an interface class declares",
          "[rename][rename-complete]") {
    check_complete(Project("put",
                          {{"i_pkg.sv", "package i_pkg;\ninterface class putter;\n"
                                        "  pure virtual function void <put>(int n);\nendclass\nendpackage\n"},
                           {"c_pkg.sv", "package c_pkg;\nimport i_pkg::*;\n"
                                        "class fifo implements putter;\n"
                                        "  virtual function void <put>(int n); endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: refused when the owner of a use is unknown",
          "[rename][rename-complete]") {
    // `T` has no class to look the method up in.
    check_refused(Project("poke",
                          {{"p.sv", "package p;\nclass d;\n  function void <poke>(int n); endfunction\nendclass\n"
                                    "class box #(type T = d);\n  T held;\n"
                                    "  virtual function void f(); held.poke(1); endfunction\nendclass\n"
                                    "class other; function void poke(int n); endfunction endclass\n"
                                    "class u;\n  box #(d) a; box #(other) b;\n  d h;\n"
                                    "  function void g(); h.<poke>(2); endfunction\n"
                                    "endclass\nendpackage\n"}}),
                  "cannot tell");
}

TEST_CASE("rename complete: a method declared in a file included inside the class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "state_of",
        {{"p.sv", "package p;\n`include \"instr.svh\"\n`include \"more.svh\"\nendpackage\n"},
         {"instr.svh", "class instr;\n`include \"cov.svh\"\n"
                       "  function int here(); return <state_of>(1); endfunction\nendclass\n"},
         {"cov.svh", "virtual function int <state_of>(int n);\n  return n;\nendfunction\n"},
         {"more.svh", "class zba extends instr;\n"
                      "  function int f(); return <state_of>(2); endfunction\nendclass\n"}}));
}

TEST_CASE("rename complete: a package's names in a file its importer includes",
          "[rename][rename-complete]") {
    // `INCR` alone in tx.svh leads nowhere, or to the field of `own`.
    check_complete(Project(
        "INCR",
        {{"g_pkg.sv", "package g_pkg;\n  typedef enum {FIXED, <INCR>} burst_e;\nendpackage\n"},
         {"tx_pkg.sv", "package tx_pkg;\n  import g_pkg::*;\n`include \"tx.svh\"\nendpackage\n"},
         {"tx.svh", "class base; rand burst_e burst; rand int len; endclass\n"
                    "class tx extends base;\n"
                    "  constraint c {(burst == <INCR>) -> len inside {1, 2};}\n"
                    "  function bit f(); return burst == <INCR>; endfunction\nendclass\n"
                    "class own;\n  int INCR;\n  function int f(); return INCR; endfunction\nendclass\n"}}),
        "g_pkg.sv");
}

TEST_CASE("rename complete: a use in a file that a macro `include`s",
          "[rename][rename-complete]") {
    check_complete(Project(
        "finished",
        {{"p.sv", "`define ADD(file) `include `\"file`\"\npackage p;\n"
                  "`ADD(item.svh)\n`ADD(drv.svh)\nendpackage\n"},
         {"item.svh", "class item;\n  function bit <finished>(); return 1; endfunction\nendclass\n"},
         {"drv.svh", "class drv;\n  item it;\n"
                     "  function bit f(); return it.<finished>(); endfunction\nendclass\n"}}),
        "item.svh");
}

TEST_CASE("rename complete: a task of an interface called through a virtual handle",
          "[rename][rename-complete]") {
    check_complete(Project(
        "sample",
        {{"bfm.sv", "interface bfm(input bit clk);\n  int v;\n"
                    "  task <sample>(output int n);\n    n = v;\n  endtask\nendinterface\n"},
         {"p.sv", "package p;\nclass mon;\n  virtual bfm h;\n"
                  "  task run(); int n; h.<sample>(n); endtask\nendclass\nendpackage\n"},
         {"top.sv", "module top; import p::*; bit clk; bfm b(clk); mon m; endmodule\n"}}));
}

TEST_CASE("rename complete: names that only look like the renamed one are no reason to refuse",
          "[rename][rename-complete]") {
    // `cb.data` is a clocking block's, `held.copy()` in the macro another class's.
    check_complete(Project(
        "data",
        {{"bfm.sv", "interface bfm(input bit clk);\n  int data;\n"
                    "  clocking cb @(posedge clk); output data; endclocking\n"
                    "  task drive(int n); cb.data <= n; endtask\nendinterface\n"},
         {"p.sv", "package p;\nclass tx;\n  int <data>;\nendclass\nclass u;\n  tx t;\n"
                  "  function int f(); return t.<data>; endfunction\nendclass\nendpackage\n"},
         {"top.sv", "module top; bit clk; bfm b(clk); endmodule\n"}}));
    check_complete(Project(
        "copy",
        {{"p.sv", "`define COPY(n) begin other held__; held__ = new; n = held__.copy(); end\n"
                  "package p;\nclass other;\n  function int copy(); return 1; endfunction\nendclass\n"
                  "class mine;\n  function int <copy>(); return 2; endfunction\nendclass\n"
                  "class u;\n  mine m;\n  function int f(); int n; `COPY(n) return n + m.<copy>(); endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: an argument typed at a macro's use is renamed",
          "[rename][rename-complete]") {
    check_complete(Project(
        "send",
        {{"p.sv", "`define TWICE(call) begin call; call; end\npackage p;\nclass d;\n"
                  "  function void <send>(int n); endfunction\nendclass\n"
                  "class u;\n  d h;\n  function void f(); `TWICE(h.<send>(1)) endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: refused when a macro's body writes a signal of the module",
          "[rename][rename-complete]") {
    check_refused(Project("busy", {{"m.sv", "`define STALL if (busy) q <= q\n"
                                            "module m(input logic clk, output logic q);\n"
                                            "  logic <busy>;\n  assign <busy> = q;\n"
                                            "  always_ff @(posedge clk) `STALL;\nendmodule\n"
                                            "module n;\n  logic busy;\nendmodule\n"}}),
                  "STALL");
}

TEST_CASE("rename complete: refused when a macro's argument has the name as its default",
          "[rename][rename-complete]") {
    // The calls that leave the argument out write it, and where it is written is
    // not in their file.
    check_refused(Project("root", {{"m.svh", "\n\n`define LOG(X, TO = root()) TO.log(X)\n"},
                                   {"p.sv", "`include \"m.svh\"\npackage p;\nclass o;\n"
                                            "  function void log(int n); endfunction\nendclass\n"
                                            "function o <root>(); return null; endfunction\n"
                                            "function void f();\n  `LOG(1);\n  `LOG(1, <root>());\n"
                                            "endfunction\nendpackage\n"}}),
                  "LOG");
}

TEST_CASE("rename complete: an argument of a constructor that is returned, or in parentheses",
          "[rename][rename-complete]") {
    check_complete(Project("size", {{"p.sv", "package p;\nclass c;\n"
                                             "  function new(int <size>); endfunction\n"
                                             "  static function c make(); return new(.<size>(1)); endfunction\n"
                                             "  extern static function c made();\nendclass\n"
                                             "function c c::made();\n  c h;\n  h = (new(.<size>(2)));\n"
                                             "  return (new(.<size>(3)));\nendfunction\nendpackage\n"}}));
}

TEST_CASE("rename complete: refused when a macro pastes the name together",
          "[rename][rename-complete]") {
    check_refused(Project("write_in",
                          {{"p.sv", "`define IMP(SFX) class imp``SFX #(type T = int); T m_imp; \\\n"
                                    "  function void write(int n); m_imp.write``SFX(n); endfunction endclass\n"
                                    "package p;\ntypedef class sb;\n`IMP(_in)\n"
                                    "class sb;\n  imp_in #(sb) port;\n"
                                    "  function void <write_in>(int n); endfunction\nendclass\nendpackage\n"}}),
                  "IMP");
}

TEST_CASE("rename complete: a method's result is the receiver", "[rename][rename-complete]") {
    check_complete(Project("drive",
                           {{"a.sv", "package a;\nclass drv;\n  function void <drive>(int n); endfunction\nendclass\n"
                                     "class agent;\n  drv d;\n  function drv get(); return d; endfunction\nendclass\nendpackage\n"},
                            {"b.sv", "package b;\nimport a::*;\nclass env;\n  agent g;\n"
                                     "  function void f(); g.get().<drive>(1); endfunction\nendclass\nendpackage\n"}}),
                   "a.sv");
    // Functions of one name that return different classes: the receiver tells.
    check_complete(Project("drive",
                          {{"a.sv", "package a;\nclass drv;\n  function void <drive>(int n); endfunction\nendclass\n"
                                    "class other;\n  function void drive(int n); endfunction\nendclass\n"
                                    "class agent;\n  drv d;\n  function drv get(); return d; endfunction\nendclass\n"
                                    "class agent2;\n  other d;\n  function other get(); return d; endfunction\nendclass\nendpackage\n"},
                           {"b.sv", "package b;\nimport a::*;\nclass env;\n  agent g;\n"
                                    "  function void f(); g.get().<drive>(1); endfunction\nendclass\nendpackage\n"}}),
                   "a.sv");
}

TEST_CASE("rename complete: a clocking block and its uses", "[rename][rename-complete]") {
    check_complete(Project(
        "mon_cb",
        {{"bus.sv", "interface bus(input bit clk);\n  logic v;\n"
                    "  clocking <mon_cb> @(posedge clk); input v; endclocking\n"
                    "  always @(<mon_cb>) $display(\"tick\");\nendinterface\n"},
         {"p.sv", "package p;\nclass mon;\n  virtual bus h;\n"
                  "  task run(); @(h.<mon_cb>); if (h.<mon_cb>.v) return; endtask\nendclass\nendpackage\n"},
         {"top.sv", "module top; bit clk; bus b(clk); endmodule\n"}}));
}

TEST_CASE("rename complete: an interface's signal that a clocking block lists",
          "[rename][rename-complete]") {
    check_complete(Project(
                       "valid",
                       {{"bus.sv", "interface bus(input bit clk);\n  logic <valid>;\n"
                                   "  clocking cb @(posedge clk); output <valid>; endclocking\n"
                                   "  modport drv(clocking cb);\nendinterface\n"},
                        {"p.sv", "package p;\nclass drv;\n  virtual bus h;\n"
                                 "  task run(); h.cb.<valid> <= 1; endtask\nendclass\nendpackage\n"},
                        {"top.sv", "module top; bit clk; bus b(clk); endmodule\n"}}),
                   "bus.sv");
    // Through a modport, next to another interface with that signal.
    check_complete(
        Project("valid",
                {{"bus.sv", "interface bus2(input bit clk);\n  logic valid;\n"
                            "  clocking cb @(posedge clk); output valid; endclocking\n"
                            "  modport drv(clocking cb);\nendinterface\n"
                            "interface bus(input bit clk);\n  logic <valid>;\n"
                            "  clocking cb @(posedge clk); output <valid>; endclocking\n"
                            "  modport drv(clocking cb);\nendinterface\n"},
                 {"p.sv", "package p;\nclass drv;\n  virtual bus.drv h;\n  virtual bus2.drv h2;\n"
                          "  task run(); this.h.cb.<valid> <= 1; h2.cb.valid <= 1; endtask\n"
                          "endclass\nendpackage\n"},
                 {"top.sv", "module top; bit clk; bus b(clk); bus2 b2(clk); endmodule\n"}}),
        "bus.sv");
    // The handle is another class's, and both interfaces have the name.
    check_complete(
        Project("valid",
                {{"bus.sv", "interface bus2(input bit clk);\n  logic valid;\n"
                            "  clocking cb @(posedge clk); output valid; endclocking\nendinterface\n"
                            "interface bus(input bit clk);\n  logic <valid>;\n"
                            "  clocking cb @(posedge clk); output <valid>; endclocking\nendinterface\n"},
                 {"p.sv", "package p;\nclass cfg; virtual bus h; endclass\nclass drv;\n  cfg c;\n"
                          "  task run(); c.h.cb.<valid> <= 1; endtask\nendclass\nendpackage\n"},
                 {"top.sv", "module top; bit clk; bus b(clk); bus2 b2(clk); endmodule\n"}}),
        "bus.sv");
    // An interface in the interface.
    check_complete(
        Project("valid",
                {{"bus.sv", "interface sub;\n  logic valid;\nendinterface\n"
                            "interface bus;\n  logic <valid>;\n  sub s();\nendinterface\n"},
                 {"p.sv", "package p;\nclass drv;\n  virtual bus h;\n"
                          "  task run(); h.s.valid = 1; endtask\nendclass\nendpackage\n"},
                 {"top.sv", "module top; bus b(); endmodule\n"}}),
        "bus.sv");
}

TEST_CASE("rename complete: a field through a typedef of its class", "[rename][rename-complete]") {
    check_complete(Project(
        "len",
        {{"a.sv", "package a;\nclass item #(int W = 1);\n  int <len>;\nendclass\n"
                  "typedef item #(2) item2;\nclass other; int len; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass u;\n"
                  "  function int f(); item2 g; other o; g = new; o = new; g.<len> = o.len; return g.<len>;"
                  " endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a method where fields and built-in classes use its name",
          "[rename][rename-complete]") {
    check_complete(Project(
        "next",
        {{"a.sv", "package a;\ntypedef enum {R, G} color_e;\nclass iter;\n"
                  "  function int <next>(); return 1; endfunction\nendclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass node; node next; endclass\n"
                  "class map #(type T = color_e);\n  T e;\n  function void f(); e = e.next(); endfunction\nendclass\n"
                  "class u;\n  typedef node node_t;\n  node_t n;\n  iter i;\n"
                  "  function int f(); n = n.next; return i.<next>(); endfunction\nendclass\nendpackage\n"}}));
    check_complete(Project(
        "get",
        {{"a.sv", "package a;\nclass store;\n  mailbox #(int) mb;\n"
                  "  task <get>(output int n); mb.get(n); endtask\nendclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass u;\n  store s;\n"
                  "  task f(); int n; s.<get>(n); endtask\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a field in a coverpoint outside a class",
          "[rename][rename-complete]") {
    check_complete(Project("kind",
                          {{"a.sv", "package a;\nclass item;\n  bit [1:0] <kind>;\nendclass\nendpackage\n"},
                           {"b.sv", "package b;\nimport a::*;\ncovergroup cg with function sample(item it);\n"
                                    "  cp: coverpoint it.<kind>;\nendgroup\nendpackage\n"}}));
}

TEST_CASE("rename complete: a receiver the project does not declare",
          "[rename][rename-complete]") {
    // `sqr` comes from a macro of a library that is not in the filelist.
    const auto run = [](const std::string& argument) {
        Project project("cfg", {{"a.sv", "package a;\nclass env;\n  int <cfg>;\nendclass\nendpackage\n"},
                                {"b.sv", "package b;\nimport a::*;\nclass seq;\n  `declare_sqr(" + argument +
                                             ")\n  int v;\n  function void f(); v = sqr.cfg; endfunction\n"
                                             "endclass\nendpackage\n"}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        return provide_rename(analyzer, rename_params(project.uri("a.sv"), at));
    };
    CHECK(run("some_sqr").changes->size() == 1);
    CHECK_THROWS_WITH(run("env"), Catch::Matchers::ContainsSubstring("b.sv:6"));
}

TEST_CASE("rename complete: what follows from what was read is waited for too",
          "[rename][rename-complete]") {
    const Project project("cfg", {{"a.svh", "class <cfg>; int v; endclass\n"},
                                  {"b.svh", "class env;\n  <cfg> c;\nendclass\n"},
                                  {"p.sv", "package p;\n`include \"a.svh\"\n`include \"b.svh\"\n"
                                           "endpackage\n"}});
    const auto expected = project.expected("renamed_one");
    const auto& b = project.files[1];
    const auto params = rename_params(project.uri("b.svh"), Project::position(b.text, b.marks[0]));
    // Holds a step of the analyzer until told to go on.
    std::promise<void> reached, go_on;
    std::atomic<bool> hold{false};
    const auto held = [&, go = go_on.get_future().share()] {
        if (hold.exchange(false)) {
            reached.set_value();
            go.wait_for(std::chrono::seconds(30));
        }
    };
    const auto wait_for_it = [&] {
        REQUIRE(reached.get_future().wait_for(std::chrono::seconds(30)) ==
                std::future_status::ready);
    };
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);

    SECTION("open headers whose includer was just indexed") {
        analyzer.set_project_index_publish_callback(held);
        for (const auto* name : {"a.svh", "b.svh"})
            analyzer.enqueue_parse(project.uri(name), project.file(name).text);
        REQUIRE(analyzer.wait_until_read());
        hold = true;
        analyzer.set_extra_files({(project.dir / "p.sv").string()});
        wait_for_it(); // the index is published
        CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(10)));
        go_on.set_value();
        CHECK(project.apply(provide_rename(analyzer, params)) == expected);
    }
    SECTION("open headers whose includer was just opened") {
        analyzer.set_parse_complete_callback([&](const std::string&) { held(); });
        for (const auto* name : {"a.svh", "b.svh"})
            analyzer.enqueue_parse(project.uri(name), project.file(name).text);
        REQUIRE(analyzer.wait_until_read());
        hold = true;
        analyzer.enqueue_parse(project.uri("p.sv"), project.file("p.sv").text);
        wait_for_it(); // p.sv has its tree
        CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(10)));
        go_on.set_value();
        CHECK(project.apply(provide_rename(analyzer, params)) == expected);
    }
    SECTION("the closed includer of an edited header") {
        std::atomic<int> indexed{0};
        analyzer.set_background_index_hook_for_testing(
            [&](const std::string& path, bool) { indexed += path.ends_with("p.sv"); });
        analyzer.set_extra_files({(project.dir / "p.sv").string()});
        analyzer.enqueue_parse(project.uri("a.svh"), project.file("a.svh").text);
        REQUIRE(analyzer.wait_until_read());
        indexed = 0;
        analyzer.enqueue_parse(project.uri("a.svh"), "\n" + project.file("a.svh").text);
        REQUIRE(analyzer.wait_until_read());
        CHECK(indexed > 0);
        CHECK(analyzer.wait_until_read(std::chrono::milliseconds(0)));
    }
}

TEST_CASE("rename complete: refused while files are still to be read", "[rename][rename-complete]") {
    Project project("a_sig", {{"m.sv", "module m;\n  logic <a_sig>;\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "m.sv", false);
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK(provide_rename(analyzer, rename_params(project.uri("m.sv"), at)).changes->size() == 1);
    analyzer.set_read_wait_limit(std::chrono::milliseconds(200));
    // The files stay unread until both requests have returned.  A request that
    // waits for them gets them in the end, so that it fails rather than hangs.
    std::promise<void> returned;
    analyzer.set_project_index_build_hook_for_testing(
        [go = returned.get_future().share()] { go.wait_for(std::chrono::seconds(10)); });
    std::ofstream(project.dir / "n.sv") << "module n; endmodule\n";
    analyzer.set_extra_files({(project.dir / "m.sv").string(), (project.dir / "n.sv").string()});
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("m.sv"), at)),
                      Catch::Matchers::ContainsSubstring("still being read"));
    // The offer to rename holds up what is typed meanwhile: it does not wait.
    analyzer.set_read_wait_limit(std::chrono::seconds(30));
    std::ofstream(project.dir / "k.sv") << "module k; endmodule\n";
    analyzer.set_extra_files({(project.dir / "m.sv").string(), (project.dir / "k.sv").string()});
    CHECK(prepare_rename(analyzer, position_params(project.uri("m.sv"), at)));
    CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(0)));
    returned.set_value();
}

TEST_CASE("rename complete: an escaped new name", "[rename][rename-complete]") {
    Project project("a", {{"m.sv", "module m(input <a>);\n  wire b = <a>;\nendmodule\n"
                                   "module n(input a);\n  m u(.<a>(a));\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "m.sv", false);
    auto params = rename_params(
        project.uri("m.sv"), Project::position(project.files[0].text, project.files[0].marks[0]));
    for (const std::string name : {"\\a+b", "\\a+b ", "\\module"}) {
        params.newName = name;
        const auto result = project.apply(provide_rename(analyzer, params));
        const auto put = name.ends_with(' ') ? name : name + ' ';
        CHECK(result == project.expected(put));
        CHECK(project.errors(result) == "");
    }
    for (const std::string name : {"\\", "\\ ", "\\a b", "\\b"}) { // `\b ` is `b`
        params.newName = name;
        CHECK_THROWS_AS(provide_rename(analyzer, params), RenameRefused);
    }
}

TEST_CASE("rename complete: a class that adds to its parameter, applied twice",
          "[rename][rename-complete]") {
    const std::string base = "class base2;\n  int <f>;\nendclass\n"
                             "class w #(type B = int) extends B;\nendclass\n";
    // Through a type parameter, in one another, and with a class between.
    check_complete(Project("f", {{"m.sv", base + "class v #(type T = int);\n  w #(T) h;\n"
                                                 "  function void g(); h.<f> = 1; endfunction\nendclass\n"
                                                 "module m;\n  v #(w #(base2)) x;\nendmodule\n"}}));
    check_complete(Project("f", {{"m.sv", base + "module m;\n  w #(w #(base2)) x = new;\n"
                                                 "  initial x.<f> = 1;\nendmodule\n"}}));
    check_complete(Project("f", {{"m.sv", base + "class mid extends w #(base2);\nendclass\n"
                                                 "class top extends w #(mid);\n"
                                                 "  function void g(); <f> = 1; endfunction\nendclass\n"
                                                 "module m;\n  top x = new;\n  initial x.<f> = 1;\nendmodule\n"}}));
    // An override chain through both.
    check_complete(Project(
        "f", {{"m.sv", "class base2;\n  virtual function void <f>(); endfunction\nendclass\n"
                       "class w #(type B = int) extends B;\nendclass\n"
                       "class mid extends w #(base2);\nendclass\nclass top extends w #(mid);\n"
                       "  virtual function void <f>(); super.<f>(); endfunction\nendclass\n"
                       "module m;\n  top x = new;\n  initial x.<f>();\nendmodule\n"}}));
}

TEST_CASE("rename complete: classes that inherit from each other", "[rename][rename-complete]") {
    // While it is typed: any answer, but an answer.
    for (const std::string text :
         {"interface class a extends b; pure virtual function void h(); endclass\n"
          "interface class b extends a; pure virtual function void h(); endclass\n",
          "interface class a extends a, b; endclass\ninterface class b extends a; endclass\n"
          "class c implements a, b; function void h(); h(); g(); endfunction endclass\n",
          "class a #(type T = int) extends b #(a #(T)); function void h(); h(); g(); endfunction endclass\n"
          "class b #(type T = int) extends a #(b #(T)); endclass\n"}) {
        Project project("a", {{"m.sv", text}});
        Analyzer analyzer;
        project.load(analyzer, "m.sv", false);
        for (size_t at = 0; at < text.size(); ++at)
            try {
                provide_rename(analyzer,
                               rename_params(project.uri("m.sv"), Project::position(text, at)));
            } catch (const RenameRefused&) {
            }
    }
}

TEST_CASE("rename complete: a signal read through an instance", "[rename][rename-complete]") {
    check_complete(Project("a_sig", {{"m.sv", "module m;\n  logic <a_sig>;\nendmodule\n"},
                                     {"n.sv", "module n;\n  m u();\n  wire w = u.<a_sig>;\nendmodule\n"}}));
}

TEST_CASE("rename complete: a module's signal through a hierarchy", "[rename][rename-complete]") {
    // `v.sig` is of another module, `it.sig` of a class.
    check_complete(Project(
        "sig",
        {{"m.sv", "module m;\n  logic <sig>;\n  if (1) begin : g\n    logic x;\n    assign x = m.<sig>;\n  end\nendmodule\n"
                  "module k;\n  logic sig;\nendmodule\n"},
         {"mid.sv", "module mid;\n  m u[2]();\n  k v();\nendmodule\n"},
         {"top.sv", "class item;\n  int sig;\nendclass\nmodule top;\n  mid t();\n  item it;\n"
                    "  initial begin\n    top.t.u[1].<sig> = 1;\n    force t.u[0].<sig> = 0;\n    t.v.sig = 1;\n"
                    "    it = new;\n    it.sig = 1;\n  end\nendmodule\n"}}));
    check_complete(Project("W", {{"m.sv", "module m #(parameter int <W> = 1);\n  logic [<W>-1:0] a;\nendmodule\n"},
                                 {"n.sv", "module n;\n  m u();\n  defparam u.<W> = 4;\n"
                                          "  localparam int X = 3;\n  initial $display(u.<W>);\nendmodule\n"}}));
}

TEST_CASE("rename complete: two modules of a file with an instance of one name",
          "[rename][rename-complete]") {
    check_complete_or_refused(Project(
        "sig", {{"m.sv", "module m;\n  logic <sig>;\nendmodule\nmodule k;\n  logic sig;\nendmodule\n"},
                {"n.sv", "module a;\n  k u();\n  initial u.sig = 1;\nendmodule\n"
                         "module b;\n  m u();\n  initial u.<sig> = 1;\nendmodule\n"}}));
}

TEST_CASE("rename complete: asked for while the project is read, it waits",
          "[rename][rename-complete]") {
    Project project("a_sig", {{"m.sv", "module m;\n  logic <a_sig>;\nendmodule\n"},
                              {"n.sv", "module n;\n  m u();\n  wire w = u.<a_sig>;\nendmodule\n"}});
    Analyzer analyzer;
    analyzer.open(project.uri("m.sv"), project.files[0].text);
    analyzer.set_project_index_build_hook_for_testing( // a project that takes a while
        [] { std::this_thread::sleep_for(std::chrono::milliseconds(700)); });
    analyzer.set_extra_files({(project.dir / "m.sv").string(), (project.dir / "n.sv").string()});
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK(provide_rename(analyzer, rename_params(project.uri("m.sv"), at)).changes->size() == 2);
}

TEST_CASE("rename complete: it does not wait for more edits", "[rename][rename-complete]") {
    Project project("a_sig", {{"m.sv", "module m;\n  logic <a_sig>;\nendmodule\n"}});
    Analyzer analyzer;
    analyzer.open(project.uri("m.sv"), project.files[0].text);
    analyzer.set_read_wait_limit(std::chrono::seconds(20));
    analyzer.set_project_index_publish_debounce_ms(60000);
    analyzer.set_extra_files({(project.dir / "m.sv").string()});
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK(provide_rename(analyzer, rename_params(project.uri("m.sv"), at)).changes->size() == 1);
}

TEST_CASE("rename complete: a handle that a macro declares", "[rename][rename-complete]") {
    // uvm's `p_sequencer.cfg`.
    const auto project = [](const std::string& type) {
        const bool target = type == "sqr_a";
        const std::string use = target ? "<cfg>" : "cfg";
        return Project(
            "cfg", {{"m.svh", "`define declare_sqr(T) \\\n  T p_sqr; \\\n"
                              "  function void set(T t); p_sqr = t; endfunction\n"},
                    {"p.sv", "`include \"m.svh\"\npackage p;\nclass sqr_a;\n  int <cfg>;\nendclass\n"
                             "class sqr_b;\n  int cfg;\nendclass\n`include \"seq.svh\"\nendpackage\n"},
                    {"seq.svh", "class seq;\n  int cfg;\n  `declare_sqr(" + type + ")\n"
                                "  function void f(); cfg = p_sqr." + use + "; endfunction\nendclass\n"}});
    };
    check_complete(project("sqr_a"));
    check_complete(project("sqr_b"));
}

TEST_CASE("rename complete: an argument of one of two covergroups", "[rename][rename-complete]") {
    check_complete(Project(
        "wide", {{"p.sv", "package p;\n`include \"cov.svh\"\n`include \"model.svh\"\nendpackage\n"},
                 {"cov.svh", "covergroup cg_a(string name, bit <wide>) with function sample(int v);\n"
                             "  coverpoint v { bins b[] = {[0:3]} with (item < 3 || <wide>); }\nendgroup\n"
                             "covergroup cg_b(bit wide) with function sample(int v);\n"
                             "  coverpoint v { bins b[] = {[0:3]} with (item < 3 || wide); }\nendgroup\n"},
                 {"model.svh", "class model;\n  cg_a a;\n  cg_b b;\n  bit wide[2];\n  function new();\n"
                               "    a = new(\"a\", .<wide>(wide[1]));\n    b = new(.wide(wide[0]));\n"
                               "  endfunction\nendclass\n"}}), "cov.svh");
}

TEST_CASE("rename complete: a static method through a type parameter", "[rename][rename-complete]") {
    // uvm_registry_common's `Tregistry::get()`, given each registry's `this_type`.
    check_complete(Project(
        "get", {{"reg.sv", "package reg_pkg;\nclass common #(type R = int);\n"
                           "  static function int make(); return R::get(); endfunction\nendclass\n"
                           "class creator;\nendclass\n"
                           "class registry #(type T = int);\n  typedef registry #(T) this_type;\n"
                           "  typedef common #(this_type) common_type;\n"
                           "  static function int get(); return 1; endfunction\nendclass\nendpackage\n"},
                {"p.sv", "package p;\nclass proxy;\n  typedef proxy this_type;\n"
                         "  static function int <get>(); return 2; endfunction\n"
                         "  static function int f(); return this_type::<get>(); endfunction\n"
                         "endclass\nendpackage\n"}}), "p.sv");
}

TEST_CASE("rename complete: a macro that calls a method of its argument's object",
          "[rename][rename-complete]") {
    // uvm_imps.svh: `imp.get(arg)`, never of the target's class.
    const auto project = [](const std::string& given) {
        return Project(
            "get",
            {{"m.svh", "`define GET(IMP, V) V = IMP.get();\n"},
             {"imp.sv", "`include \"m.svh\"\npackage lib;\nclass imp #(type IMP = int);\n  IMP m_imp;\n"
                        "  function void f(); int v; `GET(m_imp, v) endfunction\nendclass\nendpackage\n"},
             {"p.sv", "package p;\nimport lib::*;\nclass a;\n  function int <get>(); return 1; endfunction\nendclass\n"
                      "class b;\n  function int get(); return 2; endfunction\nendclass\n"
                      "class env;\n  imp #(" + given + ") i;\n  a x;\n"
                      "  function int f(); return x.<get>(); endfunction\nendclass\nendpackage\n"}});
    };
    check_complete(project("b"));
    const auto bound = project("a");
    Analyzer analyzer;
    bound.load(analyzer, "p.sv", false);
    const auto at = Project::position(bound.files[2].text, bound.files[2].marks[0]);
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(bound.uri("p.sv"), at)),
                      Catch::Matchers::ContainsSubstring("macro"));
}

TEST_CASE("rename complete: a method's result, of one of two classes of a name",
          "[rename][rename-complete]") {
    // uvma_axi and uvma_axi5 both have a uvma_axi_cfg_c.
    check_complete(Project(
        "width", {{"a.sv", "package a;\nclass txn;\n  function int <width>(); return 8; endfunction\nendclass\n"
                           "class cfg;\n  txn t;\n  function txn get(); return t; endfunction\nendclass\nendpackage\n"},
                  {"b.sv", "package b;\nclass txn2;\n  function int width(); return 8; endfunction\nendclass\n"
                           "class cfg;\n  int n;\nendclass\n"
                           "class cfg2;\n  txn2 t;\n  function txn2 get(); return t; endfunction\nendclass\nendpackage\n"},
                  {"c.sv", "package c;\nimport a::*;\nclass mon;\n  cfg g;\n"
                           "  function int f(); return g.get().<width>(); endfunction\nendclass\nendpackage\n"}}),
        "a.sv");
}

TEST_CASE("rename complete: a member at the end of a path", "[rename][rename-complete]") {
    // Fields `t` of two classes, of two types, each with a `width`.
    check_complete(Project(
        "width", {{"a.sv", "package a;\nclass txn;\n  function int <width>(); return 8; endfunction\nendclass\n"
                           "class txn2;\n  function int width(); return 8; endfunction\nendclass\n"
                           "class cfg;\n  txn t;\n  function txn get(); return t; endfunction\nendclass\n"
                           "class cfg2;\n  txn2 t;\n  function txn2 get(); return t; endfunction\nendclass\n"
                           "class agent;\n  cfg c[2];\nendclass\nclass agent2;\n  cfg2 c[2];\nendclass\nendpackage\n"},
                  {"c.sv", "package c;\nimport a::*;\nclass mon;\n  agent g;\n  agent2 h;\n"
                           "  function void s();\n    // the class of the function is a parameter\n"
                           "    void'($cast(h, g));\n    // no class or function\n    $display(\"class\", g);\n  endfunction\n"
                           "  function int f(); return g.c[0].t.<width>() + h.c[1].t.width(); endfunction\n"
                           "  function int i(); return this.g.c[0].get().<width>() + h.c[1].get().width(); endfunction\n"
                           "endclass\nendpackage\n"}}),
        "a.sv");
}

TEST_CASE("rename complete: a parameter of a class, of a specialization",
          "[rename][rename-complete]") {
    // Also through a class that inherits it; `other` has one of its own.
    check_complete(Project(
        "W1", {{"a.sv", "package a;\nclass entry #(int MODE = 3);\n  parameter int <W1> = MODE == 1 ? 12 : 9;\n"
                        "  bit [<W1>-1:0] x;\nendclass\nclass more extends entry #(1);\nendclass\n"
                        "class other #(int MODE = 3);\n  parameter int W1 = 2;\nendclass\nendpackage\n"},
               {"b.sv", "package b;\nimport a::*;\nclass list #(int MODE = 3);\n"
                        "  function int f(); return 5 >> (entry#(MODE)::<W1>); endfunction\n"
                        "  function int g(); return other#(MODE)::W1 + entry#(1)::<W1> + more::<W1>; endfunction\n"
                        "endclass\nendpackage\n"}}),
        "a.sv");
}

TEST_CASE("rename complete: a signal through fields of fields", "[rename][rename-complete]") {
    check_complete(Project(
        "clk", {{"a.sv", "interface clk_if; logic <clk>; endinterface\n"
                         "interface st_if; logic clk; endinterface\n"},
                {"p.sv", "package p;\nclass ck_cntxt;\n  virtual clk_if vif;\nendclass\n"
                         "class cs_cntxt;\n  virtual st_if vif;\nendclass\n"
                         "class env_cntxt;\n  ck_cntxt ck;\n  cs_cntxt cs;\nendclass\n"
                         "class base;\n  env_cntxt cntxt;\nendclass\nendpackage\n"},
                {"q.sv", "package q;\nimport p::*;\nclass vseq extends base;\n  extern task body();\nendclass\n"
                         "task vseq::body();\n  cntxt.ck.vif.<clk> = 0;\n  cntxt.cs.vif.clk = 0;\nendtask\n"
                         "endpackage\n"}}),
        "a.sv");
}

TEST_CASE("rename complete: a signal of an instance the project does not declare",
          "[rename][rename-complete]") {
    const Project project(
        "clk", {{"a.sv", "interface csr_if(input logic <clk>);\n  logic q;\n  assign q = <clk>;\nendinterface\n"},
                {"m.sv", "module wrap(csr_if c);\n  missing_if e();\n  assign e.clk = 1;\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    const auto edits = provide_rename(
        analyzer, rename_params(project.uri("a.sv"),
                                Project::position(project.files[0].text, project.files[0].marks[0])));
    REQUIRE(edits.changes);
    CHECK(edits.changes->size() == 1);
    CHECK(edits.changes->begin()->second.size() == 2);
}

TEST_CASE("rename complete: a field of a struct in a list, in an open header",
          "[rename][rename-complete]") {
    // uvm_hdl_concat2string(): on its own the header does not know the types.
    check_complete(Project(
        "offset", {{"p.sv", "package p;\n`include \"a.svh\"\n`include \"b.svh\"\nendpackage\n"},
                   {"a.svh", "class item;\n  int <offset>;\n  function int f(); return <offset>; endfunction\nendclass\n"
                             "typedef struct { string path; int offset; } slice_t;\n"
                             "class concat;\n  slice_t slices[];\nendclass\n"},
                   {"b.svh", "class other;\n  int n;\nendclass\n"
                             "function automatic int g(concat c, item i);\n"
                             "  return c.slices[0].offset + i.<offset>;\nendfunction\n"}}));
}

TEST_CASE("rename complete: the size of an argument that is an array of bits, in an open header",
          "[rename][rename-complete]") {
    // uvm_compat_packer.svh, `include`d in the class.
    check_complete(Project(
        "size", {{"p.sv", "package p;\n`include \"a.svh\"\n`include \"c.svh\"\nendpackage\n"},
                 {"a.svh", "class queue;\n  function int <size>(); return 1; endfunction\nendclass\n"},
                 {"c.svh", "class packer;\n  queue q;\n  function int h(); return q.<size>(); endfunction\n"
                           "`include \"b.svh\"\nendclass\n"},
                 {"b.svh", "function int f(ref bit stream []);\n  int n;\n  n = stream.size();\n"
                           "  return n;\nendfunction\n"}}));
}

TEST_CASE("rename complete: the size of a list in an object of a list",
          "[rename][rename-complete]") {
    // uvm_cmdline_report.svh; `fifo` has a method called like the list.
    check_complete(Project(
        "size", {{"a.sv", "package a;\nclass queue;\n  function int <size>(); return 1; endfunction\nendclass\n"
                          "class fifo;\n  function int used(); return 1; endfunction\nendclass\nendpackage\n"},
                 {"b.sv", "package b;\nimport a::*;\nclass setting;\n  queue q;\n  int used[$];\n"
                          "  static setting settings[$];\n  static function int f();\n"
                          "    foreach (settings[i]) begin\n      $display(\"%d %p\", 1,\n        settings[i].used);\n    end\n"
                          "    return settings[0].used.size() + settings[0].q.<size>();\n  endfunction\nendclass\n"
                          "endpackage\n"}}));
}

TEST_CASE("rename complete: the size of a list whose type is a typedef",
          "[rename][rename-complete]") {
    // uvm_utils #(TYPE), uvm_misc.svh; and uvm_queue #(T) with its `T queue[$]`.
    check_complete(Project(
        "size", {{"a.sv", "package a;\nclass queue #(type T = int);\n  T list[$];\n"
                          "  function int <size>(); return list.size(); endfunction\nendclass\nendpackage\n"},
                 {"b.sv", "package b;\nimport a::*;\nclass utils #(type TYPE = int);\n"
                          "  typedef TYPE types_t[$];\n  static function int f(queue q);\n    types_t types;\n"
                          "    return types.size() + q.<size>();\n  endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a member of what an interface holds", "[rename][rename-complete]") {
    // `vif.proxy.write()`, the usual way into a BFM, and a struct signal's member.
    const std::string ifc = "interface ifc(input clk);\n  import p::*;\n  proxy px;\n  req_t req;\n"
                            "  logic id, put;\n  clocking cb @(posedge clk);\n    input id, put;\n"
                            "  endclocking\nendinterface\n";
    const auto use = [](const std::string& method, const std::string& field, const std::string& member) {
        return "package u;\nclass c;\n  virtual ifc vif;\n  task g();\n    vif.px." + method +
               "();\n    $display(vif.px." + field + ", vif.req." + member +
               ", vif.cb.id, vif.cb.put, vif.id, vif.put);\n  endtask\nendclass\nendpackage\n";
    };
    const auto pkg = [](const std::string& method, const std::string& field, const std::string& member) {
        return "package p;\nclass proxy;\n  int " + field + ";\n  function void " + method +
               "(); endfunction\nendclass\ntypedef struct { int " + member + "; } req_t;\nendpackage\n";
    };
    check_complete(Project("put", {{"a.sv", pkg("<put>", "id", "id")}, {"b.sv", ifc},
                                   {"c.sv", use("<put>", "id", "id")}}));
    check_complete(Project("id", {{"a.sv", pkg("put", "<id>", "id")}, {"b.sv", ifc},
                                  {"c.sv", use("put", "<id>", "id")}}));
    check_complete(Project("id", {{"a.sv", pkg("put", "id", "<id>")}, {"b.sv", ifc},
                                  {"c.sv", use("put", "id", "<id>")}}));
    // The interface's own signal, and not what its proxy or struct has.
    check_complete(Project(
        "id", {{"a.sv", pkg("put", "id", "id")},
               {"b.sv", "interface ifc(input clk);\n  import p::*;\n  proxy px;\n  req_t req;\n"
                        "  logic <id>;\nendinterface\n"},
               {"c.sv", "package u;\nclass c;\n  virtual ifc vif;\n  task g();\n"
                        "    $display(vif.px.id, vif.req.id, vif.<id>);\n  endtask\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a step of a path is no argument or local of that name",
          "[rename][rename-complete]") {
    // `this.parent.get_default_door()` next to `input uvm_sequence_base parent`, uvm_vreg.svh.
    const auto text = [](const std::string& block, const std::string& seq) {
        return "package p;\nclass seq;\n  virtual function int " + seq +
               "(); return 1; endfunction\nendclass\nclass blk;\n  virtual function int " + block +
               "(); return 2; endfunction\nendclass\nclass holder;\n  blk parent;\nendclass\nendpackage\n";
    };
    const auto use = [](const std::string& block, const std::string& seq) {
        return "package u;\nimport p::*;\nclass vreg;\n  blk parent;\n  holder h;\n"
               "  function int f(seq parent);\n    return this.parent." + block + "() + h.parent." +
               block + "() + parent." + seq + "() + this.h.parent." + block +
               "();\n  endfunction\nendclass\nendpackage\n";
    };
    check_complete(Project("m", {{"a.sv", text("<m>", "m")}, {"b.sv", use("<m>", "m")}}));
    check_complete(Project("m", {{"a.sv", text("m", "<m>")}, {"b.sv", use("m", "<m>")}}));
}

TEST_CASE("rename complete: a signal next to a file that does not parse",
          "[rename][rename-complete]") {
    // `ref` names an instance: Verilog, but no SystemVerilog.
    const Project project("clk", {
        {"a.sv", "interface st_if(input logic <clk>);\n  logic q;\n  assign q = <clk>;\nendinterface\n"},
        {"m.sv", "module miter(input logic clk, output logic o);\nlogic v;\n  alu ref (\n"
                 "    .mutsel (1'b0),\n    .Clk_CI (clk),\n    .Out (o)\n  );\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    const auto edits = provide_rename(
        analyzer, rename_params(project.uri("a.sv"),
                                Project::position(project.files[0].text, project.files[0].marks[0])));
    REQUIRE(edits.changes);
    CHECK(edits.changes->size() == 1);
    CHECK(edits.changes->begin()->second.size() == 2);
}

TEST_CASE("rename complete: a handle passed on after a comma", "[rename][rename-complete]") {
    check_complete(Project(
        "width", {{"p.sv", "package p;\nclass cfg;\n  function int <width>(); return 1; endfunction\nendclass\n"
                           "class other;\n  function int width(); return 2; endfunction\nendclass\nendpackage\n"},
                  {"q.sv", "package q;\nimport p::*;\nclass c;\n  other o;\n  cfg g;\n"
                           "  function void f(); $display(\"%d %d\", 1,\n    o.width(), g.<width>()); endfunction\n"
                           "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a macro called by a name put together writes the name",
          "[rename][rename-complete]") {
    // `` `uvm_pack_``TYPE``(ARG) ``
    check_refused(Project("total", {{"m.svh", "`define add_int(V) total += V;\n"
                                              "`define add(T, V) `add_``T(V)\n"},
                                    {"p.sv", "`include \"m.svh\"\npackage p;\nclass c;\n  int <total>;\n"
                                             "  function void f(int n); `add(int, n) endfunction\n"
                                             "endclass\nendpackage\n"}}),
                  "macro");
}

TEST_CASE("rename complete: an argument that a macro joins into another name is no use",
          "[rename][rename-complete]") {
    // tvip_axi_item.svh: `` `declare_event_api(address) `` beside a member `address`
    const std::string before = "`define left(E) function bit ``E``_began(); return 1; endfunction\n"
                               "`define right(E) function bit has_``E(); return 1; endfunction\n"
                               "`define nested(E) `right(E)\n"
                               "`define first(A, B) function bit first_``A(); return 1; endfunction\n"
                               "`define both(A) function int get_``A(); return A; endfunction\n"
                               "class c;\n  int <address>;\n";
    const std::string after = "  function void f(); <address> = 1; endfunction\nendclass\n";
    const auto with = [&](const std::string& call) {
        return Project("address", {{"m.sv", before + "  " + call + "\n" + after}});
    };
    check_complete(with("`left(address)"));
    check_complete(with("`right(address)"));
    check_complete(with("`nested(address)"));
    check_complete(with("`first(address, )"));
    // What is not used at all may be, where the macro is defined another way.
    check_complete(with("`first(address, <address>)"));
    check_complete(with("`both(<address>)"));
    // In a file whose macros another one defines.
    Project apart(
        "address", {{"a.sv", "`define right(E) function bit has_``E(); return 1; endfunction\n"},
                    {"m.sv", "class c;\n  int <address>;\n  `right(address)\n" + after}});
    apart.carries_macros = true;
    check_complete(apart);
    // The name that is made is the macro's.
    for (const std::string call : {"`left(address)", "`right(address)", "`nested(address)"}) {
        const std::string made = call == "`left(address)" ? "address_began" : "has_address";
        std::string text = before + "  " + call + "\n  function bit g(); return <" + made +
                           ">(); endfunction\n" + after;
        for (auto at = text.find("<address>"); at != std::string::npos;
             at = text.find("<address>"))
            text.replace(at, 9, "address");
        check_refused(Project(made, {{"m.sv", text}}), "the macro");
    }
}

TEST_CASE("rename complete: a joined argument where the parse did not look",
          "[rename][rename-complete]") {
    const std::string define = "`define R(E) function bit has_``E(); return 1; endfunction\n";
    const std::string after = "  function void f(); <address> = 1; endfunction\nendclass\n";
    const std::string off = "class c;\n  int <address>;\n`ifdef NOPE\n  `R(address)\n`endif\n" + after;
    check_complete(Project("address", {{"m.sv", define + off}}));
    // As it is where it is used too.
    check_complete(Project("address", {{"m.sv", "`define R(E) function int get(); return E; "
                                                "endfunction\nclass c;\n  int <address>;\n"
                                                "`ifdef NOPE\n  `R(<address>)\n`endif\n" +
                                                    after}}));
    // Or where another file has the macro.
    Project apart("address", {{"a.sv", define}, {"m.sv", off}});
    apart.carries_macros = true;
    check_complete(apart);
}

TEST_CASE("rename complete: an argument that is the digits of a number",
          "[rename][rename-complete]") {
    for (const std::string number : {"8'h``N", "8'h N", "8'h1``N", "'h``N"}) {
        INFO(number);
        check_complete(Project("ff", {{"m.sv", "`define H(N) assign x = " + number +
                                                   ";\nmodule m;\n  logic [7:0] <ff>, x;\n"
                                                   "  `H(ff)\n  assign <ff> = 8'h ff;\nendmodule\n"}}));
    }
    check_complete(Project("x", {{"m.sv", "`define B(N) assign y = 8'b``N;\nmodule m;\n"
                                          "  logic [7:0] <x>, y;\n  `B(x)\n  assign <x> = 1;\n"
                                          "endmodule\n"}}));
}

TEST_CASE("rename complete: a macro that uses its argument and makes a name of it",
          "[rename][rename-complete]") {
    const auto with = [](const std::string& use) {
        return Project("address",
                       {{"m.sv", "`define M(E) int E``_q; function int g(); return E; endfunction\n"
                                 "`define D(E) int E; function int get_``E(); return E; endfunction\n"
                                 "class c;\n  int <address>;\n  `M(<address>)\n"
                                 "  function void f(); " +
                                     use + " endfunction\nendclass\n"}});
    };
    check_complete(with("<address> = 1;"));
    check_refused(with("address = 1; address_q = 2;"), "a macro makes `address_q` of the `address`");
    const auto declared = [](const std::string& use) {
        return Project("address",
                       {{"m.sv", "`define D(E) int E; function int get_``E(); return E; endfunction\n"
                                 "class c;\n  `D(<address>)\n  function void f(); " +
                                     use + " endfunction\nendclass\n"}});
    };
    check_complete(declared("<address> = 1;"));
    check_refused(declared("address = get_address();"), "a macro makes `get_address`");
    // An open file is parsed twice when it has more than one design unit.
    check_complete(Project(
        "address", {{"m.sv", "class c;\n  int <address>;\n"
                             "`define G(E) function int get_``E(); return E; endfunction\n"
                             "  `G(<address>)\nendclass\nclass d;\nendclass\n"}}));
    // A name that is made is used by the same call, and declared elsewhere:
    const auto module = [](const std::string& text) {
        return Project("address", {{"m.sv", "`define DCL(E) logic E, E``_q;\n"
                                            "`define SET(E) assign E``_q = E;\n"
                                            "`define CLR(E) assign E``_q = 0;\n"
                                            "`define CON(E) .E``_i(E)\n"
                                            "module s(input address_i);\nendmodule\n"
                                            "module m;\n  logic x;\n" +
                                                text + "  assign x = <address>;\nendmodule\n"}});
    };
    check_refused(module("  logic address, address_q;\n  `SET(address)\n"),
                  "a macro makes `address_q`");
    check_refused(module("  logic address;\n  s u(`CON(address));\n"),
                  "a macro makes `address_i`");
    // by another that changes with it,
    check_complete(module("  `DCL(<address>)\n  `SET(<address>)\n"));
    // or one that does not.
    check_refused(module("  `DCL(address)\n  `CLR(address)\n"), "a macro makes `address_q`");
    check_refused(module("  `DCL(address)\n`ifdef NOPE\n  assign address_q = 1;\n`endif\n"),
                  "a macro makes `address_q`");
}

TEST_CASE("rename complete: what a class implements gives it no names",
          "[rename][rename-complete]") {
    const std::string text = "typedef bit [3:0] t;\n"
                             "interface class i;\n  typedef int T1;\n"
                             "  pure virtual function void F1();\nendclass\n"
                             "class b;\n  typedef bit T2;\n"
                             "  virtual function void F2(); endfunction\nendclass\n"
                             "class d extends b implements i;\n  T3 v;\nendclass\n"
                             "interface class j extends i;\n  pure virtual function T4 g();\n"
                             "endclass\n"
                             "module m;\n  d h = new;\n  initial h.F3();\nendmodule\n";
    const auto with = [&](const std::string& symbol, const std::set<std::string>& marked) {
        auto out = text;
        for (const std::string slot : {"T1", "T2", "T3", "T4", "F1", "F2", "F3"}) {
            const std::string name = slot[0] == 'T' ? "t" : "f";
            const auto at = out.find(slot);
            out.replace(at, 2, marked.contains(slot) ? "<" + name + ">" : name);
        }
        return Project(symbol, {{"m.sv", out}});
    };
    check_complete(with("t", {"T2", "T3"}));
    check_complete(with("t", {"T1", "T4"}));
    // `b::f` is what `i::f` calls, though neither knows of the other.
    check_complete(with("f", {"F1", "F2", "F3"}));
}

TEST_CASE("rename complete: a macro that selects from its argument", "[rename][rename-complete]") {
    // `` VAR``[i] `` writes no name of its own.
    check_complete(Project("total", {{"m.svh", "`define sum(V) V``[0] + V``[1]\n"},
                                     {"p.sv", "`include \"m.svh\"\npackage p;\nclass c;\n  int <total>[2];\n"
                                              "  function int f(); return `sum(<total>); endfunction\n"
                                              "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a member of what a function returns", "[rename][rename-complete]") {
    // axi_superset_monitor_c.svh: `m_agent_config.get_txn_config().get_data_width()`
    check_complete(Project(
        "get_width",
        {{"a.sv", "package a;\nclass txn;\n  function int <get_width>(); return 8; endfunction\nendclass\n"
                  "class txn_config;\n  function int get_width(); return 4; endfunction\nendclass\n"
                  "class agent_config;\n  txn_config c;\n"
                  "  function txn_config get_txn_config(); return c; endfunction\nendclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass mon;\n  agent_config m;\n  txn t;\n"
                  "  function int f(); return m.get_txn_config().get_width() + t.<get_width>(); endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a type parameter that is never given the target's class",
          "[rename][rename-complete]") {
    // uvm_analysis_imp's `m_imp.write(t)`, uvm_pair's `first.copy()`.
    const auto project = [](const std::string& given, const std::string& through) {
        return Project(
            "write",
            {{"imp.sv", "package lib;\nclass imp #(type T = int, type IMP = int);\n  IMP m_imp;\n"
                        "  function void put(T t); m_imp." + through + "(t); endfunction\nendclass\n"
                        "`define IMP_DECL(SFX) class imp``SFX; endclass\nendpackage\n"},
             {"mem.sv", "package mem_pkg;\nclass mem;\n  virtual function void <write>(int t); endfunction\n"
                        "endclass\nclass sb;\n  virtual function void write(int t); endfunction\nendclass\n"
                        "endpackage\n"},
             {"env.sv", "package env_pkg;\nimport lib::*;\nimport mem_pkg::*;\nclass env;\n  imp #(int, " +
                            given + ") i;\n  mem m;\n  function void f(); m.<write>(1); endfunction\n"
                            "endclass\nendpackage\n"}});
    };
    check_complete(project("sb", "write"), "mem.sv");
    check_complete(project("sb", "write"), "env.sv");
    // It is the target's there.
    check_complete(project("mem", "<write>"));
    // And another's: `m_imp.write()` cannot be both.
    check_refused(project("mem) i2; imp #(int, sb", "write"), "imp.sv:4");
}

TEST_CASE("rename complete: a class that extends a type parameter", "[rename][rename-complete]") {
    // tue_component_base.svh: every class given to BASE extends one of them.
    check_complete(Project(
        "build",
        {{"p.sv", "package p;\n`include \"base.svh\"\n`include \"mixin.svh\"\n`include \"leaf.svh\"\n"
                  "endpackage\n"},
         {"base.svh", "class comp;\n  virtual function int <build>(); return 1; endfunction\nendclass\n"
                      "class drv extends comp;\nendclass\n"
                      "class mon extends comp;\n"
                      "  virtual function int <build>(); return super.<build>(); endfunction\nendclass\n"},
         {"mixin.svh", "virtual class mixin #(type BASE = comp, type CFG = int) extends BASE;\n  CFG cfg;\n"
                       "  virtual function int <build>(); return super.<build>() + 1; endfunction\n"
                       "endclass\n"},
         {"leaf.svh", "class my_drv #(type C = int) extends mixin #(drv, C);\n"
                      "  virtual function int <build>(); return super.<build>() + 2; endfunction\n"
                      "endclass\n"
                      "class my_mon extends mixin #(.BASE(mon));\n"
                      "  virtual function int <build>(); return super.<build>() + 3; endfunction\n"
                      "endclass\n"
                      "class other;\n  function int build(); return 4; endfunction\nendclass\n"}}));
    // Given a class that has the method and one that does not know it.
    check_complete_or_refused(Project(
        "build",
        {{"p.sv", "package p;\nclass a; virtual function int <build>(); return 1; endfunction endclass\n"
                  "class b; endclass\n"
                  "virtual class mixin #(type BASE = b) extends BASE; endclass\n"
                  "class x extends mixin #(a);\n"
                  "  virtual function int <build>(); return super.<build>(); endfunction\nendclass\n"
                  "class y extends mixin #(b);\n"
                  "  virtual function int build(); return 2; endfunction\nendclass\n"
                  "endpackage\n"}}));
}

TEST_CASE("rename complete: a class that extends a typedef of the method's class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "active",
        {{"a.sv", "package a;\nclass base #(type T = int);\n"
                  "  virtual function bit <active>(); return 1; endfunction\nendclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\ntypedef base #(byte) my_base;\n"
                  "class leaf extends my_base;\n"
                  "  function bit f(); return <active>(); endfunction\nendclass\n"
                  "class over extends my_base;\n"
                  "  virtual function bit <active>(); return super.<active>(); endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a field used in a class that inherits it",
          "[rename][rename-complete]") {
    check_complete(Project(
        "delay",
        {{"a.sv", "package a;\nclass item; int <delay>; endclass\n"
                  "class master_item extends item; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass seq;\n  int delay;\n"
                  "  function void f(master_item it); it.<delay> = delay; endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a name in randomize() with { } is the object's",
          "[rename][rename-complete]") {
    // `seq` has an `addr` of its own, and so has `other`.
    const std::string items = "package a;\nclass item; rand int <addr>; endclass\n"
                              "class other; rand int addr; endclass\nendpackage\n";
    check_complete(Project(
        "addr",
        {{"a.sv", items},
         {"b.sv", "package b;\nimport a::*;\nclass seq;\n  int addr;\n"
                  "  function void f(item it, other ot);\n"
                  "    void'(it.randomize() with { <addr> == local::addr; });\n"
                  "    void'(ot.randomize() with { addr == local::addr; });\n"
                  "  endfunction\nendclass\nendpackage\n"}}));
    // The other way round: the class around it is the one renamed.
    check_complete(Project(
        "addr",
        {{"a.sv", "package a;\nclass item; rand int addr; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass seq;\n  int <addr>;\n"
                  "  function void f(item it);\n"
                  "    void'(it.randomize() with { addr == local::<addr>; });\n"
                  "  endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a field of the elements of a queue", "[rename][rename-complete]") {
    check_complete(Project(
        "id",
        {{"a.sv", "package a;\nclass item; int <id>; endclass\nclass other; int id; endclass\n"
                  "endpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass seq;\n  item q[$];\n  other o[$];\n"
                  "  function void f(int v);\n    int found[$];\n"
                  "    found = q.find_first_index() with (item.<id> == v);\n"
                  "    found = o.find_first_index(x) with (x.id == v);\n"
                  "    found = q.find_first_index(x) with (x.<id> == v);\n"
                  "  endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a local of the receiver's name in another method",
          "[rename][rename-complete]") {
    // `it` is of a type parameter in g() only.
    check_complete(Project(
        "len",
        {{"a.sv", "package a;\nclass item; int <len>; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass seq #(type T = int);\n"
                  "  function void f(item it); it.<len> = 1; endfunction\n"
                  "  function void g();\n    T it;\n    it = T'(0);\n  endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a method named like a covergroup's", "[rename][rename-complete]") {
    check_complete(Project(
        "sample",
        {{"a.sv", "package a;\nclass c; function void <sample>(); endfunction endclass\n"
                  "endpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass cov;\n  int v; c h;\n"
                  "  covergroup cg; coverpoint v; endgroup\n  function new(); cg = new; endfunction\n"
                  "  function void f(); cg.sample(); h.<sample>(); endfunction\n"
                  "endclass\nendpackage\n"},
         {"i.sv", "interface bus_if(input logic clk);\n  logic v;\n"
                  "  covergroup bus_cg @(posedge clk); coverpoint v; endgroup\n"
                  "  bus_cg inst = new;\n  function void f(); inst.sample(); endfunction\n"
                  "endinterface\n"}}));
}

TEST_CASE("rename complete: constraints in the arguments of a macro nothing expands",
          "[rename][rename-complete]") {
    // As in a sequence whose package `include`s the macros; `a.svh` does not.
    check_complete(
        Project("len",
                {{"item.svh", "class item;\n  rand int <len>;\n  rand int kind;\nendclass\n"
                              "class other;\n  rand int len;\nendclass\n"},
                 {"macros.svh", "`define do_with(OBJ, C) begin OBJ = new; "
                                "void'(OBJ.randomize() with C); end\n"},
                 {"p.sv", "`include \"macros.svh\"\npackage p;\n`include \"item.svh\"\n"
                          "`include \"seq.svh\"\nendpackage\n"},
                 {"seq.svh", "class seq;\n  item it;\n  other ot;\n  task body();\n"
                             "    `do_with(it, {<len> == 3; kind inside {1, 2}; <len> != kind;})\n"
                             "    `do_with(ot, {\n      len == 4; // len, of the other\n    })\n"
                             "  endtask\nendclass\n"}}),
        "item.svh");
}

TEST_CASE("rename complete: a field in a message of a macro nothing expands",
          "[rename][rename-complete]") {
    check_complete(
        Project("size",
                {{"base.svh", "typedef enum {A, B} kind_e;\nclass base;\n  kind_e <size>;\n"
                              "endclass\n"},
                 {"p.sv", "`define info(ID, MSG, LEVEL) begin $display(ID, MSG); end\n"
                          "`define utils(T) typedef T this_type;\npackage p;\n"
                          "`include \"base.svh\"\n`include \"seq.svh\"\nendpackage\n"},
                 {"seq.svh", "class seq extends base;\n  `utils(seq)\n  task body();\n"
                             "    <size> = A;\n"
                             "    `info(\"id\", $sformatf(\"size=%s\",\n"
                             "          <size>.name()), UVM_LOW)\n"
                             "    fork\n    join_none\n  endtask\nendclass\n"}}),
        "base.svh");
}

TEST_CASE("rename complete: bins and coverpoints named like a field", "[rename][rename-complete]") {
    check_complete(Project(
        "err",
        {{"a.sv", "package a;\nclass item; bit <err>; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass cov;\n  item it;\n"
                  "  covergroup cg;\n    err: coverpoint it.<err> { bins err = {1}; }\n"
                  "  endgroup\n  function new(); cg = new; endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a field of a covergroup's argument", "[rename][rename-complete]") {
    check_complete(Project(
        "err",
        {{"a.sv", "package a;\nclass item; bit <err>; endclass\nclass other; bit err; endclass\n"
                  "endpackage\n"},
         {"b.sv", "package b;\nimport a::*;\n"
                  "covergroup cg with function sample(item it, other ot);\n"
                  "  err: coverpoint (it.<err>);\n  e2: coverpoint ot.err;\nendgroup\n"
                  "endpackage\n"}}));
}

TEST_CASE("rename complete: a field named like a signal of an interface",
          "[rename][rename-complete]") {
    const Project project("addr", {{"a.sv", "package a;\nclass cfg; int <addr>; endclass\n"
                                            "endpackage\n"},
                                   {"b.sv", "interface bus_if; int addr; endinterface\n"
                                            "package b;\nimport a::*;\n"
                                            "class cntxt; virtual bus_if vif; endclass\n"
                                            "class drv;\n  cntxt ctx;\n  cfg c;\n"
                                            "  task run(); ctx.vif.addr = c.<addr>; endtask\n"
                                            "endclass\nendpackage\n"}});
    check_complete(project);
}

TEST_CASE("rename complete: a signal through an inherited handle of a typedef",
          "[rename][rename-complete]") {
    check_complete(Project(
        "ready",
        {{"bus_if.sv", "interface bus_if(input logic clk);\n  logic <ready>;\nendinterface\n"
                       "interface apb_if(input logic clk);\n  logic ready;\nendinterface\n"},
         {"p.sv", "package p;\ntypedef virtual bus_if bus_vif;\ntypedef virtual apb_if apb_vif;\n"
                  "class base #(type T = int); bus_vif vif; endclass\n"
                  "class abase; apb_vif vif; endclass\nendpackage\n"},
         {"mon.sv", "package mon_pkg;\nimport p::*;\nclass mon extends base #(int);\n"
                    "  function void f(); $display(vif.<ready>); endfunction\nendclass\n"
                    "class amon extends abase;\n"
                    "  function void f(); $display(vif.ready); endfunction\nendclass\n"
                    "endpackage\n"}}));
}

TEST_CASE("rename complete: an inherited field in a body outside its class",
          "[rename][rename-complete]") {
    // The macro call hides the name from the index.
    check_complete(
        Project("size",
                {{"p.sv", "`define info(MSG) begin $display(MSG); end\npackage p;\n"
                          "class base; int <size>; endclass\nclass other; int size; endclass\n"
                          "`include \"seq.svh\"\nendpackage\n"},
                 {"seq.svh", "class seq extends base;\n  extern task body();\n"
                             "  extern task late(int size);\nendclass\n"
                             "class oseq extends other;\n  extern task body();\nendclass\n"
                             "task seq::body();\n  `info(<size>)\nendtask\n"
                             "task seq::late(int size);\n  `info(size)\nendtask\n"
                             "task oseq::body();\n  `info(size)\nendtask\n"}}),
        "p.sv");
}

TEST_CASE("rename complete: a loop variable and a built-in method named like a field",
          "[rename][rename-complete]") {
    check_complete(Project(
        "size",
        {{"a.sv", "package a;\nclass item; int <size>; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass base; int list[$]; int own; endclass\n"
                  "class drv extends base;\n  item it;\n  task run();\n"
                  "    foreach (list[size]) own = list[size];\n"
                  "    own = list.size() + it.<size>;\n  endtask\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a signal named like a built-in method", "[rename][rename-complete]") {
    check_complete(Project(
        "name",
        {{"m.sv", "module m;\n  string <name> = \"m\";\n  initial $display(<name>);\nendmodule\n"},
         {"p.sv", "package p;\ntypedef enum {A, B} state_e;\nclass phase;\n  state_e state;\n"
                  "  string name;\n"
                  "  function void f(); $display(state.name(), name); endfunction\n"
                  "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a signal of an interface named like a formal of a class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "name",
        {{"bfm.sv", "interface bfm(input logic clk);\n  string <name> = \"bfm\";\n"
                    "  initial $display(<name>);\nendinterface\n"},
         {"p.sv", "package p;\nclass object; function new(string name); endfunction endclass\n"
                  "class visitor #(type NODE = int) extends object;\n"
                  "  function new(string name = \"\");\n    super.new(name);\n  endfunction\n"
                  "endclass\nendpackage\n"}}));
}

// The class files are listed and `include`d in their package: read twice, and
// on their own they do not know the package.
static Project listed_fragments(const std::string& name, const std::string& first,
                                const std::string& second) {
    return Project(name,
                   {{"a.svh", first},
                    {"b.svh", second},
                    {"p.sv", "package p;\n`include \"a.svh\"\n`include \"b.svh\"\nendpackage\n"}});
}

TEST_CASE("rename complete: a class, not the argument or member of its name",
          "[rename][rename-complete]") {
    check_complete(listed_fragments(
        "cfg", "class <cfg>; int v; endclass\n",
        "class other;\n  int cfg;\n  function void set(int cfg); this.cfg = cfg; endfunction\n"
        "endclass\n"
        "class env;\n  <cfg> c;\n  other o;\n  function void f();\n    c = <cfg>::new;\n"
        "    o.set(.cfg(c.v));\n    o.cfg = 1;\n  endfunction\nendclass\n"));
}

TEST_CASE("rename complete: a package function, not the method of its name",
          "[rename][rename-complete]") {
    check_complete(listed_fragments(
        "size", "function int <size>(); return 1; endfunction\n",
        "class base; function int size(); return 2; endfunction endclass\n"
        "class kid extends base;\n  function int f(); return size(); endfunction\nendclass\n"
        "class user;\n  base b;\n  function base get(); return b; endfunction\n"
        "  function int f(); return <size>() + get().size(); endfunction\nendclass\n"),
                   "a.svh");
}

TEST_CASE("rename complete: an inherited member hides the package's class or function",
          "[rename][rename-complete]") {
    check_complete(Project(
        "cfg", {{"p.sv", "package p;\nclass <cfg>; int v; endclass\n"
                         "class base; int cfg; endclass\n"
                         "class kid extends base;\n  function int f(); return cfg; endfunction\n"
                         "  function void set(int cfg); this.cfg = cfg; endfunction\n"
                         "  function void g(); set(.cfg(cfg)); endfunction\nendclass\n"
                         "class user; <cfg> c; endclass\nendpackage\n"}}));
    check_complete(Project(
        "size", {{"p.sv", "package p;\nfunction int <size>(); return 1; endfunction\n"
                          "class base; function int size(); return 2; endfunction endclass\n"
                          "class kid extends base;\n"
                          "  function int f(); return size(); endfunction\nendclass\n"
                          "class user;\n  function int f(); return <size>(); endfunction\n"
                          "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a field, not the argument of its name", "[rename][rename-complete]") {
    check_complete(Project(
        "cfg", {{"p.sv", "package p;\nclass other;\n  int v;\n"
                         "  function void set(int cfg); v = cfg; endfunction\nendclass\n"
                         "class env;\n  int <cfg>;\n  other o;\n"
                         "  function void f(); o.set(.cfg(<cfg>)); endfunction\nendclass\n"
                         "class kid extends env;\n"
                         "  function void g(); o.set(.cfg(<cfg>)); endfunction\nendclass\n"
                         "endpackage\n"}}));
}

TEST_CASE("rename complete: a member of a type parameter's default",
          "[rename][rename-complete]") {
    // Nothing gives `T` another class.
    check_complete(Project("kind", {{"a.sv", "package a;\nclass item; int <kind>; endclass\nendpackage\n"},
                                   {"b.sv", "package b;\nimport a::*;\n"
                                            "class box #(type T = item);\n  T held;\n"
                                            "  function int f(); return held.<kind>; endfunction\n"
                                            "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a method, not the field of its name in another class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "next", {{"a.sv", "package a;\nclass iter; function int <next>(); return 1; endfunction endclass\n"
                          "class node; node next; int v; endclass\nendpackage\n"},
                 {"b.sv", "package b;\nimport a::*;\nclass user;\n  node n;\n  iter i;\n"
                          "  function int f(); return n.next.v + i.<next>(); endfunction\n"
                          "endclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: refused at a member of an object nothing declares",
          "[rename][rename-complete]") {
    // `configuration` comes from a base class whose library is not in the filelist.
    Project project("vif", {{"a.sv", "package a;\nclass drv extends lib_drv;\n  int vif;\n"
                                     "  function void f(); vif = configuration.<vif>; endfunction\n"
                                     "endclass\nendpackage\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("a.sv"), at)),
                      Catch::Matchers::ContainsSubstring("cannot tell whose `vif`"));
}

TEST_CASE("rename complete: a package's parameter where another class has a field of its name",
          "[rename][rename-complete]") {
    // `kid` extends a class whose library is not in the filelist.
    Project project("INCR", {{"a.sv", "package a;\nparameter int <INCR> = 1;\nendpackage\n"},
                             {"b.sv", "package b;\nimport a::*;\nclass other; int INCR; endclass\n"
                                      "class kid extends lib_base;\n"
                                      "  function int f(); return INCR; endfunction\nendclass\n"
                                      "endpackage\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    const auto edit = provide_rename(analyzer, rename_params(project.uri("a.sv"), at));
    REQUIRE(edit.changes->contains(project.uri("b.sv")));
    CHECK(edit.changes->at(project.uri("b.sv")).size() == 1);
}

TEST_CASE("rename complete: an argument of a method whose body is outside its class",
          "[rename][rename-complete]") {
    const std::string cls = "class fld;\n  extern function int get(int <map> = 0, int n = 1);\n"
                            "  function int other(int map); return map; endfunction\nendclass\n"
                            "class sub;\n  extern function int get(int map);\nendclass\n"
                            "function int sub::get(int map);\n  return map;\nendfunction\n";
    const std::string body = "function int fld::get(int <map> = 0, int n = 1);\n"
                             "  return <map> + n;\nendfunction\n";
    const std::string user = "class user;\n  fld f;\n  sub s;\n  function int run(int map);\n"
                             "    return f.get(.<map>(map)) + s.get(.map(map));\n"
                             "  endfunction\nendclass\n";
    SECTION("in one file") {
        check_complete(Project(
            "map", {{"p.sv", "package p;\n`include \"fld.svh\"\n`include \"user.svh\"\nendpackage\n"},
                    {"fld.svh", cls + body},
                    {"user.svh", user}}));
    }
    SECTION("in two files") {
        check_complete(Project("map", {{"p.sv", "package p;\n`include \"fld.svh\"\n"
                                                "`include \"user.svh\"\n`include \"body.svh\"\n"
                                                "endpackage\n"},
                                       {"fld.svh", cls},
                                       {"body.svh", body},
                                       {"user.svh", user}}));
    }
}

TEST_CASE("rename complete: an argument named like a built-in method",
          "[rename][rename-complete]") {
    check_complete(Project(
        "size", {{"p.sv", "package p;\n`include \"packer.svh\"\nendpackage\n"},
                 {"packer.svh", "class packer;\n  extern function int pack(int v[], int <size> = -1);\n"
                                "  extern function int load(ref bit stream[]);\nendclass\n"
                                "function int packer::load(ref bit stream[]);\n"
                                "  return stream.size();\nendfunction\n"
                                "function int packer::pack(int v[], int <size> = -1);\n"
                                "  if (<size> < 0) <size> = v.size();\n  return <size>;\n"
                                "endfunction\n"}}));
}

TEST_CASE("rename refused: an argument of a method whose body is nowhere",
          "[rename][rename-complete]") {
    Project project("map", {{"p.sv", "package p;\nclass fld;\n  extern function int get(int <map>);\n"
                                     "endclass\nendpackage\n"}});
    Analyzer analyzer;
    project.load(analyzer, "p.sv", false);
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("p.sv"), at)),
                      Catch::Matchers::ContainsSubstring("the body of `fld::get`"));
}

TEST_CASE("rename refused: a macro of an included file writes the package's name",
          "[rename][rename-complete]") {
    check_refused(Project("isa_list",
                          {{"a.sv", "package a;\n`include \"set.sv\"\nendpackage\n"},
                           {"set.sv", "int <isa_list>[$] = {1, 2};\n"},
                           {"b.sv", "package b;\nimport a::*;\n`include \"cov.svh\"\nendpackage\n"},
                           {"cov.svh", "`define IF_ISA(I) if (I inside {isa_list}) begin\n"
                                       "class cov;\n  int n;\n  function void f();\n"
                                       "    `IF_ISA(1)\n      n = 1;\n    end\n"
                                       "    if (2 inside {isa_list}) n = 2;\n"
                                       "  endfunction\nendclass\n"}}),
                  "the macro `IF_ISA`");
}

TEST_CASE("rename complete: a method a macro calls through an object of its own",
          "[rename][rename-complete]") {
    // `DO_CB(cbs, post(1))` calls `cb.post(1)`, not the `post` of the class around.
    const auto project = [](const std::string& cbs, const std::string& call, const std::string& own) {
        return Project("post",
                       {{"p.sv", "package p;\n`include \"macros.svh\"\n`include \"cbs.svh\"\n"
                                 "`include \"door.svh\"\nendpackage\n"},
                        {"macros.svh", "`define DO_OBJ(CB, OBJ, METHOD) \\\n  begin CB cb = new; "
                                       "if (OBJ != null) cb.METHOD; end\n"
                                       "`define DO_CB(CB, METHOD) `DO_OBJ(CB, this, METHOD)\n"},
                        {"cbs.svh", "class cbs;\n  virtual task " + cbs + "(int n); endtask\nendclass\n"},
                        {"door.svh", "class door;\n  task run();\n    `DO_CB(cbs, " + call + "(1))\n"
                                     "    " + own + "(2);\n  endtask\n"
                                     "  virtual task " + own + "(int n); endtask\nendclass\n"}});
    };
    SECTION("of the callback class") { check_complete(project("<post>", "<post>", "post")); }
    SECTION("of the class around") { check_complete(project("post", "post", "<post>")); }
}

TEST_CASE("rename complete: a use after a comment that ends in a period",
          "[rename][rename-complete]") {
    SECTION("of a local") {
        check_complete(Project(
            "val", {{"p.sv", "package p;\nclass c;\n  int cfg;\n  function int f();\n    int <val>;\n"
                             "    if (cfg > 1) begin\n      // As in cfg.\n      <val> = 1;\n    end\n"
                             "    /* or cfg. */ <val> += 2;\n    return <val>;\n  endfunction\n"
                             "endclass\nendpackage\n"}}));
    }
    SECTION("of a local a macro nothing expands is given") {
        check_complete(Project(
            "val", {{"p.sv", "package p;\n`include \"m.svh\"\n`include \"c.svh\"\nendpackage\n"},
                    {"m.svh", "`define CHECK(V, C) if (!(V inside {[0:9]}) || !(C)) $error(\"no\");\n"},
                    {"c.svh", "class c;\n  int cfg;\n  function void f();\n    int <val>;\n"
                              "    `CHECK(<val>, <val> == 1)\n    if (cfg > 1) begin\n"
                              "      // As in cfg.\n      <val> = 1;\n    end\n  endfunction\n"
                              "  function void g();\n    int val;\n    `CHECK(val, val == 2)\n"
                              "    // Another cfg.\n    val = 1;\n  endfunction\nendclass\n"}}));
    }
    SECTION("of a field and a method") {
        for (const std::string name : {"cnt", "run"}) {
            const auto mark = [&](const std::string& n) { return n == name ? "<" + n + ">" : n; };
            check_complete(Project(
                name, {{"p.sv", "package p;\n`include \"o.svh\"\n`include \"b.svh\"\n`include \"c.svh\"\n"
                                "endpackage\n"},
                       {"o.svh", "class other;\n  int cnt;\n  function void run(); endfunction\nendclass\n"},
                       {"b.svh", "class base;\n  int " + mark("cnt") + ";\n  function void " +
                                     mark("run") + "(); endfunction\nendclass\n"},
                       {"c.svh", "class c extends base;\n  other o;\n  function void f();\n"
                                 "    // Not that of o.\n    " + mark("cnt") + " = 1;\n"
                                 "    // Nor o.\n    " + mark("run") + "();\n  endfunction\nendclass\n"}}));
        }
    }
}

TEST_CASE("rename complete: an argument named in a call within its class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "status", {{"p.sv", "package p;\n`include \"m.svh\"\n`include \"c.svh\"\n`include \"d.svh\"\n"
                            "endpackage\n"},
                   {"m.svh", "`define FIELD(F) function int get_``F(); return F; endfunction\n"},
                   {"c.svh", "class c;\n  int status;\n  virtual function void set(int n, int <status> = 0);\n"
                             "    this.status = <status> + n;\n  endfunction\n"
                             "  function void f(); set(.n(1), .<status>(status)); endfunction\n"
                             "  `FIELD(status)\nendclass\n"},
                   {"d.svh", "class d extends c;\n  function void g(); set(.<status>(2), .n(1)); endfunction\n"
                             "endclass\n"}}));
}

TEST_CASE("rename complete: a struct field named like a method of an enum",
          "[rename][rename-complete]") {
    check_complete(Project(
        "name", {{"p.sv", "package p;\n`include \"m.svh\"\n`include \"t.svh\"\n`include \"c.svh\"\n"
                          "endpackage\n"},
                 {"m.svh", "`define INFO(M) $display(M);\n"},
                 {"t.svh", "typedef enum {FRONT, BACK} door_e;\ntypedef struct {string <name>; int n;} set_t;\n"},
                 {"c.svh", "class c;\n  set_t s;\n  extern task f(door_e path = FRONT);\nendclass\n"
                           "task c::f(door_e path = FRONT);\n  s.<name> = \"a\";\n"
                           "  `INFO($sformatf(\"%s\", path.name))\nendtask\n"}}));
}

TEST_CASE("rename complete: an argument named like a field a macro is given",
          "[rename][rename-complete]") {
    // tvip's tue_object_base.svh: the macros between the two are no calls.
    check_complete(Project(
        "status",
        {{"p.sv", "package p;\n`include \"m.svh\"\n`include \"c.svh\"\nendpackage\n"},
         {"m.svh", "typedef int unsigned flag_t;\n`define UTILS_BEGIN(T) function void show();\n"
                   "`define FIELD(F, FLAG) $display(F, FLAG);\n`define UTILS_END endfunction\n"
                   "`define MAKE(T) function new(); endfunction\nclass base_o;\nendclass\n"},
         {"c.svh", "virtual class c #(type BASE = base_o, type STATUS = int) extends BASE;\n  static int n_of;\n  protected STATUS status;\n"
                   "  virtual function void set_status(int status);\n    this.status = status;\n"
                   "  endfunction\n  virtual function void set_all(int n, int <status>);\n"
                   "    set_status(<status>);\n  endfunction\n"
                   "  `MAKE(c)\n  `UTILS_BEGIN(c #(BASE, STATUS))\n    `FIELD(n_of, 1 | 2)\n    `FIELD(status, 1 | 2)\n"
                   "  `UTILS_END\nendclass\n"}}));
}

TEST_CASE("rename complete: a method named like a field of another class",
          "[rename][rename-complete]") {
    check_complete(Project(
        "next", {{"p.sv", "package p;\n`include \"node.svh\"\n`include \"iter.svh\"\n`include \"use.svh\"\n"
                          "endpackage\n"},
                 {"node.svh", "class node;\n  node next;\n  int v;\nendclass\n"},
                 {"iter.svh", "class iter;\n  node at;\n  function node <next>();\n    at = at.next;\n"
                              "    return at;\n  endfunction\nendclass\n"},
                 {"use.svh", "class use_it;\n  iter it;\n  node n;\n  function int f();\n"
                             "    n = it.<next>();\n    n = n.next;\n"
                             "    return n.next.v;\n  endfunction\nendclass\n"}}));
}

TEST_CASE("rename: an argument of a covergroup named like a field",
          "[rename][rename-complete]") {
    for (const std::string which : {"argument", "field"}) {
        CAPTURE(which);
        const std::string argument = which == "argument" ? "<cfg>" : "cfg";
        const std::string field = which == "field" ? "<cfg>" : "cfg";
        check_complete_or_refused(Project(
            "cfg", {{"p.sv", "package p;\n`include \"m.svh\"\nendpackage\n"},
                    {"m.svh", "class model;\n  int n;\n  int " + field + ";\n  covergroup cg(int " + argument +
                                  ");\n    coverpoint n { bins b = {" + argument +
                                  "}; }\n  endgroup\n  function new();\n    cg = new(." +
                                  argument + "(" + field + "));\n  endfunction\nendclass\n"}}));
    }
}

TEST_CASE("rename complete: a signal named like a method of an enum",
          "[rename][rename-complete]") {
    check_complete(Project(
        "name", {{"bus.sv", "interface bus;\n  string <name>;\nendinterface\n"},
                 {"p.sv", "package p;\n`include \"m.svh\"\n`include \"c.svh\"\nendpackage\n"},
                 {"m.svh", "`define INFO(M) $display(M);\ntypedef enum {FRONT, BACK} door_e;\n"},
                 {"c.svh", "class c;\n  virtual bus vif;\n  function void f(door_e path);\n"
                           "    vif.<name> = \"a\";\n    `INFO($sformatf(\"%s\", path.name))\n"
                           "  endfunction\nendclass\n"}}));
}

TEST_CASE("rename: an argument of a covergroup", "[rename][rename-complete]") {
    const Project project(
        "wide", {{"p.sv", "package p;\n`include \"cov.svh\"\n`include \"model.svh\"\nendpackage\n"},
                 {"cov.svh", "covergroup cg_a(string name, bit <wide>) with function sample(int v);\n"
                             "  coverpoint v { bins b[] = {[0:3]} with (item < 3 || <wide>); }\nendgroup\n"},
                 {"model.svh", "class model;\n  cg_a a;\n  bit wide[2];\n  function new();\n"
                               "    a = new(\"a\", .<wide>(wide[1]));\n  endfunction\nendclass\n"}});
    check_complete_or_refused(project);
}

TEST_CASE("rename complete: a port of an interface through its clocking block",
          "[rename][rename-complete]") {
    check_complete(Project(
        "rst_n", {{"bus.sv", "interface bus(input var clk, input var <rst_n>);\n  logic data;\n"
                             "  clocking cb @(posedge clk, negedge <rst_n>);\n    input data;\n  endclocking\n"
                             "  clocking mon @(posedge clk);\n    input <rst_n>;\n    input data;\n"
                             "  endclocking\nendinterface\n"},
                  {"p.sv", "package p;\n`include \"mon.svh\"\nendpackage\n"},
                  {"mon.svh", "class monitor;\n  virtual bus vif;\n  task run();\n"
                              "    @(negedge vif.<rst_n>);\n    @(posedge vif.mon.<rst_n>);\n"
                              "  endtask\nendclass\n"}}));
}

TEST_CASE("rename complete: names in the arguments of a macro nothing expands",
          "[rename][rename-complete]") {
    // A loop's variable is no other file's, and `cfg` there is no field of `mon`.
    const std::string other = "package b;\nclass gen;\n  int cfg;\n  function void f();\n"
                              "    foreach (list[i])\n      `log_it($sformatf(\"%0d %0d\", i, cfg))\n"
                              "  endfunction\nendclass\nendpackage\n";
    for (const auto& [name, text] : std::vector<std::pair<std::string, std::string>>{
             {"i", "package a;\nfunction void g();\n  for (int <i> = 0; <i> < 4; <i>++) $display(<i>);\n"
                   "endfunction\nendpackage\n"},
             {"cfg", "package a;\nclass mon;\n  int <cfg>;\n  function int f(); return <cfg>; endfunction\n"
                     "endclass\nendpackage\n"}}) {
        CAPTURE(name);
        Project project(name, {{"a.sv", text}, {"b.sv", other}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        const auto edit = provide_rename(analyzer, rename_params(project.uri("a.sv"), at));
        CHECK(edit.changes->size() == 1);
        CHECK(edit.changes->at(project.uri("a.sv")).size() == project.files[0].marks.size());
    }
}

TEST_CASE("rename complete: a net named like a field elsewhere", "[rename][rename-complete]") {
    // A net has no identity in the index, so its uses are found by name.
    check_complete(Project(
        "rdata",
        {{"bus_if.sv", "interface bus_if(input logic clk);\n  wire <rdata>;\n"
                       "  clocking cb @(posedge clk); input <rdata>; endclocking\nendinterface\n"},
         {"drv.sv", "package drv_pkg;\nclass drv;\n  virtual bus_if vif;\n"
                    "  function void f(); $display(vif.cb.<rdata>); endfunction\nendclass\n"
                    "class mon extends drv;\n"
                    "  function void g(); $display(vif.<rdata>); endfunction\nendclass\n"
                    "endpackage\n"},
         {"item.sv", "package item_pkg;\nclass item;\n  int rdata;\n"
                     "  function int get(); return rdata; endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a net through the second of two clocking blocks",
          "[rename][rename-complete]") {
    // Only the clocking items are listed as values, not the wire.
    check_complete(Project(
        "gnt",
        {{"bus_if.sv", "interface bus_if(input logic clk);\n  wire <gnt>;\n"
                       "  clocking mon_cb @(posedge clk); input <gnt>; endclocking\n"
                       "  clocking drv_cb @(posedge clk); inout <gnt>; endclocking\n"
                       "  modport drv_mp(clocking drv_cb);\nendinterface\n"},
         {"drv_pkg.sv", "package drv_pkg;\nclass drv;\n  virtual bus_if.drv_mp mp;\n"
                        "  virtual bus_if vif;\n"
                        "  task run();\n    mp.drv_cb.<gnt> <= 1'b1;\n"
                        "    $display(vif.mon_cb.<gnt>, vif.<gnt>);\n  endtask\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: another target's setting of the same name",
          "[rename][rename-complete]") {
    // Nothing `include`s `a/setting.sv`; it is another target's.  A fragment
    // that was open is indexed on its own from then on, without its package.
    for (const bool reopened : {false, true}) {
        CAPTURE(reopened);
        check_complete(
            Project("XLEN",
                    {{"a/setting.sv", "parameter int XLEN = 64;\n"},
                     {"z/setting.svh", "parameter int <XLEN> = 32;\n"},
                     {"src/core_pkg.sv", "package core_pkg;\n`include \"../z/setting.svh\"\n"
                                         "`include \"instr.svh\"\nendpackage\n"},
                     {"src/instr.svh", "class instr;\n  bit [<XLEN>-1:0] value;\n"
                                       "  function int width(); return <XLEN>; endfunction\n"
                                       "endclass\n"},
                     {"src/user_pkg.sv", "package user_pkg;\nimport core_pkg::*;\n"
                                         "`include \"user.svh\"\nendpackage\n"},
                     {"src/user.svh", "class user;\n  bit [<XLEN>-1:0] value;\nendclass\n"}}),
            {}, reopened);
    }
}

TEST_CASE("rename complete: a selected static field", "[rename][rename-complete]") {
    check_complete(Project(
        "list",
        {{"a.sv", "package a;\nclass c; static int <list>[4]; endclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass u; int list;\n"
                  "  function int f(int i); f = c::<list>[i]; endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a signal read through a clocking block of its interface",
          "[rename][rename-complete]") {
    check_complete(Project(
        "arid",
        {{"i.sv", "interface bus(input logic clk, input logic [3:0] <arid>);\n"
                  "  clocking cb @(posedge clk); input <arid>; endclocking\n"
                  "  task t(output logic [3:0] v); v = cb.<arid>; endtask\nendinterface\n"}}));
}

TEST_CASE("rename complete: a formal of the method's name in another file",
          "[rename][rename-complete]") {
    check_complete(Project(
        "init",
        {{"a.sv", "package a;\nimport \"DPI-C\" function int start_c(int init);\nclass c;\n"
                  "  function int <init>(); return 1; endfunction\nendclass\nendpackage\n"},
         {"b.sv", "package b;\nimport a::*;\nclass u;\n  c h;\n"
                  "  function int f(int init); return h.<init>() + init; endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a use in the arguments of a macro the server cannot expand",
          "[rename][rename-complete]") {
    // The macro comes from a library that is not in the filelist.
    const auto run = [](const std::string& body) {
        Project project("limit", {{"m.sv", "module m;\n  logic <limit>;\n" + body + "endmodule\n"}});
        Analyzer analyzer;
        project.load(analyzer, "m.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        return provide_rename(analyzer, rename_params(project.uri("m.sv"), at));
    };
    // Read as an expression of the scope it is written in.
    CHECK(run("  initial begin\n    `lib_info(\"T\", $sformatf(\"%0d\", limit))\n  end\n")
              .changes->begin()->second.size() == 2);
    CHECK(run("  task t(int limit); `lib_info(\"T\", limit) endtask\n").changes->size() == 1);
    // Not a use: a comment, a string, a macro's body, code that is switched off.
    CHECK(run("  // limit\n  initial $display(\"limit\"); /* limit */\n").changes->size() == 1);
    CHECK(run("`ifdef NEVER\n  assign limit = 1;\n`endif\n").changes->size() == 1);
}

TEST_CASE("rename complete: a field macro that is not expanded, after an `include`",
          "[rename][rename-complete]") {
    // The two readings of cfg.sv number its files in another order.
    Project project(
        "depth", {{"defs.svh", "`ifndef DEFS\n`define DEFS\npackage defs;\n  typedef int unsigned count_t;\nendpackage\n`endif\n"},
                  {"cfg.sv", "`include \"defs.svh\"\npackage p;\nclass cfg;\n  defs::count_t <depth>;\n"
                             "  `lib_begin(cfg);\n    `lib_field(<depth>, ALL);\n  `lib_end;\nendclass\nendpackage\n"},
                  {"use.sv", "package u;\nimport p::*;\nclass user;\n  cfg c;\n"
                             "  function int f(); return c.<depth>; endfunction\nendclass\nendpackage\n"}});
    project.library = {"lib_begin(T)=function void show()",
                       "lib_field(F, W)=$display(\"%0d\", F)", "lib_end=endfunction"};
    check_complete(project);
}

TEST_CASE("rename complete: a macro of a covergroup that is not expanded",
          "[rename][rename-complete]") {
    Project project(
        "imm", {{"i.sv", "package p;\nclass instr;\n  function int <imm>(); return 1; endfunction\n"
                         "endclass\nendpackage\n"},
                {"j.sv", "package q;\nimport p::*;\ncovergroup cg with function sample(instr i);\n  a: coverpoint i.<imm>();\n"
                         "  `LIB_BITS(cp_imm, i.<imm>(), 1)\nendgroup\nendpackage\n"}});
    project.library = {"LIB_BITS(N, V, C)=N: coverpoint (V) iff (C);"};
    check_complete(project);
}

TEST_CASE("rename complete: a loop variable is nobody else's",
          "[rename][rename-complete]") {
    // What b.sv writes cannot be read, and cannot mean the `i` of a.sv.
    Project project(
        "i", {{"a.sv", "module a;\n  int q[4];\n  initial foreach (q[<i>]) q[<i>] = <i>;\nendmodule\n"},
              {"b.sv", "module b;\n  int q[];\n  initial begin\n"
                       "    `LIB_RANDOMIZE(q, foreach (q[i]) { q[i] inside {[1:4]}; })\n  end\nendmodule\n"}});
    project.library = {"LIB_RANDOMIZE(V, C)=void'(std::randomize(V) with { C });"};
    check_complete(project);
}

TEST_CASE("rename complete: the C name of an imported function is another name",
          "[rename][rename-complete]") {
    check_complete(Project(
        "rs1", {{"i.sv", "package d;\n  import \"DPI-C\" rs1 = function int dasm_rs1(int code);\nendpackage\n"},
                {"c.sv", "package p;\nclass instr;\n  int <rs1>;\n"
                         "  function int f(); return <rs1>; endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a macro gives a name of its own to another",
          "[rename][rename-complete]") {
    check_refused(Project(
                      "count", {{"m.svh", "`define SHOW(V) $display(\"%0d\", V);\n"
                                          "`define SHOW_ALL `SHOW(count)\n"},
                                {"m.sv", "`include \"m.svh\"\nmodule m;\n  int <count>;\n"
                                         "  initial begin\n    `SHOW_ALL\n  end\nendmodule\n"}}),
                  "the macro `SHOW_ALL`, used at");
}

TEST_CASE("rename complete: a constraint given to a macro that is not expanded",
          "[rename][rename-complete]") {
    // Read as a statement, `imm` is nothing: it is a member of what is randomized.
    const auto project = [](const std::string& imm, const std::string& local) {
        Project made(
            "imm",
            {{"i.sv", "package p;\nclass instr;\n  rand int <imm>;\n  rand int rd;\nendclass\nendpackage\n"},
             {"j.sv", "package q;\nimport p::*;\nclass gen;\n  instr i;\n" + local +
                          "  function void f(int n);\n"
                          "    `LIB_RANDOMIZE_WITH(i, rd == n; " + imm + " == n + 1;)\n"
                          "  endfunction\nendclass\nendpackage\n"}});
        made.library = {"LIB_RANDOMIZE_WITH(V, C)=if (!V.randomize() with { C }) $fatal;"};
        return made;
    };
    {
        const auto one = project("<imm>", "");
        check_complete(one);
    }
    // Here the macro decides whose it is.
    const auto two = project("imm", "  int imm;\n");
    check_refused(two, "cannot tell whose `imm` is used at");
}

TEST_CASE("rename complete: what a macro is given is not another class's",
          "[rename][rename-complete]") {
    Project project(
        "cfg", {{"a.sv", "package p;\nclass conf; int n; endclass\nclass agent;\n  conf <cfg>;\n"
                         "  function int f(); return <cfg>.n; endfunction\nendclass\nendpackage\n"},
                {"b.sv", "package q;\nclass env;\n  int cfg;\n"
                         "  function void f(); `LIB_INFO(\"T\", $sformatf(\"%0d\", cfg)) endfunction\n"
                         "endclass\nendpackage\n"}});
    project.library = {"LIB_INFO(T, M)=$display(\"%s %s\", T, M);"};
    check_complete(project);
}

TEST_CASE("rename complete: an argument next to text nobody can read",
          "[rename][rename-complete]") {
    // `name` of b.sv cannot be the argument of a function in a.sv.
    Project project(
        "name", {{"a.sv", "package p;\n  function int f(int <name>); return <name>; endfunction\nendpackage\n"},
                 {"b.sv", "`ifdef TEMPLATE\nclass test_${name}_c; endclass\n`endif\nmodule b; endmodule\n"}});
    check_complete(project);
}

TEST_CASE("rename complete: a pattern given to a call", "[rename][rename-complete]") {
    check_complete(Project(
        "cfg", {{"p.sv", "package p;\n  typedef struct { int <cfg>; int prio; } entry_t;\n"
                         "  typedef struct { int cfg; } other_t;\nendpackage\n"},
                {"c.sv", "package q;\nimport p::*;\nclass c;\n  entry_t stack[$];\n  int cfg;\n"
                         "  function void put(other_t o, entry_t e); endfunction\n"
                         "  function void f();\n    stack.push_back('{<cfg>: 1, prio: 2});\n"
                         "    stack.insert(0, '{<cfg>: cfg, prio: 2});\n"
                         "    put('{cfg: 1}, '{<cfg>: 1, prio: 2});\n"
                         "    put(.e('{<cfg>: 1, prio: 2}), .o('{cfg: 1}));\n"
                         "  endfunction\nendclass\nendpackage\n"}}));
}

TEST_CASE("rename complete: a type written once in each branch of a conditional",
          "[rename][rename-complete]") {
    check_complete(Project(
        "mode", {{"p.sv", "package p;\n`ifdef OLD_TOOL\n  typedef struct packed { bit <mode>;\n`else\n"
                          "  typedef struct { rand bit <mode>;\n`endif\n    bit other;\n  } reg_t;\n"
                          "`include \"c.svh\"\nendpackage\n"},
                 {"c.svh", "class c;\n  reg_t r;\n  function bit f(); return r.<mode>; endfunction\nendclass\n"}}));
}

TEST_CASE("rename complete: a macro an earlier file defines writes the name",
          "[rename][rename-complete]") {
    // m.sv does not `include` it: the tool reads a.sv first.
    Project project(
                      "OP_ADD", {{"a.sv", "package p;\n  typedef enum { <OP_ADD>, OP_SUB } op_t;\n"
                                          "`define IS_ADD(X) ((X) == p::OP_ADD)\nendpackage\n"},
                                 {"m.sv", "module m(input p::op_t op, output logic y);\n"
                                          "  assign y = `IS_ADD(op);\nendmodule\n"}});
    project.carries_macros = true;
    check_refused(project, "the macro `IS_ADD`, used at");
}

TEST_CASE("rename complete: a macro an earlier file defines declares the handle",
          "[rename][rename-complete]") {
    Project project(
        "read_h", {{"a.sv", "`define DECLARE_SEQUENCER(T) \\\n  T p_sequencer;\npackage p;\nclass seqr;\n"
                            "  int <read_h>;\nendclass\nendpackage\n"},
                   {"b.sv", "package q;\nimport p::*;\nclass base;\n  `DECLARE_SEQUENCER(seqr)\n"
                            "endclass\nendpackage\n"},
                   {"c.sv", "package r;\nimport q::*;\nclass one extends base;\n"
                            "  function int f(); return p_sequencer.<read_h>; endfunction\n"
                            "endclass\nendpackage\n"}});
    project.carries_macros = true;
    check_complete(project);
}

TEST_CASE("rename complete: a genvar and the parameter its loop makes",
          "[rename][rename-complete]") {
    check_complete(Project("i", {{"top.sv", "module top;\n  int seen[2];\n"
                                            "  property p(i); i; endproperty\n"
                                            "  for (genvar <i> = 0; <i> < 2; <i>++) begin : g\n"
                                            "    initial seen[<i>] = <i>;\n"
                                            "    a: assert property (@(seen[0]) p(<i>));\n"
                                            "  end\nendmodule\n"},
                                 {"other.sv", "module other;\n  int x;\n"
                                              "  initial x = top.g[0].<i>;\nendmodule\n"}}));
}

TEST_CASE("rename complete: a genvar declared before the loops that use it",
          "[rename][rename-complete]") {
    check_complete(Project("i", {{"top.sv", "module top;\n  genvar <i>;\n"
                                            "  for (<i> = 0; <i> < 2; <i>++) begin : g\n"
                                            "    wire [<i>:0] w;\n  end\n"
                                            "  for (<i> = 0; <i> < 2; <i>++) begin : h\n"
                                            "    int i;\n  end\n"
                                            "  int x = g[1].<i> + h[0].i;\nendmodule\n"}}));
}

TEST_CASE("rename complete: a package changed on disk since it was indexed",
          "[rename][rename-complete]") {
    const std::string pkg = "package p;\n  function int <width>(); return 1; endfunction\n";
    const std::string use = "module m;\n  int a = p::<width>();\nendmodule\n";
    const Project project("width", {{"m.sv", use},
                                    {"p.sv", pkg + "  function int twice(); return 2 * <width>(); "
                                                   "endfunction\nendpackage\n"}});
    Analyzer analyzer;
    std::ofstream(project.dir / "p.sv", std::ios::binary)
        << "package p;\n  function int width(); return 1; endfunction\nendpackage\n";
    project.load(analyzer, "m.sv", false);
    std::ofstream(project.dir / "p.sv", std::ios::binary) << project.files[1].text;
    analyzer.refresh_changed_extra_files({project.uri("p.sv")});
    analyzer.wait_for_background_index_idle();
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK(project.apply(provide_rename(analyzer, rename_params(project.uri("m.sv"), at))) ==
          project.expected("renamed_one"));
}

TEST_CASE("rename complete: declared in each branch of an ifdef", "[rename][rename-complete]") {
    check_complete(Project("clk_g", {{"m.sv", "module m(input logic clk, en, output logic q);\n"
                                              "`ifdef SYNTHESIS\n  wire <clk_g> = clk;\n"
                                              "`else\n  wire <clk_g> = clk & en;\n`endif\n"
                                              "  always @(posedge <clk_g>) q <= en;\nendmodule\n"}}));
    // Nothing uses it: the two are one name all the same.
    check_complete(Project("cnt", {{"m.sv", "module m;\n`ifdef FAST\n  logic [7:0] <cnt>;\n"
                                            "`else\n  logic [15:0] <cnt>;\n`endif\nendmodule\n"}}));
    check_complete(Project("clk_i", {{"m.sv", "`ifdef SIM\nmodule leaf(input wire <clk_i>); endmodule\n"
                                              "`else\nmodule leaf(input logic <clk_i>); endmodule\n`endif\n"},
                                     {"t.sv", "module top; logic clk;\n  leaf u(.<clk_i>(clk));\nendmodule\n"}}));
    check_complete(Project("a", {{"p.sv", "package p;\n`ifdef WIDE\n"
                                          "  typedef struct packed { logic <a>; logic b; } s_t;\n"
                                          "`else\n  typedef struct packed { logic <a>; } s_t;\n`endif\n"
                                          "  function automatic logic f(s_t s); return s.<a>; endfunction\n"
                                          "endpackage\n"}}));
}

TEST_CASE("rename complete: refused for a name that stands for others", "[rename][rename-complete]") {
    check_refused(Project("A", {{"m.sv", "module m;\n  typedef enum {<A>[3], B} e_t;\n  e_t x;\n"
                                         "  initial x = A1;\nendmodule\n"}}),
                  "gives `A` its name");
}

TEST_CASE("rename complete: the reason of a refusal is told", "[rename][rename-complete]") {
    check_refused(Project("addr", {{"p.sv", "`define LIB_DRIVER lib_driver\npackage p;\n"
                                            "class item; int <addr>; endclass\n"
                                            "class lib #(type T = int); T req; endclass\n"
                                            "class drv #(type B = lib #(item)) extends B;\n"
                                            "endclass\nclass other; int addr; endclass\n"
                                            "class box #(type T = item);\n  T t;\n"
                                            "  function int f(); return t.addr; endfunction\nendclass\n"
                                            "class user; box #(other) o; box b; endclass\nendpackage\n"}}),
                  "(it can also mean another `addr`)");
}

TEST_CASE("rename complete: the port of a module two files declare", "[rename][rename-complete]") {
    Project project("c", {{"t.sv", "module top; logic w; leaf u(.<c>(w)); endmodule\n"},
                          {"x.sv", "module leaf(input logic <c>); endmodule\n"},
                          {"y.sv", "module leaf(input logic <c>); logic d; assign d = <c>; endmodule\n"}});
    for (const auto& file : project.files) {
        Analyzer analyzer;
        project.load(analyzer, file.name, false);
        const auto at = Project::position(file.text, file.marks[0]);
        const auto edit = provide_rename(analyzer, rename_params(project.uri(file.name), at));
        for (const auto& [name, text] : project.apply(edit))
            CHECK(text == project.expected("renamed_one").at(name));
        CHECK(edit.changes->size() == 3);
    }
}

TEST_CASE("rename complete: a new name that is taken", "[rename][rename-complete]") {
    const auto rename = [](const std::string& source, const std::string& new_name) -> std::string {
        Project project("sig", {{"m.sv", source}});
        Analyzer analyzer;
        project.load(analyzer, "m.sv", false);
        auto params = rename_params(project.uri("m.sv"), Project::position(project.files[0].text,
                                                                           project.files[0].marks[0]));
        params.newName = new_name;
        try {
            provide_rename(analyzer, params);
            return "done";
        } catch (const RenameRefused& refused) {
            return refused.what();
        }
    };
    using Catch::Matchers::ContainsSubstring;
    const std::string plain = "module m; logic <sig>; assign <sig> = 1; endmodule\n";
    CHECK(rename(plain, "zz") == "done");
    CHECK(rename(plain, "sig") == "done");
    for (const std::string bad : {"module", "9 bad-name", "", "a.b"})
        CHECK_THAT(rename(plain, bad), ContainsSubstring("is not an identifier"));
    // In the same scope.
    CHECK_THAT(rename("module m; logic <sig>;\n  logic zz;\nendmodule\n", "zz"),
               ContainsSubstring("`zz` is declared at"));
    CHECK_THAT(rename("module zz; endmodule\nmodule <sig>; endmodule\n", "zz"),
               ContainsSubstring("`zz` is declared at"));
    // Between the declaration and a use.
    CHECK_THAT(rename("module m; logic <sig>;\n  function logic f(logic zz);\n"
                      "    return <sig> & zz;\n  endfunction\nendmodule\n",
                      "zz"),
               ContainsSubstring("`zz` means something else at"));
    // One further out is hidden from its use.
    CHECK_THAT(rename("package p; parameter zz = 1; endpackage\nmodule m; import p::*;\n"
                      "  logic <sig>;\n  int w = zz;\nendmodule\n",
                      "zz"),
               ContainsSubstring("`zz` would mean it at"));
    // What a class inherits, and what one that extends it declares.
    CHECK_THAT(rename("package p; class b; int zz; endclass\nclass d extends b;\n  int <sig>;\n"
                      "endclass endpackage\n",
                      "zz"),
               ContainsSubstring("`zz` is declared at"));
    CHECK_THAT(rename("package p; class b; int <sig>; endclass\nclass d extends b; int zz;\n"
                      "  function int f(); return <sig>; endfunction\nendclass endpackage\n",
                      "zz"),
               ContainsSubstring("`zz` means something else at"));
    // The same name of something else.
    CHECK(rename("module n; logic zz; assign zz = 1; endmodule\nmodule m; logic <sig>;\n"
                 "  typedef struct packed { logic zz; } s_t; s_t s; assign s.zz = <sig>;\n"
                 "  function logic f(logic zz); return zz; endfunction\nendmodule\n",
                 "zz") == "done");
}

TEST_CASE("rename complete: a switched-off branch, and a macro of another file on its lines",
          "[rename-complete]") {
    // `V`'s variable is declared in line 5 of defs.svh, not of m.sv.
    check_complete(Project("cnt", {{"m.sv", "`include \"defs.svh\"\n"
                                            "module m;\n  int <cnt>;\n"
                                            "`ifdef OFF\n"
                                            "  initial <cnt> = 1;\n"
                                            "`else\n  `V\n`endif\nendmodule\n"},
                                   {"defs.svh", "\n\n\n`define V \\\n  int made;\n"}}));
    // Nor is this `cnt` the one of m.sv at the same place.
    const Project same("cnt", {{"m.sv", "`include \"defs.svh\"\n"
                                        "module m;\n  int <cnt>;\n"
                                        "`ifdef OFF\n"
                                        "  int x = <cnt>;\n"
                                        "`else\n  function void f(); `V endfunction\n`endif\n"
                                        "endmodule\n"},
                               {"defs.svh", "\n\n\n`define V \\\n  int     cnt;\n"}});
    check_complete(same);
}

TEST_CASE("references: what a macro of another file declares, after the text of one that was lacking",
          "[references][names]") {
    // m.sv lacks `NOTE`, whose text is read before that of m.sv.
    const Project project("made", {{"notes.sv", "`define NOTE(x) \\\n  int note_``x;\n"},
                                   {"m.sv", "`include \"defs.svh\"\n"
                                            "module m;\n  `NOTE(a)\n  `V\n"
                                            "  initial <made> = 1;\nendmodule\n"},
                                   {"defs.svh", "\n\n\n\n\n\n\n`define V \\\n  int made;\n"}});
    for (const bool all_open : {false, true}) {
        INFO("all_open := " << all_open);
        Analyzer analyzer;
        project.load(analyzer, "m.sv", all_open);
        std::set<std::pair<std::string, int>> found;
        for (const auto& each : analyzer.find_references(project.uri("m.sv"), 4, 11, true))
            found.emplace(fs::path(each.uri).filename().string(), each.line);
        CHECK(found == std::set<std::pair<std::string, int>>{{"defs.svh", 8}, {"m.sv", 4}});
    }
}

TEST_CASE("rename complete: a name a macro makes is a name that changes", "[rename-complete][names]") {
    const auto module = [](const std::string& before, const std::string& text) {
        return Project("address", {{"m.sv", "`define DCL(E) logic E, E``_q;\n"
                                            "`define DQ(E) logic E``_q;\n"
                                            "`define SET(E) assign E``_q = E;\n" +
                                                before + "module m;\n" + text + "endmodule\n"}});
    };
    // Each call declares its own.
    check_complete(module("module n;\n  `DCL(address)\n  `SET(address)\nendmodule\n",
                          "  `DCL(<address>)\n  `SET(<address>)\n"));
    // After a call that is read by putting text around it.
    Project same_line = module("", "  logic <address>;\n  `UNKNOWN(<address>) `SET2(<address>)\n");
    same_line.library = {"UNKNOWN(x)=initial $display(x);",
                         "SET2(E)=logic E``_q; assign E``_q = E;"};
    check_complete(same_line);
    same_line = module("`define SET2(E) logic E``_q; assign E``_q = E;\n",
                       "  logic <address>;\n  `UNKNOWN(<address>) `SET2(<address>)\n");
    same_line.library = {"UNKNOWN(x)=initial $display(x);"};
    check_complete(same_line);
    // A nearer one that stays.
    check_refused(module("", "  `DCL(<address>)\n  if (1) begin : g\n    `DQ(address)\n"
                             "    `SET(address)\n  end\n"),
                  "a macro makes `address_q`");
    check_refused(Project("count", {{"m.sv",
                                     "`define FIELD(E) int E; function int get_``E(); return E; "
                                     "endfunction\n"
                                     "`define GQ(E) function int get_``E(); return 7; endfunction\n"
                                     "`define USE(E) (get_``E() + E)\n"
                                     "class base;\n  `FIELD(<count>)\nendclass\n"
                                     "class der extends base;\n  `GQ(count)\n"
                                     "  function int f(); return `USE(count); endfunction\n"
                                     "endclass\n"}}),
                  "a macro makes `get_count`");
    // The macro writes it as well, whatever it is given.
    check_refused(module("`define MIX(E) assign E``_q = E; assign other = address_q;\n",
                         "  logic other;\n  `DCL(<address>)\n  `MIX(address)\n"),
                  "a macro makes `address_q`");
    // Of what the project does not declare.
    auto cell = module("`define INST(E) E``_buf u_``E (.o(E));\n",
                       "  logic <address>;\n  `INST(address)\n");
    cell.outside = "module address_buf(output logic o);\nendmodule\n";
    check_refused(cell, "a macro makes `address_buf`");
    auto member = module("`define GET(E) cfg.get_``E(E)\n",
                         "  logic <address>, x;\n  lib::outside_cfg cfg;\n"
                         "  initial x = `GET(address);\n");
    member.outside = "package lib;\nclass outside_cfg;\n  function logic get_address(logic i); return i; "
                     "endfunction\nendclass\nendpackage\n";
    check_refused(member, "a macro makes `get_address`");
    check_refused(module("module sub(input i);\nendmodule\n",
                         "  logic <address>;\n  `SET(address)\n  sub u(.i(address_q));\n"),
                  "a macro makes `address_q`");
    // `.*` connects it.
    check_refused(module("module sub(input logic address_q);\nendmodule\n",
                         "  `DCL(<address>)\n  sub u(.*);\n"),
                  "`.*` at");
    // What it makes of the new name is taken.
    const auto taken = module("", "  logic renamed_one_q;\n  `DCL(<address>)\n");
    Analyzer analyzer;
    taken.load(analyzer, "m.sv", false);
    const auto at = Project::position(taken.files[0].text, taken.files[0].marks[0]);
    CHECK_NOTHROW(prepare_rename(analyzer, position_params(taken.uri("m.sv"), at)));
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(taken.uri("m.sv"), at)),
                      Catch::Matchers::ContainsSubstring("`renamed_one_q` is declared"));
}

TEST_CASE("rename complete: an open package without the name is still being parsed",
          "[rename][rename-complete]") {
    // Only pkg.sv tells that a.svh and b.svh are of one package, as of now.
    const Project project("cfg", {{"pkg.sv", "package p;\n`include \"a.svh\"\nendpackage\n"},
                                  {"a.svh", "class <cfg>;\nendclass\n"},
                                  {"b.svh", "class env;\n  <cfg> c;\nendclass\n"}});
    Analyzer analyzer;
    project.load(analyzer, "b.svh", true);
    const auto at = Project::position(project.files[2].text, project.files[2].marks[0]);
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(project.uri("pkg.sv"), 
                           "package p;\n`include \"a.svh\"\n`include \"b.svh\"\nendpackage\n");
    analyzer.set_read_wait_limit(std::chrono::milliseconds(100));
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("b.svh"), at)),
                      Catch::Matchers::ContainsSubstring("still being read"));
    analyzer.set_read_wait_limit(std::chrono::seconds(30));
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        analyzer.set_parse_paused(false);
    });
    CHECK(provide_rename(analyzer, rename_params(project.uri("b.svh"), at)).changes->size() == 2);
    later.join();
}

// A header is parsed again when what `include`s it is indexed.
TEST_CASE("rename complete: the file asked from is parsed again meanwhile",
          "[rename][rename-complete]") {
    const Project project("cfg", {{"p.sv", "package p;\n  class <cfg>; endclass\n"
                                           "  class env; <cfg> c; endclass\nendpackage\n"}});
    Analyzer analyzer;
    project.load(analyzer, "p.sv", true);
    const auto uri = project.uri("p.sv");
    const auto& text = project.files.front().text;
    std::atomic<bool> stop{false};
    std::thread parses([&] {
        while (!stop) {
            analyzer.enqueue_parse(uri, text);
            // Not only its parse: the rename waits for a moment with nothing
            // left to read, and without a pause there need not be one.
            analyzer.wait_until_read();
        }
    });
    const auto at = Project::position(text, project.files.front().marks.front());
    std::string wrong;
    for (int i = 0; i < 2000 && wrong.empty(); ++i) {
        std::string refusal;
        const auto found = analyzer.rename_locations(uri, at.line, at.character, "other", refusal);
        if (refusal.empty() && found.size() != 2)
            wrong = std::to_string(found.size()) + " places in round " + std::to_string(i);
        if (!analyzer.identifier_at(uri, at.line, at.character))
            wrong = "no name in round " + std::to_string(i);
    }
    stop = true;
    parses.join();
    CHECK(wrong == "");
}

TEST_CASE("rename: a name is not looked for in the text before an edit", "[rename]") {
    const Project project("cfg", {{"m.sv", "module m;\n  logic aaa;\n  logic <cfg>;\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "m.sv", true);
    const auto uri = project.uri("m.sv");
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, "\n" + project.files.front().text);
    CHECK_FALSE(analyzer.identifier_at(uri, 2, 9)); // `aaa` now, `cfg` before
    CHECK_THROWS_AS(prepare_rename(analyzer, position_params(uri, lsPosition(2, 9))),
                    RenameRefused);
    analyzer.set_parse_paused(false);
    analyzer.get_parsed_state(uri, std::chrono::seconds(10));
    const auto found = analyzer.identifier_at(uri, 2, 9);
    REQUIRE(found);
    CHECK(found->name == "aaa");
}

TEST_CASE("rename complete: a dot being written after a module's name connects nothing",
          "[rename][rename-complete]") {
    const std::string top = "module top;\n  logic clk;\n  sub u(.clk(clk));\n"
                            "  initial begin\n    sub.\n  end\nendmodule\n";
    const std::string sub = "module sub(input logic clk);\n  always @(posedge clk) begin end\n"
                            "endmodule\n";
    const Project project("clk", {{"top.sv", top}, {"sub.sv", sub}});
    Analyzer analyzer;
    project.load(analyzer, "sub.sv", true);
    std::string refusal;
    const auto found = analyzer.rename_locations(project.uri("sub.sv"), 0, 23, "ck", refusal);
    CHECK(refusal == "");
    CHECK(found.size() == 3);
}

namespace {

/// A rename of @p project's symbol from its first mark, only the files of its
/// filelist indexed.
std::optional<std::string> refusal_with_the_rest(const Project& project) {
    Analyzer::NotIndexed rest;
    std::ranges::transform(project.files, std::back_inserter(rest.files), [&](const auto& each) {
        return (project.dir / each.name).string();
    });
    const auto& file = *std::ranges::find_if(project.files, [](const auto& each) { return !each.marks.empty(); });
    const auto at = Project::position(file.text, file.marks.front());
    Analyzer analyzer;
    project.load(analyzer, file.name, false);
    // As an editor does: what is offered is kept, and the rename checks all the same.
    CHECK(prepare_rename(analyzer, position_params(project.uri(file.name), at)));
    try {
        provide_rename(analyzer, rename_params(project.uri(file.name), at), false, &rest);
    } catch (const RenameRefused& e) {
        return e.what();
    }
    return std::nullopt;
}

/// `depth` of a class in a package; @p left_out is in no filelist.
Project depth_and(const std::string& name, const std::string& left_out) {
    return Project("depth", {{"pkg.sv", "package p;\n"
                                        "  class cfg_c;\n"
                                        "    int <depth>;\n"
                                        "  endclass\n"
                                        "endpackage\n"
                                        "module fifo #(parameter W = 1) (input logic clk);\n"
                                        "endmodule\n"},
                             {"used.svh", "`define USED 1\n"},
                             {"top.sv", "`include \"used.svh\"\n"
                                        "module top;\n"
                                        "  p::cfg_c c = new;\n"
                                        "  initial c.<depth> = `USED;\n"
                                        "endmodule\n"},
                             {name, left_out}});
}

} // namespace

TEST_CASE("a file the index does not hold and that uses the name stops a rename",
          "[rename-complete][not-indexed]") {
    using Catch::Matchers::ContainsSubstring;
    const std::string used = "function void show(p::cfg_c c);\n  $display(c.depth);\nendfunction\n";
    const auto refused = [](const std::string& name, const std::string& text) {
        const auto why = refusal_with_the_rest(depth_and(name, text));
        CAPTURE(name, text);
        REQUIRE(why);
        CHECK_THAT(*why, ContainsSubstring(fs::path(name).filename().string()));
    };
    refused("tb/debug_utils.svh", used);
    refused("tb/debug.svh", "`ifdef NEVER\n" + used + "`endif\n");
    refused("tb/member.svh", "  c.depth = 3;\n");
    refused("tb/extends.svh", "class more_c extends p::cfg_c;\n"
                              "  function int f(); return depth; endfunction\nendclass\n");
}

TEST_CASE("the type a file uses is declared in others that the index does not hold",
          "[rename-complete][not-indexed]") {
    const auto why = refusal_with_the_rest(
        Project("depth", {{"pkg.sv", "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\n"
                                     "endpackage\n"},
                          {"tb/more.svh", "class more_c extends p::cfg_c;\nendclass\n"},
                          {"tb/most.svh", "class most_c extends more_c;\nendclass\n"},
                          {"tb/show.svh", "function void f(most_c x);\n  x.depth = 1;\n"
                                          "endfunction\n"}}));
    REQUIRE(why);
    CHECK_THAT(*why, Catch::Matchers::ContainsSubstring("show.svh:2"));
}

TEST_CASE("what leads to a name is declared in files that the index does not hold",
          "[rename-complete][not-indexed]") {
    using Files = std::vector<std::pair<std::string, std::string>>;
    const std::string cls = "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n";
    const std::string str = "package p;\n  typedef struct packed {\n    logic [3:0] <depth>;\n"
                            "  } cfg_t;\nendpackage\n";
    const auto check = [](const std::string& name, const Files& files, const std::string& where) {
        const auto why = refusal_with_the_rest(Project(name, files));
        CAPTURE(where, why.value_or("renamed"));
        REQUIRE(why);
        CHECK_THAT(*why, Catch::Matchers::ContainsSubstring(where));
    };
    // Typedefs of a struct, an interface; a class with a member of that type.
    check("depth", {{"pkg.sv", str},
                    {"tb/types.svh", "package tp;\n  typedef p::cfg_t my_t;\nendpackage\n"},
                    {"tb/x.svh", "module x;\n  tp::my_t v;\n  assign v.depth = 1;\nendmodule\n"}},
          "x.svh:3");
    check("depth", {{"pkg.sv", str},
                    {"tb/types.svh", "class holder;\n  p::cfg_t c;\nendclass\n"},
                    {"tb/x.svh", "function void f(holder v);\n  v.c.depth = 1;\nendfunction\n"}},
          "x.svh:2");
    check("sig", {{"my_if.sv", "interface my_if;\n  logic <sig>;\nendinterface\n"},
                  {"tb/types.svh", "typedef virtual my_if my_t;\n"},
                  {"tb/x.svh", "function void f(my_t v);\n  v.sig = 1;\nendfunction\n"}},
          "x.svh:2");
    // The class between is indexed.
    check("depth", {{"pkg.sv", cls},
                    {"hold.sv", "package h;\n  class holder;\n    p::cfg_c c;\n  endclass\nendpackage\n"},
                    {"tb/more.svh", "class more_c extends h::holder;\nendclass\n"},
                    {"tb/x.svh", "function void f(more_c v);\n  v.c.depth = 1;\nendfunction\n"}},
          "x.svh:2");
    // Scopes: an instance in a testbench nobody listed.
    check("sig", {{"dut.sv", "module dut;\n  logic <sig>;\nendmodule\n"},
                  {"tb/tb.svh", "module tb;\n  dut u_dut();\nendmodule\n"},
                  {"tb/x.svh", "module x;\n  initial $display(tb.u_dut.sig);\nendmodule\n"}},
          "x.svh:2");
    // A class whose methods are in a file of their own.
    check("depth", {{"pkg.sv", cls},
                    {"tb/env.svh", "class env;\n  p::cfg_c c;\n  `include \"env_body.svh\"\nendclass\n"},
                    {"tb/env_body.svh", "function void go();\n  c.depth = 1;\nendfunction\n"}},
          "env_body.svh:2");
    // The use is in a file that is indexed.
    check("depth", {{"pkg.sv", cls},
                    {"top.sv", "module top;\n  import vip::*;\n  more_c m = new;\n"
                               "  initial m.depth = 2;\nendmodule\n"},
                    {"vip.svh", "package vip;\n  class more_c extends p::cfg_c;\n  endclass\nendpackage\n"}},
          "top.sv:4");
}

TEST_CASE("a file that nothing includes can go where the name is declared",
          "[rename-complete][not-indexed]") {
    const std::string pkg = "package p;\n  class cfg_c;\n    int <depth>;\n"
                            "    extern function void go(int k);\n  endclass\nendpackage\n";
    const auto why = [](const std::string& name,
                        const std::vector<std::pair<std::string, std::string>>& files) {
        return refusal_with_the_rest(Project(name, files)).value_or("renamed");
    };
    const auto refused = [&](const std::string& text, int line) {
        CAPTURE(text);
        CHECK_THAT(why("depth", {{"pkg.sv", pkg}, {"tb/x.svh", text}}),
                   Catch::Matchers::ContainsSubstring("x.svh:" + std::to_string(line)));
    };
    refused("function void show(cfg_c c);\n  $display(c.depth);\nendfunction\n", 2);
    refused("class b extends uvm_test;\n  cfg_c c;\n  function void f();\n    c.depth = 1;\n"
                       "  endfunction\nendclass\n", 4);
    refused("class s extends cfg_c;\n  function void f();\n    depth = 1;\n"
                          "  endfunction\nendclass\n", 3);
    refused("function void cfg_c::go(int k);\n  depth = 1;\nendfunction\n", 2);

    CHECK_THAT(why("cfg_c", {{"pkg.sv", "package p;\n  class <cfg_c>;\n  endclass\nendpackage\n"},
                             {"x.svh", "class d extends cfg_c;\nendclass\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:1"));
    CHECK_THAT(why("W", {{"top.sv", "module top;\n  localparam int <W> = 4;\nendmodule\n"},
                         {"x.svh", "logic [W-1:0] q;\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:1"));
    // Two of them: one has what the other needs.
    CHECK_THAT(why("depth", {{"pkg.sv", pkg},
                             {"a.svh", "class holder;\n  cfg_c c;\nendclass\n"},
                             {"x.svh", "function void f(holder h);\n  h.c.depth = 1;\nendfunction\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:2"));

    // What one declares does not hide the name from another.
    const std::string top = "module top(input logic clk, input logic <req_i>);\nendmodule\n";
    const std::string sva = "a1: assert property (@(posedge clk) req_i |-> ##1 !req_i);\n";
    for (const std::string other : {"logic req_i;\n", "function bit req_i();\nendfunction\n"})
        CHECK_THAT(why("req_i", {{"top.sv", top}, {"a.svh", sva}, {"b.svh", other}}),
                   Catch::Matchers::ContainsSubstring("a.svh:1"));
    CHECK_THAT(why("depth", {{"pkg.sv", pkg}, {"old.svh", "class cfg_c;\n  int depth;\nendclass\n"},
                             {"x.svh", "class env;\n  cfg_c c;\n  function void f();\n    c.depth = 1;\n"
                                       "  endfunction\nendclass\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:4"));
    // They include each other, or one of them the other.
    CHECK_THAT(why("req_i", {{"top.sv", top}, {"a.svh", "`include \"b.svh\"\n" + sva},
                             {"b.svh", "`include \"a.svh\"\n"}}),
               Catch::Matchers::ContainsSubstring("a.svh:2"));
    CHECK_THAT(why("depth", {{"pkg.sv", pkg}, {"a.svh", "`include \"b.svh\"\n"},
                             {"b.svh", "constraint c1 { depth > 0; }\n"}}),
               Catch::Matchers::ContainsSubstring("b.svh:1"));

    // Something else wherever it goes.
    const auto renamed = [&](const std::string& name, const std::string& first,
                             const std::string& text) {
        CAPTURE(text);
        CHECK(why(name, {{"first.sv", first}, {"x.svh", text}}) == "renamed");
    };
    renamed("depth", pkg, "function void f(vendor_c v);\n  v.depth = 1;\nendfunction\n");
    renamed("depth", pkg, "function void f();\n  int depth;\n  depth = 1;\nendfunction\n");
    renamed("depth", pkg, "localparam int depth = 1;\nlogic [depth-1:0] q;\n");
    renamed("depth", pkg, "module m;\n  int depth;\n  initial depth = 1;\nendmodule\n");
    renamed("data", "package p;\n  typedef struct packed {\n    logic [7:0] <data>;\n  } bus_t;\nendpackage\n",
            "task t();\n  data = 1;\nendtask\n");
    // Nobody knows whether the library's class has the name: this is how the driver
    // of an interface is written.
    CHECK_THAT(why("req", {{"bus.sv", "interface bus_if(input logic clk);\n  logic <req>;\nendinterface\n"},
                           {"x.svh", "class bfm extends uvm_component;\n  task drive();\n"
                                     "    @(posedge clk) req <= 1;\n  endtask\nendclass\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:3"));
    // Something at the top of another file, or what the text imports, has the name
    // or the type only where the scope that takes the text has not.
    const std::string width = "module top #(parameter <WIDTH> = 8)(input logic [<WIDTH>-1:0] d);\nendmodule\n";
    CHECK_THAT(why("WIDTH", {{"top.sv", width}, {"q.sv", "parameter WIDTH = 3;\n"},
                             {"x.svh", "logic [WIDTH-1:0] zz;\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:1"));
    CHECK_THAT(why("WIDTH", {{"top.sv", width}, {"q.sv", "package q;\nparameter WIDTH = 3;\nendpackage\n"},
                             {"x.svh", "import q::*;\nlogic [WIDTH-1:0] zz;\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:2"));
    CHECK_THAT(why("WIDTH", {{"top.sv", width}, {"q.sv", "package q;\nparameter WIDTH = 3;\nendpackage\n"},
                             {"x.svh", "import q::*;\nfunction int g();\n  import q::WIDTH;\n"
                                       "  return WIDTH;\nendfunction\nlogic [WIDTH-1:0] zz;\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:6"));
    CHECK_THAT(why("depth", {{"pkg.sv", pkg}, {"q.sv", "class cfg_c;\n  int depth;\nendclass\n"},
                             {"x.svh", "function void f(cfg_c c);\n  c.depth = 1;\nendfunction\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:2"));
    for (const std::string text : {"logic [q::WIDTH-1:0] zz;\n", "import q::WIDTH;\nlogic [WIDTH-1:0] zz;\n"})
        CHECK(why("WIDTH", {{"top.sv", width}, {"q.sv", "package q;\nparameter WIDTH = 3;\nendpackage\n"},
                            {"x.svh", text}}) == "renamed");
    CHECK_THAT(why("data", {{"pkg.sv", "package p;\n  typedef struct packed {\n    logic [7:0] <data>;\n  } bus_t;\nendpackage\n"},
                            {"x.svh", "function void f(bus_t b);\n  b.data = 1;\nendfunction\n"}}),
               Catch::Matchers::ContainsSubstring("x.svh:2"));
    renamed("depth", pkg, "class b extends uvm_test;\n  function void f();\n    depth = 1;\n"
                          "  endfunction\nendclass\n"); // of the library
    CHECK(why("depth", {{"pkg.sv", pkg},
                        {"env.svh", "`include \"b.svh\"\n"},
                        {"b.svh", "class b extends uvm_test;\n  function void f();\n    depth = 1;\n"
                                  "  endfunction\nendclass\n"}}) == "renamed");
    renamed("clk", "module top(input logic <clk>);\nendmodule\n",
            "class t extends uvm_test;\n  virtual my_if vif;\n  task f();\n    @(posedge vif.clk);\n"
            "  endtask\nendclass\n");
}

TEST_CASE("an open buffer that no project holds stops a rename like the closed file",
          "[rename-complete][not-indexed]") {
    const std::string use = "function void show(cfg_c c);\n  $display(c.depth);\nendfunction\n";
    const Project project("depth", {{"pkg.sv", "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n"},
                                    {"a.svh", "`include \"x.svh\"\n"},
                                    {"x.svh", use}});
    const std::vector<std::vector<std::string>> all{{"x.svh"}, {"a.svh"}, {"a.svh", "x.svh"}};
    for (const auto& open : all) {
        CAPTURE(open);
        Analyzer analyzer;
        project.load(analyzer, "pkg.sv", false);
        for (const auto& file : project.files)
            if (std::ranges::find(open, file.name) != open.end()) {
                analyzer.open(project.uri(file.name), file.text);
                analyzer.get_parsed_state(project.uri(file.name), std::chrono::seconds(10));
            }
        const Analyzer::NotIndexed rest{
            {(project.dir / "a.svh").string(), (project.dir / "x.svh").string()}, {}};
        CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("pkg.sv"), {2, 8}), false, &rest),
                          Catch::Matchers::ContainsSubstring("x.svh:2"));
    }
}

TEST_CASE("the unsaved text of a file that is not indexed counts, however its uri is spelled",
          "[rename-complete][not-indexed]") {
    const auto check = [](const std::string& name, const std::string& first, const std::string& buffer,
                          const std::string& other, const std::string& where) {
        const Project project(name, {{"top.sv", first}, {"a+b.svh", "\n"}, {"x.svh", other}});
        Analyzer analyzer;
        project.load(analyzer, "top.sv", false);
        auto uri = project.uri("a+b.svh");
        if (const auto at = uri.find("a+b"); at != uri.npos)
            uri.replace(at, 3, "a%2Bb"); // as some editors send it
        REQUIRE(uri != project.uri("a+b.svh"));
        analyzer.open(uri, buffer);
        analyzer.get_parsed_state(uri, std::chrono::seconds(10));
        const Analyzer::NotIndexed rest{
            {(project.dir / "a+b.svh").string(), (project.dir / "x.svh").string()}, {}};
        const auto& file = project.file("top.sv");
        CHECK_THROWS_WITH(provide_rename(analyzer,
                                         rename_params(project.uri("top.sv"),
                                                       Project::position(file.text, file.marks[0])),
                                         false, &rest),
                          Catch::Matchers::ContainsSubstring(where));
    };
    check("W", "`define <W> 8\nmodule t;\n  logic [`<W>-1:0] x;\nendmodule\n", "int y = `W;\n", "\n",
          "a+b.svh:1");
    // A default is only in the text.
    check("depth", "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n",
          "`define G(c, s = pth) c.de``s\n",
          "function void f(p::cfg_c c);\n  `G(c) = 1;\nendfunction\n", "x.svh:2");
}

TEST_CASE("a name put together of words", "[rename-complete][not-indexed]") {
    const auto made = [](std::string_view name, std::set<std::string_view> words) {
        return names::made_of(name, [&](std::string_view word) { return words.contains(word); });
    };
    CHECK(made("depth", {"de", "pth"}));
    CHECK(made("a_b_c", {"a", "_b", "_c"}));
    CHECK(made("q_10", {"q_"})); // a number is no word
    CHECK_FALSE(made("depth", {"de", "th"}));
    CHECK_FALSE(made("depth", {"depths", "pth"}));

    CHECK(names::joins_words("a``b"));
    CHECK(names::joins_words("c.`J(s)pth")); // slang joins these, too
    CHECK(names::joins_words("c.pre`J(s)"));
    CHECK_FALSE(names::joins_words("`A(x) + b"));
    CHECK_FALSE(names::joins_words("(a) b(c)"));

    CHECK(names::joins_a_call("x + `get_``k"));
    CHECK_FALSE(names::joins_a_call("a``b `A(x) `\"a`\""));

    std::vector<std::string> all;
    names::each_define("`define A(x = f(1, 2), y) x \\\n  y\n`define B\n`define",
                       [&](const names::DefineText& each) {
                           all.push_back(std::string(each.name) + "|" + std::string(each.body));
                           for (size_t i = 0; i < each.params.size(); ++i)
                               all.push_back(std::string(each.params[i]) + "|" +
                                             std::string(each.defaults[i]));
                       });
    CHECK(all == std::vector<std::string>{"A| x \\\n  y", "x| = f(1, 2)", "y|", "B|"});
    all.clear();
    names::each_call_text("a(b) `C (d, `E(f)) g `H i `J(\")\", k", [&](std::string_view text) {
        all.emplace_back(text);
    });
    CHECK(all == std::vector<std::string>{"(d, `E(f))", "(\")\", k"});
}

TEST_CASE("a rename sees what macros make of parts, wherever these are written",
          "[rename-complete][not-indexed]") {
    const std::string cls = "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n";
    const auto use = [](const std::string& access) {
        return "function void f(p::cfg_c c);\n  " + access + " = 1;\nendfunction\n";
    };
    const auto rename = [](const std::string& macros_and_class,
                           const std::vector<std::pair<std::string, std::string>>& rest) {
        std::vector<std::pair<std::string, std::string>> files{{"pkg.sv", macros_and_class}};
        files.insert(files.end(), rest.begin(), rest.end());
        return refusal_with_the_rest(Project("depth", files)).value_or("renamed");
    };
    const std::string join = "`define JOIN(a, b) a``b\n";
    // The macros, the use.
    for (const auto& [macros, access] : std::vector<std::pair<std::string, std::string>>{
             {"`define G(x) c.de``x\n", "`G(pth)"},
             {join + "`define G(x) `JOIN(x, pth)\n", "c.`G(de)"},
             {join + "`define G `JOIN(de, pth)\n", "c.`G"},
             {join, "c.`JOIN(de, pth)"},
             {"`define PRE de\n`define G(s) c.`PRE``s\n", "`G(pth)"},
             {"`define get_x c.depth\n`define G(k) `get_``k\n", "`G(x)"},
             {"`define G(a = $clog2(1), s = x) c.dep``s\n", "`G(, th)"},
             {"`define G(s = th) c.dep``s\n", "`G()"},
             {"`define G(c, /*suffix*/ s = pth) c.de``s\n", "`G(c)"},
             {join, "c.`JOIN /*x*/ (de, pth)"},
             {join, "c.`JOIN // x\n  (de, pth)"},
             {"`define ID(x) x\n", "c.`ID(de``pth)"},
             {"`define get_x(a) c.a``pth\n`define G(k, a) `get_``k(a)\n", "`G(x, de)"},
             {"`define DEP depth\n`define AP(M) `M\n", "c.`AP(D``EP)"},
             {"`define SUF pth\n`define G(x) c.de``x\n", "`G(`SUF)"},
             {"`define SUF pth\n`define G(x) c.de``x\n`define H(x) `G(x)\n", "`H(`SUF)"},
             {"`define SUF pth\n`define G c.de```SUF\n", "`G"},
             {"`define G(c, f = depth) c.f\n", "`G(c)"},
             {"`define J(a) a\n`define G(s) c.`J(s)pth\n", "`G(de)"}}) {
        CAPTURE(macros);
        // In a file that is indexed, or in one more that is not.
        CHECK(rename(macros + cls, {{"x.svh", use(access)}}) != "renamed");
        CHECK(rename(cls, {{"m.svh", macros}, {"x.svh", use(access)}}) != "renamed");
        CHECK(rename(cls, {{"x.svh", macros + use(access)}}) != "renamed");
    }
    CHECK(rename(join + cls, {{"x.svh", use("c.`JOIN(wid, th)")}}) == "renamed");
    // An indexed file calls an indexed macro that calls one which is not.
    for (const auto& [macro, rest, access] : std::vector<std::array<std::string, 3>>{
             {"`define A `GG\n", "`define GG c.depth\n", "`A"},
             {"`define A(x) `GG(x)\n", "`define GG(x) c.de``x\n", "`A(pth)"},
             {"\n", "`define ID(x) x\n", "c.`ID(de``pth)"},
             {"\n", "`define SUF pth\n`define G(x) c.de``x\n", "`G(`SUF)"},
             {"\n", "`define FLD depth\n`define G(x) c.x\n", "`G(`FLD)"},
             {"\n", "`define GG(k) `get_``k\n`define get_x c.depth\n", "`GG(x)"}}) {
        CAPTURE(access);
        CHECK(rename(cls, {{"m.sv", macro}, {"g.svh", rest},
                           {"q.sv", "module q;\n" + use(access) + "endmodule\n"}}) != "renamed");
    }
}

TEST_CASE("a macro writes the name in a file that the index does not hold",
          "[rename-complete][not-indexed]") {
    const std::string cls = "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n";
    const std::string get = "`define GET(c) c.depth\n`define GET2(c) `GET(c)\n";
    const std::string tb = "module tb;\n  p::cfg_c c = new;\n  initial $display(`GET2(c));\nendmodule\n";
    const auto refused = [](const std::string& name,
                            const std::vector<std::pair<std::string, std::string>>& files,
                            const std::string& where) {
        const auto why = refusal_with_the_rest(Project(name, files));
        CAPTURE(where, why.value_or("renamed"));
        REQUIRE(why);
        CHECK_THAT(*why, Catch::Matchers::ContainsSubstring(where));
    };
    refused("depth", {{"pkg.sv", cls}, {"tb/defs.svh", get}, {"tb/tb.svh", tb}}, "tb.svh:3");
    refused("depth", {{"pkg.sv", cls},
                      {"tb/tb.svh", "`define G(x) c.de``x\nmodule tb;\n  p::cfg_c c = new;\n"
                                    "  initial $display(`G(pth));\nendmodule\n"}}, "tb.svh:4");
    refused("depth", {{"defs.sv", get}, {"pkg.sv", cls}, {"tb/tb.svh", tb}}, "tb.svh:3");
    refused("depth", {{"pkg.sv", cls}, {"tb.sv", tb}, {"tb/defs.svh", get}}, "tb.sv:3");
    refused("fifo", {{"fifo.sv", "module <fifo>;\nendmodule\n"},
                     {"tb/b.svh", "`define TOP fifo\n"},
                     {"tb/c.svh", "module tb;\n  `TOP u();\nendmodule\n"}},
            "c.svh:2");
}

TEST_CASE("a testbench that is not in the filelist lets a rename of what it does not use be",
          "[rename-complete][not-indexed]") {
    const auto rename = [](const std::string& tb) {
        return refusal_with_the_rest(
                   Project("clk", {{"fifo.sv", "module fifo(input logic <clk>);\n  wire c = <clk>;\nendmodule\n"},
                                   {"tb/my_if.svh", "interface my_if;\n  logic clk;\nendinterface\n"},
                                   {"tb/base.svh", "class base;\n  virtual my_if vif;\nendclass\n"},
                                   {"tb/t.svh", tb}}))
            .value_or("");
    };
    CHECK(rename("class t extends base;\n  task run();\n    @(posedge vif.clk);\n  endtask\nendclass\n") == "");
    CHECK(rename("class t extends uvm_driver #(x);\n  task run();\n    @(posedge vif.clk);\n"
                 "  endtask\nendclass\n") == "");
}

TEST_CASE("a file the index does not hold and that means something else lets a rename be",
          "[rename-complete][not-indexed]") {
    for (const std::string text :
         {"function void f(vendor_c x);\n  x.depth = 1;\nendfunction\n",
          "function int f();\n  int depth;\n  depth = 3;\n  return depth;\nendfunction\n",
          "// depth\n", "module other(input logic depth);\nendmodule\n",
          "class other_c;\n  int depth;\n  function int f(); return depth; endfunction\nendclass\n"
          "function int g(other_c o);\n  return o.depth;\nendfunction\n"}) {
        CAPTURE(text);
        CHECK(refusal_with_the_rest(depth_and("tb/other.svh", text)).value_or("") == "");
    }
}

TEST_CASE("a name only its file can use is renamed whatever the index misses",
          "[rename-complete][not-indexed]") {
    const Project project("i", {{"top.sv", "module top;\n"
                                           "  initial begin\n"
                                           "    int <i>;\n"
                                           "    <i> = 1;\n"
                                           "  end\n"
                                           "endmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "top.sv", false);
    Analyzer::NotIndexed unknown{{}, {{"", "/big is not indexed"}}};
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK_NOTHROW(provide_rename(analyzer, rename_params(project.uri("top.sv"), at), false, &unknown));
}

TEST_CASE("a rename of what others can use is refused while files are not listed",
          "[rename-complete][not-indexed]") {
    const auto project = depth_and("tb/none.svh", "\n");
    Analyzer analyzer;
    project.load(analyzer, "pkg.sv", false);
    Analyzer::NotIndexed unknown{{}, {{"", "/big is not indexed"}}};
    const auto at = Project::position(project.file("pkg.sv").text, project.file("pkg.sv").marks[0]);
    CHECK_THROWS_WITH(
        provide_rename(analyzer, rename_params(project.uri("pkg.sv"), at), false, &unknown),
        Catch::Matchers::ContainsSubstring("/big is not indexed"));
}

TEST_CASE("a rename through indexed files is not refused for being told of all files",
          "[rename-complete][not-indexed]") {
    // The server tells of every file in the folder, the indexed ones as well.
    const auto rename = [](const std::string& name, const std::string& first,
                           const std::string& second) {
        const Project project(name, {{"a.sv", first}, {"sub/b.sv", second}, {"sub/used.svh", "// used\n"}});
        CHECK(refusal_with_the_rest(project).value_or("") == "");
    };
    rename("depth", "package p;\n  class cfg_c;\n    int <depth>;\n  endclass\nendpackage\n",
           "`include \"used.svh\"\nmodule b;\n  p::cfg_c c;\n  initial c.depth = 1;\nendmodule\n");
    rename("clk", "module fifo(input logic <clk>);\nendmodule\n",
           "`include \"used.svh\"\nmodule b;\n  logic c;\n  fifo u(.clk(c));\nendmodule\n");
}

TEST_CASE("a port and a macro used in a file the index does not hold stop a rename",
          "[rename-complete][not-indexed]") {
    const auto port = [](const std::string& unlisted) {
        return refusal_with_the_rest(Project("clk", {{"fifo.sv", "module fifo(input logic <clk>);\nendmodule\n"},
                                                     {"tb/tb.svh", unlisted}}));
    };
    CHECK(port("module tb;\n  logic c;\n  fifo u(.clk(c));\nendmodule\n"));
    CHECK(port("module tb;\n  logic clk;\n  fifo u(.clk);\nendmodule\n"));
    CHECK(port("module other(input logic clk);\nendmodule\n"
               "module tb;\n  logic c;\n  other u(.clk(c));\nendmodule\n")
              .value_or("") == "");

    const auto macro = [](const std::string& unlisted) {
        return refusal_with_the_rest(
            Project("WIDTH", {{"a.sv", "`define <WIDTH> 4\nmodule a;\n  int w = `<WIDTH>;\nendmodule\n"},
                              {"tb/tb.svh", unlisted}}));
    };
    CHECK(macro("module tb;\n  int w = `WIDTH;\nendmodule\n"));
    CHECK(macro("`ifdef NEVER\n  int w = `WIDTH;\n`endif\n"));
    CHECK(macro("`ifndef WIDTH\n`endif\n"));
    CHECK(macro("`define WIDTH 8\n`undef WIDTH\nint w = `WIDTH;\n"));
    CHECK(macro("`define WIDTH 8\n`undef WIDTH\n`define WIDTH 9\n"));
    CHECK(macro("`define WIDTH 8\n`ifdef NEVER\n`undef WIDTH\n`endif\n"));
    CHECK(macro("`ifdef FOO\n`define WIDTH 4\n`endif\nint w = `WIDTH;\n`undef WIDTH\n"));
    CHECK(macro("`ifdef FOO\n`define WIDTH 4\n`else\nint w = `WIDTH;\n`endif\n`undef WIDTH\n"));
    CHECK(macro("`define WIDTH 8\n")); // it can be what another branch includes
    CHECK(macro("`define WIDTH 8\nint w = `WIDTH;\n`undef WIDTH\n").value_or("") == "");
    CHECK(macro("// `WIDTH\nmodule tb;\n  int WIDTH;\nendmodule\n").value_or("") == "");
}

TEST_CASE("a file the parser gives up on stops a rename of what it can use", "[rename-complete]") {
    using Catch::Matchers::ContainsSubstring;
    const std::string nested = std::string(20000, '(') + "1" + std::string(20000, ')');
    const std::string pkg = "package p;\n  class cfg_c;\n    int <depth>;\n    int other;\n"
                            "  endclass\nendpackage\n";
    const std::string macros = "`define DEEP(n) int n = " + nested + ";\n"
                               "`define GET(c) c.depth\n`define TWICE(c) (`GET(c) * 2)\n";
    const auto in_deep = [&](const std::string& body) {
        return Project("depth", {{"defs.sv", macros},
                                 {"pkg.sv", pkg},
                                 {"deep.sv", "module t;\n  p::cfg_c c = new;\n  " + body +
                                                 "\nendmodule\n"}});
    };
    const auto rename = [](const Project& project, const std::string& name) {
        Analyzer analyzer;
        project.load(analyzer, "pkg.sv", false);
        const auto& text = project.file("pkg.sv").text;
        return provide_rename(analyzer, rename_params(project.uri("pkg.sv"),
                                                      Project::position(text, text.find(name))));
    };
    // Read with its macros, `GET is seen to write the name.
    CHECK_THROWS_WITH(rename(in_deep("initial $display(`TWICE(c));"), "depth"),
                      ContainsSubstring("writes `depth` itself"));
    const auto unread = in_deep("`DEEP(a)\n  initial $display(`TWICE(c));");
    CHECK_THROWS_WITH(rename(unread, "depth"), ContainsSubstring("deep.sv"));
    CHECK_NOTHROW(rename(unread, "other"));
    CHECK_NOTHROW(rename(in_deep("`DEEP(a)\n  int other;\n  initial other = 1;"), "other"));

    // Without any macro.
    CHECK_THROWS_WITH(rename(in_deep("int a = " + nested + ";\n  initial c.depth = 1;"), "depth"),
                      ContainsSubstring("deep.sv"));
}

TEST_CASE("a macro whose parameter list goes on after a line continuation is read",
          "[rename-complete][macro-rename]") {
    // What `DECL declares gives `c` its type.
    const auto check = [](const std::string& list, const std::string& use) {
        CAPTURE(list, use);
        const Project project("fld", {{"a.sv", "`define DECL(" + list + ") T n;\n"
                                               "class C; int <fld>; endclass\n"
                                               "class D; int fld; endclass\n"
                                               "module m;\n  " + use + "\n  `DECL(D, d)\n"
                                               "  initial begin c.<fld> = 1; d.fld = 2; end\n"
                                               "endmodule\n"}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        const auto edit = provide_rename(analyzer, rename_params(project.uri("a.sv"), at));
        REQUIRE(edit.changes);
        CHECK(edit.changes->at(project.uri("a.sv")).size() == 2);
    };
    for (const std::string list :
         {"T, n", "T, \\\n  n", " \\\n  T \\\n  , \\\n  n \\\n ", "T, \\\r\n  n", "T, n = \\\n  c",
          "T, n = c \\\n "})
        check(list, "`DECL(C, c)");
    check("T, n", "`DECL \\\n  (C, \\\n  c)");
}

TEST_CASE("a macro that writes the name where the parse did not look stops the rename",
          "[rename-complete][macro-rename]") {
    const std::string classes = "class C; int <fld>; endclass\nclass D; int fld; endclass\n";
    struct Case {
        std::string defines, body;
        bool refused{true};
        std::string by{"SETF"};
    };
    const std::string set = "`define SETF(o) o.fld = 1;\n";
    const auto off = [](const std::string& text) { return "`ifdef OFF\n" + text + "\n`endif\n"; };
    for (const auto& each : std::vector<Case>{
             {set, off("  initial begin `SETF(c) end")},
             {set, "`ifndef OFF\n`else\n  initial begin `SETF(c) end\n`endif\n"},
             {set, off("  initial begin `SETF(d) end"), false}, // the other class
             {set + "`define TWO(o) `SETF(o) `SETF(o)\n", off("  initial begin `TWO(c) end")},
             {set + "`define ID(x) x\n", off("  initial begin `ID(`SETF(c)) end"), true, ""},
             // Only the branch that is not read writes it.
             {"`ifdef OFF\n`define V c.fld\n`else\n`define V 0\n`endif\n", "  int a = `V;\n", true, "V"},
             // What the call leaves out, and what it gives.
             {"`define V(o, x = c.fld) o = x;\n", off("  int a; initial begin `V(a) end"), true, "V"},
             {"`define V(o, x = c.fld) o = x;\n", off("  int a; initial begin `V(a, 1) end"), false},
             // What it writes is declared there.
             {"`define V int fld;\n`define W `V\n",
              "  function void f(); `V endfunction\n  function void g(); `W endfunction\n" + off("int a;"),
              false},
             {"`define V int fld;\n`define ID(x) x\n", off("int a;") + "  function void f(); `ID(`V) endfunction\n",
              false},
             // Given to a macro that drops it, or that is none of the parentheses.
             {set + "`define NOP(x)\n", "  initial begin `NOP(`SETF(d)) end\n", false},
             {set + "`define NOP(x)\n", "  initial begin `NOP(`SETF(c)) end\n"},
             {"`define V(o) o.fld\n`define F $display\n", "  initial `F (`V(d));\n" + off("  initial `F (`V(d));"),
              false},
             // Not written.
             {"// `define V c.fld\n`define V 0\n", "  int a = `V;\n", false},
             {"`define V(o) $display(`\"fld: o`\");\n", off("  initial `V(a)"), false},
             {"`define V(fld) fld = 1;\n", off("  int a; initial begin `V(a) end"), false},
             {"`define V(o) o = 1; /* fld */\n", off("  int a; initial begin `V(a) end"), false},
             {set, "", false},
         }) {
        CAPTURE(each.defines, each.body);
        const Project project("fld", {{"m.svh", each.defines},
                                      {"a.sv", "`include \"m.svh\"\n" + classes},
                                      {"b.sv", "`include \"m.svh\"\nmodule m;\n  C c;\n  D d;\n" +
                                                   each.body + "endmodule\n"}});
        for (const bool open : {false, true}) {
            Analyzer analyzer;
            project.load(analyzer, "a.sv", open);
            const auto& file = project.file("a.sv");
            const auto at = Project::position(file.text, file.marks.front());
            std::string refusal;
            const auto found = analyzer.rename_locations(project.uri("a.sv"), at.line, at.character,
                                                         "other", refusal);
            CAPTURE(open, refusal);
            CHECK(refusal.empty() != each.refused);
            if (each.refused) {
                CHECK(refusal.find("the macro `" + each.by) != std::string::npos);
                CHECK(refusal.find("b.sv:") != std::string::npos);
            } else {
                CHECK(found.size() == 1);
            }
        }
    }
}

TEST_CASE("how a macro writes the name tells whose it can be", "[rename-complete][macro-rename]") {
    // `clk` of p.sv; the macro is called in t.sv.
    const auto branches = [](const std::string& on, const std::string& off) {
        return "`ifdef SIM\n" + on + "\n`else\n" + off + "\n`endif\n";
    };
    struct Case {
        std::string defines, call;
        bool refused, refused_there; ///< from p.sv, and of the `clk` of t.sv
    };
    for (const auto& each : std::vector<Case>{
             {branches("`define A(x) assert property (@(posedge clk) x);", "`define A(x)"), "`A(a)", false, true},
             {branches("`define A(x) assert property (@(posedge u.clk) x);", "`define A(x)"), "`A(a)", true, true},
             {branches("`define A(x) assert property (@(posedge clk) x);", "`define A(x)"),
              "`A(a)\n  bind p q v();", true, true},
             // Only without the argument.
             {branches("`define A(x, c = clk) assert property (@(posedge c) x);", "`define A(x, c = clk)"),
              "`A(a)", false, true},
             {branches("`define A(x, c = clk) assert property (@(posedge c) x);", "`define A(x, c = clk)"),
              "`A(a, )", false, true},
             {branches("`define A(x, c = clk) assert property (@(posedge c) x);", "`define A(x, c = clk)"),
              "`A(a, b)", false, false},
             {"`define B(x, c = clk) assert property (@(posedge c) x);\n" +
                  branches("`define A(x) `B(x)", "`define A(x)"), "`A(a)", false, true},
             {"`define B(x, c = clk) assert property (@(posedge c) x);\n" +
                  branches("`define A(x) `B(x, b)", "`define A(x)"), "`A(a)", false, false},
             // What stands before the call.
             {branches("`define A clk", "`define A b"), "assign b = u.`A;", true, true},
             {branches("`define N clk\n`define A u.`N", "`define A b"), "assign b = `A;", true, true},
             // In an argument, as the macro it is given to uses that.
             {"`define H(s) u.s\n" + branches("`define A `H(clk)", "`define A b"), "assign b = `A;", true, true},
             {"`define H(s) u.s\n" + branches("`define A(s = clk) `H(s)", "`define A(s = clk) b"),
              "assign b = `A();", true, true},
             {"`define H(s) !s\n" + branches("`define A `H(clk)", "`define A b"), "assign b = `A;", false, true},
             {"`define H(i) u.\n" + branches("`define A `H(0) clk", "`define A b"), "assign b = `A;", true, true},
             {branches("`define A(m) bind m q v(.c(clk));", "`define A(m)"), "`A(p)", true, true},
         }) {
        CAPTURE(each.defines, each.call);
        const Project project("clk", {{"m.svh", each.defines},
                                      {"p.sv", "module p(input logic <clk>);\nendmodule\n"},
                                      {"t.sv", "`include \"m.svh\"\nmodule t(input logic <clk>, a, b);\n"
                                               "  p u(b);\n  " + each.call + "\nendmodule\n"}});
        for (const std::string from : {"p.sv", "t.sv"}) {
            Analyzer analyzer;
            project.load(analyzer, from, false);
            const auto& file = project.file(from);
            const auto at = Project::position(file.text, file.marks.front());
            std::string refusal;
            const auto found = analyzer.rename_locations(project.uri(from), at.line, at.character,
                                                         "other", refusal);
            CAPTURE(from, refusal);
            CHECK(refusal.empty() != (from == "p.sv" ? each.refused : each.refused_there));
        }
    }
}

TEST_CASE("a bare name in a macro is no member, and is one of the module around it",
          "[rename-complete][macro-rename]") {
    const std::string header = "`ifdef SIM\n`define A(x) assert property (@(posedge clk) x);\n"
                               "`define K '{clk: 1}\n`define T a ? clk : 0\n`else\n`define A(x)\n`define K 0\n`define T 0\n`endif\n";
    struct Case {
        std::string declares, uses;
        bool refused;
    };
    const std::string around = "module t(input logic clk, a);\n  `A(a)\nendmodule\n";
    for (const auto& each : std::vector<Case>{
             {"package p; typedef struct packed {logic <clk>;} s_t; endpackage\n", around, false},
             // Neither a comment nor another `:` makes it one.
             {"module p(input logic <clk>); endmodule\n",
              "// a function of the 2-bit register. bind, with, class\n" + around, false},
             {"module p(input logic <clk>); endmodule\n",
              "module t(input logic clk, a); assign b = `T; endmodule\n", false},
             {"class c; bit <clk>; endclass\n",
              "package q; string s = \"with a class\"; function automatic e::t f(); endfunction endpackage\n" + around, false},
             {"package p; typedef struct packed {logic <clk>;} s_t; endpackage\n",
              "module t; p::s_t s = `K; endmodule\n", true},
             {"class c; bit <clk>; endclass\n", around, false},
             {"class c; bit <clk>; endclass\n",
              "class d extends c; task f(bit a); `A(a) endtask endclass\n", true},
             {"class c; bit <clk>; extern task f(); endclass\n", "task c::f(); `A(1) endtask\n", true},
             // A fragment of the module, wherever it is `include`d.
             {"module p(input logic <clk>);\n  if (1) begin : g\n`include \"f.svh\"\n  end\nendmodule\n", "", true},
             {"module p(input logic <clk>);\n`ifdef OFF\n`include \"f.svh\"\n`endif\nendmodule\n", "", true},
         }) {
        CAPTURE(each.declares, each.uses);
        const Project project("clk", {{"m.svh", header},
                                      {"f.svh", each.uses.empty() ? "`A(1)\n" : ""},
                                      {"p.sv", "`include \"m.svh\"\n" + each.declares},
                                      {"t.sv", "`include \"m.svh\"\n" + each.uses},
                                      {"x.sv", "`include \"m.svh\"\nmodule x;\n`include \"" +
                                                  std::string(each.uses.empty() ? "f.svh" : "m.svh") +
                                                  "\"\nendmodule\n"}});
        Analyzer analyzer;
        project.load(analyzer, "p.sv", false);
        const auto& file = project.file("p.sv");
        const auto at = Project::position(file.text, file.marks.front());
        std::string refusal;
        analyzer.rename_locations(project.uri("p.sv"), at.line, at.character, "other", refusal);
        CAPTURE(refusal);
        CHECK(refusal.empty() != each.refused);
    }
}

TEST_CASE("a file that a switched-off branch includes is of the module there as well",
          "[rename-complete][off-include]") {
    const std::string off = "`ifdef FORMAL\n`include \"f.svh\"\n`endif\n";
    const std::string with_other = "module q(input logic clk);\n`include \"f.svh\"\nendmodule\n";
    struct Case {
        std::vector<std::pair<std::string, std::string>> files; ///< the first is asked from
        std::string places;
    };
    for (const auto& each : std::vector<Case>{
             // The fragment has one text: both modules change with it.
             {{{"p.sv", "module p(input logic <clk>);\n" + off + "endmodule\n"},
               {"q.sv", with_other},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 "},
             {{{"q.sv", "module q(input logic <clk>);\n`include \"f.svh\"\nendmodule\n"},
               {"p.sv", "module p(input logic clk);\n" + off + "endmodule\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 "},
             // Through another file, and by one file in two places.
             {{{"p.sv", "module p(input logic <clk>);\n`ifdef FORMAL\n`include \"g.svh\"\n`endif\nendmodule\n"},
               {"q.sv", with_other},
               {"g.svh", "`include \"f.svh\"\n"},
               {"r.sv", "module r(input logic clk);\n`include \"g.svh\"\nendmodule\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 r.sv:1 "},
             {{{"p.sv", "module p(input logic <clk>);\n" + off + "endmodule\n" + with_other},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "refused"}, // which of the two is not told apart
             // A type, and the first name of `u.x`.
             {{{"p.sv", "module p;\ntypedef int <clk>;\n" + off + "endmodule\n"},
               {"q.sv", "module q;\ntypedef int clk;\n`include \"f.svh\"\nendmodule\n"},
               {"f.svh", "clk x;\n"}},
              "f.svh:1 p.sv:2 q.sv:2 "},
             // What it declares, for the text behind it.
             {{{"p.sv", "module p;\n`ifdef A\n`include \"a.svh\"\n`else\n`include \"f.svh\"\n"
                        "`endif\nassign <clk> = 1;\nendmodule\n"},
               {"q.sv", "module q;\n`include \"a.svh\"\nendmodule\n"},
               {"a.svh", "logic clk;\n"},
               {"f.svh", "logic clk;\n"}},
              "a.svh:1 f.svh:1 p.sv:7 "},
             // Only in a switched-off part of the fragment as well.
             {{{"p.sv", "module p(input logic <clk>);\n" + off + "endmodule\n"},
               {"q.sv", with_other},
               {"f.svh", "`ifdef FORMAL\nassert property (@(posedge clk) 1);\n`endif\n"}},
              "refused"}, // read in neither place at first: which is not told apart
             // Through a file nobody else `include`s, which switches it off too.
             {{{"p.sv", "module p(input logic <clk>);\n`ifdef A\n`include \"g.svh\"\n`endif\nendmodule\n"},
               {"q.sv", with_other},
               {"g.svh", "`ifdef B\n`include \"f.svh\"\n`endif\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 "},
             // Another file of that name is read.
             {{{"p.sv", "module p(input logic <clk>);\n`include \"sub/f.svh\"\n" + off + "endmodule\n"},
               {"q.sv", with_other},
               {"sub/f.svh", "wire z;\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 "},
             // The first reading that has it has not all of them.
             {{{"q.sv", "module q(input logic <clk>);\n`include \"f.svh\"\nendmodule\n"},
               {"p.sv", "module p(input logic clk);\n`ifdef C\nwire z;\n`elsif D\n`include \"f.svh\"\n"
                        "`endif\nendmodule\nmodule r(input logic clk);\n" + off + "endmodule\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 p.sv:8 q.sv:1 "},
             // One that its guard keeps out where it stands, and is read.
             {{{"p.sv", "`include \"d.svh\"\n`include \"e.svh\"\nmodule p(input logic <clk>);\n`ifdef A\n"
                        "`include \"d.svh\"\n`endif\nendmodule\n"},
               {"d.svh", "`ifndef D\n`define D\nfunction void f(int clk); endfunction\n`endif\n"},
               {"e.svh", "`include \"d.svh\"\n`ifdef B\nint z;\n`endif\n"}},
              "p.sv:3 "},
             // One that a macro names is read, and not this.
             {{{"p.sv", "`define H \"f.svh\"\nmodule o(input logic clk);\n`include `H\nendmodule\n"
                        "module p(input logic <clk>);\n" + off + "endmodule\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "refused"},
             // The guard keeps it out of the second, unless the first is switched off.
             {{{"p.sv", "module o(input logic clk);\n`ifndef FORMAL\n`include \"f.svh\"\n`endif\n"
                        "endmodule\nmodule p(input logic <clk>);\n" + off + "endmodule\n"},
               {"f.svh", "`ifndef G\n`define G\nassert property (@(posedge clk) 1);\n`endif\n"}},
              "refused"},
             // What is before it is no unit of its own.
             {{{"p.sv", "module p(input logic <clk>);\n`ifdef FORMAL\n`include \"g.svh\"\n`endif\nendmodule\n"},
               {"q.sv", "module q(input logic clk);\n`include \"f.svh\"\nendmodule\n"},
               {"g.svh", "interface class ic; endclass\n`define TB module tb;\n`include \"f.svh\"\n"},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "f.svh:1 p.sv:1 q.sv:1 "},
             // Twice, and the guard of it: each branch is read.
             {{{"p.sv", "`ifdef A\n`include \"h.svh\"\n`endif\n`ifdef B\n`include \"h.svh\"\n`endif\n"
                        "module p(input logic <clk>);\nendmodule\n"},
               {"h.svh", "`ifndef H\n`define H\nclass hc; int clk; endclass\n`endif\n"}},
              "p.sv:7 "},
             // None that is read: in a comment, in a macro nobody calls, of no file.
             {{{"p.sv", "module p(input logic <clk>);\n// `include \"f.svh\"\n/* `include \"f.svh\" */\n"
                        "`define INC `include \"f.svh\"\n`ifdef SIM\ninitial $display(clk);\n"
                        "`include \"none/f.svh\"\n`endif\nendmodule\n"},
               {"q.sv", with_other},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "p.sv:1 p.sv:6 "},
             // Another `clk`: of the unit's package, of a struct, of a function, of
             // another module of the file.
             {{{"p.sv", "module p(input logic <clk>);\nendmodule\n" + off},
               {"k.sv", "package k; parameter int clk = 1; endpackage\n"},
               {"q.sv", "`include \"f.svh\"\n"},
               {"f.svh", "module f import k::*; (output int o);\nassign o = clk;\nendmodule\n"}},
              "p.sv:1 "},
             {{{"p.sv", "module p;\nstruct {logic <clk>;} s;\nassign s.clk = 1;\n" + off + "endmodule\n"},
               {"q.sv", with_other},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "p.sv:2 p.sv:3 "},
             {{{"p.sv", "module p(input logic <clk>); endmodule\nmodule p2(input logic clk);\n" + off +
                            "endmodule\n"},
               {"q.sv", with_other},
               {"f.svh", "assert property (@(posedge clk) 1);\n"}},
              "p.sv:1 "},
         }) {
        CAPTURE(each.files.front().second);
        CHECK(renamed_from_first("clk", each.files) == each.places);
    }
}

TEST_CASE("a name in a branch that is off is found in whatever file is open",
          "[rename-complete][off-open]") {
    const std::string decl = "package k; class c; int <name>; endclass endpackage\n",
                      use = "module u; import k::*; c i; initial i.name = 1; endmodule\n",
                      off = "`ifdef BAR\n" + use + "`endif\n",
                      lib = "`ifdef FOO\n`include \"lib.svh\"\n`endif\n";
    struct Case {
        std::string open, places;
        std::vector<std::pair<std::string, std::string>> files;
    };
    const Case cases[] = {
        // Of the project, and all of it is off.
        {"u.sv", "k.sv:1 u.sv:2 ", {{"k.sv", decl}, {"u.sv", off}}},
        // A part of what no index holds: only the parse of the open file has read it.
        {"lib.svh", "k.sv:1 u.svh:2 ",
         {{"k.sv", decl + lib}, {"lib.svh", "module v; endmodule\n`include \"u.svh\"\n"},
          {"u.svh", off}}},
        {"lib.svh", "k.sv:1 u.svh:3 ",
         {{"k.sv", "package k; class c; int <name>; endclass\n" + lib + "endpackage\n"},
          {"lib.svh", "class e extends c;\n`include \"u.svh\"\nendclass\n"},
          {"u.svh", "function void f();\n`ifdef BAR\nname = 1;\n`endif\nendfunction\n"}}},
    };
    for (const auto& each : cases) {
        CAPTURE(each.files.back().second);
        CHECK(renamed_from_first("name", each.files) == each.places);
        CHECK(renamed_from_first("name", each.files, each.open) == each.places);
    }
}

TEST_CASE("a `.*` in a branch that is off connects by name like any other",
          "[rename-complete][off-include]") {
    using Files = std::vector<std::pair<std::string, std::string>>;
    const auto off = [](const std::string& text) { return "`ifdef OFF\n" + text + "\n`endif\n"; };
    const auto top = [](const std::string& body, const std::string& clk = "clk") {
        return "module top(input logic " + clk + ", d);\n" + body + "endmodule\n";
    };
    const std::pair<std::string, std::string> port{"sub.sv", "module sub(input logic <clk>); endmodule\n"},
        sub{"sub.sv", "module sub(input logic clk); endmodule\n"},
        inst{"inst.svh", "sub u(.*);\n"};
    struct Case {
        std::string places;
        Files files;
    };
    const Case cases[] = {
        // From the port, and from the signal.
        {"refused", {port, {"top.sv", top(off("sub u(.*);"))}}},
        {"refused", {{"top.sv", top(off("sub u(.*);"), "<clk>")}, sub}},
        {"refused", {{"top.sv", "module sub(input logic <clk>); endmodule\n" + top(off("sub u(.*);"))}}},
        {"refused", {port, {"top.sv", top("`ifndef OFF\nother u();\n`else\nsub u(.d(d), /**/ .*);\n`endif\n")}}},
        // The file does not write the name.
        {"refused",
         {port, {"top.sv", "module top;\n`include \"sig.svh\"\n" + off("sub u(.*);") + "endmodule\n"},
          {"sig.svh", "logic clk;\n"}}},
        // In a file that is `include`d there.
        {"refused", {port, {"top.sv", top(off("`include \"inst.svh\""))}, inst}},
        {"refused", {{"top.sv", top(off("`include \"inst.svh\""), "<clk>")}, sub, inst}},
        {"refused",
         {port, {"top.sv", top(off("`include \"inst.svh\""))},
          {"other.sv", "module sub2(input logic e); endmodule\n"
                       "module m;\n logic e;\n `include \"inst.svh\"\nendmodule\n"},
          inst}},
        // Given to a macro that nobody defines, and written by one.
        {"refused", {port, {"top.sv", top("`UNKNOWN(sub u(.*);)\n")}}},
        {"refused", {port, {"top.sv", "`define SUB sub u(.*);\n" + top(off("`SUB"))}}},
        {"refused",
         {{"top.sv", "`include \"m.svh\"\n" + top(off("`INST(sub)"), "<clk>")}, sub,
          {"m.svh", "`define ALL(m) m u(.*);\n`define INST(m) `ALL(m)\n"}}},
        {"refused", {port, {"top.sv", "`ifdef OFF\n`define SUB sub u(.*);\n`else\n`define SUB\n`endif\n" + top("`SUB\n")}}},
        // Connected by name as well: the text says all that changes.
        {"sub.sv:1 top.sv:3 ", {port, {"top.sv", top(off("sub u(.clk(d), .*);"))}}},
        // A module without that port, a `.*` that connects nothing, one in a comment.
        {"sub.sv:1 ",
         {port, {"top.sv", "module other(input logic d); endmodule\n" + top(off("other u(.*);"))}}},
        {"sub.sv:1 ",
         {port, {"top.sv", "module e(.*);\nendmodule\n"
                           "module t(input logic d);\n"
                           " typedef union tagged { int A; void B; } u_t;\n u_t v;\n"
                           " initial case (v) matches\n  tagged A .*: ;\n  default: ;\n endcase\n"
                           " // sub u(.*);\nendmodule\n"}}},
        // A macro that is expanded writes it: it is known what that connects.
        {"sub.sv:1 ",
         {port, {"top.sv", "`define INST(m) m u(.*);\nmodule other(input logic d); endmodule\n" + top("`INST(other)\n")}}},
        {"refused", {port, {"top.sv", "`define INST(m) m u(.*);\n" + top("`INST(sub)\n")}}},
        {"top.sv:3 top.sv:5 ",
         {{"top.sv", "`define INST(m) m u(.*);\nmodule other(input logic d); endmodule\n" + top("`INST(other)\nassign d = clk;\n", "<clk>")}}},
        {"sub.sv:1 ",
         {port, {"top.sv", "`define PAT(T) tagged T .*\nmodule t(input logic d);\n"
                           " typedef union tagged { int A; void B; } u_t;\n u_t v;\n"
                           " initial case (v) matches\n  `PAT(A): ;\n  default: ;\n endcase\nendmodule\n"}}},
        // The port is in a branch that is off, whether the `.*` is or not, or in the text of a macro, as well.
        {"refused", {{"top.sv", top("late u(.*);\n", "<clk>")},
                     {"late.sv", "module late(input logic d\n" + off(", input logic clk") + "); endmodule\n"}}},
        {"refused", {{"top.sv", top(off("late u(.*);"), "<clk>")},
                     {"late.sv", off("module late(input logic clk); endmodule")}}},
        {"refused", {{"top.sv", top(off("late u(.*);"), "<clk>")},
                     {"late.sv", "module late(\n" + off("`include \"ports.svh\"") + "); endmodule\n"},
                     {"on.sv", "module on(\n`include \"ports.svh\"\n); endmodule\n"},
                     {"ports.svh", "input logic clk\n"}}},
        {"refused", {{"top.sv", top(off("late u(.*);"), "<clk>")},
                     {"late.sv", "`define PORTS input logic clk\n" + off("module late(`PORTS); endmodule")}}},
        // Another signal of the name, nothing of which goes through a port.
        {"q.sv:1 ", {{"q.sv", "module q; logic <clk>; endmodule\n"}, sub, {"top.sv", top(off("sub u(.*);"))}}},
        {"q.sv:1 ", {{"q.sv", "module q; logic <clk>; endmodule\n"}, sub, {"top.sv", top("`UNKNOWN(sub u(.*);)\n")}}},
    };
    for (const auto& each : cases) {
        CAPTURE(each.files.front().second, each.files.back().second);
        CHECK(renamed_from_first("clk", each.files) == each.places);
    }
}

TEST_CASE("only a `.*` of a module that can have the name counts for its rename",
          "[rename-complete][off-include]") {
    std::vector<std::pair<std::string, std::string>> files{
        {"p.sv", "module p(input logic <rare>); endmodule\n"}};
    for (int i = 0; i < 300; ++i) {
        const auto n = std::to_string(i);
        files.push_back({"q" + n + ".sv", "module o" + n + "(input logic d); endmodule\nmodule q" + n +
                                              "(input logic d);\n`ifdef OFF\no" + n +
                                              " u(.*);\n`endif\nendmodule\n"});
    }
    CHECK(renamed_from_first("rare", files) == "p.sv:1 ");
    files.push_back({"r.sv", "module r(input logic rare);\n`ifdef OFF\np u(.*);\n`endif\nendmodule\n"});
    CHECK(renamed_from_first("rare", files) == "refused");
}

TEST_CASE("a module in a header sees the names around the `include` in a branch that is off",
          "[rename-complete][off-include]") {
    const auto off = [](const std::string& text) { return "`ifdef OFF\n" + text + "\n`endif\n"; };
    const auto module = [](const std::string& name, const std::string& clk, const std::string& body) {
        return "module " + name + "(input logic " + clk + ");\n" + body + "endmodule\n";
    };
    const std::string n = "`include \"n.svh\"\n",
                      chk = "module chk;\n assert property (@(posedge clk) 1);\nendmodule\n";
    using File = std::pair<std::string, std::string>;
    const auto p = [&](const std::string& clk, const std::string& body = "") {
        return File{"p.sv", module("p", clk, off(body.empty() ? n : body))};
    };
    const auto q = [&](const std::string& clk) { return File{"q.sv", module("q", clk, n)}; };
    struct Case {
        std::string places;
        std::vector<File> files;
    };
    const Case cases[] = {
        // Read where another module `include`s it, too: both change with it.
        {"n.svh:2 p.sv:1 q.sv:1 ", {p("<clk>"), q("clk"), {"n.svh", chk}}},
        {"n.svh:2 p.sv:1 q.sv:1 ", {q("<clk>"), p("clk"), {"n.svh", chk}}},
        // In the filelist, with another module that has the name, or nowhere else.
        {"n.sv:2 p.sv:1 ", {p("<clk>", "`include \"n.sv\""), {"n.sv", chk}}},
        {"n.svh:2 p.sv:1 ", {p("<clk>"), {"n.svh", chk}}},
        // Further in, or further out.
        {"n.svh:2 p.sv:1 q.sv:1 ",
         {p("<clk>"), q("clk"), {"n.svh", "interface i;\n module chk; assign a = clk; endmodule\nendinterface\n"}}},
        {"f.svh:1 p.sv:1 q.sv:1 ",
         {p("<clk>"), q("clk"), {"n.svh", "module chk;\n`include \"f.svh\"\nendmodule\n"},
          {"f.svh", "assert property (@(posedge clk) 1);\n"}}},
        {"f.svh:2 p.sv:1 q.sv:1 r.sv:1 ",
         {p("<clk>"), q("clk"), {"n.svh", "`ifdef MORE\n`include \"f.svh\"\n`endif\n"}, {"f.svh", chk},
          {"r.sv", module("r", "clk", "`include \"f.svh\"\n")}}},
        // Of a name of its own, and in a package, it is not.
        {"p.sv:1 ", {p("<clk>"), q("clk"), {"n.svh", module("chk", "clk", " assign a = clk;\n")}}},
        {"p.sv:4 ",
         {{"p.sv", off("`include \"n.svh\"") + module("p", "<clk>", "")},
          {"q.sv", n},
          {"n.svh", "package k;\n int clk; int b = clk;\nendpackage\n"}}},
        // At the top of a file it is in no module.
        {"p.sv:4 ",
         {{"p.sv", off("`include \"n.svh\"") + module("p", "<clk>", "")},
          {"q.sv", n},
          {"n.svh", module("chk", "clk", " assign a = clk;\n")}}},
    };
    for (const auto& each : cases) {
        CAPTURE(each.files.front().second, each.files.back().second);
        CHECK(renamed_from_first("clk", each.files) == each.places);
    }
}

TEST_CASE("a scope that one file opens goes on in the text of the next",
          "[rename-complete][split-scope]") {
    using Files = std::vector<std::pair<std::string, std::string>>;
    const std::string abc = "`include \"a.svh\"\n`include \"b.svh\"\n`include \"c.svh\"\n";
    const std::pair<std::string, std::string> a{"a.svh", "class o; int name;\n"},
        b{"b.svh", "function void f(); name = 1; endfunction\n"}, c{"c.svh", "endclass\n"},
        u{"p.sv", "package u;\n" + abc + "endpackage\n"},
        x{"x.sv", "module x; u::o i; initial i.name = 2; endmodule\n"},
        k{"k.sv", "class name; endclass\n"};
    struct Case {
        std::string places;
        Files files;
    };
    const Case cases[] = {
        // The class of the unit is not the member that b.svh writes.
        {"k.sv:1 ", {{"k.sv", "class <name>; endclass\n"}, u, a, b, c, x}},
        {"a.svh:1 b.svh:1 x.sv:1 ", {{"a.svh", "class o; int <name>;\n"}, u, b, c, x, k}},
        // Declared in the text that goes on, and named before, around and after it.
        {"a.svh:1 b.svh:1 p.sv:4 x.sv:1 ",
         {{"b.svh", "int <name>;\n"},
          {"p.sv", "package u;\n`include \"a.svh\"\n`include \"b.svh\"\n"
                   "function void h(); name = 3; endfunction\n`include \"c.svh\"\nendpackage\n"},
          {"a.svh", "class o; function void g(); name = 1; endfunction\n"},
          c, x, k}},
        // The file that has the `include`s opens it, and another ends it.
        {"b.svh:1 p.sv:2 x.sv:1 ",
         {{"p.sv", "package u;\nclass o; int <name>;\n`include \"b.svh\"\n`include \"c.svh\"\n"
                   "endpackage\n"},
          b, c, x, k}},
        // A local variable, which no other scope can name.
        {"a.svh:1 b.svh:1 ",
         {{"a.svh", "function void f(); int <name>;\n"},
          {"p.sv", "module m;\n" + abc + "endmodule\n"},
          {"b.svh", "name = 1;\n"}, {"c.svh", "endfunction\n"}, k}},
        // The text of a listed file goes on in it, and what that `include`s.
        {"a.svh:1 p.sv:2 ",
         {{"a.svh", "module m(input logic <name>);\n"},
          {"p.sv", "`include \"a.svh\"\nwire w = name;\nendmodule\n"}, k}},
        {"k.sv:1 ",
         {{"k.sv", "class <name>; endclass\n"},
          {"p.sv", "`include \"a.svh\"\n`include \"b.svh\"\nendmodule\n"},
          {"a.svh", "module m(input logic name);\n"}, {"b.svh", "wire v = name;\n"}}},
        // By way of other headers.
        {"a.svh:1 b.svh:1 ",
         {{"a.svh", "class o; int <name>;\n"},
          {"p.sv", "package u;\n`include \"a0.svh\"\n`include \"b0.svh\"\n`include \"c.svh\"\n"
                   "endpackage\n"},
          {"a0.svh", "`include \"a.svh\"\n"}, {"b0.svh", "`include \"b.svh\"\n"}, b, c, k}},
        // One scope in another, each opened in a header, and what comes after both.
        {"a.svh:1 c.svh:1 p.sv:4 ",
         {{"a.svh", "class o; int <name>;\n"},
          {"p.sv", "package u;\n`include \"a.svh\"\n`include \"b.svh\"\nname = 1;\n`include \"c.svh\"\n"
                   "int j = name;\nendpackage\n"},
          {"b.svh", "function void f();\n"},
          {"c.svh", "name = 2; endfunction endclass int name;\n"}, k}},
        {"c.svh:1 p.sv:6 ",
         {{"c.svh", "name = 2; endfunction endclass int <name>;\n"},
          {"p.sv", "package u;\n`include \"a.svh\"\n`include \"b.svh\"\nname = 1;\n`include \"c.svh\"\n"
                   "int j = name;\nendpackage\n"},
          {"a.svh", "class o; int name;\n"}, {"b.svh", "function void f();\n"}, k}},
        {"c.svh:1 x.sv:1 ",
         {{"c.svh", "endmodule module <name>; endmodule\n"}, {"p.sv", abc},
          {"a.svh", "module m;\n"}, {"b.svh", "int i;\n"},
          {"x.sv", "module x; name u(); endmodule\n"}}},
        // A test bench that is around the body of each test: a module of each, but what they
        // declare in it has one name, as they read one text.
        {"p.sv:2 p.sv:3 q.sv:2 q.sv:3 ",
         {{"p.sv", "`include \"a.svh\"\nlogic <name>;\nassign name = clk;\n`include \"c.svh\"\n"},
          {"q.sv", "`include \"a.svh\"\nlogic name;\nassign name = clk;\n`include \"c.svh\"\n"},
          {"a.svh", "module tb; logic clk;\n"}, {"c.svh", "endmodule\n"}, k}},
        {"c.svh:1 p.sv:2 q.sv:2 ",
         {{"p.sv", "`include \"a.svh\"\nlogic <name>;\n`include \"c.svh\"\n"},
          {"q.sv", "`include \"a.svh\"\nlogic name;\n`include \"c.svh\"\n"},
          {"a.svh", "module tb; logic clk;\n"}, {"c.svh", "initial name = 1; endmodule\n"}, k}},
        // But no test sees what only another one declares.
        {"k.sv:1 q.sv:2 ",
         {{"k.sv", "class <name>; endclass\n"},
          {"q.sv", "`include \"a.svh\"\nname i;\n`include \"c.svh\"\n"},
          {"p.sv", "`include \"a.svh\"\nlogic name;\n`include \"c.svh\"\n"},
          {"a.svh", "module tb; logic clk;\n"}, {"c.svh", "endmodule\n"}}},
        {"a.svh:1 p.sv:2 q.sv:2 ",
         {{"a.svh", "module tb; logic <name>;\n"},
          {"p.sv", "`include \"a.svh\"\nassign name = 1;\n`include \"c.svh\"\n"},
          {"q.sv", "`include \"a.svh\"\nassign name = 1;\n`include \"c.svh\"\n"},
          {"c.svh", "endmodule\n"}, k}},
        // Two of its name in the file that opens it: nobody knows which goes on.
        {"refused",
         {{"a.svh", "module tb; int i; endmodule\nmodule tb; logic <name>;\n"},
          {"p.sv", "`include \"a.svh\"\nassign name = 1;\n`include \"c.svh\"\n"},
          {"c.svh", "endmodule\n"}}},
        // Nor what another one imports, inherits or finds outside.
        {"k.sv:1 q.sv:2 ",
         {{"k.sv", "package k; logic <name>; endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nlogic name; initial name = 1;\nendmodule\n"},
          {"q.sv", "`include \"a.svh\"\nimport k::*; initial name = 1;\nendmodule\n"},
          {"a.svh", "module tb;\n"}}},
        {"k.sv:1 q.sv:2 q.sv:2 ",
         {{"k.sv", "package k; logic <name>; endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nlogic name; initial name = 1;\nendmodule\n"},
          {"q.sv", "`include \"a.svh\"\nimport k::name; initial name = 1;\nendmodule\n"},
          {"a.svh", "module tb;\n"}}},
        {"k.sv:1 p.sv:3 ",
         {{"k.sv", "package k; logic <name>; endpackage\npackage k2; logic name; endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nimport k::*;\ninitial name = 1;\nendmodule\n"},
          {"q.sv", "`include \"a.svh\"\nimport k2::*;\ninitial name = 1;\nendmodule\n"},
          {"a.svh", "module tb;\n"}}},
        {"k.sv:1 p.sv:2 ",
         {{"k.sv", "package k; logic <name>; endpackage\nlogic name;\n"},
          {"p.sv", "`include \"a.svh\"\nimport k::*; initial name = 1;\nendmodule\n"},
          {"q.sv", "`include \"a.svh\"\ninitial name = 1;\nendmodule\n"},
          {"a.svh", "module tb;\n"}}},
        {"k.sv:2 q.sv:2 ",
         {{"k.sv", "package k; logic name; endpackage\nlogic <name>;\n"},
          {"p.sv", "`include \"a.svh\"\nimport k::*; initial name = 1;\nendmodule\n"},
          {"q.sv", "`include \"a.svh\"\ninitial name = 1;\nendmodule\n"},
          {"a.svh", "module tb;\n"}}},
        {"k.sv:1 q.sv:2 ",
         {{"k.sv", "package k; class z; int <name>; endclass endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nint name; function void f(); this.name = 1; endfunction endclass\n"},
          {"q.sv", "`include \"a.svh\"\nfunction void f(); this.name = 1; endfunction endclass\n"},
          {"a.svh", "class o extends k::z;\n"}}},
        {"k.sv:1 q.sv:2 ",
         {{"k.sv", "package k; class z; int <name>; endclass endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nint name; endclass\n"},
          {"q.sv", "`include \"a.svh\"\nfunction void f(); super.name = 1; endfunction endclass\n"},
          {"a.svh", "class o extends k::z;\n"}}},
        // What two of them read means the name of each.
        {"refused",
         {{"k.sv", "package k; logic <name>; endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nlogic name;\n`include \"c.svh\"\n"},
          {"q.sv", "`include \"a.svh\"\nimport k::*;\n`include \"c.svh\"\n"},
          {"a.svh", "module tb;\n"}, {"c.svh", "initial name = 1; endmodule\n"}}},
        // From outside of them, it is the name of whichever has it.
        {"q.sv:2 x.sv:1 ",
         {{"q.sv", "`include \"a.svh\"\nint <name>; endclass\n"},
          {"p.sv", "`include \"a.svh\"\nint rest; endclass\n"},
          {"x.sv", "module x; o i; initial i.name = 1; endmodule\n"}, {"a.svh", "class o;\n"}, k}},
        {"q.sv:2 x.sv:1 ",
         {{"q.sv", "`include \"a.svh\"\nint <name>; endpackage\n"},
          {"p.sv", "`include \"a.svh\"\nint rest; endpackage\n"},
          {"x.sv", "module x; initial u::name = 1; endmodule\n"}, {"a.svh", "package u;\n"}, k}},
        {"q.sv:2 x.sv:1 x.sv:1 ",
         {{"q.sv", "`include \"a.svh\"\ninput <name>); endmodule\n"},
          {"p.sv", "`include \"a.svh\"\ninput rest); endmodule\n"},
          {"x.sv", "module x; logic e; m i(.name(e)); initial i.name = 1; endmodule\n"},
          {"a.svh", "module m(\n"}, k}},
        // One text that reads the head twice has two scopes, which nothing tells apart:
        // the index of the head says one, as the first file reads it.
        {"refused",
         {{"a.sv", "package u; logic <name>; endpackage\nmodule x; logic e;\n`include \"b.svh\"\n"
                   "e = l; end\nendmodule\n"},
          {"m.sv", "module m; import u::*;\n`include \"t1.svh\"\n`include \"t2.svh\"\nendmodule\n"},
          {"t1.svh", "`include \"b.svh\"\nint name; name = l; end\n"},
          {"t2.svh", "`include \"b.svh\"\nname = l; end\n"}, {"b.svh", "initial begin int l;\n"}}},
        {"refused",
         {{"a.sv", "package u; logic <name>; endpackage\nmodule x; logic e;\n`include \"w.svh\"\n"
                   "e = l; end\nendmodule\n"},
          {"m.sv", "module m; import u::*;\n`include \"t1.svh\"\n`include \"t2.svh\"\nendmodule\n"},
          {"t1.svh", "`include \"w.svh\"\nint name; name = l; end\n"},
          {"t2.svh", "`include \"w.svh\"\nname = l; end\n"}, {"b.svh", "initial begin int l;\n"},
          {"w.svh", "`include \"b.svh\"\n"}}},
        // Not where what goes on in it is read as often.
        {"p.svh:4 t1.svh:2 t2.svh:2 ",
         {{"p.svh", "`ifndef P\n`define P\n`include \"b.svh\"\nlogic <name>;\nendpackage\n`endif\n"},
          {"all.sv", "`include \"t1.svh\"\n`include \"t2.svh\"\n"},
          {"t1.svh", "`include \"p.svh\"\nmodule t1; import p::*; initial name = 1; endmodule\n"},
          {"t2.svh", "`include \"p.svh\"\nmodule t2; import p::*; initial name = 1; endmodule\n"},
          {"b.svh", "package p;\n"}}},
        // The struct has its name where it ends.
        {"p.sv:2 p.sv:4 ",
         {{"p.sv", "`include \"a.svh\"\nint <name>;\n`include \"c.svh\"\n"
                   "module q; st v; initial v.name = 1; endmodule\n"},
          {"a.svh", "typedef struct {\n"}, {"c.svh", "// Its end.\n} st;\n"}, k}},
        // A port of the name that has nothing to do with it.
        {"w.sv:1 z.sv:1 ",
         {{"z.sv", "module z(input logic <name>); endmodule\n"},
          {"w.sv", "module w; logic e; z u(.name(e)); endmodule\n"},
          {"p.sv", "`include \"a.svh\"\ninitial @(posedge name);\n`include \"c.svh\"\n"},
          {"a.svh", "module tb; logic name;\n"}, {"c.svh", "endmodule\n"}}},
        // Nothing of the name is written in what goes on.
        {"k.sv:1 y.sv:1 ",
         {{"k.sv", "class <name>; endclass\n"}, u, {"a.svh", "class o; int other;\n"},
          {"b.svh", "function void f(); other = 1; endfunction\n"}, c,
          {"y.sv", "module y; name i; endmodule\n"}}},
        // The one that goes on has no name, and nothing in the file that opens it.
        {"a.svh:1 a.svh:1 ",
         {{"a.svh", "initial begin int <name>; name = 1; end\ninitial begin\n"},
          {"p.sv", "module m; int name;\n`include \"a.svh\"\nname = 2;\nend\nendmodule\n"}, k}},
        // A method of the base class and the one that the text behind the head has for it.
        {"b.sv:1 b.sv:3 ",
         {{"b.sv", "class b; virtual function void <name>(); endfunction endclass\n"
                   "`include \"h.svh\"\nfunction void name(); endfunction endclass\n"},
          {"h.svh", "class o extends b;\n"}}},
        {"b.sv:1 f.svh:1 ",
         {{"b.sv", "class b; virtual function void <name>(); endfunction endclass\n"
                   "class o extends b;\n`include \"f.svh\"\nendclass\n"},
          {"f.svh", "function void name(); endfunction\n"}}},
        // The head is in a branch, and the scope goes on behind it: what the class extends,
        // `import`s or declares there is of one configuration.
        {"refused",
         {{"b.sv", "package p; class a; int <name>; endclass class b; int name; endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void f(); name = 1; endfunction endclass endpackage\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"refused",
         {{"b.sv", "package p; class a; int name; endclass class b; int <name>; endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void f(); name = 1; endfunction endclass endpackage\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"refused",
         {{"b.sv", "package p; class a; int <name>; endclass class b; int name; endclass\n`ifdef OFF\nclass o extends a;\n`else\n`include \"h2.svh\"\n`endif\nfunction void f(); name = 1; endfunction endclass endpackage\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"refused",
         {{"b.sv", "package p; class a; int <name>; endclass class b; int name; endclass\n`include \"h.svh\"\nfunction void f(); name = 1; endfunction endclass endpackage\n"}, {"h.svh", "`ifdef OFF\nclass o extends a;\n`else\nclass o extends b;\n`endif\n"}}},
        {"refused",
         {{"b.sv", "package p; class a; int <name>; endclass class b; int name; endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void f(); super.name = 1; endfunction endclass endpackage\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"refused",
         {{"b.sv", "int <name>;\n`ifndef OFF\n`include \"h.svh\"\n`else\nmodule o;\n`endif\ninitial name = 1;\nendmodule\n"}, {"h.svh", "module o; int name;\n"}}},
        {"refused",
         {{"b.sv", "logic <name>;\n`ifndef OFF\n`include \"h.svh\"\n`else\nmodule o();\n`endif\ninitial name = 1;\nendmodule\n"}, {"h.svh", "module o(input name);\n"}}},
        // The guard of a header is no such branch, unless it has another one.
        {"b.sv:2 h.svh:3 ",
         {{"h.svh", "`ifndef H\n`define H\nmodule o; int <name>;\n`endif\n"},
          {"b.sv", "`include \"h.svh\"\ninitial name = 1;\nendmodule\n"}}},
        {"b.sv:2 h.svh:6 ",
         {{"h.svh", "`ifndef H\n`define H\n`define W 1\n`ifdef OFF\n`endif\nmodule o; int <name>;\n`endif\n"},
          {"b.sv", "`include \"h.svh\"\ninitial name = 1;\nendmodule\n"}}},
        {"refused",
         {{"h.svh", "`ifndef H\n`define H\nmodule o; int <name>;\n`else\nmodule o;\n`endif\n"},
          {"b.sv", "`include \"h.svh\"\ninitial name = 1;\nendmodule\n"}}},
        {"refused",
         {{"h.svh", "`ifndef H\n`define H\nmodule o; int <name>;\n`endif\nint z;\n"},
          {"b.sv", "`include \"h.svh\"\ninitial name = 1;\nendmodule\n"}}},
        {"refused",
         {{"h.svh", "typedef int t;\n`ifndef H\n`define H\nmodule o; int <name>;\n`endif\n"},
          {"b.sv", "`include \"h.svh\"\ninitial name = 1;\nendmodule\n"}}},
        {"refused",
         {{"b.sv", "class a; int <name>; endclass\nclass b; int name; endclass\n`ifdef ALT\n`define HEAD\nclass o extends a;\n`endif\n"
                   "`ifndef HEAD\n`define HEAD\n`include \"h.svh\"\n`endif\nfunction void f(); name = 1; endfunction endclass\n"},
          {"h.svh", "class o extends b;\n"}}},
        {"b.sv:1 b.sv:6 ",
         {{"b.sv", "class a; int name; endclass class b; int <name>; endclass\n`ifdef ALT\n`include \"h1.svh\"\n`endif\n`include \"h2.svh\"\nfunction void f(); name = 1; endfunction endclass\n"},
          {"h1.svh", "`ifndef H\n`define H\nclass o extends a;\n`endif\n"},
          {"h2.svh", "`ifndef H\n`define H\nclass o extends b;\n`endif\n"}}},
        // The method of another class that one behind such a head overrides there, if any has it.
        {"refused",
         {{"b.sv", "class a; virtual function void <name>(); endfunction endclass\nclass b; virtual function void name(); endfunction endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void name(); endfunction endclass\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"refused",
         {{"b.sv", "class a; virtual function void name(); endfunction endclass\nclass b; virtual function void name(); endfunction endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void <name>(); endfunction endclass\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        {"b.sv:2 b.sv:8 ",
         {{"b.sv", "class a; endclass\nclass b; virtual function void <name>(); endfunction endclass\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nfunction void name(); endfunction endclass\n"}, {"h1.svh", "class o extends a;\n"}, {"h2.svh", "class o extends b;\n"}}},
        // A package is one, whatever is around.
        {"b.sv:7 k.sv:1 ",
         {{"k.sv", "package k; typedef int <name>; endpackage\n"},
          {"b.sv", "\n`ifdef OFF\n`include \"h1.svh\"\n`else\n`include \"h2.svh\"\n`endif\nk::name x;\nendmodule\n"},
          {"h1.svh", "module m1;\n"}, {"h2.svh", "module m2;\n"}}},
        // A header that one file reads to the end of the module, and another not, whichever first.
        {"refused",
         {{"h.svh", "module tb; int <name>;\n`ifdef FULL\nendmodule\n`endif\n"},
          {"t1.sv", "`define FULL\n`include \"h.svh\"\n"},
          {"t2.sv", "`include \"h.svh\"\ninitial name = 1; endmodule\n"}}},
        {"refused",
         {{"h.svh", "module tb; int <name>;\n`ifdef FULL\nendmodule\n`endif\n"},
          {"t1.sv", "`include \"h.svh\"\ninitial name = 1; endmodule\n"},
          {"t2.sv", "`define FULL\n`include \"h.svh\"\n"}}},
        // What it declares behind that is of all, and so is what a branch has as a whole.
        {"b.sv:6 b.sv:6 ",
         {{"b.sv", "`ifndef OFF\n`include \"h.svh\"\n`else\nclass o extends z;\n`endif\nint <name>; function void f(); name = 1; endfunction endclass\n"}, {"h.svh", "class o;\n"}}},
        {"b.sv:6 x.sv:1 ",
         {{"b.sv", "`ifndef OFF\n`include \"h.svh\"\n`else\nclass o; int z;\n`endif\nint <name>; endclass\n"}, {"h.svh", "class o;\n"}, {"x.sv", "module x; o h; initial h.name = 1; endmodule\n"}}},
        {"b.sv:6 x.sv:1 ",
         {{"b.sv", "`ifndef OFF\n`include \"h.svh\"\n`else\npackage p; int z;\n`endif\nint <name>; endpackage\nint name;\n"}, {"h.svh", "package p;\n"}, {"x.sv", "module x; import p::*; initial name = 1; endmodule\n"}}},
        {"b.sv:7 ",
         {{"b.sv", "`ifndef OFF\n`include \"h.svh\"\n`else\npackage p; int z;\n`endif\nint name; endpackage\nint <name>;\n"}, {"h.svh", "package p;\n"}, {"x.sv", "module x; import p::*; initial name = 1; endmodule\n"}}},
        {"b.sv:3 b.sv:3 b.sv:4 ",
         {{"b.sv", "`ifndef OFF\n`include \"h.svh\"\nint <name>; function void f(); name = 1; endfunction\ntask t(); name = 2; endtask endclass\n`endif\n"}, {"h.svh", "class o;\n"}}},
        {"b.sv:1 b.sv:3 ",
         {{"b.sv", "class b; int <name>; endclass\n`include \"h.svh\"\nfunction void f(); name = 1; endfunction\n`ifdef OFF\nendclass\n`else\n`include \"e.svh\"\n`endif\n"}, {"h.svh", "class o extends b;\n"}, {"e.svh", "endclass\n"}}},
        // Its own local variable, whatever the scope is.
        {"b.svh:1 b.svh:1 ",
         {{"b.svh", "function void f(int <name>); name = 1; endfunction\n"}, u,
          {"a.svh", "class o;\n"}, c, k}},
    };
    for (const auto& each : cases) {
        CAPTURE(each.files[0].second, each.files[1].second);
        CHECK(renamed_from_first("name", each.files) == each.places);
        // Whatever is open in the editor, and has a text that is not on the disk.
        for (const auto& [file, text] : each.files) {
            CAPTURE(file);
            CHECK(renamed_from_first("name", each.files, file) == each.places);
        }
    }
}

// A header in a unit is one text, however many ways lead to it, also beside a scope that
// goes on in another file.
TEST_CASE("a scope that goes on in another file adds no reading of the headers beside it",
          "[rename-complete][split-scope][scaling]") {
    const auto cost_of = [](const std::string& opened, const std::string& rest) {
        const auto header = [](const std::string& name, const std::string& includes) {
            return std::pair{name + ".svh", "`ifndef G_" + name + "\n`define G_" + name + "\n" + includes +
                                                "class k" + name + "; int nn; endclass\n`endif\n"};
        };
        const auto include = [](const std::string& name) { return "`include \"" + name + ".svh\"\n"; };
        std::vector<std::pair<std::string, std::string>> files{
            {"t.sv", include("x0") + include("a") + rest}, {"a.svh", opened}};
        constexpr int depth = 14; // twice as many ways to the next one at each
        for (int i = 0; i < depth; ++i) {
            const auto at = std::to_string(i);
            const auto next = i + 1 < depth ? include("x" + std::to_string(i + 1)) : "";
            files.push_back(header("x" + at, include("y" + at) + include("z" + at)));
            files.push_back(header("y" + at, next));
            files.push_back(header("z" + at, next));
        }
        const Project project("nn", files);
        Analyzer analyzer;
        project.load(analyzer, "t.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        std::string refusal;
        return scaling::cost([&] {
            CHECK(analyzer.rename_locations(project.uri("t.sv"), at.line, at.character, "other",
                                            refusal).size() == 1);
        });
    };
    scaling::check(
        "a scope that goes on", 4.0, 1, [&] { return cost_of("class o; endclass\n", "class p; int <nn>;\nendclass\n"); },
        [&] { return cost_of("class o;\n", "int <nn>;\nendclass\n"); });
}

// Twice the test benches that share a head and an end, each with names of its own.
TEST_CASE("a scope that many files go on in is looked through once for each",
          "[rename-complete][split-scope][scaling]") {
    const auto cost_of = [](int count, const std::string& asked) {
        std::vector<std::pair<std::string, std::string>> files{
            {"z.sv", "module z; int cnt; endmodule\n"},
            {"a.svh", "module tb(input logic clk); int all;\n"},
            {"c.svh", "initial go();\nendmodule\n"}};
        for (int i = 0; i < count; ++i) {
            std::string text = "`include \"a.svh\"\nint cnt; function void go(); cnt = 1; endfunction\n";
            for (int j = 0; j < 10; ++j)
                text += "initial cnt = all;\n";
            files.push_back({"t" + std::to_string(i) + ".sv", text + "`include \"c.svh\"\n"});
        }
        const Project project("nn", files);
        Analyzer analyzer;
        project.load(analyzer, "z.sv", false);
        const auto& text = project.file(asked == "cnt" ? "z.sv" : "a.svh").text;
        const auto uri = project.uri(asked == "cnt" ? "z.sv" : "a.svh");
        analyzer.open(uri, text);
        const auto at = Project::position(text, text.find(asked));
        return scaling::cost([&] {
            std::string refusal;
            CHECK(analyzer.rename_locations(uri, at.line, at.character, "other", refusal).size() ==
                  (asked == "cnt" ? 1 : asked == "all" ? 1 + 10 * size_t(count) : 1));
        });
    };
    for (const std::string asked : {"cnt", "all", "clk"}) {
        CAPTURE(asked);
        scaling::check(
            "test benches around `" + asked + "`", 2.0, 4, [&] { return cost_of(50, asked); },
            [&] { return cost_of(200, asked); });
    }
}

TEST_CASE("a header typed in opens for the files that `include` it what it did when they were read",
          "[rename-complete][split-scope]") {
    // They are closed, and one of them is read again.
    const std::string body = "initial name = 1;\nendmodule\n";
    struct Case {
        std::string places, before, typed;
    };
    const Case cases[] = {
        // It ends the module: what goes on is another, or none.
        {"refused", "module tb; int name;\n",
         "module tb; int <name>; endmodule\nmodule tc; int name;\n"},
        {"refused", "module tb; int name;\n",
         "module tb; int name; endmodule\nmodule tc; int <name>;\n"},
        {"refused", "module tb; int name;\n", "module tb; int <name>; endmodule\n"},
        {"refused", "module tb; int name;\n", "module tc; int <name>;\n"},
        {"refused", "module tb; int name;\n", "module ta;\nmodule tb; int <name>;\n"},
        {"refused", "module tb; int name;\n", "module tb; int <name>;\nmodule tc; int name;\n"},
        {"refused", "`include \"tb.svh\"\nint name;\n", "`include \"tb.svh\"\nint <name>; endmodule\n"},
        // It opens one where there was none.
        {"refused", "int name;\n", "module tb; int <name>;\n"},
        // The same module goes on.
        {"b.svh:2 t1.sv:2 t2.sv:2 t3.sv:2 ", "module tb; int name;\n", "module tb;\nint <name>;\n"},
        {"b.svh:1 t1.sv:2 t2.sv:2 t3.sv:2 ", "module tb;\n", "module tb; int <name>, z;\n"},
        {"b.svh:2 t1.sv:2 t2.sv:2 t3.sv:2 ", "module tb; int name;\n",
         "module ta; endmodule\nmodule tb; int <name>;\n"},
        {"b.svh:2 t1.sv:2 t2.sv:2 t3.sv:2 ", "`include \"tb.svh\"\nint name;\n",
         "`include \"tb.svh\"\nint <name>; function void g(); endfunction\n"},
    };
    for (const auto& each : cases) {
        CAPTURE(each.before, each.typed);
        CHECK(renamed_from_first("name",
                                 {{"b.svh", each.typed},
                                  {"tb.svh", "module tb;\n"},
                                  {"t1.sv", "`include \"b.svh\"\n" + body},
                                  {"t2.sv", "`include \"b.svh\"\n" + body},
                                  {"t3.sv", "`include \"b.svh\"\n" + body}},
                                 "b.svh", each.before) == each.places);
    }
}

TEST_CASE("what a file declares in a scope that nobody knows is not renamed",
          "[rename-complete][split-scope]") {
    // From outside, it is a member of a module that is not found.
    const std::string x = "module x; tb u(); initial u.name = 1; endmodule\n";
    CHECK(renamed_from_first("name",
                             {{"t1.sv", "`include \"b.svh\"\nint <name>;\nendmodule\n"},
                              {"b.svh", "module tb; endmodule\nmodule tc;\n"},
                              {"t0.sv", "`include \"b.svh\"\nendmodule\n"},
                              {"x.sv", x}},
                             "b.svh", "module tb;\n") == "refused");
    // The same header twice: which one is ended is not known.
    CHECK(renamed_from_first("name",
                             {{"t1.sv", "package p;\n`include \"b.svh\"\nint a; endclass\nendpackage\n"
                                        "package q;\n`include \"b.svh\"\nint <name>; endclass\nendpackage\n"},
                              {"b.svh", "class c;\n"},
                              {"x.sv", "module x; q::c u; initial u.name = 1; endmodule\n"}}) ==
          "t1.sv:7 x.sv:1 ");
}

TEST_CASE("a header that the guard keeps out of one branch, read in another, is of both",
          "[rename-complete][off-include]") {
    const std::string guarded =
        "`ifndef G\n`define G\nassert property (@(posedge clk) 1);\n`endif\n";
    const auto branch = [](const std::string& name, const std::string& file) {
        return "`ifdef " + name + "\n`include \"" + file + "\"\n`endif\n";
    };
    const auto module = [](const std::string& name, const std::string& clk, const std::string& body) {
        return "module " + name + "(input logic " + clk + ");\n" + body + "endmodule\n";
    };
    const std::string on = "`ifndef FORMAL\n`include \"g.svh\"\n`endif\n";
    using Files = std::vector<std::pair<std::string, std::string>>;
    const auto renamed = [](const Files& files) { return renamed_from_first("clk", files); };
    // The header is read through another one.  Its text is of both modules: refused.
    const std::pair<std::string, std::string> g{"g.svh", "`include \"f.svh\"\n"}, f{"f.svh", guarded};
    CHECK(renamed({{"p.sv", module("o", "clk", on) + module("p", "<clk>", branch("FORMAL", "f.svh"))},
                   g, f}) == "refused");
    CHECK(renamed({{"p.sv", module("o", "<clk>", on) + module("p", "clk", branch("FORMAL", "f.svh"))},
                   g, f}) == "refused");
    CHECK(renamed({{"p.sv", module("o", "clk", branch("A", "g.svh")) +
                                module("p", "<clk>", branch("B", "f.svh"))},
                   g, f}) == "refused");
    // The other module is of a file of its own: both change.
    CHECK(renamed({{"p.sv", on + module("p", "<clk>", branch("FORMAL", "f.svh"))},
                   {"g.svh", module("gm", "clk", "`include \"f.svh\"\n")},
                   f}) == "f.svh:3 g.svh:1 p.sv:4 ");
    // Read through a header in the same branch, and so nothing where it stands.
    CHECK(renamed({{"p.sv", "`include \"g.svh\"\n" + module("p", "<clk>", branch("A", "f.svh"))},
                   {"g.svh", "class c; int clk;\n`include \"f.svh\"\nendclass\n"},
                   {"f.svh", "`ifndef G\n`define G\nfunction void h(); clk = 1; endfunction\n`endif\n"}}) ==
          "p.sv:2 ");
    // Whatever the first module is read with, it reads the header: the second never does.
    const std::string always = "`ifdef A\n`include \"f.svh\"\n`else\n`include \"f.svh\"\n`endif\n",
                      again = "`include \"f.svh\"\n";
    CHECK(renamed({{"p.sv", module("p", "<clk>", always) + module("q", "clk", again)}, f}) ==
          "f.svh:3 p.sv:1 ");
    CHECK(renamed({{"p.sv", module("p", "clk", always) + module("q", "<clk>", again)}, f}) ==
          "p.sv:8 ");
    CHECK(renamed({{"p.sv", module("p", "<clk>", "`ifdef B\n" + always + "`else\n" + again + "`endif\n") +
                                module("q", "clk", again)},
                   f}) == "f.svh:3 p.sv:1 ");
    // With neither A nor B it is the second that does: the text is of both.
    CHECK(renamed({{"p.sv", module("p", "<clk>", "`ifdef A\n" + again + "`elsif B\n" + again + "`endif\n") +
                                module("q", "clk", again)},
                   f}) == "f.svh:3 p.sv:1 p.sv:8 ");
    // As often as it is there, each time in a branch of its own.
    for (const int count : {2, 17, 18, 40}) {
        std::string body;
        for (int i = 0; i < count; ++i)
            body += branch("M" + std::to_string(i), "f.svh");
        CAPTURE(count);
        CHECK(renamed({{"p.sv", module("p", "<clk>", body)}, f}) == "f.svh:3 p.sv:1 ");
        CHECK(renamed({{"p.sv", module("p", "<clk>", "") + body},
                       {"f.svh", "`ifndef G\n`define G\nclass hc; int clk; endclass\n`endif\n"}}) ==
              "p.sv:1 ");
    }
}

TEST_CASE("many files with a switched-off include stop only a rename of what it says",
          "[rename-complete][off-include]") {
    std::vector<std::pair<std::string, std::string>> files{
        {"u.sv", "module u(input logic <data>);\nwire a = data;\nendmodule\n"
                 "module t; logic c; u i(.data(c)); endmodule\n"},
        {"k.sv", "`include \"defs.svh\"\nmodule k(input logic clk);\n`include \"f.svh\"\nendmodule\n"},
        {"defs.svh", "package d; typedef struct {int data;} t;\n"
                     "function int g(t x); return x.data; endfunction endpackage\n"},
        {"f.svh", "assert property (@(posedge clk) 1);\n"}};
    for (int i = 0; i < 300; ++i)
        files.push_back({"m" + std::to_string(i) + ".sv",
                         "`ifdef UVM\n`include \"defs.svh\"\n`endif\nmodule m" + std::to_string(i) +
                             "(input logic clk);\n`ifdef FORMAL\n`include \"f.svh\"\n`endif\nendmodule\n"});
    const Project project("data", files);
    Analyzer analyzer;
    project.load(analyzer, "u.sv", false);
    const auto renamed = [&](const std::string& name, size_t offset, std::string& refusal) {
        const auto& text = project.file(name).text;
        analyzer.open(project.uri(name), text);
        const auto at = Project::position(text, offset);
        return analyzer.rename_locations(project.uri(name), at.line, at.character, "other", refusal);
    };
    std::string refusal;
    CHECK(renamed("u.sv", project.file("u.sv").marks.front(), refusal).size() == 3);
    CHECK(refusal == "");
    renamed("k.sv", project.file("k.sv").text.find("clk"), refusal);
    CHECK_THAT(refusal, Catch::Matchers::StartsWith("too many files write"));
}

TEST_CASE("a file that nobody indexed is read with the switched-off include of it",
          "[rename-complete][off-include]") {
    const Project project(
        "clk", {{"p.sv", "module p(input logic <clk>);\n`ifdef FORMAL\n`include \"f.svh\"\n`endif\nendmodule\n"},
                {"f.svh", "assert property (@(posedge clk) 1);\n"}});
    Analyzer analyzer;
    project.load(analyzer, "p.sv", false);
    const auto& file = project.file("p.sv");
    const auto at = Project::position(file.text, file.marks.front());
    std::string refusal;
    CHECK(analyzer.rename_locations(project.uri("p.sv"), at.line, at.character, "other", refusal)
              .size() == 2);
    CHECK(refusal == "");
}

TEST_CASE("a package that nobody indexed stops a rename only if it can mean the name",
          "[rename-complete][off-include]") {
    // Outside of the project, whose files the server does not list.
    const auto why = [](const std::string& declaring, const std::string& package,
                        const std::string& x) {
        const std::vector<std::pair<std::string, std::string>> files{
            {"k.sv", declaring},
            {"p.sv", "`ifdef UVM\n`include \"lib/u.svh\"\n`endif\nmodule p; endmodule\n"},
            {"lib/u.svh", package + "\n`include \"x.svh\"\nendclass endpackage\n"},
            {"lib/x.svh", x}};
        const Project project("name", files);
        Analyzer analyzer;
        project.load(analyzer, "k.sv", false);
        const auto& file = project.file("k.sv");
        const auto at = Project::position(file.text, file.marks.front());
        std::string refusal;
        const Analyzer::NotIndexed none;
        analyzer.rename_locations(project.uri("k.sv"), at.line, at.character, "other", refusal, &none);
        return refusal;
    };
    const std::string k = "package k; class c; int <name>; endclass class d extends c; endclass endpackage\n";
    const std::string own = "int name, u; function void print(); name = 1; endfunction\n";
    CHECK(why(k, "package u; class o;", own) == "");
    CHECK(why("module u; int <name>; initial name = 1; endmodule\n", "package u; class o;", own) == "");
    CHECK(why("module m; function void print(); int <name>; name = 1; endfunction endmodule\n",
              "package u; class o;", own) == "");
    CHECK_THAT(why(k, "package u; import k::*; class o;", "function void f(d x); x.name = 1; endfunction\n"),
               Catch::Matchers::ContainsSubstring("x.svh"));
}

TEST_CASE("a package that nobody indexed is read with the indexed file it includes",
          "[rename-complete][off-include]") {
    const Project project(
        "fld", {{"k.sv", "package k; class c; int <fld>; endclass endpackage\n"},
                {"p.sv", "`ifdef UVM\n`include \"u.svh\"\n`endif\nmodule p; endmodule\n"},
                {"u.svh", "package u; class o extends k::c;\n`include \"x.svh\"\nendclass endpackage\n"},
                {"x.svh", "function void f(); fld = 1; endfunction\n"},
                {"q.sv", "class e; int fld;\n`include \"x.svh\"\nendclass\n"}});
    Analyzer analyzer;
    project.load(analyzer, "k.sv", false);
    const auto& file = project.file("k.sv");
    const auto at = Project::position(file.text, file.marks.front());
    std::string refusal;
    // k.sv, x.svh, and q.sv, whose `fld` that text means as well.
    CHECK(analyzer.rename_locations(project.uri("k.sv"), at.line, at.character, "other", refusal)
              .size() == 3);
    CHECK(refusal == "");
}

TEST_CASE("a rename reads again what changed on the disk with no event", "[rename-complete][on-disk]") {
    const std::string use = "module m;\n  C c;\n  initial c.fld = 1;\nendmodule\n";
    const Project project("fld", {{"a.sv", "class C; int <fld>; endclass\n"},
                                  {"b.sv", use},
                                  {"c.sv", "`define M\nmodule n;\n`include \"h.svh\"\nendmodule\n"},
                                  {"d.sv", "`include \"g.svh\"\nmodule d; endmodule\n"},
                                  {"g.svh", "`define G 1\n"},
                                  // Not to be read without what `include`s it.
                                  {"h.svh", "`ifdef M\n  C c;\n`endif\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    CHECK_FALSE(analyzer.read_again_what_changed());
    CHECK_FALSE(analyzer.read_again_what_changed());

    const auto write = [&](const std::string& file, const std::string& text) {
        std::ofstream(project.dir / file, std::ios::binary) << text;
    };
    // The lines that a rename changes, of each file.
    const auto renamed = [&] {
        analyzer.read_again_what_changed();
        REQUIRE(analyzer.wait_until_read());
        const auto& file = project.file("a.sv");
        const auto at = Project::position(file.text, file.marks.front());
        std::string refusal, lines;
        for (const auto& place : analyzer.rename_locations(project.uri("a.sv"), at.line,
                                                           at.character, "other", refusal))
            lines += fs::path(path_from_file_uri(place.uri)).filename().string() + ":" +
                     std::to_string(place.line + 1) + " ";
        CHECK(refusal.empty());
        return lines;
    };
    CHECK(renamed() == "a.sv:1 b.sv:3 ");
    write("b.sv", "// moved\n" + use);
    CHECK(renamed() == "a.sv:1 b.sv:4 ");
    write("d.sv", "module d;\n  C c;\n  initial c.fld = 1;\nendmodule\n");
    CHECK(renamed() == "a.sv:1 b.sv:4 d.sv:3 ");
    write("h.svh", "`ifdef M\n  C c;\n  initial c.fld = 1;\n`endif\n");
    CHECK(renamed() == "a.sv:1 b.sv:4 d.sv:3 h.svh:3 ");
    fs::remove(project.dir / "b.sv");
    CHECK(renamed() == "a.sv:1 d.sv:3 h.svh:3 ");
    CHECK_FALSE(analyzer.read_again_what_changed());
    write("b.sv", use);
    CHECK(renamed() == "a.sv:1 b.sv:3 d.sv:3 h.svh:3 ");
    // A header that was gone at one rename and is back at the next.
    fs::remove(project.dir / "h.svh");
    CHECK(renamed() == "a.sv:1 b.sv:3 d.sv:3 ");
    write("h.svh", "`ifdef M\n  C c;\n\n  initial c.fld = 1;\n`endif\n");
    CHECK(renamed() == "a.sv:1 b.sv:3 d.sv:3 h.svh:4 ");
    // The size and the time that the user sees can be as before.
    const auto time = fs::last_write_time(project.dir / "d.sv");
    write("d.sv", "module d;\n  C c;\n  initial\n c.fld=1;\nendmodule\n");
    fs::last_write_time(project.dir / "d.sv", time);
#ifndef _WIN32 // which keeps no other time
    CHECK(renamed().find("d.sv:4 ") != std::string::npos);
#endif
}

TEST_CASE("macros that call each other many times over do not hold up a rename",
          "[rename-complete][macro-rename]") {
    std::string defines = "`ifdef OFF\n`define A0 c.fld +\n";
    for (int i = 1; i <= 40; ++i) {
        const auto before = "`A" + std::to_string(i - 1);
        defines += "`define A" + std::to_string(i) + " " + before + " " + before + "\n";
    }
    defines += "`define L1 `L2\n`define L2 `L1 `A1\n`else\n`define A40 0 +\n`define L1 0 +\n`endif\n";
    for (const std::string call : {"`A40", "`L1"}) {
        const Project project("fld", {{"a.sv", "class C; int <fld>; endclass\n"},
                                      {"b.sv", defines + "module m;\n  C c;\n  int a = " + call +
                                                   " 0;\nendmodule\n"}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        std::string refusal;
        analyzer.rename_locations(project.uri("a.sv"), 0, 13, "other", refusal);
        CAPTURE(call, refusal);
        CHECK(refusal.find("the macro `") != std::string::npos);
    }
}

TEST_CASE("a macro of a header that another branch `include`s stops the rename",
          "[rename-complete][macro-rename]") {
    for (const bool writes : {false, true}) {
        const Project project(
            "fld", {{"asic.svh", "`define V 0\n"},
                    {"fpga.svh", "`include \"more.svh\"\n"},
                    {"more.svh", std::string("`define V c.") + (writes ? "fld" : "other") + "\n"},
                    {"far/asic.svh", "`define V c.fld\n"}, // another of that name
                    {"a.sv", "class C; int <fld>; int other; endclass\n"},
                    {"x.sv", "`include \"fpga.svh\"\n"},
                    {"far/y.sv", "`include \"asic.svh\"\n"},
                    {"b.sv", "`ifdef FPGA\n`include \"fpga.svh\"\n`else\n`include \"asic.svh\"\n`endif\n"
                             "module m;\n  C c;\n  int a = `V;\nendmodule\n"}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        const auto& file = project.file("a.sv");
        const auto at = Project::position(file.text, file.marks.front());
        std::string refusal;
        analyzer.rename_locations(project.uri("a.sv"), at.line, at.character, "renamed", refusal);
        CAPTURE(writes, refusal);
        CHECK(refusal.empty() != writes);
    }
}

TEST_CASE("a macro of a header nobody indexed stops the rename", "[rename-complete][macro-rename]") {
    const auto refused = [](const std::string& header, const std::string& body) {
        return refusal_with_the_rest(
            Project("fld", {{"a.sv", "class C; int <fld>; int other; endclass\n"},
                            {"fpga.svh", header},
                            {"b.sv", "`ifdef FPGA\n`include \"fpga.svh\"\n`else\n`define V 0\n`endif\n"
                                     "module m;\n  C c;\n" + body + "endmodule\n"}}));
    };
    for (const std::string body :
         {"  int a = `V;\n", "`ifdef FPGA\n  int a = `V;\n`endif\n"}) {
        const auto why = refused("`define V c.fld\n", body);
        REQUIRE(why);
        CHECK(why->find("the macro `V`, used at") != std::string::npos);
        CHECK(why->find("b.sv:") != std::string::npos);
        CHECK(refused("`define V c.other\n", body) == std::nullopt);
    }
    CHECK(refused("`define V c.fld\n", "  int a;\n") == std::nullopt);
}

TEST_CASE("macros in many files that cannot mean the name do not stop the rename",
          "[rename-complete][macro-rename]") {
    std::vector<std::pair<std::string, std::string>> files{
        {"m.svh", "`ifdef SIM\n`define A(x) assert property (@(posedge clk) x);\n"
                  "`else\n`define A(x)\n`endif\n"},
        {"p.sv", "module p(input logic <clk>);\nendmodule\n"}};
    for (int i = 0; i < 300; ++i)
        files.emplace_back("t" + std::to_string(i) + ".sv",
                           "`include \"m.svh\"\nmodule t" + std::to_string(i) +
                               "(input logic clk, a);\n  `A(a)\nendmodule\n");
    const Project project("clk", files);
    Analyzer analyzer;
    project.load(analyzer, "p.sv", false);
    std::string refusal;
    const auto found = analyzer.rename_locations(project.uri("p.sv"), 0, 21, "other", refusal);
    CHECK(refusal == "");
    CHECK(found.size() == 1);
}

TEST_CASE("the rename of a macro reaches every place that names it", "[rename-complete][macro-rename]") {
    // m.sv is parsed without the macros of defs.sv, as every file is.
    const auto rename = [](const std::string& text) {
        const Project project("WIDTH", {{"defs.sv", "`define <WIDTH> 8\n"}, {"m.sv", text}});
        Analyzer analyzer;
        project.load(analyzer, "defs.sv", false);
        const Analyzer::NotIndexed rest{};
        std::multiset<std::pair<int, int>> wanted, found;
        for (const auto mark : project.file("m.sv").marks) {
            const auto at = Project::position(project.file("m.sv").text, mark);
            wanted.emplace(at.line, at.character);
        }
        const auto& file = project.file("defs.sv");
        const auto edit = provide_rename(
            analyzer,
            rename_params(project.uri("defs.sv"), Project::position(file.text, file.marks[0])),
            false, &rest);
        REQUIRE(edit.changes);
        for (const auto& [uri, edits] : *edit.changes)
            for (const auto& each : edits)
                if (uri == project.uri("m.sv"))
                    found.emplace(each.range.start.line, each.range.start.character);
        CAPTURE(text);
        CHECK(found == wanted);
    };
    rename("module m;\n  logic [`<WIDTH>-1:0] a;\nendmodule\n");
    rename("module m;\n`ifdef SYN\n  logic [`<WIDTH>-1:0] a;\n`endif\nendmodule\n");
    rename("`ifndef <WIDTH>\n`define <WIDTH> 4\n`elsif <WIDTH>\n`endif\n`undef <WIDTH>\n");
    rename("`define TWICE (2 * `<WIDTH>)\n");
    rename("`define TWICE(x) $display(`\"`<WIDTH> `\\`\" x`\", `<WIDTH>)\n");
    rename("module m;\n  `FOO(`<WIDTH>, \"`WIDTH\") // `WIDTH\n  /* \u00e9 */ `FOO(/* \u00e9 */ `<WIDTH>)\nendmodule\n");
    rename("`define F(WIDTH) `WIDTH\nmodule WIDTH;\n  int a = `F(1);\nendmodule\n");
    rename("`define ID x``WIDTH\n`define JD x```<WIDTH>\n");
    rename("`define SAY $display(`\"a\\n`<WIDTH>\\n`\", `<WIDTH>)\n");
    rename("module m;\r\n  initial $display(\"abc \\\r\n def\", `<WIDTH>);\r\nendmodule\r\n");
    rename("module m;\n  wire \\a//b = `<WIDTH>;\n  wire \\a\"b ;\n  int c = `<WIDTH>;\nendmodule\n");
    rename("module m;\n  string s = \"\"\"a \" b\"\"\"; int a = `<WIDTH>;\nendmodule\n");
    rename("`ifdef (<WIDTH> && FOO)\n`endif\n`ifdef /* */ <WIDTH>\n`endif\n");
    rename("`define Q(WIDTH) `ifdef WIDTH a `endif\n");
}

TEST_CASE("the rename of a macro is refused where another one puts its call together",
          "[rename-complete][macro-rename]") {
    using Catch::Matchers::ContainsSubstring;
    const auto refused = [](const std::string& text, const std::string& in = "m.sv") {
        const Project project("SHOW_x", {{"defs.sv", "`define <SHOW_x> 8\n"}, {in, text}});
        return refusal_with_the_rest(project).value_or("");
    };
    CHECK_THAT(refused("`define SHOW(k) `SHOW_``k\nint a = `SHOW(x);\n"), ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define SHOW(k) `SHOW_``k\nint a = `SHOW(x);\n", "m.svh"),
               ContainsSubstring("m.svh:1"));
    CHECK_THAT(refused("`ifdef NEVER\n`define SHOW(k) `SHOW_``k\n`endif\nint a = `SHOW(x);\n"),
               ContainsSubstring("m.sv:2"));
    CHECK_THAT(refused("`define X x\n`define SHOW(k) `SHOW_``k\nint a = `SHOW(`X);\n"),
               ContainsSubstring("m.sv:2"));
    CHECK_THAT(refused("`define CALL(m) `m\nint a = `CALL(SHOW_x);\n"), ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define CALL(m) `m``x\nint a = `CALL(SHOW_);\n"), ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define TWO(a, b) `a``b\nint a = `TWO(SHOW, _x);\n"),
               ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define ALL `SHOW_``x\n"), ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define ASK(k) `ifdef SHOW_``k 1 `endif\nint a = `ASK(x);\n"),
               ContainsSubstring("m.sv:1"));
    CHECK_THAT(refused("`define DROP(m) `undef m\n`DROP(SHOW_x)\n"), ContainsSubstring("m.sv:1"));
    // Many parts take no longer than few.
    CHECK(refused("`define C(a,b,c,d,e,f,g,h,i,j) `a``b``c``d``e``f``g``h``i``j``_t\n"
                  "int x = `C(S,H,O,W,x,y,z,u,v,w);\n") == "");
    CHECK_THAT(refused("`define MORE `SHOW_x``_y\n"), ContainsSubstring("m.sv:1"));
    CHECK(refused("`define SHOW(k) `SHOW_``k\nint a = `SHOW(y);\n") == "");
    CHECK(refused("`define CALL(m) `m\nint a = `CALL(OTHER) + `CALL(`SHOW_x);\n") == "");
    CHECK(refused("`define SHOW(k) `HIDE_``k\nint a = `SHOW(x);\n") == "");
}

TEST_CASE("a macro is renamed where its definition is gone at the end of the file",
          "[rename-complete][macro-rename]") {
    for (const std::string text :
         {"`define <X>(a) a\nmodule m;\n  int a = `<X>(1);\nendmodule\n`undef <X>\n",
          "`ifdef NEVER\n`define <X>(a) a\nint a = `<X>(1);\n`endif\n"}) {
        const Project project("X", {{"a.sv", text}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        const Analyzer::NotIndexed rest{};
        const auto edit = provide_rename(analyzer, rename_params(project.uri("a.sv"), at), false, &rest);
        REQUIRE(edit.changes);
        CHECK(edit.changes->at(project.uri("a.sv")).size() == project.files[0].marks.size());
    }
}

TEST_CASE("a macro is not given a name that means something", "[rename-complete][macro-rename]") {
    const auto rename = [](const std::string& text, const std::string& to, bool ifdef = false) {
        const Project project("WIDTH", {{"a.sv", "`define <WIDTH> 8\n`ifdef <WIDTH>\n`endif\n"},
                                        {"b.sv", text}});
        Analyzer analyzer;
        project.load(analyzer, "a.sv", false);
        auto params = rename_params(
            project.uri("a.sv"),
            Project::position(project.files[0].text, project.files[0].marks[ifdef ? 1 : 0]));
        params.newName = to;
        const auto edit = provide_rename(analyzer, params);
        return edit.changes ? edit.changes->size() : 0;
    };
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(rename("`ifndef TAKEN\n`endif\n", "TAKEN"), ContainsSubstring("b.sv:1"));
    CHECK_THROWS_WITH(rename("`define F(taken) (taken + `WIDTH)\n", "taken"),
                      ContainsSubstring("parameter"));
    CHECK_THROWS_WITH(rename("\n", "resetall"), ContainsSubstring("directive"));
    CHECK(rename("int a = `WIDTH;\n", "FREE") == 2);
    CHECK(rename("int a = `WIDTH;\n", "FREE", true) == 2); // from the `ifdef
}

TEST_CASE("a macro that a project's configuration defines is not renamed",
          "[rename-complete][macro-rename]") {
    const Project project("WIDTH", {{"a/defs.sv", "`define <WIDTH> 8\n"},
                                    {"b/m.sv", "`ifdef WIDTH\n`endif\n"}});
    for (const std::string root : {"a", "b"})
        std::ofstream(project.dir / root / "lazyverilog.toml") << "";
    const auto rename = [&](const std::vector<std::string>& defines) {
        Analyzer analyzer;
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
        analyzer.set_parse_inputs_for_root(project.dir / "a", {}, {}, Analyzer::Reindex::Deferred);
        analyzer.set_parse_inputs_for_root(project.dir / "b", defines, {},
                                           Analyzer::Reindex::Deferred);
        project.load(analyzer, "a/defs.sv", false);
        const Analyzer::NotIndexed rest{};
        const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
        return provide_rename(analyzer, rename_params(project.uri("a/defs.sv"), at), false, &rest);
    };
    CHECK(rename({"OTHER"}).changes->size() == 2);
    CHECK_THROWS_WITH(rename({"WIDTH=2"}), Catch::Matchers::ContainsSubstring("m.sv defines"));
}

TEST_CASE("a macro that nothing in the project defines is not renamed",
          "[rename-complete][macro-rename]") {
    const Project project("uvm_info", {{"a.sv", "module a;\n  `<uvm_info>(1)\nendmodule\n"}});
    Analyzer analyzer;
    project.load(analyzer, "a.sv", false);
    const auto at = Project::position(project.files[0].text, project.files[0].marks[0]);
    CHECK_THROWS_WITH(provide_rename(analyzer, rename_params(project.uri("a.sv"), at)),
                      Catch::Matchers::ContainsSubstring("nothing in the project defines"));
}
