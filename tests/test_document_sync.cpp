#include <catch2/catch_test_macros.hpp>
#include "analyzer.hpp"
#include "scaling.hpp"
#include "dynamic_file_index.hpp"
#include "string_utils.hpp"
#include "utf8.hpp"
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <algorithm>
#include <thread>
#include <vector>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>

static const std::string kUri = "file:///test.sv";
static const std::string kSrc1 = "module foo; endmodule\n";
static const std::string kSrc2 = "module bar; endmodule\n";

TEST_CASE("doc sync: open creates DocumentState with parsed SyntaxTree", "[sync]") {
    Analyzer a;
    a.open(kUri, kSrc1);
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    CHECK(state->uri == kUri);
    CHECK(state->text == kSrc1);
    CHECK(state->tree != nullptr);
}

TEST_CASE("doc sync: a stringifying macro whose arguments run to end of file parses",
          "[sync]") {
    // slang v10.0 stringified through the current lexer, and by the time an
    // unterminated `S(` is expanded the last one has been popped: it read
    // lexerStack.back() of an empty vector (found by the nightly fuzz).
    // slang v12 stringifies without a lexer; this guards against a regression.
    Analyzer a;
    const std::string text = "`define S(x) `\"x`\"\n`S(a\n";
    a.open(kUri, text);
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    CHECK(state->tree != nullptr);
}

TEST_CASE("doc sync: a macro whose arguments never end costs what one that ends does",
          "[sync][scaling]") {
    // The argument takes in the rest of the file, which was copied once for each
    // place the macro writes it: 65 times the parse (found by the nightly fuzz).
    const auto source = [](const std::string& argument) {
        std::string text = "`define ONE(P) (`\"P`\" == \"S\")\n`define TWO(P) ";
        for (int i = 0; i < 40; ++i)
            text += "`ONE(P) + ";
        text += "0\nmodule m;\nint a = `TWO(" + argument + ");\n";
        for (int i = 0; i < 400; ++i)
            text += "int b" + std::to_string(i) + " = `ONE(x) + `ONE(y);\n";
        return text + "endmodule\n";
    };
    const auto parse = [](const std::string& text) {
        return [text] {
            Analyzer a;
            return scaling::cost([&] { a.open(kUri, text); });
        };
    };
    scaling::check("macro arguments that never end", 3.0, 1, parse(source("x")),
                   parse(source("x[")));
}

TEST_CASE("doc sync: a missing final newline is not reported", "[sync]") {
    // slang v12 warns newline-eof; its own driver leaves it off by default.
    Analyzer a;
    a.open(kUri, "module m;\nendmodule");
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    CHECK(state->parse_diagnostics.empty());
}

TEST_CASE("doc sync: change updates text and re-parses tree", "[sync]") {
    Analyzer a;
    a.open(kUri, kSrc1);
    auto s1 = a.get_state(kUri);
    REQUIRE(s1 != nullptr);

    a.change(kUri, kSrc2);
    auto s2 = a.get_state(kUri);
    REQUIRE(s2 != nullptr);
    CHECK(s2->text == kSrc2);
    // New snapshot — different object
    CHECK(s2.get() != s1.get());
}

TEST_CASE("doc sync: close removes DocumentState", "[sync]") {
    Analyzer a;
    a.open(kUri, kSrc1);
    REQUIRE(a.get_state(kUri) != nullptr);

    a.close(kUri);
    CHECK(a.get_state(kUri) == nullptr);
}

TEST_CASE("doc sync: concurrent reads are safe", "[sync]") {
    Analyzer a;
    a.open(kUri, kSrc1);

    std::atomic<int> errors{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 8; ++i) {
        readers.emplace_back([&] {
            for (int j = 0; j < 100; ++j) {
                auto s = a.get_state(kUri);
                if (s && s->tree == nullptr) ++errors;
            }
        });
    }
    // One writer thread interleaving changes
    std::thread writer([&] {
        for (int j = 0; j < 20; ++j) {
            a.change(kUri, j % 2 == 0 ? kSrc1 : kSrc2);
        }
    });

    for (auto& t : readers) t.join();
    writer.join();

    CHECK(errors == 0);
    CHECK(a.get_state(kUri) != nullptr);
}

// The parse worker holds a filelist file's live project shard back until the
// parse queue has been idle for a moment, so a burst of keystrokes rebuilds it
// once instead of once per character.  Held back is not dropped: this pins that
// the shard does arrive once the typing stops.
TEST_CASE("doc sync: a deferred live shard still reaches the project index", "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-deferred-shard";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto path = dir / "blk.sv";
    {
        std::ofstream out(path, std::ios::binary);
        out << "module blk;\nendmodule\n";
    }
    const auto uri = "file://" + path.string();

    Analyzer a;
    a.set_project_config({}, {dir.string()}, {path.string()});
    a.wait_for_background_index_idle();

    a.enqueue_parse(uri, "module blk_renamed;\nendmodule\n");

    auto shard_has_module = [&](const std::string& name) {
        auto snapshot = a.extra_index_snapshot_ptr();
        for (const auto& entry : *snapshot) {
            if (entry.uri != uri)
                continue;
            for (const auto& module : entry.index_ref().modules) {
                if (module.name == name)
                    return true;
            }
        }
        return false;
    };

    // Generous: the deferral is time-based, and a loaded CI runner may need
    // several rounds before the worker sees an idle queue.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && !shard_has_module("blk_renamed"))
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    CHECK(shard_has_module("blk_renamed"));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// The ExtraFileInfo snapshot (hover, definition) is patched, not rebuilt, when
// a listed file's live shard replaces its filelist shard.  The patched entry
// must carry the new shard and the new parse.
TEST_CASE("doc sync: a deferred live shard reaches the extra file snapshot", "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-deferred-file-shard";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto path = dir / "blk.sv";
    {
        std::ofstream out(path, std::ios::binary);
        out << "module blk;\nendmodule\n";
    }
    // The URI the filelist entry is keyed by, so the edit replaces its shard.
    const auto uri = uri_from_path(path);

    Analyzer a;
    a.set_project_config({}, {dir.string()}, {path.string()});
    a.wait_for_background_index_idle();
    REQUIRE(a.extra_file_snapshot_ptr()->size() == 1); // cached before the edit

    a.enqueue_parse(uri, "module blk_renamed;\nendmodule\n");

    auto entry_has_module = [&](const std::string& name) {
        auto snapshot = a.extra_file_snapshot_ptr();
        for (const auto& entry : *snapshot) {
            if (entry.uri != uri || entry.state != a.get_state(uri))
                continue;
            for (const auto& module : entry.index_ref().modules) {
                if (module.name == name)
                    return true;
            }
        }
        return false;
    };

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && !entry_has_module("blk_renamed"))
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

    CHECK(entry_has_module("blk_renamed"));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Patching the snapshot must not keep the parse it was first built from: that
// pins a whole SyntaxTree per listed open file for as long as the user types.
TEST_CASE("doc sync: edits to a listed file release its old parse", "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog-snapshot-release";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto path = dir / "blk.sv";
    const std::string text = "module blk;\n  logic sig;\n  assign sig = 1'b0;\nendmodule\n";
    {
        std::ofstream out(path, std::ios::binary);
        out << text;
    }
    const auto uri = uri_from_path(path);

    Analyzer a;
    a.set_project_config({}, {dir.string()}, {path.string()});
    a.wait_for_background_index_idle();
    a.open(uri, text);
    std::weak_ptr<const DocumentState> first = a.get_state(uri);
    REQUIRE(!first.expired());
    a.symbol_at(uri, 2, 9); // builds and ranks the snapshot

    for (int edit = 1; edit <= 3; ++edit) {
        a.enqueue_parse(uri, text + "// edit " + std::to_string(edit) + "\n");
        const auto parsed = a.get_parsed_state(uri, std::chrono::seconds(10));
        REQUIRE(parsed != nullptr);
        REQUIRE(parsed->tree != nullptr);
        a.symbol_at(uri, 2, 9);
    }

    CHECK(first.expired());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ── Diagnostic deduplication ────────────────────────────────────────────────
// A macro body is expanded once per invocation, and slang reports a problem
// inside that body once per expansion — every copy mapped back to the same
// invocation location.  The user has one line to fix, so the server publishes
// each distinct problem once.

TEST_CASE("diagnostics: identical parse diagnostics from one macro invocation collapse",
          "[diagnostics]") {
    const std::string uri = "file:///dup_diag.sv";
    const std::string src = R"SV(`define USES_MISSING(w) \
  logic [`MISSING_W-1:0] a_``w; \
  logic [`MISSING_W-1:0] b_``w; \
  logic [`MISSING_W-1:0] c_``w;

module dup_diag;
  `USES_MISSING(x)
endmodule
)SV";

    Analyzer a;
    a.open(uri, src);
    auto state = a.get_state(uri);
    REQUIRE(state != nullptr);

    const auto count_missing = [](const std::vector<ParseDiagInfo>& diags) {
        return std::count_if(diags.begin(), diags.end(), [](const ParseDiagInfo& d) {
            return d.message.find("MISSING_W") != std::string::npos;
        });
    };

    // The raw parse really does report it once per expansion.
    auto diags = state->parse_diagnostics;
    REQUIRE(count_missing(diags) > 1);

    dedup_parse_diagnostics(diags);
    CHECK(count_missing(diags) == 1);
}

TEST_CASE("diagnostics: dedup keeps distinct positions, severities and messages",
          "[diagnostics]") {
    std::vector<ParseDiagInfo> diags{
        {4, 2, 1, "same", {}},
        {4, 2, 1, "same", {}},
        {4, 2, 1, "different message", {}},
        {4, 2, 2, "same", {}},
        {4, 9, 1, "same", {}},
        {9, 2, 1, "same", {}},
    };

    dedup_parse_diagnostics(diags);

    REQUIRE(diags.size() == 5);
    // First of each duplicate group is kept, in the original order.
    CHECK(diags[0].message == "same");
    CHECK(diags[0].severity == 1);
    CHECK(diags[1].message == "different message");
    CHECK(diags[2].severity == 2);
    CHECK(diags[3].col == 9);
    CHECK(diags[4].line == 9);
}

namespace {

/// A package that `include`s its macros and then a class file using them: the
/// shape of every UVM agent, where the class file means nothing on its own.
struct IncluderTree {
    std::filesystem::path root;

    explicit IncluderTree(const std::string& tag) {
        root = std::filesystem::temp_directory_path() / ("lazyverilog-includer-" + tag);
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "inc");
        std::filesystem::create_directories(root / "rtl");
        root = std::filesystem::canonical(root);
        write(root / "inc" / "defs.svh",
              "`define ITEM_W 8\n`define ITEM_LOG(msg) $display(msg)\n");
        write(item(), item_text());
        write(root / "inc" / "orphan.svh", item_text());
        write(pkg(), pkg_text());
    }
    ~IncluderTree() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    static void write(const std::filesystem::path& path, const std::string& text) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }
    std::filesystem::path item() const { return root / "inc" / "item.svh"; }
    std::filesystem::path pkg() const { return root / "rtl" / "pkg.sv"; }
    static std::string item_text() {
        return "class item;\n"
               "  logic [`ITEM_W-1:0] data;\n"
               "  function void show();\n"
               "    `ITEM_LOG(\"x\");\n"
               "  endfunction\n"
               "endclass\n";
    }
    static std::string pkg_text() {
        return "package pkg;\n`include \"defs.svh\"\n`include \"item.svh\"\nendpackage\n";
    }
};

long unknown_macro_count(const DocumentState& state) {
    return std::count_if(state.parse_diagnostics.begin(), state.parse_diagnostics.end(),
                         [](const ParseDiagInfo& d) {
                             return d.message.find("unknown macro") != std::string::npos;
                         });
}

} // namespace

TEST_CASE("an open header parses with the macros its includer defined first",
          "[sync][includer-context]") {
    IncluderTree tree("indexed");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({tree.pkg().string()});
    a.wait_for_background_index_idle();

    const auto item_uri = uri_from_path(tree.item());
    a.open(item_uri, IncluderTree::item_text());
    const auto state = a.get_state(item_uri);
    REQUIRE(state != nullptr);
    CHECK(unknown_macro_count(*state) == 0);
    CHECK(std::none_of(state->parse_diagnostics.begin(), state->parse_diagnostics.end(),
                       [](const ParseDiagInfo& d) { return d.severity == 1; }));

    // The same text with nothing including it still reports the macros, so this
    // is the includer's context and not a blanket suppression.
    const auto orphan_uri = uri_from_path(tree.root / "inc" / "orphan.svh");
    a.open(orphan_uri, IncluderTree::item_text());
    const auto orphan = a.get_state(orphan_uri);
    REQUIRE(orphan != nullptr);
    CHECK(unknown_macro_count(*orphan) == 2);
}

TEST_CASE("a header opened before its includer gets the includer's macros once it parses",
          "[sync][includer-context]") {
    // An editor restoring a session opens the class file and the package in
    // whatever order, before any index exists.
    IncluderTree tree("open-order");
    Analyzer a;
    a.set_include_dirs({(tree.root / "inc").string()});

    const auto item_uri = uri_from_path(tree.item());
    a.enqueue_parse(item_uri, IncluderTree::item_text());
    const auto first = a.get_parsed_state(item_uri, std::chrono::seconds(10));
    REQUIRE(first != nullptr);
    REQUIRE(unknown_macro_count(*first) == 2);

    a.enqueue_parse(uri_from_path(tree.pkg()), IncluderTree::pkg_text());
    std::shared_ptr<const DocumentState> now;
    for (int i = 0; i < 500; ++i) {
        now = a.get_state(item_uri);
        if (now && now->tree && unknown_macro_count(*now) == 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(now != nullptr);
    CHECK(now->tree != nullptr);
    CHECK(unknown_macro_count(*now) == 0);
}

namespace {

/// Files under a fresh temp root, indexed from one package the way a `.f`
/// names it.
struct HeaderTree {
    std::filesystem::path root;

    explicit HeaderTree(const std::string& tag) {
        root = std::filesystem::temp_directory_path() / ("lazyverilog-hdr-" + tag);
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "inc");
        std::filesystem::create_directories(root / "src");
        root = std::filesystem::canonical(root);
    }
    ~HeaderTree() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    std::string write(const std::string& relative, const std::string& text) const {
        IncluderTree::write(root / relative, text);
        return text;
    }
    std::string uri(const std::string& relative) const { return uri_from_path(root / relative); }
    void index(Analyzer& a) const {
        a.set_project_index_publish_debounce_ms(0);
        a.set_include_dirs({(root / "inc").string()});
        a.set_extra_files({(root / "src" / "pkg.sv").string()});
        a.wait_for_background_index_idle();
    }
};

/// An inactive file -- every line skipped by a false `ifndef -- parses to an
/// end-of-file token and nothing else.
bool parses_active(const DocumentState& state) {
    return state.tree && state.tree->root().getFirstToken().kind != slang::parsing::TokenKind::EndOfFile;
}

const std::string kDrvText = "`ifndef DRV_SVH\n"
                             "`define DRV_SVH\n"
                             "class drv;\n"
                             "  logic [`M_W-1:0] x;\n"
                             "  function void f();\n"
                             "    `LOG(\"x\");\n"
                             "  endfunction\n"
                             "endclass\n"
                             "`endif\n";

void write_agent_tree(const HeaderTree& tree, bool direct_too) {
    tree.write("inc/macros.svh", "`define M_W 8\n`define LOG(x) $display(x)\n");
    tree.write("inc/agent.svh", "`ifndef AGENT_SVH\n`define AGENT_SVH\n`include \"drv.svh\"\n"
                                "class agent;\n  drv d;\nendclass\n`endif\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("src/pkg.sv", std::string("package pkg;\n`include \"macros.svh\"\n`include \"agent.svh\"\n") +
                                 (direct_too ? "`include \"drv.svh\"\n" : "") + "endpackage\n");
}

} // namespace

TEST_CASE("a guarded header included through another header and then directly stays active",
          "[sync][includer-context]") {
    // By its direct `include the package has already defined DRV_SVH, through
    // agent.svh.  Handing that to the header would skip all of it.
    HeaderTree tree("guard");
    write_agent_tree(tree, true);
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("a listed file between the package and a header does not hide the package's macros",
          "[sync][includer-context]") {
    // OpenTitan's push_pull agent: the package `include`s a sequence list,
    // which `include`s each sequence, and with every .sv listed the list has a
    // shard of its own.  Both then include the open header, and the list --
    // in the header's own directory -- was the nearer of the two, so its
    // macros were the header's: none, because the package defines them before
    // it reaches the list.  Which of the two had a shard when the header was
    // opened decided the parse, so a cold start and a warm one disagreed.
    HeaderTree tree("listed-middle");
    tree.write("inc/macros.svh", "`define M_W 8\n`define LOG(x) $display(x)\n");
    tree.write("inc/seq_list.sv", "`include \"drv.svh\"\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("src/pkg.sv", "package pkg;\n`include \"macros.svh\"\n`include \"seq_list.sv\"\n"
                             "endpackage\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({(tree.root / "src" / "pkg.sv").string(),
                       (tree.root / "inc" / "seq_list.sv").string()});
    a.wait_for_background_index_idle();
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("an open header takes the package's macros once the package's shard arrives",
          "[sync][includer-context]") {
    // core-v-verif's obi agent on a warm start: the guarded sequence list's
    // shard was there when the header was opened, the package's came after.
    // The list's macros -- only its guard -- were kept for good, because a
    // non-empty answer was never looked for again.
    HeaderTree tree("late-outer");
    tree.write("inc/macros.svh", "`define M_W 8\n`define LOG(x) $display(x)\n");
    tree.write("inc/seq_list.sv", "`ifndef SEQ_LIST_SV\n`define SEQ_LIST_SV\n"
                                  "`include \"drv.svh\"\n`endif\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("src/pkg.sv", "package pkg;\n`include \"macros.svh\"\n`include \"seq_list.sv\"\n"
                             "endpackage\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({(tree.root / "inc" / "seq_list.sv").string()});
    a.wait_for_background_index_idle();
    const auto drv_uri = tree.uri("inc/drv.svh");
    a.open(drv_uri, kDrvText);
    const auto first = a.get_state(drv_uri);
    REQUIRE(first != nullptr);
    REQUIRE(unknown_macro_count(*first) == 2);

    a.set_extra_files({(tree.root / "src" / "pkg.sv").string(),
                       (tree.root / "inc" / "seq_list.sv").string()});
    a.wait_for_background_index_idle();
    std::shared_ptr<const DocumentState> now;
    for (int i = 0; i < 500; ++i) {
        now = a.get_state(drv_uri);
        if (now && now->tree && unknown_macro_count(*now) == 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(now != nullptr);
    CHECK(now->tree != nullptr);
    CHECK(unknown_macro_count(*now) == 0);
}

TEST_CASE("an inner includer still serves a header its package reaches too deep",
          "[sync][includer-context]") {
    // The other side of the rule above: the package is tried first, but it
    // reaches the header through more headers than the walk follows, so the
    // listed file nearest the header -- which defines what the header uses --
    // must still be asked.  Dropping it lost 49 names in uvm-core.
    HeaderTree tree("deep-outer");
    tree.write("inc/l1.svh", "`include \"l2.svh\"\n");
    tree.write("inc/l2.svh", "`include \"l3.svh\"\n");
    tree.write("inc/l3.svh", "`include \"l4.sv\"\n");
    tree.write("inc/l4.sv", "`define M_W 8\n`define LOG(x) $display(x)\n`include \"drv.svh\"\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("src/pkg.sv", "package pkg;\n`include \"l1.svh\"\nendpackage\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({(tree.root / "src" / "pkg.sv").string(),
                       (tree.root / "inc" / "l4.sv").string()});
    a.wait_for_background_index_idle();
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("a bare includer does not win over the package a testbench includes",
          "[sync][includer-context]") {
    // The package is the nearest includer, and a testbench includes it; a
    // module elsewhere includes the header bare.  Trying every file no other
    // includer includes first made the bare one -- no macros -- the header's.
    HeaderTree tree("bare-outer");
    tree.write("inc/macros.svh", "`define M_W 8\n`define LOG(x) $display(x)\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("inc/pkg.sv", "`include \"macros.svh\"\npackage pkg;\n`include \"drv.svh\"\n"
                             "endpackage\n");
    tree.write("top/tb.sv", "`ifndef PKG_DONE\n`include \"pkg.sv\"\n`endif\nmodule tb; endmodule\n");
    tree.write("aaa/bare.sv", "module bare;\n`include \"drv.svh\"\nendmodule\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({(tree.root / "top" / "tb.sv").string(),
                       (tree.root / "inc" / "pkg.sv").string(),
                       (tree.root / "aaa" / "bare.sv").string()});
    a.wait_for_background_index_idle();
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("a file that includes a header bare and then its package gives the package's macros",
          "[sync][includer-context]") {
    // all.sv reaches drv.svh twice: bare first, then through the package.
    // Asked as the package's outer includer, it is the way to the package that
    // counts, not its own first `include of the header.
    HeaderTree tree("bare-then-pkg");
    tree.write("inc/macros.svh", "`define M_W 8\n`define LOG(x) $display(x)\n");
    tree.write("inc/drv.svh", kDrvText);
    tree.write("inc/pkg.sv", "`include \"macros.svh\"\npackage pkg;\n`include \"drv.svh\"\n"
                             "endpackage\n");
    tree.write("top/all.sv", "`include \"drv.svh\"\n`include \"pkg.sv\"\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({(tree.root / "top" / "all.sv").string(),
                       (tree.root / "inc" / "pkg.sv").string()});
    a.wait_for_background_index_idle();
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("a request waiting for a parse goes on when the parser gives up", "[sync]") {
    const std::string uri = "file:///tmp/gives_up.sv";
    Analyzer analyzer;
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri,
                           "module m;\nassign a = " + std::string(20000, '(') + "b;\nendmodule\n");
    CHECK(analyzer.parse_pending(uri));
    // Waits before the parse has failed, and is told when it has.
    auto waiting = std::async(std::launch::async, [&] {
        return analyzer.get_parsed_state(uri, std::chrono::seconds(30));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    analyzer.set_parse_paused(false);
    // Long before its limit; the time only bounds a failure.
    REQUIRE(waiting.wait_for(std::chrono::seconds(15)) == std::future_status::ready);
    CHECK(analyzer.parse_failed(uri));
    CHECK_FALSE(analyzer.parse_pending(uri));
    CHECK_FALSE(waiting.get()->tree);

    // One that asks after the failure does not wait at all.
    auto late = std::async(std::launch::async, [&] {
        return analyzer.get_parsed_state(uri, std::chrono::seconds(30));
    });
    CHECK(late.wait_for(std::chrono::seconds(15)) == std::future_status::ready);
}

// A directory by the name the server has for it: macOS's temporary directory
// is behind a symbolic link.
static std::filesystem::path temp_dir(const char* name) {
    return normalize_filesystem_path(std::filesystem::temp_directory_path() / name);
}

// A reparse and an edit come from two threads, and the text is installed under
// another lock than the queue has.
TEST_CASE("an edit that lands while a reparse is queued is parsed", "[sync]") {
    const auto dir = temp_dir("lost_edit");
    const std::string uri = uri_from_path((dir / "a.sv").string());
    Analyzer analyzer;
    analyzer.open(uri, "module m;\nendmodule\n");
    analyzer.set_parse_paused(true);
    int enqueued = 0;
    analyzer.set_parse_enqueue_hook_for_testing([&] {
        if (enqueued++ == 0)
            analyzer.enqueue_parse(uri, "module edited;\nendmodule\n");
    });
    analyzer.reparse_open_documents_under(dir);
    REQUIRE(enqueued == 2);
    analyzer.set_parse_paused(false);

    const auto state = analyzer.get_parsed_state(uri, std::chrono::seconds(10));
    REQUIRE(state);
    CHECK(state->tree);
    CHECK(state->text == "module edited;\nendmodule\n");
}

// The buffers to parse again are listed first and queued after: a parse that
// ends in between was of the same text, with the inputs from before.
TEST_CASE("a parse that ends while a reparse is asked for does not cancel it", "[sync]") {
    const std::string text = "module m;\nendmodule\n";
    const auto dir = temp_dir("reparse_twice");
    const std::string uris[] = {uri_from_path((dir / "a.sv").string()),
                                uri_from_path((dir / "b.sv").string())};
    Analyzer analyzer;
    for (const auto& uri : uris)
        analyzer.open(uri, text);
    analyzer.set_parse_paused(true);
    int enqueued = 0;
    analyzer.set_parse_enqueue_hook_for_testing([&] {
        if (enqueued++ == 0) // the one not queued yet
            analyzer.open(analyzer.parse_pending(uris[0]) ? uris[1] : uris[0], text);
    });
    analyzer.reparse_open_documents_under(dir);
    CHECK(enqueued == 2);
    for (const auto& uri : uris)
        CHECK(analyzer.parse_pending(uri));
}

// What is queued is the buffer, not a text of it.
TEST_CASE("a queued parse does not bring back a text that open() replaced", "[sync]") {
    const std::string uri = "file:///tmp/lost_edit/b.sv";
    Analyzer analyzer;
    analyzer.set_parse_paused(true);
    std::atomic<int> parsed{0};
    analyzer.set_parse_complete_callback([&](const std::string&) { ++parsed; });
    analyzer.enqueue_parse(uri, "module old;\nendmodule\n");
    analyzer.open(uri, "module opened;\nendmodule\n");
    const std::string last = "file:///tmp/lost_edit/c.sv";
    analyzer.set_parse_paused(false);
    analyzer.enqueue_parse(last, "module c;\nendmodule\n");
    REQUIRE(analyzer.wait_until_read(std::chrono::seconds(10)));
    CHECK(parsed == 1);
    CHECK(analyzer.get_state(uri)->text == "module opened;\nendmodule\n");
}

// stop() closes every way to start a thread, also one no thread has used yet:
// a worker started behind it is still joinable when the destructor runs, and
// std::terminate() ends the process.
TEST_CASE("a stopped analyzer starts no parse worker", "[sync][lifecycle]") {
    Analyzer a;
    a.stop();
    a.enqueue_parse("file:///stopped.sv", "module m; endmodule\n");
    SUCCEED();
}

TEST_CASE("a stopped analyzer starts no indexer", "[sync][lifecycle]") {
    HeaderTree tree("stopped");
    tree.write("src/m.sv", "module m; endmodule\n");
    std::atomic<int> parsed{0};
    Analyzer a;
    a.set_background_index_hook_for_testing([&](const std::string&, bool) { ++parsed; });
    a.stop();
    a.set_extra_files({(tree.root / "src" / "m.sv").string()});
    // Nobody will do the work, so nobody waits for it.
    a.wait_for_background_index_idle();
    CHECK(parsed == 0);
}

TEST_CASE("stopping while a publish finds an open header its includer does not start a parse",
          "[sync][includer-context]") {
    // The publish that installs the package's shard asks the open header to
    // parse again.  If that ran while stop() was joining the indexers, after
    // the parse worker was joined, it started a new one, and the destructor
    // found it still joinable: std::terminate.  With the header opened and not
    // edited yet, that worker is the first one.
    HeaderTree tree("stop-race");
    tree.write("inc/m.svh", "`define T int\n");
    tree.write("inc/h.svh", "`T x;\n");
    tree.write("src/pkg.sv", "`include \"m.svh\"\npackage p;\n`include \"h.svh\"\nendpackage\n");
    for (int i = 0; i < 6; ++i) {
        std::atomic<bool> installing{false};
        auto a = std::make_unique<Analyzer>();
        a->set_project_index_install_hook_for_testing([&] {
            installing = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        });
        if (i % 2 == 0)
            a->open(tree.uri("inc/h.svh"), "`T x;\n");
        else
            a->enqueue_parse(tree.uri("inc/h.svh"), "`T x;\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        a->set_project_index_publish_debounce_ms(0);
        a->set_include_dirs({(tree.root / "inc").string()});
        a->set_extra_files({(tree.root / "src" / "pkg.sv").string()});
        while (!installing)
            std::this_thread::yield();
        a->stop();
        a.reset();
    }
    SUCCEED();
}

TEST_CASE("a header included only through another header gets the package's macros",
          "[sync][includer-context]") {
    HeaderTree tree("nested");
    write_agent_tree(tree, false);
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/drv.svh"), kDrvText);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    CHECK(parses_active(*state));
    CHECK(unknown_macro_count(*state) == 0);
}

namespace {

/// The body of @p name as the open header's tree sees it; empty when undefined.
std::string macro_seen(const DocumentState& state, std::string_view name) {
    for (const auto* def : state.tree->getDefinedMacros()) {
        if (def->name.valueText() == name)
            return def->toString();
    }
    return {};
}

} // namespace

TEST_CASE("a macro the includer `undef's before the `include is not handed to the header",
          "[sync][includer-context]") {
    // pkg.sv defines W and U, then agent.svh -- before it reaches drv.svh --
    // `undef's U and redefines W.  The table carried into agent.svh's prefix
    // kept U, so drv.svh parsed with a macro no includer has at that point.
    HeaderTree tree("undef");
    tree.write("inc/macros.svh", "`define W 4\n`define U 1\n");
    tree.write("inc/agent.svh", "`undef U\n`undef W\n`define W 16\n`include \"drv.svh\"\n");
    const auto drv = tree.write("inc/drv.svh", "class drv;\n"
                                               "  logic [`W-1:0] d;\n"
                                               "`ifdef U\n  int u_seen;\n`endif\n"
                                               "endclass\n");
    tree.write("src/pkg.sv",
               "package pkg;\n`include \"macros.svh\"\n`include \"agent.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/drv.svh"), drv);
    const auto state = a.get_state(tree.uri("inc/drv.svh"));
    REQUIRE(state != nullptr);
    REQUIRE(state->tree != nullptr);
    CHECK(macro_seen(*state, "U").empty());
    CHECK(macro_seen(*state, "W").find("16") != std::string::npos);
}

TEST_CASE("a header's own `define wins over the includer's", "[sync][includer-context]") {
    // slang gives a predefine precedence over a later `define of the same name,
    // so passing the includer's W would silently replace the header's.
    HeaderTree tree("redef");
    tree.write("inc/defs.svh", "`define W 4\n");
    const auto item = tree.write("inc/item.svh", "`define W 16\nclass item;\n  logic [`W-1:0] d;\nendclass\n");
    tree.write("src/pkg.sv", "package pkg;\n`include \"defs.svh\"\n`include \"item.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/item.svh"), item);
    const auto state = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(state != nullptr);
    REQUIRE(state->tree != nullptr);
    std::string w;
    for (const auto* def : state->tree->getDefinedMacros()) {
        if (def->name.valueText() == "W")
            w = def->toString();
    }
    CHECK(w.find("16") != std::string::npos);
}

TEST_CASE("an open header is handed only the includer macros it uses",
          "[sync][includer-context]") {
    // All of UVM is ~280 KB of `define to lex on every keystroke; a class file
    // uses a few of them, and whatever those use in turn.
    HeaderTree tree("filter");
    tree.write("inc/defs.svh", "`define WIDTH 8\n"
                               "`define DECL(n) logic [`WIDTH-1:0] n;\n"
                               "`define UNUSED_ONE 1\n"
                               "`define RUN(F) `F(x)\n"
                               "`define ITEM_ADD(v) v = v + 1;\n");
    const auto item = tree.write("inc/item.svh", "class item;\n"
                                                 "  `DECL(a)\n"
                                                 "  logic [7:0] x;\n"
                                                 "  function void f();\n"
                                                 "    `RUN(ITEM_ADD)\n"
                                                 "  endfunction\n"
                                                 "endclass\n");
    tree.write("src/pkg.sv", "package pkg;\n`include \"defs.svh\"\n`include \"item.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/item.svh"), item);
    const auto state = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(state != nullptr);
    REQUIRE(state->includer_predefine != nullptr);
    const auto& predefine = *state->includer_predefine;
    CHECK(predefine.find("`define DECL") != std::string::npos);
    // Used only by DECL's body.
    CHECK(predefine.find("`define WIDTH") != std::string::npos);
    CHECK(predefine.find("UNUSED_ONE") == std::string::npos);
    // Named only by RUN's argument: slang asks for it, and gets it.
    CHECK(predefine.find("`define ITEM_ADD") != std::string::npos);
    CHECK(unknown_macro_count(*state) == 0);

    // A keystroke that uses no new macro keeps the same predefine.
    a.change(tree.uri("inc/item.svh"), item + "\n");
    const auto edited = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(edited != nullptr);
    CHECK(edited->includer_predefine == state->includer_predefine);
}

TEST_CASE("a header that includes itself is not reparsed forever", "[sync][includer-context]") {
    // It is in its own include list, which made it look like a header with an
    // includer nobody had looked at -- after every parse, its own included.
    HeaderTree tree("self");
    const std::string text = "`ifndef SELF_SVH\n`define SELF_SVH\n`include \"self.svh\"\n"
                             "class self_c;\nendclass\n`endif\n";
    tree.write("inc/self.svh", text);
    Analyzer a;
    a.set_include_dirs({(tree.root / "inc").string()});
    const auto uri = tree.uri("inc/self.svh");
    a.enqueue_parse(uri, text);
    REQUIRE(a.get_parsed_state(uri, std::chrono::seconds(10)) != nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto before = a.get_state(uri);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto after = a.get_state(uri);
    REQUIRE(before != nullptr);
    CHECK(after == before);
}
namespace {

/// The text of the definition of @p name the parse of @p state ended with.
std::string defined_macro(const DocumentState& state, std::string_view name) {
    std::string text;
    for (const auto* def : state.tree->getDefinedMacros()) {
        if (def->name.valueText() == name)
            text = def->toString();
    }
    return text;
}

} // namespace

TEST_CASE("a header's own include sees the includer's macros its conditions test",
          "[sync][includer-context]") {
    // item.svh never names FEATURE; sub.svh, which it includes, tests it.
    HeaderTree tree("subif");
    tree.write("inc/defs.svh", "`define FEATURE\n");
    tree.write("inc/sub.svh", "`ifdef FEATURE\n`define W2 8\n`else\n`define W2 2\n`endif\n");
    const auto item = tree.write("inc/item.svh", "`include \"sub.svh\"\nclass item;\n  logic [`W2-1:0] d;\nendclass\n");
    tree.write("src/pkg.sv", "package pkg;\n`include \"defs.svh\"\n`include \"item.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/item.svh"), item);
    const auto state = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(state != nullptr);
    REQUIRE(state->tree != nullptr);
    CHECK(defined_macro(*state, "W2").find('8') != std::string::npos);

    // Known from the first parse on: a keystroke parses once, with the same input.
    a.change(tree.uri("inc/item.svh"), item + "\n");
    const auto edited = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(edited != nullptr);
    CHECK(edited->includer_predefine == state->includer_predefine);
}

TEST_CASE("an includer's value wins over a header's `ifndef default", "[sync][includer-context]") {
    // `ifndef BUS_AW `define BUS_AW 32 is a default for when nobody set it; the
    // package did.  The include guard around it is still the header's own.
    HeaderTree tree("dflt");
    tree.write("inc/defs.svh", "`define BUS_AW 16\n");
    const auto item = tree.write("inc/item.svh", "`ifndef ITEM_SVH\n`define ITEM_SVH\n"
                                                 "`ifndef BUS_AW\n`define BUS_AW 32\n`endif\n"
                                                 "class item;\n  logic [`BUS_AW-1:0] a;\nendclass\n"
                                                 "`endif\n");
    tree.write("src/pkg.sv", "package pkg;\n`include \"defs.svh\"\n`include \"item.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/item.svh"), item);
    const auto state = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(state != nullptr);
    REQUIRE(state->includer_predefine != nullptr);
    CHECK(state->includer_predefine->find("`define BUS_AW") != std::string::npos);
    CHECK(state->includer_predefine->find("ITEM_SVH") == std::string::npos);
    CHECK(parses_active(*state));
    CHECK(defined_macro(*state, "BUS_AW").find("32") == std::string::npos);
}

TEST_CASE("a `line directive leaves includer macros and parse errors on their real lines",
          "[sync][includer-context][line]") {
    IncluderTree tree("line-directive");
    const auto defs = tree.root / "inc" / "defs.svh";
    IncluderTree::write(defs, "// first\n"
                              "`line 500 \"elsewhere.sv\" 0\n"
                              "`define ITEM_W 8\n"
                              "`define ITEM_LOG(msg) $display(msg)\n");
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({tree.pkg().string()});
    a.wait_for_background_index_idle();

    // ITEM_W reaches this buffer only through the includer's predefine text.
    const auto item_uri = uri_from_path(tree.item());
    a.open(item_uri, IncluderTree::item_text());
    const auto state = a.get_state(item_uri);
    REQUIRE(state != nullptr);
    CHECK(unknown_macro_count(*state) == 0);
    const auto def = a.definition_of(item_uri, 1, 11);
    REQUIRE(def.has_value());
    CHECK(def->uri == uri_from_path(defs));
    CHECK(def->line == 2);

    const auto bad_uri = uri_from_path(tree.root / "rtl" / "bad.sv");
    a.open(bad_uri, "module bad;\n"
                    "`line 100 \"gen.sv\" 0\n"
                    "  logic x\n"
                    "endmodule\n");
    const auto bad = a.get_state(bad_uri);
    REQUIRE(bad != nullptr);
    REQUIRE_FALSE(bad->parse_diagnostics.empty());
    CHECK(bad->parse_diagnostics.front().line == 2);
}

TEST_CASE("doc sync: an unterminated include name keeps its last character", "[sync]") {
    // slang stripped a closing quote that was not there, splitting the emoji:
    // the "could not open" message was invalid UTF-8 JSON, and MinGW's
    // std::filesystem::path threw on the name (found by the nightly fuzz).
    Analyzer a;
    const std::string text = "package p;\n  `include \"a\xF0\x9F\x98\x80\nendpackage\n";
    a.open(kUri, text);
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    bool quoted_whole_name = false;
    for (const auto& d : state->parse_diagnostics) {
        INFO(d.message);
        CHECK(is_valid_utf8(d.message));
        if (d.message.find("'a\xF0\x9F\x98\x80'") != std::string::npos)
            quoted_whole_name = true;
    }
    CHECK(quoted_whole_name);
}

TEST_CASE("doc sync: a macro argument concat that joins nothing parses", "[sync]") {
    // slang re-lexed a + `b into the same two tokens but counted `b as a new
    // macro, so argument expansion of `A(7a`b) never ended and memory grew
    // without bound (found by the nightly fuzz; slang issue #2207).
    Analyzer a;
    a.open(kUri, "`define A(n) n\nmodule m;\n`A(7a`b)\nendmodule\n");
    const auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    CHECK_FALSE(state->parse_diagnostics.empty());
}

TEST_CASE("doc sync: an unconvertible include name is reported, not thrown", "[sync]") {
    // Windows' std::filesystem::path throws on a name that does not convert;
    // slang's readHeader is patched to report it as an unopened include.
    // Covers MinGW only: Linux and MSVC under CP1252 convert the name.
    Analyzer a;
    const std::string text = "package p;\n  `include \"caf\xE9.svh\"\n  `include \"b\nendpackage\n";
    a.open(kUri, text);
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    REQUIRE(state->tree != nullptr);
    bool quoted_b = false;
    for (const auto& d : state->parse_diagnostics) {
        INFO(d.message);
        if (d.message.find("'b'") != std::string::npos)
            quoted_b = true;  // a one-character unterminated name is still a name
    }
    CHECK(quoted_b);
}

TEST_CASE("doc sync: an unconvertible `line file name does not abort the parse", "[sync]") {
    // The SV octal escape puts a lone 0xE9 into the name from valid UTF-8 text.
    // MinGW's std::filesystem::path throws on it in slang's addLineDirective,
    // which is patched to keep the line mapping under the file's own name.
    // Covers MinGW only: Linux and MSVC under CP1252 convert the name.
    Analyzer a;
    const std::string text = "`line 100 \"caf\\351.sv\" 0\nmodule m; endmodule\n";
    a.open(kUri, text);
    auto state = a.get_state(kUri);
    REQUIRE(state != nullptr);
    REQUIRE(state->tree != nullptr);
    const auto loc = state->tree->root().getFirstToken().location();
    CHECK(state->tree->sourceManager().getLineNumber(loc) == 100);
}


TEST_CASE("the macros an open header is handed are each of the file that defines them",
          "[sync][includer-context]") {
    HeaderTree tree("filter-files");
    tree.write("inc/one.svh", "`define ONE(n) logic n;\n");
    tree.write("inc/two.svh", "\n\n`define TWO(n) logic n;\n");
    const auto item = tree.write("inc/item.svh", "class item;\n  `ONE(a)\n  `TWO(b)\nendclass\n");
    tree.write("src/pkg.sv", "package pkg;\n`include \"one.svh\"\n`include \"two.svh\"\n"
                             "`include \"item.svh\"\nendpackage\n");
    Analyzer a;
    tree.index(a);
    a.open(tree.uri("inc/item.svh"), item);
    const auto state = a.get_state(tree.uri("inc/item.svh"));
    REQUIRE(state != nullptr);
    const auto& index = get_dynamic_index(*state);
    std::map<std::string, std::pair<std::string, int>> at;
    for (const auto& macro : index.macros)
        at[macro.name] = {index.source_uri(macro.file_id), macro.line};
    CHECK(at["ONE"] == std::pair{tree.uri("inc/one.svh"), 1});
    CHECK(at["TWO"] == std::pair{tree.uri("inc/two.svh"), 3});
}

// The background indexer parses an open buffer too, and may be first with the
// text of an edit.  That edit has its parse then, as from the parse worker.
TEST_CASE("an edit first parsed by the background indexer is announced", "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_first_parse";
    std::filesystem::create_directories(dir);
    const auto header = (dir / "defs.svh").string(), user = (dir / "user.sv").string();
    std::ofstream(header) << "`define NAME old_name\n";
    std::ofstream(user) << "`include \"defs.svh\"\nmodule `NAME;\nendmodule\n";
    const auto uri = uri_from_path(header), user_uri = uri_from_path(user);

    Analyzer analyzer;
    std::atomic<int> announced{0};
    analyzer.set_parse_complete_callback([&](const std::string& of) { announced += of == uri; });
    analyzer.open(user_uri, "`include \"defs.svh\"\nmodule `NAME;\nendmodule\n");
    analyzer.open(uri, "`define NAME old_name\n");
    const auto user_has = [&](const char* name) {
        const auto state = analyzer.get_state(user_uri);
        return state->tree && state->tree->root().toString().find(name) != std::string::npos;
    };

    analyzer.set_parse_paused(true);
    const std::string edited = "`define NAME new_name\n";
    analyzer.enqueue_parse(uri, edited);
    // Somebody waits for the parse before it comes from the other side.
    std::atomic<bool> waiting{false};
    std::thread waiter([&] {
        waiting = true;
        const auto state = analyzer.get_parsed_state(uri, std::chrono::seconds(60));
        CHECK((state && state->tree && state->text == edited));
    });
    while (!waiting)
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto start = std::chrono::steady_clock::now();
    analyzer.set_extra_files({header});
    waiter.join();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(30));
    CHECK_FALSE(analyzer.parse_pending(uri));

    // The parse worker still holds what follows from it, so nobody is told that
    // everything is read.
    CHECK(announced == 0);
    CHECK_FALSE(analyzer.wait_until_read(std::chrono::milliseconds(20)));
    analyzer.set_parse_paused(false);
    REQUIRE(analyzer.wait_until_read(std::chrono::seconds(60)));
    CHECK(announced == 1);
    CHECK(analyzer.get_state(uri)->text == edited);
    // The file that includes it was parsed again.
    CHECK(user_has("new_name"));
    std::filesystem::remove_all(dir);
}

// Only an edit or a close ends the announcement of an edit, not one more parse
// of its text.
TEST_CASE("an edit the background indexer parses twice is announced", "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_second_parse";
    std::filesystem::create_directories(dir);
    const auto header = (dir / "defs.svh").string(), user = (dir / "user.sv").string();
    std::ofstream(header) << "`define NAME old_name\n";
    const std::string user_text = "`include \"defs.svh\"\nmodule `NAME;\nendmodule\n";
    std::ofstream(user) << user_text;
    const auto uri = uri_from_path(header), user_uri = uri_from_path(user);

    Analyzer analyzer;
    std::atomic<int> announced{0};
    analyzer.set_parse_complete_callback([&](const std::string& of) { announced += of == uri; });
    analyzer.open(user_uri, user_text);
    analyzer.open(uri, "`define NAME old_name\n");

    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, "`define NAME new_name\n");
    analyzer.set_extra_files({header});
    const auto first = analyzer.get_parsed_state(uri, std::chrono::seconds(60));
    REQUIRE((first && first->tree));
    analyzer.refresh_changed_extra_files({header});
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (analyzer.get_state(uri) == first && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(analyzer.get_state(uri) != first);

    analyzer.set_parse_paused(false);
    REQUIRE(analyzer.wait_until_read(std::chrono::seconds(60)));
    CHECK(announced == 1);
    const auto state = analyzer.get_state(user_uri);
    REQUIRE(state->tree);
    CHECK(state->tree->root().toString().find("new_name") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("closing a buffer the background indexer parsed first leaves nothing to wait for",
          "[sync]") {
    const auto file = (temp_dir("first_parse_closed") / "a.sv").string();
    const std::string uri = uri_from_path(file);
    Analyzer analyzer;
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(uri, "module m;\nendmodule\n");
    analyzer.set_extra_files({file});
    REQUIRE(analyzer.get_parsed_state(uri, std::chrono::seconds(60))->tree);
    analyzer.close(uri);
    CHECK(analyzer.wait_until_read(std::chrono::seconds(60)));
}

TEST_CASE("an edit whose parse failed is announced when the background indexer parses it",
          "[sync]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_failed_parse";
    std::filesystem::create_directories(dir);
    const auto header = (dir / "deep.svh").string(), file = (dir / "a.sv").string();
    std::ofstream(header) << "assign a = " + std::string(20000, '(') + "b;\n";
    const std::string text = "module m;\n`include \"deep.svh\"\nendmodule\n";
    std::ofstream(file) << text;
    const auto uri = uri_from_path(file);

    Analyzer analyzer;
    std::atomic<int> announced{0};
    analyzer.set_parse_complete_callback([&](const std::string& of) { announced += of == uri; });
    analyzer.enqueue_parse(uri, text);
    REQUIRE(analyzer.wait_until_read(std::chrono::seconds(60)));
    REQUIRE(analyzer.parse_failed(uri));
    // One more parse, so that the parse worker is done with the failed one.
    const auto next = uri_from_path((dir / "next.sv").string());
    analyzer.enqueue_parse(next, "module next;\nendmodule\n");
    REQUIRE(analyzer.get_parsed_state(next, std::chrono::seconds(60))->tree);
    REQUIRE(announced == 0);

    std::ofstream(header) << "assign a = b;\n";
    analyzer.set_extra_files({file});
    CHECK(analyzer.wait_until_read(std::chrono::seconds(60)));
    CHECK(analyzer.get_state(uri)->tree);
    CHECK(announced == 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a `define in a comment or string of a header does not hide the includer's macro",
          "[sync][includer-context]") {
    const std::string text = "// `define ITEM_W 8  is set by the includer\n"
                             "/* `undef ITEM_LOG */\n"
                             "localparam string s = \"`define ITEM_W 8\";\n" +
                             IncluderTree::item_text();
    IncluderTree tree("commented");
    IncluderTree::write(tree.item(), text);
    Analyzer a;
    a.set_project_index_publish_debounce_ms(0);
    a.set_include_dirs({(tree.root / "inc").string()});
    a.set_extra_files({tree.pkg().string()});
    a.wait_for_background_index_idle();

    const auto item_uri = uri_from_path(tree.item());
    a.open(item_uri, text);
    const auto state = a.get_state(item_uri);
    REQUIRE(state != nullptr);
    CHECK(unknown_macro_count(*state) == 0);
}

TEST_CASE("doc sync: a \\r of its own ends no line", "[sync]") {
    // An editor shows it in its line; slang took it for a line end, and a place in the
    // lines below was looked up one line off.
    for (const std::string stray : {"// one\r// two\n", "  \r\r\n", "/* a\r b */\n"}) {
        CAPTURE(stray);
        Analyzer a;
        a.open(kUri, stray + "module m;\n  logic [7:0] aa;\n  logic [3:0] bb;\n"
                             "  assign aa = bb;\nendmodule\n");
        const auto at = a.definition_of(kUri, 4, 14);
        REQUIRE(at);
        CHECK(at->line == 3);
        const auto hover = a.symbol_at(kUri, 4, 14);
        REQUIRE(hover);
        CHECK(hover->detail == "logic [3:0]");
        CHECK(a.find_references(kUri, 4, 14, true).size() == 2);
    }
}

TEST_CASE("doc sync: a byte that is not UTF-8 takes nothing along", "[sync]") {
    // The Korean word in EUC-KR: its last byte promised slang another one, so a `*` or a
    // quote behind it was gone, and with it the rest of the file.
    const std::string word = "\xC7\xD1\xB1\xDB";
    for (const auto& line : {"/* " + word + "*/", "// " + word, "string s = \"" + word + "\";"}) {
        CAPTURE(line);
        Analyzer a;
        a.open(kUri, "module m;\n  " + line + "\n  logic aa;\nendmodule\n");
        const auto state = a.get_state(kUri);
        REQUIRE(state);
        for (const auto& each : state->parse_diagnostics)
            CHECK(each.severity != 1);
        CHECK(a.find_references(kUri, 2, 8, true).size() == 1);
    }
}
