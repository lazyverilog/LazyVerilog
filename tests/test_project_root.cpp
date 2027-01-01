#include "design_units.hpp"
#include "analyzer.hpp"
#include "background_compiler.hpp"
#include "features/autoinst.hpp"
#include "features/autowire.hpp"
#include "features/code_action.hpp"
#include "features/completion.hpp"
#include "features/connect.hpp"
#include "features/inlay_hints.hpp"
#include "features/lint.hpp"
#include "features/rename.hpp"
#include "features/rtl_tree.hpp"
#include "features/signature_help.hpp"
#include "index_cache.hpp"
#include "project_root.hpp"
#include "string_utils.hpp"
#include "scaling.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <map>
#include <set>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {

/// Unique directory per test, removed on scope exit.
struct TempTree {
    fs::path root;

    explicit TempTree(const std::string& name) {
        // Named, not randomized, matching the TempDir idiom in
        // tests/test_index_cache.cpp: remove_all() first is what makes a rerun
        // after a crashed run behave like a fresh one.
        root = fs::temp_directory_path() / ("lazyverilog-project-root-" + name);
        fs::remove_all(root);
        fs::create_directories(root);
        // The temp directory is a symlink on macOS (/var -> /private/var), and
        // the resolver normalizes what it is handed.  Comparing against an
        // unresolved path would fail there for a reason that has nothing to do
        // with the lookup.
        root = fs::canonical(root);
    }
    ~TempTree() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    TempTree(const TempTree&) = delete;
    TempTree& operator=(const TempTree&) = delete;

    fs::path dir(const std::string& relative) const {
        auto path = root / relative;
        fs::create_directories(path);
        return path;
    }

    fs::path write(const std::string& relative, std::string_view contents = "") const {
        auto path = root / relative;
        fs::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out << contents;
        return path;
    }
};

} // namespace

TEST_CASE("a file finds the lazyverilog.toml above it", "[project-root]") {
    TempTree tree("basic");
    tree.write("lazyverilog.toml", "[design]\n");
    auto source = tree.write("rtl/core/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;
    auto info = resolver.project_info(source);

    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
}

TEST_CASE("the nearest lazyverilog.toml wins over one higher up", "[project-root]") {
    // The case Neovim's marker-order resolution gets wrong: a `.git` at the top
    // of a monorepo outranks a nearer config, and the sub-project is served the
    // wrong one -- or none.  Proximity is the whole point of walking up.
    TempTree tree("nearest");
    tree.write("lazyverilog.toml", "[design]\n");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    auto source = tree.write("chip_a/rtl/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;
    auto info = resolver.project_info(source);

    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root / "chip_a");
}

TEST_CASE("two files in one session resolve to different roots", "[project-root]") {
    // The reason the resolver answers per file rather than once per session.
    TempTree tree("multi");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a; endmodule\n");
    auto b = tree.write("chip_b/rtl/b.sv", "module b; endmodule\n");

    ProjectRootResolver resolver;

    CHECK(resolver.project_info(a)->source_root == tree.root / "chip_a");
    CHECK(resolver.project_info(b)->source_root == tree.root / "chip_b");
}

TEST_CASE("no config anywhere above is nullopt, not a guessed root", "[project-root]") {
    // Substituting the file's own directory here is what puts a .cache
    // directory next to whatever file the user happened to open.  The caller
    // needs to be able to tell "no project" from "project rooted here".
    TempTree tree("none");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;

    CHECK_FALSE(resolver.project_info(source).has_value());
}

TEST_CASE("a directory resolves like a file in it", "[project-root]") {
    TempTree tree("dir");
    tree.write("lazyverilog.toml", "[design]\n");
    auto dir = tree.dir("rtl/core");

    ProjectRootResolver resolver;
    auto info = resolver.project_info(dir);

    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
}

TEST_CASE("a directory holding the marker is its own root", "[project-root]") {
    TempTree tree("self");
    tree.write("lazyverilog.toml", "[design]\n");

    ProjectRootResolver resolver;
    auto info = resolver.project_info(tree.root);

    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
}

TEST_CASE("a file that does not exist still resolves", "[project-root]") {
    // didOpen can arrive for a buffer that was never written, and an indexer
    // can be handed a path from a filelist that is stale.  Neither should be
    // answered "no project" when the config above it is plainly there.
    TempTree tree("missing");
    tree.write("lazyverilog.toml", "[design]\n");

    ProjectRootResolver resolver;
    auto info = resolver.project_info(tree.root / "rtl" / "never_written.sv");

    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
}

TEST_CASE("a directory named lazyverilog.toml is not a root", "[project-root]") {
    // is_regular_file, not exists: a directory with that name would otherwise
    // root the project somewhere load_config() can never read.
    TempTree tree("dirmarker");
    tree.dir("lazyverilog.toml");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;

    CHECK_FALSE(resolver.project_info(source).has_value());
}

TEST_CASE("invalidate picks up a config created after a miss was cached",
          "[project-root]") {
    // The negative cache is what makes a deep miss affordable, so this is the
    // path that has to work when the client reports a new config: the answer
    // has to change without waiting out the freshness window.
    TempTree tree("invalidate");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;
    REQUIRE_FALSE(resolver.project_info(source).has_value());

    tree.write("lazyverilog.toml", "[design]\n");
    CHECK_FALSE(resolver.project_info(source).has_value()); // still the cached miss

    resolver.invalidate();
    auto info = resolver.project_info(source);
    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
}

TEST_CASE("an empty path resolves to nothing", "[project-root]") {
    ProjectRootResolver resolver;
    CHECK_FALSE(resolver.project_info({}).has_value());
}

TEST_CASE("the user cache directory follows the platform convention",
          "[project-root]") {
    auto dir = user_cache_directory();

#if defined(_WIN32)
    // LOCALAPPDATA is set for any interactive Windows session; CI runners have
    // it too.  Nothing to assert about its value beyond it being absolute.
    if (dir)
        CHECK(dir->is_absolute());
#elif defined(__APPLE__)
    if (std::getenv("HOME") != nullptr) {
        REQUIRE(dir.has_value());
        CHECK(dir->filename() == "Caches");
        CHECK(dir->parent_path().filename() == "Library");
    }
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME");
        xdg != nullptr && *xdg != '\0' && fs::path(xdg).is_absolute()) {
        REQUIRE(dir.has_value());
        CHECK(*dir == fs::path(xdg));
    } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        REQUIRE(dir.has_value());
        CHECK(*dir == fs::path(home) / ".cache");
    }
#endif
}

// ── IndexCacheStorage ────────────────────────────────────────────────────────
//
// The point of the storage manager is that ONE index serves files from several
// projects, each writing shards beside its own lazyverilog.toml.  These tests
// assert where a shard actually lands, because that is the whole user-visible
// behaviour: "a .cache directory appeared somewhere I did not expect" is how
// the old editor-decided root was noticed in the first place.

TEST_CASE("a shard lands beside its own project's config", "[project-root][storage]") {
    TempTree tree("storage-basic");
    tree.write("lazyverilog.toml", "[design]\n");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    IndexCacheStorage storage(resolver);

    const IndexCache* cache = storage.for_uri(uri_from_path(source));
    REQUIRE(cache != nullptr);
    CHECK(cache->directory() == tree.root / ".cache" / "lazyverilog" / "index");
}

TEST_CASE("files from two projects get two cache directories",
          "[project-root][storage]") {
    TempTree tree("storage-multi");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a; endmodule\n");
    auto b = tree.write("chip_b/rtl/b.sv", "module b; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    IndexCacheStorage storage(resolver);

    const IndexCache* cache_a = storage.for_uri(uri_from_path(a));
    const IndexCache* cache_b = storage.for_uri(uri_from_path(b));

    REQUIRE(cache_a != nullptr);
    REQUIRE(cache_b != nullptr);
    CHECK(cache_a->directory() == tree.root / "chip_a" / ".cache" / "lazyverilog" / "index");
    CHECK(cache_b->directory() == tree.root / "chip_b" / ".cache" / "lazyverilog" / "index");
    CHECK(storage.opened().size() == 2);
}

TEST_CASE("two files in one project share one cache object",
          "[project-root][storage]") {
    // Not just the same directory -- the same object.  A cache opened per file
    // would create the directory and stat the .gitignore once per indexed file,
    // which on a shared filesystem is the cost this manager exists to avoid.
    TempTree tree("storage-share");
    tree.write("lazyverilog.toml", "[design]\n");
    auto a = tree.write("rtl/a.sv", "module a; endmodule\n");
    auto b = tree.write("rtl/sub/b.sv", "module b; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    IndexCacheStorage storage(resolver);

    CHECK(storage.for_uri(uri_from_path(a)) == storage.for_uri(uri_from_path(b)));
    CHECK(storage.opened().size() == 1);
}

TEST_CASE("a file in no project falls back to the user cache directory",
          "[project-root][storage]") {
    TempTree tree("storage-fallback");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    IndexCacheStorage storage(resolver);

    const IndexCache* cache = storage.for_uri(uri_from_path(source));

    auto base = user_cache_directory();
    if (!base) {
        // No HOME (or LOCALAPPDATA): running uncached is the documented answer.
        CHECK(cache == nullptr);
        return;
    }

    REQUIRE(cache != nullptr);
    CHECK(cache->directory() == *base / "lazyverilog" / "index");
    // The thing this replaces: nothing was written next to the opened file.
    CHECK_FALSE(std::filesystem::exists(tree.root / ".cache"));
    CHECK_FALSE(std::filesystem::exists(tree.root / "rtl" / ".cache"));
}

TEST_CASE("the project cache is gitignored and the fallback is not",
          "[project-root][storage]") {
    // Inside a repo the directory would otherwise show up in git status for
    // everyone who runs the server; the user's own cache directory is in no
    // repository and a .gitignore there is litter.
    TempTree tree("storage-gitignore");
    tree.write("lazyverilog.toml", "[design]\n");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    IndexCacheStorage storage(resolver);

    const IndexCache* cache = storage.for_uri(uri_from_path(source));
    REQUIRE(cache != nullptr);
    CHECK(std::filesystem::is_regular_file(cache->directory() / ".gitignore"));

    if (auto base = user_cache_directory()) {
        auto fallback = *base / "lazyverilog" / "index";
        std::error_code ec;
        const bool existed_before = std::filesystem::exists(fallback, ec);
        if (!existed_before) {
            TempTree orphan_tree("storage-gitignore-orphan");
            auto orphan = orphan_tree.write("a.sv", "module a; endmodule\n");
            IndexCacheStorage fallback_storage(std::make_shared<ProjectRootResolver>());
            if (fallback_storage.for_uri(uri_from_path(orphan)) != nullptr)
                CHECK_FALSE(std::filesystem::exists(fallback / ".gitignore"));
        }
    }
}

// ── Per-file parse inputs ────────────────────────────────────────────────────
//
// The point of ProjectParseInputs: one Analyzer, but each file preprocessed
// with its own project's defines and include directories -- clangd's
// per-file compile command, not a session-wide set.
//
// Every test here is built so that a session-wide set CANNOT pass it: each
// project's source only produces a module when *its* define is set, so a single
// merged define list would leave one of the two missing.

namespace {

/// The spelling the index stores for @p path.
///
/// A shard's path is normalized -- weakly_canonical, native separators -- and a
/// path built by appending "chip_a/rtl/fifo.sv" is not: on Windows those
/// forward slashes survive into the spelling, while the analyzer's copy has
/// backslashes.  Comparing the raw spelling passed on POSIX, where the two
/// happen to agree, and failed on Windows for a reason that has nothing to do
/// with what is being tested.
std::string indexed_path(const fs::path& path) {
    return normalize_filesystem_path(path).string();
}

/// Module names the project index holds, across every shard.
std::set<std::string> indexed_module_names(const Analyzer& analyzer) {
    std::set<std::string> names;
    auto snapshot = analyzer.project_index_snapshot();
    if (!snapshot)
        return names;
    for (const auto& [name, ref] : snapshot->module_by_name)
        names.insert(name);
    return names;
}

} // namespace

TEST_CASE("two projects parse under their own defines", "[project-root][parse-inputs]") {
    TempTree tree("inputs-defines");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv",
                        "`ifdef CHIP_A\nmodule m_only_in_a; endmodule\n`endif\n");
    auto b = tree.write("chip_b/rtl/b.sv",
                        "`ifdef CHIP_B\nmodule m_only_in_b; endmodule\n`endif\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.set_parse_inputs_for_root(tree.root / "chip_a", {"CHIP_A"}, {});
    analyzer.set_parse_inputs_for_root(tree.root / "chip_b", {"CHIP_B"}, {});
    // No defaults: whatever these files parse with has to have come from their
    // own project's entry.
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    const auto names = indexed_module_names(analyzer);
    CHECK(names.contains("m_only_in_a"));
    CHECK(names.contains("m_only_in_b"));
}

TEST_CASE("a define from one project does not leak into another",
          "[project-root][parse-inputs]") {
    // The other half: CHIP_A must NOT be set while parsing chip_b's file.  A
    // merged list would define both and index the guarded module anyway.
    TempTree tree("inputs-isolation");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module m_plain_a; endmodule\n");
    // Guarded by the *other* project's define, and by its own.  Serving chip_b
    // the wrong entry shows up as m_leaked appearing and m_plain_b vanishing;
    // merging every project's defines shows up as m_leaked appearing alongside
    // it.  Neither can be mistaken for a pass.
    auto b = tree.write("chip_b/rtl/b.sv",
                        "`ifdef CHIP_A\nmodule m_leaked; endmodule\n`endif\n"
                        "`ifdef CHIP_B\nmodule m_plain_b; endmodule\n`endif\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.set_parse_inputs_for_root(tree.root / "chip_a", {"CHIP_A"}, {});
    analyzer.set_parse_inputs_for_root(tree.root / "chip_b", {"CHIP_B"}, {});
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    const auto names = indexed_module_names(analyzer);
    CHECK(names.contains("m_plain_a"));
    CHECK(names.contains("m_plain_b"));
    CHECK_FALSE(names.contains("m_leaked"));
}

TEST_CASE("each project searches its own include directories",
          "[project-root][parse-inputs]") {
    // Both files include "shared.svh" by the same spelling, resolving to
    // different headers through different +incdir+ entries.  This is also what
    // the preload's include-resolution memo has to be keyed on: keyed by
    // spelling alone, whichever project resolved first would answer for both.
    TempTree tree("inputs-incdir");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    tree.write("chip_a/inc/shared.svh", "module m_header_a; endmodule\n");
    tree.write("chip_b/inc/shared.svh", "module m_header_b; endmodule\n");
    auto a = tree.write("chip_a/rtl/a.sv", "`include \"shared.svh\"\n");
    auto b = tree.write("chip_b/rtl/b.sv", "`include \"shared.svh\"\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.set_parse_inputs_for_root(tree.root / "chip_a", {},
                                       {(tree.root / "chip_a" / "inc").string()});
    analyzer.set_parse_inputs_for_root(tree.root / "chip_b", {},
                                       {(tree.root / "chip_b" / "inc").string()});
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    const auto names = indexed_module_names(analyzer);
    CHECK(names.contains("m_header_a"));
    CHECK(names.contains("m_header_b"));
}

TEST_CASE("a file in no registered project uses the defaults",
          "[project-root][parse-inputs]") {
    // clangd's fallback command.  Answering "no inputs" for an unconfigured
    // file would make it fail to preprocess rather than merely parse without a
    // project's defines.
    TempTree tree("inputs-fallback");
    auto loose = tree.write("loose/rtl/x.sv",
                            "`ifdef FROM_DEFAULTS\nmodule m_fallback; endmodule\n`endif\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.set_project_config({"FROM_DEFAULTS"}, {}, {loose.string()});
    analyzer.wait_for_background_index_idle();

    CHECK(indexed_module_names(analyzer).contains("m_fallback"));
}

// ── Duplicate module names across projects ───────────────────────────────────
//
// SystemVerilog has no namespaces.  Two projects open in one editor session
// routinely both declare `fifo`, and the index is deliberately a union across
// them -- splitting it is what would make the buffer you were just reading
// disappear when you open a second project.  So the disambiguation happens at
// the lookup, and it ranks rather than filters: see
// DesignUnits::find().
//
// Every test below is built so the pre-existing "first declaration wins"
// behaviour CANNOT pass it: whichever of the two files won that race, one of
// the two directions asserted here would get the other project's answer.

TEST_CASE("path proximity counts whole components", "[module-proximity]") {
    // A sibling checkout is the case this exists to tell apart, and it is
    // exactly the case a raw string prefix gets wrong.
    // "w" alone: chipA_old is a different component, not a longer chipA.
    CHECK(shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipA_old/rtl/fifo.sv") == 1);
    // "w", "chipA", "rtl"; the file names differ.
    CHECK(shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipA/rtl/fifo.sv") == 3);
    CHECK(shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipB/rtl/fifo.sv") == 1);
    // A sibling checkout scores no better than an unrelated sibling project,
    // which is the point: neither is the project that asked.
    CHECK(shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipA_old/rtl/fifo.sv") ==
          shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipB/rtl/fifo.sv"));
    // Deeper inside the same project still beats a sibling project.
    CHECK(shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipA/verif/fifo.sv") >
          shared_path_prefix_components("/w/chipA/rtl/top.sv", "/w/chipB/rtl/fifo.sv"));
    // Either separator, so a Windows path and a POSIX one score alike.
    CHECK(shared_path_prefix_components("C:\\w\\chipA\\top.sv", "C:/w/chipA/fifo.sv") == 3);
    CHECK(shared_path_prefix_components("/w/a.sv", "/x/b.sv") == 0);
    CHECK(shared_path_prefix_components("", "/w/a.sv") == 0);
}

/// The file that declares what @p name means in @p asking, or "".
static std::string declaring_file(Analyzer& analyzer, const fs::path& asking,
                                  const std::string& name) {
    const auto uri = uri_from_path(asking);
    analyzer.open(uri, "module asking; endmodule\n");
    DesignUnits units(analyzer, analyzer.get_state(uri));
    const auto* unit = units.find(name);
    return unit ? unit->uri : std::string{};
}

TEST_CASE("a name two projects declare resolves toward the asking file",
          "[project-root][module-proximity]") {
    TempTree tree("dup-modules");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/fifo.sv", "module fifo; endmodule\n");
    auto b = tree.write("chip_b/rtl/fifo.sv", "module fifo; endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    CHECK(declaring_file(analyzer, tree.root / "chip_a/rtl/top.sv", "fifo") == uri_from_path(a));
    CHECK(declaring_file(analyzer, tree.root / "chip_b/rtl/top.sv", "fifo") == uri_from_path(b));
}

TEST_CASE("a module only the other project declares is still found",
          "[project-root][module-proximity]") {
    // The tie-break ranks, it does not filter.  A name with one declaration
    // anywhere resolves from anywhere -- which is what a filter would break,
    // and what shared IP outside either project root depends on.
    TempTree tree("dup-crossproject");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/fifo.sv", "module fifo; endmodule\n");
    auto b = tree.write("chip_b/rtl/fifo.sv", "module fifo; endmodule\n");
    auto only_b = tree.write("chip_b/rtl/only_b.sv", "module only_in_b; endmodule\n");
    // No lazyverilog.toml above it: shared IP in no project at all.
    auto shared = tree.write("common_ip/sync.sv", "module sync_2ff; endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({a.string(), b.string(), only_b.string(), shared.string()});
    analyzer.wait_for_background_index_idle();

    const auto asking = tree.root / "chip_a/rtl/top.sv";
    CHECK(declaring_file(analyzer, asking, "only_in_b") == uri_from_path(only_b));
    CHECK(declaring_file(analyzer, asking, "sync_2ff") == uri_from_path(shared));
    CHECK(declaring_file(analyzer, asking, "no_such_module") == "");
}

TEST_CASE("autoinst instantiates its own project's module",
          "[project-root][module-proximity]") {
    // End to end through a feature: the two `fifo`s differ in their ports, so
    // the ports that come back name which project answered.
    TempTree tree("dup-autoinst");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/fifo.sv",
                        "module fifo(input logic i_a_clk, output logic o_a_full); endmodule\n");
    auto b = tree.write("chip_b/rtl/fifo.sv",
                        "module fifo(input logic i_b_clk, output logic o_b_full); endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    const std::string top = "module top;\n    fifo u_fifo ();\nendmodule\n";
    const auto ports_seen_from = [&](const fs::path& top_path) {
        const std::string uri = uri_from_path(top_path);
        analyzer.open(uri, top);
        auto state = analyzer.get_state(uri);
        REQUIRE(state);
        DesignUnits units(analyzer, state);
        auto result = autoinst_named(*state, 1, 9, units);
        REQUIRE(result.has_value());
        return result->edit.text;
    };

    const auto from_b = ports_seen_from(tree.root / "chip_b/rtl/top.sv");
    CHECK(from_b.find(".i_b_clk") != std::string::npos);
    CHECK(from_b.find(".i_a_clk") == std::string::npos);

    const auto from_a = ports_seen_from(tree.root / "chip_a/rtl/top.sv");
    CHECK(from_a.find(".i_a_clk") != std::string::npos);
    CHECK(from_a.find(".i_b_clk") == std::string::npos);
}

// ── The same rule, through the features that consume it ──────────────────────
//
// Ranking once lived in a lookup of the index of its own, and the guard above
// exercised it through AutoInst.  Go-to-definition, hover, references and
// Connect never called it: they scan the project's shards by name and take the
// first that answers, over a container sorted by path, so the alphabetically
// first project won every tie regardless of which file was asking.  AutoInst
// was already correct, so testing AutoInst could not see it.
//
// Each case below asserts *both* directions.  A first-match implementation
// answers both with the same project, so whichever of the two files it happens
// to pick, one direction fails.
//
// find_references() takes the rule from the other end.  Its SymbolID really is
// `module::<name>` with no project in it -- the shard indexer is syntactic and
// cannot know which file declares the `fifo` a use site means -- so ranking
// cannot help the occurrence search that follows.  What decides there is the
// *file* an occurrence was written in: an occurrence in a project that is
// neither the declaration's nor the asking file's cannot mean this declaration.
// Both escapes are load-bearing, and both are asserted below: a file under no
// project is never rejected, and the asking file's own project is always
// admitted.

namespace {

/// Two projects that both declare `fifo`, differing in ports and doc comment so
/// the answer names which project produced it.
struct TwoProjectTree {
    TempTree tree;
    fs::path a;
    fs::path b;

    explicit TwoProjectTree(const std::string& name) : tree(name) {
        tree.write("chip_a/lazyverilog.toml", "[design]\n");
        tree.write("chip_b/lazyverilog.toml", "[design]\n");
        a = tree.write("chip_a/rtl/fifo.sv",
                       "module fifo (\n"
                       "    input logic i_clk,\n"
                       "    output logic o_a_full\n"
                       ");\n"
                       "    leaf_a u_leaf ();\n"
                       "endmodule\n"
                       "module leaf_a;\n"
                       "endmodule\n");
        // One line lower, a wider clock, its own port name and its own leaf:
        // four independent ways for an answer to say which project produced it.
        b = tree.write("chip_b/rtl/fifo.sv",
                       "\n"
                       "module fifo (\n"
                       "    input logic [1:0] i_clk,\n"
                       "    output logic o_b_full\n"
                       ");\n"
                       "    leaf_b u_leaf ();\n"
                       "endmodule\n"
                       "module leaf_b;\n"
                       "endmodule\n");
    }

    void index(Analyzer& analyzer) const {
        analyzer.set_project_index_publish_debounce_ms(0);
        // The server hands the analyzer one resolver for every per-file
        // question (server.cpp).  Without it a file has no project here, and
        // the rule that a file under no project is never rejected would make
        // the reference cases below pass for the wrong reason.
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
        analyzer.set_extra_files({a.string(), b.string()});
        analyzer.wait_for_background_index_idle();
    }

    /// A `top` in the named project instantiating `fifo`, opened and ready.
    std::string open_top(Analyzer& analyzer, const std::string& project) const {
        const std::string uri = uri_from_path(tree.root / (project + "/rtl/top.sv"));
        analyzer.open(uri, "module top;\n"
                           "    fifo u_fifo (\n"
                           "        .i_clk(1'b0)\n"
                           "    );\n"
                           "endmodule\n");
        return uri;
    }
};

/// Run one background semantic compilation and flatten what it reported.
///
/// Every diagnostic as "<uri>: <message>", which is what these cases actually
/// assert on: which project's module was elaborated, and under whose defines.
std::string semantic_messages(Analyzer& analyzer) {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<BackgroundCompileResult> result;
    BackgroundCompiler compiler([&] { return analyzer.compilation_snapshot(); },
                                [&](BackgroundCompileResult compiled) {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    result = std::move(compiled);
                                    cv.notify_all();
                                });

    BackgroundCompilerConfig config;
    config.enabled = true;
    compiler.configure(config);
    // No coalescing window: one scheduled generation, waited on below.
    compiler.compile_now();
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!cv.wait_for(lock, std::chrono::seconds(60), [&] { return result.has_value(); }))
            return "<background compilation did not finish>";
    }
    compiler.stop();

    std::string messages;
    for (const auto& [uri, diags] : result->diagnostics_by_uri) {
        for (const auto& diag : diags)
            messages += uri + ": " + diag.message + "\n";
    }
    return messages;
}

} // namespace

TEST_CASE("go to definition lands in the asking file's project",
          "[project-root][module-proximity]") {
    // The reported symptom: open project A, open project B in a split, go to
    // definition on an instance in B -- and land in A.
    TwoProjectTree fixture("dup-definition");
    Analyzer analyzer;
    fixture.index(analyzer);

    const auto module_declaration_from = [&](const std::string& project) {
        const std::string uri = fixture.open_top(analyzer, project);
        auto loc = analyzer.definition_of(uri, 1, 6); // cursor on `fifo`
        REQUIRE(loc.has_value());
        return loc->uri;
    };

    CHECK(module_declaration_from("chip_b") == uri_from_path(fixture.b));
    CHECK(module_declaration_from("chip_a") == uri_from_path(fixture.a));
}

TEST_CASE("a named port connection resolves in the asking project's module",
          "[project-root][module-proximity]") {
    // `.i_clk(...)` names a port both `fifo`s declare, so the port name cannot
    // say which module answered -- only the file it was found in can.
    TwoProjectTree fixture("dup-named-port");
    Analyzer analyzer;
    fixture.index(analyzer);

    const auto port_declaration_from = [&](const std::string& project) {
        const std::string uri = fixture.open_top(analyzer, project);
        auto loc = analyzer.definition_of(uri, 2, 10); // cursor on `.i_clk`
        REQUIRE(loc.has_value());
        return loc->uri;
    };

    CHECK(port_declaration_from("chip_b") == uri_from_path(fixture.b));
    CHECK(port_declaration_from("chip_a") == uri_from_path(fixture.a));
}

TEST_CASE("hover describes the asking file's module", "[project-root][module-proximity]") {
    // Hover shares its lookup with go-to-definition, so it had the
    // same defect; the doc comments differ so the rendered hover names which
    // project answered.
    TwoProjectTree fixture("dup-hover");
    Analyzer analyzer;
    fixture.index(analyzer);

    const auto hover_from = [&](const std::string& project, int line, int col) {
        const std::string uri = fixture.open_top(analyzer, project);
        auto info = analyzer.symbol_at(uri, line, col);
        REQUIRE(info.has_value());
        return *info;
    };

    // `module fifo` sits one line lower in chip_b, so the declaration position
    // hover reports names the file it resolved through.  Hover on a module
    // renders a bare kind, which is the same string for both.
    CHECK(hover_from("chip_b", 1, 6).line == 1);
    CHECK(hover_from("chip_a", 1, 6).line == 0);

    // And on a port both modules declare, where the rendered type differs.
    CHECK(hover_from("chip_b", 2, 10).detail == "input logic [1:0]");
    CHECK(hover_from("chip_a", 2, 10).detail == "input logic");
}

TEST_CASE("connect resolves the asking project's module", "[project-root][module-proximity]") {
    // The two `fifo`s differ in one port, so the
    // ports Connect reports name which project it resolved into.
    TwoProjectTree fixture("dup-connect");
    Analyzer analyzer;
    fixture.index(analyzer);

    // Each project's fifo holds its own leaf, so the instances below it name which
    // fifo Connect resolved into.
    for (const std::string project : {"chip_a", "chip_b"}) {
        CAPTURE(project);
        const auto uri = fixture.open_top(analyzer, project);
        const std::string own = project == "chip_a" ? "leaf_a" : "leaf_b";
        const std::string other = project == "chip_a" ? "leaf_b" : "leaf_a";
        CHECK(connect_module_json(analyzer, uri, own).find("top.u_fifo.") != std::string::npos);
        CHECK(connect_module_json(analyzer, uri, other).find("\"error\"") != std::string::npos);
        const auto fifo = connect_module_json(analyzer, uri, "fifo");
        CHECK((fifo.find("\"logic [1:0]\"") != std::string::npos) == (project == "chip_b"));
    }
}

TEST_CASE("every feature reads the ports of the module go-to-definition goes to",
          "[project-root][module-proximity][design-units]") {
    TempTree tree("dup-units");
    std::map<std::string, fs::path> fifo;
    for (const std::string p : {"a", "b"}) {
        tree.write("chip_" + p + "/lazyverilog.toml", "[design]\n");
        fifo[p] = tree.write("chip_" + p + "/rtl/fifo.sv", "module fifo #(parameter int " + p +
                                                               "_depth = 4) (input logic " + p +
                                                               "_clk, output logic [3:0] " + p +
                                                               "_out);\nendmodule\n");
    }
    const auto read = [](const fs::path& path) {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    // The index has both, both are open, or the other project's alone is.
    const std::string how = GENERATE("closed", "open", "other open");
    const std::string p = GENERATE("a", "b");
    const std::string other = p == "a" ? "b" : "a";
    CAPTURE(how, p);

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({fifo["a"].string(), fifo["b"].string()});
    for (const auto& each : {other, p})
        if (how == "open" || (how == "other open" && each == other))
            analyzer.open(uri_from_path(fifo[each]), read(fifo[each]));
    const std::string uri = uri_from_path(tree.root / ("chip_" + p + "/rtl/top.sv"));
    analyzer.open(uri, "module top;\n"
                       "    fifo #(." + p + "_depth(1)) u_fifo (\n"
                       "        ." + p + "_out(net)\n"
                       "    );\n"
                       "    fifo #(.x(1)) u_two (\n"
                       "        .y(1)\n"
                       "    );\n"
                       "endmodule\n");
    analyzer.wait_for_background_index_idle();
    const auto state = analyzer.get_state(uri);
    REQUIRE(state);
    const auto at = [&](int line, int col) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position = lsPosition(line, col);
        return params;
    };
    const auto labels = [&](int line, int col) {
        std::vector<std::string> out;
        for (const auto& item :
             complete(at(line, col), state, analyzer, DesignConfig{}).items)
            out.push_back(item.label);
        std::ranges::sort(out);
        return out;
    };
    using Names = std::vector<std::string>;

    const auto def = analyzer.definition_of(uri, 1, 6);
    REQUIRE(def);
    CHECK(def->uri == uri_from_path(fifo[p]));
    CHECK(labels(4, 12) == Names{"." + p + "_depth"});
    CHECK(labels(5, 9) == Names{"." + p + "_clk", "." + p + "_out"});

    const auto help = provide_signature_help(analyzer, at(4, 11));
    REQUIRE(help);
    CHECK(help->signatures.at(0).label.find(p + "_depth") != std::string::npos);

    const auto hints = provide_inlay_hints(analyzer, uri, 0, 3);
    CHECK(std::ranges::any_of(hints, [](const auto& hint) { return hint.label == "1/2 ports"; }));

    DesignUnits units(analyzer, state);
    const auto inst = autoinst_named(*state, 1, 5, units);
    REQUIRE(inst);
    CHECK(inst->edit.text.find("." + p + "_clk") != std::string::npos);
    CHECK(inst->edit.text.find("." + p + "_out") != std::string::npos);
    CHECK(inst->edit.text.find("." + other + "_") == std::string::npos);
    const auto wires = autowire(*state, units, AutowireOptions{});
    REQUIRE(wires);
    CHECK(wires->edit.text.find("logic [3:0] net;") != std::string::npos);

    LintConfig lint;
    lint.instance.enable = true;
    lint.instance.stale_instance_diagnostic = true;
    std::string found;
    for (const auto& diag : run_lint(*state, lint, &units))
        found += diag.message + "\n";
    CHECK(found.find("missing port '" + p + "_clk'") != std::string::npos);
    CHECK(found.find(other + "_") == std::string::npos);
}

TEST_CASE("a module of another directory is this project's when its filelist has it",
          "[project-root][module-proximity][design-units]") {
    // chip/files.f names lib/fifo.sv; chip/nested, a project of its own, is nearer.
    TempTree tree("listed-elsewhere");
    tree.write("chip/lazyverilog.toml", "[design]\n");
    tree.write("chip/nested/lazyverilog.toml", "[design]\n");
    const auto good = tree.write("lib/fifo.sv", "module fifo (input logic good);\nendmodule\n");
    const auto wrong =
        tree.write("chip/nested/fifo.sv", "module fifo (input logic wrong);\nendmodule\n");
    const std::string text = "module top;\n  logic w;\n  fifo u_f (w);\nendmodule\n";
    const auto top = tree.write("chip/top.sv", text);

    std::vector<ProjectCompilationInputs> projects(2);
    projects[0].root = tree.root / "chip";
    projects[0].files = {top.string(), good.string()};
    projects[1].root = tree.root / "chip/nested";
    projects[1].files = {wrong.string()};
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs(std::move(projects));
    analyzer.set_extra_files({top.string(), good.string(), wrong.string()});
    const auto uri = uri_from_path(top);
    analyzer.open(uri, text);
    analyzer.wait_for_background_index_idle();

    const auto def = analyzer.definition_of(uri, 2, 3);
    REQUIRE(def);
    CHECK(def->uri == uri_from_path(good));
    const auto rows = single_interface_json(analyzer, uri, "u_f");
    CHECK(rows.find("good") != std::string::npos);
    CHECK(rows.find("wrong") == std::string::npos);

    // Positional AutoInst must not guess between declarations: only one is this project's.
    lsCodeActionParams params;
    params.textDocument.uri.raw_uri_ = uri;
    params.range.start = params.range.end = lsPosition(2, 8);
    Config config;
    config.autoinst.use_named_arguments = false;
    const auto actions = provide_code_actions(analyzer, config, params);
    CHECK(std::ranges::any_of(actions, [](const auto& action) {
        return action.title.starts_with("AutoInst") && action.edit.has_value();
    }));
}

TEST_CASE("the RTL tree stays in the project it is asked in",
          "[project-root][module-proximity][design-units][rtltree]") {
    // Both chips have `top`, `mid` and `leaf`; the filelist of each names `ip`, which
    // instantiates `leaf`.
    TempTree tree("dup-rtl-tree");
    std::map<std::string, std::string> uris;
    std::vector<std::string> files;
    const auto write = [&](const std::string& name, const std::string& text) {
        const auto path = tree.write(name, text);
        files.push_back(path.string());
        uris[name] = uri_from_path(path);
        return text;
    };
    const std::string top = "module top;\n  mid u_mid ();\nendmodule\n";
    const std::string leaf = "module leaf;\nendmodule\n";
    const auto ip = "ip/ip.sv";
    write(ip, "module ip;\n  leaf u_leaf ();\nendmodule\n");
    std::vector<ProjectCompilationInputs> projects;
    for (const std::string p : {"a", "b"}) {
        const auto dir = "chip_" + p;
        tree.write(dir + "/lazyverilog.toml", "[design]\n");
        write(dir + "/top.sv", top);
        write(dir + "/mid.sv", "module mid;\n  ip u_ip ();\nendmodule\n");
        write(dir + "/leaf.sv", leaf);
        auto& project = projects.emplace_back();
        project.root = tree.root / dir;
        for (const auto* name : {"/top.sv", "/mid.sv", "/leaf.sv"})
            project.files.push_back((project.root / (name + 1)).string());
        project.files.push_back((tree.root / ip).string());
    }
    const bool open_others = GENERATE(false, true);
    const std::string p = GENERATE("a", "b");
    CAPTURE(open_others, p);

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs(std::move(projects));
    analyzer.set_extra_files(files);
    const auto dir = "chip_" + p;
    for (const std::string each : {"a", "b"})
        if (open_others || each == p) {
            analyzer.open(uris["chip_" + each + "/top.sv"], top);
            analyzer.open(uris["chip_" + each + "/leaf.sv"], leaf);
        }
    analyzer.wait_for_background_index_idle();

    std::vector<std::string> path;
    const auto walk = [&](std::optional<RtlTreeNode> found) {
        path.clear();
        for (const auto* node = found ? &*found : nullptr; node;
             node = node->children.empty() ? nullptr : &node->children[0]) {
            path.push_back(node->file);
            CHECK(node->children.size() < 2);
        }
        return path;
    };
    using Files = std::vector<std::string>;
    CHECK(walk(provide_rtl_tree(analyzer, uris[dir + "/top.sv"])) ==
          Files{uris[dir + "/top.sv"], uris[dir + "/mid.sv"], uris[ip], uris[dir + "/leaf.sv"]});
    CHECK(walk(provide_rtl_tree_reverse(analyzer, uris[dir + "/leaf.sv"])) ==
          Files{uris[dir + "/leaf.sv"], uris[ip], uris[dir + "/mid.sv"], uris[dir + "/top.sv"]});
}

TEST_CASE("nearest-first ordering sees past the shared prefix", "[module-proximity]") {
    // A sibling declaration beats one three directories below the same prefix.
    TempTree tree("proximity-same-prefix");
    tree.write("chip/lazyverilog.toml", "[design]\n");
    auto near = tree.write("chip/rtl/fifo.sv", "module fifo;\nendmodule\n");
    auto deep = tree.write("chip/rtl/sub/legacy/fifo.sv", "module fifo;\nendmodule\n");
    auto top = tree.write("chip/rtl/top.sv", "module top;\n  fifo u_fifo ();\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {near.string(), deep.string(), top.string()});
    analyzer.wait_for_background_index_idle();

    CHECK(declaring_file(analyzer, top, "fifo") == uri_from_path(near));
    // And from inside the deep directory the deep one wins, so this is ranking
    // and not a fixed preference for shallow paths.
    CHECK(declaring_file(analyzer, tree.root / "chip/rtl/sub/legacy/top.sv", "fifo") ==
          uri_from_path(deep));
}

TEST_CASE("nearest-first ordering ranks without filtering", "[module-proximity]") {
    // The primitive every one of the above now shares.  Three properties the
    // scans depend on: nothing is dropped, ties keep the caller's order, and a
    // single project -- the overwhelmingly common case -- is returned untouched.
    struct Candidate {
        std::string path;
    };
    const std::vector<Candidate> files{
        {"/w/chip_a/rtl/fifo.sv"},
        {"/w/chip_b/rtl/fifo.sv"},
        {"/w/common_ip/sync.sv"},
        {"/w/chip_b/verif/fifo.sv"},
    };

    const auto paths = [](const std::vector<const Candidate*>& ranked) {
        std::vector<std::string> out;
        for (const auto* c : ranked)
            out.push_back(c->path);
        return out;
    };

    const auto from_b =
        paths(by_path_proximity(std::span<const Candidate>(files), "/w/chip_b/rtl/top.sv"));
    CHECK(from_b.front() == "/w/chip_b/rtl/fifo.sv");
    // Ranks, does not filter: shared IP in no project is still reachable.
    CHECK(from_b.size() == files.size());
    CHECK(std::find(from_b.begin(), from_b.end(), "/w/common_ip/sync.sv") != from_b.end());
    // The whole order, which is clangd's directory-tree edit distance for these
    // four: 0 up/down to chip_b/rtl, 2 to chip_b/verif, 3 to common_ip, 4 to
    // chip_a/rtl.
    CHECK(from_b == std::vector<std::string>{"/w/chip_b/rtl/fifo.sv",
                                             "/w/chip_b/verif/fifo.sv",
                                             "/w/common_ip/sync.sv",
                                             "/w/chip_a/rtl/fifo.sv"});

    // No path in hand, and one project: both return the caller's order as-is.
    CHECK(paths(by_path_proximity(std::span<const Candidate>(files), "")) ==
          std::vector<std::string>{"/w/chip_a/rtl/fifo.sv", "/w/chip_b/rtl/fifo.sv",
                                   "/w/common_ip/sync.sv", "/w/chip_b/verif/fifo.sv"});

    // What the shared prefix alone cannot see: both of these share exactly
    // `w/chip_b/rtl` with the asking file, so on that term they tie and the
    // winner was whichever the caller's path order happened to put first.  The
    // sibling is nearer -- one step down against three -- and saying so is the
    // "down" half of the edit distance.
    const std::vector<Candidate> same_prefix{{"/w/chip_b/rtl/sub/legacy/fifo.sv"},
                                             {"/w/chip_b/rtl/fifo.sv"}};
    CHECK(paths(by_path_proximity(std::span<const Candidate>(same_prefix),
                                  "/w/chip_b/rtl/top.sv"))
              .front() == "/w/chip_b/rtl/fifo.sv");

    const std::vector<Candidate> one_project{{"/w/chip_a/rtl/a.sv"}, {"/w/chip_a/rtl/b.sv"}};
    CHECK(paths(by_path_proximity(std::span<const Candidate>(one_project),
                                  "/w/chip_a/rtl/top.sv")) ==
          std::vector<std::string>{"/w/chip_a/rtl/a.sv", "/w/chip_a/rtl/b.sv"});
}

TEST_CASE("project root: the File hint answers exactly as the stat would", "[project-root]") {
    // Deciding whether a path is a file or a directory costs an is_directory()
    // the per-directory cache cannot serve: that cache is keyed on directories,
    // and this question is about the path itself.  So it was one uncached stat
    // per lookup, and lookups run per request (config_for) and per parse
    // (ProjectParseInputs::for_path) -- measured on a warm launch of a 300-file
    // project as roughly three metadata calls per project file, 1814 against
    // 902 after.
    //
    // The hint is only sound while it answers identically for a real file,
    // which is what this pins, and while nothing passes File for a directory --
    // stated here by showing what that would do.
    TempTree tree("file-hint");
    tree.write(ProjectRootResolver::kMarker, "[design]\n");
    const auto file = tree.write("rtl/core/m.sv", "module m;\nendmodule\n");

    ProjectRootResolver resolver;

    const auto stated = resolver.project_info(file, ProjectRootResolver::PathKind::File);
    const auto probed = resolver.project_info(file, ProjectRootResolver::PathKind::Unknown);
    REQUIRE(stated.has_value());
    REQUIRE(probed.has_value());
    CHECK(stated->source_root == tree.root);
    CHECK(stated->source_root == probed->source_root);

    // A directory that *is* a project root, asked about without the stat: the
    // walk starts at its parent, so the marker inside it is not seen.  Callers
    // holding a path that may be either must leave the hint at Unknown.
    const auto nested = tree.root / "rtl";
    tree.write(std::string("rtl/") + ProjectRootResolver::kMarker, "[design]\n");
    resolver.invalidate();
    CHECK(resolver.project_info(nested, ProjectRootResolver::PathKind::Unknown)->source_root ==
          nested);
    CHECK(resolver.project_info(nested, ProjectRootResolver::PathKind::File)->source_root ==
          tree.root);
}

TEST_CASE("references stay inside the asking file's project",
          "[project-root][module-proximity]") {
    // Both projects declare `fifo` and both instantiate it.  The occurrence
    // search is keyed on `module::fifo`, which is one SymbolID for both, so
    // before the file an occurrence was written in was consulted this reported
    // all four -- including the *other* project's `module fifo` declaration.
    TwoProjectTree fixture("dup-references");
    Analyzer analyzer;
    fixture.index(analyzer);

    const auto reference_uris = [&](const std::string& project) {
        const std::string uri = fixture.open_top(analyzer, project);
        std::set<std::string> uris;
        for (const auto& ref : analyzer.find_references(uri, 1, 6, true))
            uris.insert(ref.uri);
        return uris;
    };

    const auto from_b = reference_uris("chip_b");
    CHECK(from_b.contains(uri_from_path(fixture.b)));
    CHECK_FALSE(from_b.contains(uri_from_path(fixture.a)));

    const auto from_a = reference_uris("chip_a");
    CHECK(from_a.contains(uri_from_path(fixture.a)));
    CHECK_FALSE(from_a.contains(uri_from_path(fixture.b)));
}

TEST_CASE("rename does not rewrite the other project's declaration",
          "[project-root][module-proximity]") {
    // The consequence of the case above, and the reason it is worth a guard of
    // its own: over-reporting a reference is noise, but renaming through it
    // edits a file in a project the user never opened the buffer for.
    TwoProjectTree fixture("dup-rename");
    Analyzer analyzer;
    fixture.index(analyzer);

    const std::string uri = fixture.open_top(analyzer, "chip_b");
    TextDocumentRename::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(1, 6); // cursor on `fifo`
    params.newName = "fifo_v2";

    auto edit = provide_rename(analyzer, params);
    REQUIRE(edit.changes.has_value());
    CHECK(edit.changes->contains(uri_from_path(fixture.b)));
    CHECK_FALSE(edit.changes->contains(uri_from_path(fixture.a)));
}

TEST_CASE("references to shared IP reach every project that uses it",
          "[project-root][module-proximity]") {
    // The case a project *filter* would break, and the reason the rule rejects
    // only what it can prove.  One `fifo`, outside every root -- a `common_ip/`
    // with no lazyverilog.toml is routine in hardware -- used by two projects.
    // Renaming it from either side has to edit both, or the other project stops
    // compiling.
    TempTree tree("shared-ip-references");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto ip = tree.write("common_ip/fifo.sv", "module fifo (input logic i_clk);\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({ip.string()});
    analyzer.wait_for_background_index_idle();

    const auto open_top = [&](const std::string& project) {
        const std::string uri = uri_from_path(tree.root / (project + "/rtl/top.sv"));
        analyzer.open(uri, "module top;\n    fifo u_fifo ();\nendmodule\n");
        return uri;
    };
    const std::string uri_b = open_top("chip_b");
    const std::string uri_a = open_top("chip_a");

    std::set<std::string> uris;
    for (const auto& ref : analyzer.find_references(uri_b, 1, 4, true))
        uris.insert(ref.uri);

    CHECK(uris.contains(uri_from_path(ip)));
    CHECK(uris.contains(uri_b));
    // The whole point: asked from chip_b, a use in chip_a is still a use.
    CHECK(uris.contains(uri_a));
}

TEST_CASE("references from a project that borrows another's module keep the asking file",
          "[project-root][module-proximity]") {
    // Declaration in chip_a, asked from chip_b: three projects' worth of
    // answers, none of them provably wrong.  Admitting the asking file's own
    // project is what stops this returning results that omit the very file the
    // cursor is in.
    TempTree tree("borrowed-module-references");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto owned = tree.write("chip_a/rtl/fifo.sv", "module fifo (input logic i_clk);\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({owned.string()});
    analyzer.wait_for_background_index_idle();

    const std::string uri_b = uri_from_path(tree.root / "chip_b/rtl/top.sv");
    analyzer.open(uri_b, "module top;\n    fifo u_fifo ();\nendmodule\n");

    std::set<std::string> uris;
    for (const auto& ref : analyzer.find_references(uri_b, 1, 4, true))
        uris.insert(ref.uri);

    CHECK(uris.contains(uri_from_path(owned)));
    CHECK(uris.contains(uri_b));
}

TEST_CASE("semantic compilation keeps two projects' same-named modules apart",
          "[project-root][module-proximity]") {
    // Background compilation is one slang Compilation over every open project's
    // files -- it has a single preprocessor, so it cannot be split per project
    // -- and SystemVerilog's module namespace is flat.  Two projects that both
    // declare `fifo` were therefore a redefinition to slang, which said so and
    // kept one of them.
    //
    // The undeclared identifier is the other half of the guard, and the reason
    // every library here is marked default.  It is reported only from inside a
    // module that was really elaborated, and slang never auto-instantiates a
    // definition sitting in a library -- so assigning libraries the obvious way
    // silences the redefinition by elaborating nothing at all, and this notices.
    TempTree tree("dup-compilation");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto fifo_a = tree.write("chip_a/rtl/fifo.sv", "module fifo;\n"
                                                   "    logic [1:0] w;\n"
                                                   "    assign w = undeclared_in_a;\n"
                                                   "endmodule\n");
    auto fifo_b = tree.write("chip_b/rtl/fifo.sv", "module fifo;\n"
                                                   "    logic [1:0] w;\n"
                                                   "    assign w = undeclared_in_b;\n"
                                                   "endmodule\n");
    // Each project's own top, so `fifo` is instantiated rather than picked as a
    // top-level module itself.  Two same-named tops would collide as instance
    // names under $root, which is a different problem and not one libraries
    // answer.
    auto top_a = tree.write("chip_a/rtl/top_a.sv", "module top_a;\n    fifo u_fifo ();\nendmodule\n");
    auto top_b = tree.write("chip_b/rtl/top_b.sv", "module top_b;\n    fifo u_fifo ();\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files(
        {fifo_a.string(), fifo_b.string(), top_a.string(), top_b.string()});
    analyzer.wait_for_background_index_idle();

    const std::string all_messages = semantic_messages(analyzer);
    INFO(all_messages);

    // Neither `fifo` is a redefinition of the other -- they are in different
    // libraries now, which SystemVerilog allows.
    CHECK(all_messages.find("edefinition of 'fifo'") == std::string::npos);
    CHECK(all_messages.find("duplicate definition of 'fifo'") == std::string::npos);
    // And the design still elaborates, so the diagnostics the user actually
    // wants did not go with it.
    CHECK(all_messages.find("undeclared_in_a") != std::string::npos);
}

TEST_CASE("each project compiles under its own defines", "[project-root][module-proximity]") {
    // Semantic compilation used to be one slang Compilation over the union, and
    // a Compilation has one preprocessor -- so it could only ever be handed the
    // *merged* defines.  Each module here is visible only under its own
    // project's define, so a merged compilation either sees both (if the merge
    // is what it gets) or neither.  With no defaults registered at all, the only
    // way both diagnostics appear is if each project was compiled with its own.
    TempTree tree("per-project-compilation-defines");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "`ifdef CHIP_A\n"
                                           "module a_top;\n"
                                           "    logic [1:0] w;\n"
                                           "    assign w = undeclared_in_a;\n"
                                           "endmodule\n"
                                           "`endif\n");
    auto b = tree.write("chip_b/rtl/b.sv", "`ifdef CHIP_B\n"
                                           "module b_top;\n"
                                           "    logic [1:0] w;\n"
                                           "    assign w = undeclared_in_b;\n"
                                           "endmodule\n"
                                           "`endif\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_parse_inputs_for_root(tree.root / "chip_a", {"CHIP_A"}, {});
    analyzer.set_parse_inputs_for_root(tree.root / "chip_b", {"CHIP_B"}, {});
    // No defaults: a define that reaches either file has to have come from that
    // file's own project entry.
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {a.string()}, .background_compilation = true},
        {.root = tree.root / "chip_b", .files = {b.string()}, .background_compilation = true},
    });
    analyzer.wait_for_background_index_idle();

    const std::string all_messages = semantic_messages(analyzer);
    INFO(all_messages);
    CHECK(all_messages.find("undeclared_in_a") != std::string::npos);
    CHECK(all_messages.find("undeclared_in_b") != std::string::npos);
}

TEST_CASE("a project with compilation off stays quiet next to one with it on",
          "[project-root][module-proximity]") {
    // The direct analog of `[lint]`, which has been per file since config_for()
    // existed.  `[compilation]` was read from the session config, so one
    // project's switch decided for every project open beside it.
    TempTree tree("per-project-compilation-switch");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a_top;\n"
                                           "    logic [1:0] w;\n"
                                           "    assign w = undeclared_in_a;\n"
                                           "endmodule\n");
    auto b = tree.write("chip_b/rtl/b.sv", "module b_top;\n"
                                           "    logic [1:0] w;\n"
                                           "    assign w = undeclared_in_b;\n"
                                           "endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {a.string()}, .background_compilation = true},
        {.root = tree.root / "chip_b", .files = {b.string()}, .background_compilation = false},
    });
    analyzer.wait_for_background_index_idle();

    const std::string all_messages = semantic_messages(analyzer);
    INFO(all_messages);
    CHECK(all_messages.find("undeclared_in_a") != std::string::npos);
    CHECK(all_messages.find("undeclared_in_b") == std::string::npos);
}

TEST_CASE("a buffer under no project joins no compilation group",
          "[project-root][module-proximity]") {
    // Not an oversight -- it is what that file's config says.  `config_for()`
    // resolves a file with no `lazyverilog.toml` above it to `Config{}`, and
    // `[compilation].background_compilation` defaults to false, so
    // `publish_diagnostics()` never publishes semantic diagnostics for such a
    // buffer.  Compiling it anyway is work whose result is always discarded.
    //
    // Measured against the real server before this guard was written: with an
    // orphan group in place, `common_ip/shared.sv` was compiled and its
    // diagnostic never appeared in a single `publishDiagnostics` notification,
    // while the project beside it published its own.  A user who wants these
    // adds a `lazyverilog.toml` to the shared tree, which is the same opt-in
    // every other per-project setting takes.
    //
    // This asserts the grouping directly rather than through the compiler: a
    // compiler-level check passes whether or not the publish gate would ever
    // let the result out, which is exactly how the wasted work went unnoticed.
    TempTree tree("no-project-buffer-forms-no-group");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a_top;\nendmodule\n");
    auto ip = tree.write("common_ip/shared.sv", "module shared_ip;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {a.string()});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {a.string()}, .background_compilation = true},
    });
    analyzer.open(uri_from_path(ip), "module shared_ip;\nendmodule\n");
    analyzer.wait_for_background_index_idle();

    const auto snapshot = analyzer.compilation_snapshot();
    const auto ip_path = normalize_filesystem_path(ip).string();
    const auto a_path = normalize_filesystem_path(a).string();

    bool ip_grouped = false;
    bool a_grouped = false;
    for (const auto& group : snapshot.groups) {
        for (const auto index : group.files) {
            const auto& file = snapshot.files[index];
            if (file.path == ip_path)
                ip_grouped = true;
            if (file.path == a_path)
                a_grouped = true;
        }
    }
    // The project that asked for compilation still gets it...
    CHECK(a_grouped);
    // ...and the buffer whose config never asked does not.
    CHECK_FALSE(ip_grouped);
    // The snapshot still carries the buffer -- the index needs every open
    // buffer, and `files` is what exists rather than what is compiled.  Only
    // the grouping leaves it out.
    CHECK(std::any_of(snapshot.files.begin(), snapshot.files.end(),
                      [&](const CompilationSourceFile& f) { return f.path == ip_path; }));
}

TEST_CASE("a filelist entry reaches its open buffer however the `.f` spells it",
          "[project-root][module-proximity]") {
    // A `.f` names a file; it does not dictate a spelling.  `chip_a/./rtl/a.sv`
    // is what a hand-written list produces when entries are pasted under a
    // variable, and on Windows a filelist routinely uses forward slashes, which
    // are not the separator `normalize_filesystem_path()` returns.
    //
    // compilation_snapshot() looks each filelist entry up in the table it
    // builds from docs_ and extra_files_, and both of those hold *normalized*
    // spellings.  So an entry spelled any other way used to miss, and the miss
    // was silent: the file was appended to the snapshot a second time with no
    // text, and the group kept both -- one Compilation handed the disk bytes
    // and the open buffer, i.e. the same module declared twice.  A listed
    // buffer outside the project's root, which the open-buffer pass would not
    // have added either, lost its unsaved edit outright.
    //
    // This asserts the identity -- one entry, shared with the open buffer,
    // carrying its text -- rather than a diagnostic.  The tests either side of
    // it check `semantic_messages()` for one substring, and a duplicate only
    // *adds* messages, so they pass against the broken grouping; that is why
    // the Windows job showed this in exactly one place and showed it as an
    // unrelated-looking assertion about which files a group holds.
    TempTree tree("filelist-spelling-reaches-buffer");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a_top;\nendmodule\n");

    // The same file, spelled the way a filelist might.
    const auto as_listed = (tree.root / "chip_a" / "." / "rtl" / "a.sv").string();
    const auto a_path = normalize_filesystem_path(a).string();
    REQUIRE(as_listed != a_path);

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {as_listed});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {as_listed}, .background_compilation = true},
    });
    // The unsaved text differs from what is on disk, so a group that compiled
    // the wrong entry would be compiling the wrong bytes.
    analyzer.open(uri_from_path(a), "module a_top;\n    logic unsaved_edit;\nendmodule\n");
    analyzer.wait_for_background_index_idle();

    const auto snapshot = analyzer.compilation_snapshot();

    // Owned once, under the normalized spelling, however the `.f` spelled it.
    const auto entries = std::count_if(
        snapshot.files.begin(), snapshot.files.end(),
        [&](const CompilationSourceFile& f) { return f.path == a_path; });
    CHECK(entries == 1);
    CHECK(std::none_of(snapshot.files.begin(), snapshot.files.end(),
                       [&](const CompilationSourceFile& f) { return f.path == as_listed; }));

    // ...and the group points at that entry, with the buffer's text attached.
    REQUIRE(snapshot.groups.size() == 1);
    REQUIRE(snapshot.groups[0].files.size() == 1);
    const auto& compiled = snapshot.files[snapshot.groups[0].files[0]];
    CHECK(compiled.path == a_path);
    REQUIRE(compiled.text != nullptr);
    CHECK(compiled.text->find("unsaved_edit") != std::string::npos);
}

TEST_CASE("an unlisted buffer respects its own project's compilation switch",
          "[project-root][module-proximity]") {
    // The other half of the rule above: a buffer *does* have a project, that
    // project's filelist just does not name it yet -- a file created a moment
    // ago, or opened before being added to the `.f`.  It joins its project's
    // group, so the project's switch is what decides, not the fact that the
    // filelist is out of date.
    TempTree tree("unlisted-buffer-respects-switch");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a_top;\n"
                                           "    logic [1:0] w;\n"
                                           "    assign w = undeclared_in_a;\n"
                                           "endmodule\n");
    auto b = tree.write("chip_b/rtl/b.sv", "module b_top;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {a.string()});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {a.string()}, .background_compilation = true},
        {.root = tree.root / "chip_b", .files = {}, .background_compilation = false},
    });
    analyzer.open(uri_from_path(b), "module b_top;\n"
                                    "    logic [1:0] w;\n"
                                    "    assign w = undeclared_in_b;\n"
                                    "endmodule\n");
    analyzer.wait_for_background_index_idle();

    const std::string all_messages = semantic_messages(analyzer);
    INFO(all_messages);
    CHECK(all_messages.find("undeclared_in_a") != std::string::npos);
    CHECK(all_messages.find("undeclared_in_b") == std::string::npos);
}

TEST_CASE("every project declining compilation leaves nothing to compile",
          "[project-root][module-proximity]") {
    // The fallback group and the per-project groups answer different questions,
    // and only one thing may pick between them: whether any project registered
    // what it compiles.  Choosing on "did the project loop produce a group"
    // instead conflated "nobody told us what to compile" with "everybody told us
    // not to" -- so a session whose projects all have `[compilation]` off fell
    // through to the merged fallback and compiled the union of their filelists
    // anyway, under one project's defines, with publish_diagnostics() then
    // discarding every result.
    //
    // Reachable from the session config alone: the background compiler runs
    // when *anybody* wants it, and `config_.compilation.background_compilation`
    // is enough to start it even when no project's own switch is on.
    //
    // The grouping is what is asserted, not the compiler's output.  A
    // compiler-level check passes whether or not the publish gate would ever let
    // the result out, which is how this went unnoticed in the first place.
    TempTree tree("all-projects-decline-compilation");
    tree.write("chip_a/lazyverilog.toml", "[design]\n");
    tree.write("chip_b/lazyverilog.toml", "[design]\n");
    auto a = tree.write("chip_a/rtl/a.sv", "module a_top;\nendmodule\n");
    auto b = tree.write("chip_b/rtl/b.sv", "module b_top;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.set_project_compilation_inputs({
        {.root = tree.root / "chip_a", .files = {a.string()}, .background_compilation = false},
        {.root = tree.root / "chip_b", .files = {b.string()}, .background_compilation = false},
    });
    analyzer.wait_for_background_index_idle();

    const auto snapshot = analyzer.compilation_snapshot();
    CHECK(snapshot.groups.empty());
    // The files are still in the snapshot -- `files` is what the analyzer knows
    // about, and the index needs all of it.  Only the grouping is empty, which
    // is the difference between "compiled and thrown away" and "not compiled".
    CHECK(snapshot.files.size() >= 2);
}

TEST_CASE("a session with no registered project still compiles as one group",
          "[project-root][module-proximity]") {
    // The other side of the same branch, and the reason it cannot simply be
    // deleted: a CLI tool, a test, or a client that sent no rootUri registers no
    // project at all.  Everything the analyzer knows about becomes one group
    // against the merged defaults, exactly as it did before groups existed.
    TempTree tree("no-registered-project-one-group");
    auto a = tree.write("rtl/a.sv", "module a_top;\nendmodule\n");
    auto b = tree.write("rtl/b.sv", "module b_top;\nendmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {a.string(), b.string()});
    analyzer.wait_for_background_index_idle();

    const auto snapshot = analyzer.compilation_snapshot();
    REQUIRE(snapshot.groups.size() == 1);
    // An empty root is what marks the fallback, and it carries every file.
    CHECK(snapshot.groups.front().root.empty());
    CHECK(snapshot.groups.front().files.size() == snapshot.files.size());
    CHECK(snapshot.files.size() >= 2);
}

// ── Implicit projects ────────────────────────────────────────────────────────
//
// A workspace folder or VCS checkout with no lazyverilog.toml, registered by
// the server.  The resolver answers it only after the toml walk misses, so a
// config anywhere at or above a file still decides.

TEST_CASE("no implicit roots registered: no config anywhere above is still nullopt",
          "[project-root]") {
    TempTree tree("implicit-none");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    ProjectRootResolver resolver;
    resolver.set_implicit_roots({});
    CHECK_FALSE(resolver.project_info(source).has_value());
}

TEST_CASE("an implicit root answers for a file with no config above it, marked implicit",
          "[project-root]") {
    TempTree tree("implicit-basic");
    auto source = tree.write("rtl/core/alu.sv", "module alu; endmodule\n");
    auto outside = fs::temp_directory_path() / "lazyverilog-project-root-implicit-elsewhere.sv";

    ProjectRootResolver resolver;
    resolver.set_implicit_roots({tree.root});

    auto info = resolver.project_info(source, ProjectRootResolver::PathKind::File);
    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root);
    CHECK(info->implicit);
    CHECK_FALSE(resolver.project_info(outside, ProjectRootResolver::PathKind::File).has_value());
}

TEST_CASE("a lazyverilog.toml below an implicit root wins for files under it",
          "[project-root]") {
    TempTree tree("implicit-toml-below");
    tree.write("chip/lazyverilog.toml", "[design]\n");
    auto governed = tree.write("chip/rtl/a.sv", "module a; endmodule\n");
    auto loose = tree.write("scratch/b.sv", "module b; endmodule\n");

    ProjectRootResolver resolver;
    resolver.set_implicit_roots({tree.root});

    auto info = resolver.project_info(governed);
    REQUIRE(info.has_value());
    CHECK(info->source_root == tree.root / "chip");
    CHECK_FALSE(info->implicit);

    auto loose_info = resolver.project_info(loose);
    REQUIRE(loose_info.has_value());
    CHECK(loose_info->implicit);
}

TEST_CASE("the innermost of two nested workspace folders wins", "[project-root]") {
    TempTree tree("implicit-nested");
    auto inner_file = tree.write("ip/uart/rtl/uart.sv", "module uart; endmodule\n");
    auto outer_file = tree.write("top/top.sv", "module top; endmodule\n");

    ProjectRootResolver resolver;
    // Given inner first: the answer must not depend on registration order.
    resolver.set_implicit_roots({tree.root / "ip" / "uart", tree.root});

    auto inner = resolver.project_info(inner_file);
    REQUIRE(inner.has_value());
    CHECK(inner->source_root == tree.root / "ip" / "uart");
    auto outer = resolver.project_info(outer_file);
    REQUIRE(outer.has_value());
    CHECK(outer->source_root == tree.root);
}

TEST_CASE("the home directory and a filesystem root are refused as implicit roots",
          "[project-root]") {
    TempTree tree("implicit-refused");
    CHECK(is_refused_implicit_root(tree.root.root_path()));
    CHECK_FALSE(is_refused_implicit_root(tree.root));
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    if (home != nullptr && *home != '\0') {
        CHECK(is_refused_implicit_root(home));
        // Above the home directory holds everyone else's.
        CHECK(is_refused_implicit_root(fs::path(home).parent_path()));
    }
    if (auto cache = user_cache_directory())
        CHECK(is_refused_implicit_root(*cache / "lazyverilog" / "i"));
}

TEST_CASE("an implicit project's shards land in the user cache, never in the tree",
          "[project-root][storage]") {
    TempTree tree("implicit-storage");
    auto source = tree.write("rtl/alu.sv", "module alu; endmodule\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    resolver->set_implicit_roots({tree.root});
    IndexCacheStorage storage(resolver);
    const IndexCache* cache = storage.for_uri(uri_from_path(source));

    auto expected = IndexCache::implicit_directory_for(tree.root);
    if (!expected) {
        CHECK(cache == nullptr); // no user cache: uncached, as for no project
        return;
    }
    REQUIRE(cache != nullptr);
    CHECK(cache->directory() == *expected);
    CHECK(expected->parent_path() == *user_cache_directory() / "lazyverilog" / "i");
    CHECK(fs::is_regular_file(*expected / "root.txt"));
    CHECK_FALSE(fs::exists(tree.root / ".cache"));
    CHECK_FALSE(fs::exists(tree.root / "rtl" / ".cache"));
    std::error_code ec;
    fs::remove_all(*expected, ec);
}

TEST_CASE("a filelist entry inside an implicit root keeps the defaults",
          "[project-root][parse-inputs]") {
    // An explicit project elsewhere names a file that sits inside an implicit
    // root.  It must keep parsing the way it did before implicit projects
    // existed -- with the defaults, which carry the explicit project's define --
    // and not with the implicit root's define-less inputs.
    TempTree tree("implicit-explicit-entry");
    tree.write("chip/lazyverilog.toml", "[design]\n");
    auto listed = tree.write("shared/listed.sv",
                             "`ifdef CHIP\nmodule m_listed; endmodule\n`endif\n");
    auto unlisted = tree.write("shared/unlisted.sv",
                               "`ifdef CHIP\nmodule m_unlisted; endmodule\n`endif\n");

    auto resolver = std::make_shared<ProjectRootResolver>();
    resolver->set_implicit_roots({tree.root / "shared"});
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(resolver);
    analyzer.set_parse_inputs_for_root(tree.root / "shared", {}, {}, Analyzer::Reindex::Deferred);
    analyzer.set_project_compilation_inputs({ProjectCompilationInputs{
        .root = tree.root / "chip", .files = {listed.string()}, .background_compilation = false}});
    analyzer.set_project_config({"CHIP"}, {}, {listed.string(), unlisted.string()});
    analyzer.wait_for_background_index_idle();

    const auto names = indexed_module_names(analyzer);
    CHECK(names.contains("m_listed"));
    CHECK_FALSE(names.contains("m_unlisted"));
}

TEST_CASE("a warning inside another project's macro body is not reported",
          "[project-root][macro-warnings]") {
    // `uvm_field_int expands to ten warnings about UVM's own code, all landing
    // on the user's line.  The same truncation six ways, each its own width so
    // the message says which one survived: written inside a library macro, on
    // the user's argument assigned to the library's own variable, wholly
    // inside the user's argument to one, inside the user's own macro, on
    // the user's argument to it, and inline.
    TempTree tree("foreign-macro-warning");
    tree.write("lib/lazyverilog.toml", "[design]\n");
    tree.write("chip/lazyverilog.toml", "[design]\n");
    tree.write("lib/lib_macros.svh",
               "`define LIB_DECL logic [2:0] lib_n; int lib_w; assign lib_n = lib_w; assign lib_w = undeclared_lib_thing;\n"
               "`define LIB_SET(v) logic [1:0] lib_q; assign lib_q = v;\n"
               "`define LIB_DO(stmt) initial begin stmt; end\n");
    tree.write("chip/rtl/own_macros.svh",
               "`define OWN_DECL logic [4:0] own_n; int own_w; assign own_n = own_w;\n"
               "`define OWN_SET(v) logic [5:0] own_q; assign own_q = v;\n");
    auto top = tree.write("chip/rtl/top.sv", "`include \"../../lib/lib_macros.svh\"\n"
                                             "`include \"own_macros.svh\"\n"
                                             "module top;\n"
                                             "    `LIB_DECL\n"
                                             "    `OWN_DECL\n"
                                             "    logic [3:0] n;\n"
                                             "    int w;\n"
                                             "    assign n = w;\n"
                                             "    `LIB_SET(w)\n"
                                             "    logic [6:0] n7;\n"
                                             "    `LIB_DO(n7 = w)\n"
                                             "    `OWN_SET(w)\n"
                                             "endmodule\n");

    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_config({}, {}, {top.string()});
    analyzer.wait_for_background_index_idle();

    const std::string all_messages = semantic_messages(analyzer);
    INFO(all_messages);
    // The library macro did expand: its error is still the user's to see.
    CHECK(all_messages.find("undeclared_lib_thing") != std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 3 bits") == std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 2 bits") == std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 7 bits") != std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 5 bits") != std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 6 bits") != std::string::npos);
    CHECK(all_messages.find("truncates from 32 to 4 bits") != std::string::npos);
}

namespace {

// base_c::run is virtual; derived_c overrides it with an extern prototype and an
// out-of-block body that calls super.run(); top calls it through a base handle.
// other_c::run is an unrelated non-virtual method of the same name.
constexpr std::string_view kOverrideBase =
    "class base_c;\n"                       // 0
    "  virtual function void run(int x);\n" // 1
    "  endfunction\n"                       // 2
    "endclass\n"                            // 3
    "class other_c;\n"                      // 4
    "  function void run(int x);\n"         // 5
    "  endfunction\n"                       // 6
    "endclass\n";                           // 7
constexpr std::string_view kOverrideDerived =
    "class derived_c extends base_c;\n"            // 0
    "  extern virtual function void run(int x);\n" // 1
    "endclass\n"                                   // 2
    "function void derived_c::run(int x);\n"       // 3
    "  super.run(x);\n"                            // 4
    "endfunction\n"                                // 5
    "module top;\n"                                // 6
    "  base_c b;\n"                                // 7
    "  other_c o;\n"                               // 8
    "  initial begin\n"                            // 9
    "    b.run(1);\n"                              // 10
    "    o.run(2);\n"                              // 11
    "  end\n"                                      // 12
    "endmodule\n";                                 // 13

/// The derived file open, the base closed, both indexed; returns the derived URI.
std::string open_override_chain(Analyzer& analyzer, const fs::path& base,
                                const fs::path& derived) {
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({base.string(), derived.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(derived);
    analyzer.open(uri, std::string(kOverrideDerived));
    return uri;
}

TextDocumentRename::Params rename_run_at(const std::string& uri, int line, int col) {
    TextDocumentRename::Params params;
    params.textDocument.uri.raw_uri_ = uri;
    params.position = lsPosition(line, col);
    params.newName = "go";
    return params;
}

std::set<std::pair<int, int>> edit_starts(const lsWorkspaceEdit& edit, const std::string& uri) {
    std::set<std::pair<int, int>> starts;
    if (edit.changes && edit.changes->contains(uri))
        for (const auto& e : edit.changes->at(uri))
            starts.emplace(e.range.start.line, e.range.start.character);
    return starts;
}

} // namespace

TEST_CASE("rename: a method renames its whole override chain inside the project",
          "[rename][override-chain]") {
    TempTree tree("override-chain");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto base = tree.write("proj/base.sv", kOverrideBase);
    const auto derived = tree.write("proj/derived.sv", kOverrideDerived);
    Analyzer analyzer;
    const std::string uri = open_override_chain(analyzer, base, derived);
    const std::string base_uri = uri_from_path(base);

    const std::set<std::pair<int, int>> want_derived = {{1, 31}, {3, 25}, {4, 8}, {10, 6}};
    const std::set<std::pair<int, int>> want_base = {{1, 24}};
    // From the override's prototype, and from a call through the base handle.
    for (const auto& [line, col] : {std::pair{1, 33}, std::pair{10, 7}}) {
        CAPTURE(line, col);
        const auto edit = provide_rename(analyzer, rename_run_at(uri, line, col));
        CHECK(edit_starts(edit, uri) == want_derived);
        CHECK(edit_starts(edit, base_uri) == want_base); // other_c::run untouched
    }

    // References answer for the same chain.
    std::set<std::pair<std::string, int>> refs;
    for (const auto& ref : analyzer.find_references(uri, 4, 9, true))
        refs.emplace(ref.uri, ref.line);
    CHECK(refs == std::set<std::pair<std::string, int>>{
                      {base_uri, 1}, {uri, 1}, {uri, 3}, {uri, 4}, {uri, 10}});
    // documentHighlight: the chain's occurrences in this file.
    CHECK(analyzer.find_references(uri, 1, 33, true, true).size() == 4);
}

TEST_CASE("rename: an override chain reaching outside the project is refused",
          "[rename][override-chain]") {
    // A library outside every root (uvm-core beside the project), and another
    // project's file: neither is the user's to edit.
    for (const std::string base_dir : {"lib", "other"}) {
        CAPTURE(base_dir);
        TempTree tree("override-chain-outside-" + base_dir);
        tree.write("proj/lazyverilog.toml", "[design]\n");
        if (base_dir == "other")
            tree.write("other/lazyverilog.toml", "[design]\n");
        const auto base = tree.write(base_dir + "/base.sv", kOverrideBase);
        const auto derived = tree.write("proj/derived.sv", kOverrideDerived);
        Analyzer analyzer;
        const std::string uri = open_override_chain(analyzer, base, derived);

        try {
            provide_rename(analyzer, rename_run_at(uri, 1, 33));
            FAIL("rename was not refused");
        } catch (const RenameRefused& e) {
            const std::string message = e.what();
            CHECK(message.find("base_c::run") != std::string::npos);
            CHECK(message.find("base.sv:2") != std::string::npos);
        }
    }
}

TEST_CASE("rename: a class another project uses is refused, an unrelated one there is not",
          "[rename][rename-complete]") {
    for (const bool uses_it : {true, false}) {
        CAPTURE(uses_it);
        TempTree tree("rename-other-project");
        tree.write("lib/lazyverilog.toml", "[design]\n");
        tree.write("app/lazyverilog.toml", "[design]\n");
        const std::string text = "class item;\n  function int size(); return 1; endfunction\nendclass\n";
        const auto lib = tree.write("lib/item.sv", text);
        std::string use = "class user;\n  item it;\n"
                          "  function int f(); return it.size(); endfunction\nendclass\n";
        if (!uses_it)
            use = "class item;\n  function int size(); return 2; endfunction\nendclass\n" + use;
        const auto app = tree.write("app/user.sv", use);
        Analyzer analyzer;
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
        analyzer.set_extra_files({lib.string(), app.string()});
        analyzer.wait_for_background_index_idle();
        const auto uri = uri_from_path(lib);
        analyzer.open(uri, text);
        std::string message;
        try {
            const auto edit = provide_rename(analyzer, rename_run_at(uri, 1, 16));
            CHECK(edit_starts(edit, uri).size() == 1);
        } catch (const RenameRefused& e) {
            message = e.what();
        }
        CHECK((message.find("user.sv:3") != std::string::npos) == uses_it);
    }
}

TEST_CASE("rename: a file is of the projects that list what includes it", "[rename][rename-complete]") {
    // The filelist names only lib/pkg.sv, outside its project; lib has a project
    // of its own, whose filelist names nothing.
    TempTree tree("rename-included");
    const auto root = tree.write("proj/lazyverilog.toml", "[design]\n").parent_path();
    tree.write("lib/lazyverilog.toml", "[design]\n");
    const auto package = tree.write("lib/pkg.sv", "package p;\n`include \"a.svh\"\nendpackage\n");
    const std::string outer = "class a;\n  int knob;\n`include \"b.svh\"\nendclass\n";
    const auto a = tree.write("lib/a.svh", outer);
    const auto b = tree.write("lib/b.svh", "function void f(); knob = 1; endfunction\n");
    const std::string text = "module m;\n  p::a x;\n  initial x.knob = 1;\nendmodule\n";
    const auto user = tree.write("proj/m.sv", text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs({{root, {package.string(), user.string()}, false}});
    analyzer.set_extra_files({package.string(), user.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(uri_from_path(user), text);
    const auto edit = provide_rename(analyzer, rename_run_at(uri_from_path(user), 2, 13));
    using Places = std::set<std::pair<int, int>>;
    CHECK(edit_starts(edit, uri_from_path(user)) == Places{{2, 12}});
    CHECK(edit_starts(edit, uri_from_path(a)) == Places{{1, 6}});
    CHECK(edit_starts(edit, uri_from_path(b)) == Places{{0, 19}});
}

namespace {

/// Projects given as root and filelist, over the files of @p tree.
void load_projects(Analyzer& analyzer, const TempTree& tree,
                   const std::vector<std::pair<std::string, std::vector<std::string>>>& projects) {
    std::vector<ProjectCompilationInputs> inputs;
    std::vector<std::string> all;
    for (const auto& [root, listed] : projects) {
        const auto toml = tree.write(root + "/lazyverilog.toml", "[design]\n");
        inputs.push_back({toml.parent_path(), {}, false});
        for (const auto& file : listed) {
            inputs.back().files.push_back((tree.root / file).string());
            all.push_back(inputs.back().files.back());
        }
    }
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs(inputs);
    analyzer.set_extra_files(all);
    analyzer.wait_for_background_index_idle();
}

/// The files that renaming @p name at its first place in @p file changes, or why not.
std::set<std::string> renamed_from(Analyzer& analyzer, const TempTree& tree,
                                   const std::string& file, const std::string& name,
                                   const Analyzer::NotIndexed& not_indexed = {}) {
    const auto path = tree.root / file;
    std::ifstream in(path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), {});
    const auto at = text.find(name);
    REQUIRE(at != std::string::npos);
    const auto line = int(std::count(text.begin(), text.begin() + long(at), '\n'));
    const auto start = text.rfind('\n', at);
    analyzer.open(uri_from_path(path), text);
    analyzer.wait_for_background_index_idle();
    std::set<std::string> files;
    try {
        const auto edit = provide_rename(
            analyzer, rename_run_at(uri_from_path(path), line,
                                    int(at - (start == std::string::npos ? 0 : start + 1))),
            false, &not_indexed);
        for (const auto& [uri, edits] : *edit.changes)
            files.insert(std::filesystem::path(path_from_file_uri(uri))
                             .lexically_relative(tree.root)
                             .generic_string());
    } catch (const RenameRefused& refused) {
        files.insert(refused.what());
    }
    return files;
}

} // namespace

TEST_CASE("rename: what a listed file `include`s outside any package is of its project",
          "[rename][rename-complete]") {
    using Files = std::set<std::string>;
    const std::string package = "package p;\nint knob;\nendpackage\n";
    const auto use = [](const std::string& module) {
        return "module " + module + "; import p::*; initial knob = 1; endmodule\n";
    };
    SECTION("and no other project's package of that name is") {
        TempTree tree("include-unit");
        tree.write("lib/lazyverilog.toml", "[design]\n");
        tree.write("lib/all.sv", "`include \"p.svh\"\n");
        tree.write("lib/p.svh", package);
        tree.write("x/a/a.sv", use("a"));
        tree.write("x/b/b.sv", use("b"));
        tree.write("x/b/p.sv", package);
        Analyzer analyzer;
        load_projects(analyzer, tree,
                      {{"x/a", {"lib/all.sv", "x/a/a.sv"}}, {"x/b", {"x/b/p.sv", "x/b/b.sv"}}});
        CHECK(renamed_from(analyzer, tree, "x/a/a.sv", "knob") == Files{"lib/p.svh", "x/a/a.sv"});
        CHECK(renamed_from(analyzer, tree, "x/b/b.sv", "knob") == Files{"x/b/b.sv", "x/b/p.sv"});
        CHECK(renamed_from(analyzer, tree, "lib/p.svh", "knob") == Files{"lib/p.svh", "x/a/a.sv"});
    }
    SECTION("at every step, asked from either project") {
        TempTree tree("include-steps");
        tree.write("s/top2.sv", "`include \"top.sv\"\n");
        tree.write("s/top.sv", "package p;\n`include \"x.svh\"\nendpackage\n");
        tree.write("s/x.svh", "int knob;\n");
        tree.write("a/a.sv", use("a"));
        tree.write("b/b.sv", use("b"));
        Analyzer analyzer;
        load_projects(analyzer, tree,
                      {{"a", {"s/top.sv", "a/a.sv"}}, {"b", {"s/top2.sv", "b/b.sv"}}});
        const Files all{"a/a.sv", "b/b.sv", "s/x.svh"};
        CHECK(renamed_from(analyzer, tree, "a/a.sv", "knob") == all);
        CHECK(renamed_from(analyzer, tree, "b/b.sv", "knob") == all);
        CHECK(renamed_from(analyzer, tree, "s/x.svh", "knob") == all);
    }
    SECTION("and so are its macros") {
        TempTree tree("include-macro");
        tree.write("lib/lazyverilog.toml", "[design]\n");
        tree.write("lib/all.sv", "`include \"d.svh\"\n");
        tree.write("lib/d.svh", "`define SET(n) n = 1;\n");
        tree.write("x/a/a.sv", "module a;\n int knob, other;\n initial `SET(knob)\nendmodule\n");
        tree.write("x/b/d.sv", "`define SET(n) other = 1;\n");
        tree.write("x/b/b.sv", "module b;\n int other;\n initial `SET(q)\nendmodule\n");
        Analyzer analyzer;
        load_projects(analyzer, tree,
                      {{"x/a", {"lib/all.sv", "x/a/a.sv"}}, {"x/b", {"x/b/d.sv", "x/b/b.sv"}}});
        CHECK(renamed_from(analyzer, tree, "x/a/a.sv", "other") == Files{"x/a/a.sv"});
        CHECK(renamed_from(analyzer, tree, "x/a/a.sv", "knob") == Files{"x/a/a.sv"});
    }
}

TEST_CASE("rename: a header two projects share, with a package of one name in each",
          "[rename][rename-complete]") {
    const std::string package = "package p;\n int knob;\nendpackage\n";
    const std::string header = "function int hh(); import p::*; return knob; endfunction\n";
    const bool deep = GENERATE(false, true), listed = GENERATE(false, true),
               inside = GENERATE(false, true); // the module, or before it
    const auto use = [&](const std::string& module) {
        const std::string include = "`include \"../inc/h.svh\"\n";
        return (inside ? "" : include) + "module " + module + ";\n int alone;\n" +
               (inside ? include : "") + " initial p::knob = alone;\nendmodule\n";
    };
    TempTree tree("shared-header");
    tree.write("a/p.sv", package);
    tree.write("b/p.sv", package);
    tree.write("a/a.sv", use("a"));
    tree.write("b/b.sv", use("b"));
    tree.write("inc/h.svh", deep ? "`include \"h2.svh\"\n" : header);
    tree.write("inc/h2.svh", header);
    Analyzer analyzer;
    std::vector<std::string> a{"a/p.sv", "a/a.sv"}, b{"b/p.sv", "b/b.sv"};
    if (listed) // and compiled on its own by each
        for (auto* files : {&a, &b})
            files->push_back(deep ? "inc/h2.svh" : "inc/h.svh");
    load_projects(analyzer, tree, {{"a", a}, {"b", b}});
    const std::string shared = deep ? "inc/h2.svh" : "inc/h.svh";
    for (const std::string file : {"a/p.sv", "b/p.sv"}) {
        const auto answer = renamed_from(analyzer, tree, file, "knob");
        INFO(file << ": " << *answer.begin());
        REQUIRE(answer.size() == 1);
        CHECK(answer.begin()->find("cannot tell whose `knob`") != std::string::npos);
    }
    // In a module it stands once in each, and means both.
    const auto answer = renamed_from(analyzer, tree, shared, "knob");
    if (inside)
        CHECK(answer == std::set<std::string>{"a/a.sv", "a/p.sv", "b/b.sv", "b/p.sv", shared});
    else
        CHECK(answer.begin()->find("have a `p` each") != std::string::npos);
    // What is not of either package is not in doubt.
    CHECK(renamed_from(analyzer, tree, "a/a.sv", "alone") == std::set<std::string>{"a/a.sv"});
}

TEST_CASE("rename: a listed file two projects share, with units of one name in each",
          "[rename][rename-complete]") {
    TempTree tree("shared-listed");
    const std::string package = "package p;\n typedef struct { int fld, both; } s_t;\n"
                                " function int pf(int arg); return arg; endfunction\n"
                                " class base;\n  virtual function void vf(); endfunction\n"
                                " endclass\nendpackage\n";
    const std::string sub = "module sub #(parameter int W = 1) (input logic clk);\n"
                            " logic sig;\nendmodule\n";
    for (const std::string dir : {"a/", "b/"}) {
        tree.write(dir + "p.sv", package);
        tree.write(dir + "sub.sv", sub);
    }
    tree.write("common/x.sv", "module x;\n logic clk; int fld, W, sig, arg; p::s_t v;\n"
                              " sub #(.W(2)) u(.clk(clk));\n"
                              " class c extends p::base;\n"
                              "  virtual function void vf(); endfunction\n endclass\n"
                              " initial begin\n  v.fld = fld; v = '{fld: 1, both: 2};\n"
                              "  u.sig = sig; W = p::pf(.arg(arg));\n end\nendmodule\n");
    Analyzer analyzer;
    load_projects(analyzer, tree,
                  {{"a", {"a/p.sv", "a/sub.sv", "common/x.sv"}},
                   {"b", {"b/p.sv", "b/sub.sv", "common/x.sv"}}});
    using Files = std::set<std::string>;
    // Its own names are not in doubt, whichever `sub` it has.
    for (const std::string own : {"clk", "fld", "W", "sig", "arg"}) {
        INFO(own);
        CHECK(renamed_from(analyzer, tree, "common/x.sv", own) == Files{"common/x.sv"});
    }
    // What each project has one of cannot change in one alone.
    for (const auto& [file, name] : std::vector<std::pair<std::string, std::string>>{
             {"sub.sv", "clk"}, {"sub.sv", "W"}, {"sub.sv", "sig"},
             {"p.sv", "fld"},   {"p.sv", "arg"}, {"p.sv", "both"}})
        for (const std::string dir : {"a/", "b/"}) {
            const auto answer = renamed_from(analyzer, tree, dir + file, name);
            INFO(dir << file << ' ' << name << ": " << *answer.begin());
            CHECK(answer.begin()->find("cannot tell whose") != std::string::npos);
        }
    const auto answer = renamed_from(analyzer, tree, "a/p.sv", "vf");
    INFO(*answer.begin());
    CHECK((answer == Files{"a/p.sv", "b/p.sv", "common/x.sv"} ||
           answer.begin()->find("not renaming it") != std::string::npos));
}

TEST_CASE("rename: a listed file is of the project around it as well", "[rename][rename-complete]") {
    // app lists lib/m.sv; lib/n.sv, which only lib has, uses it too.
    TempTree tree("rename-around");
    const auto root = tree.write("app/lazyverilog.toml", "[design]\n").parent_path();
    tree.write("lib/lazyverilog.toml", "[design]\n");
    const std::string text = "module m(input knob);\nendmodule\n";
    const auto listed = tree.write("lib/m.sv", text);
    const auto other = tree.write("lib/n.sv", "module n;\n  m u(.knob(1'b1));\nendmodule\n");
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs({{root, {listed.string()}, false}});
    analyzer.set_extra_files({listed.string(), other.string()});
    analyzer.wait_for_background_index_idle();
    analyzer.open(uri_from_path(listed), text);
    const auto edit = provide_rename(analyzer, rename_run_at(uri_from_path(listed), 0, 16));
    CHECK(edit.changes->size() == 2);
}

TEST_CASE("rename: what two projects list is renamed in both", "[rename][rename-complete]") {
    // Each lists ../shared/common.sv, which is in neither's directory; `c` has
    // a package of that name of its own.
    TempTree tree("rename-shared");
    const std::string common = "package common;\n  int knob;\nendpackage\n";
    const auto use = [](const std::string& module) {
        return "module " + module + ";\n  import common::*;\n  initial knob = 1;\nendmodule\n";
    };
    const auto shared = tree.write("shared/common.sv", common);
    std::map<std::string, std::string> files;
    std::vector<ProjectCompilationInputs> projects;
    std::vector<std::string> all{shared.string()};
    for (const std::string name : {"a", "b", "c"}) {
        const auto root = tree.write(name + "/lazyverilog.toml", "[design]\n").parent_path();
        const auto user = tree.write(name + "/" + name + ".sv", use(name));
        const auto package = name == "c" ? tree.write("c/common.sv", common) : shared;
        projects.push_back({root, {package.string(), user.string()}, false});
        files[name] = uri_from_path(user);
        all.push_back(user.string());
        if (name == "c")
            all.push_back(package.string());
    }
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_project_compilation_inputs(projects);
    analyzer.set_extra_files(all);
    analyzer.wait_for_background_index_idle();
    const auto shared_uri = uri_from_path(shared);
    using Places = std::set<std::pair<int, int>>;
    const auto check = [&](const std::string& uri, int line, int col) {
        CAPTURE(uri);
        const auto edit = provide_rename(analyzer, rename_run_at(uri, line, col));
        CHECK(edit_starts(edit, shared_uri) == Places{{1, 6}});
        CHECK(edit_starts(edit, files["a"]) == Places{{2, 10}});
        CHECK(edit_starts(edit, files["b"]) == Places{{2, 10}});
        CHECK(edit.changes->size() == 3);
    };
    analyzer.open(files["a"], use("a"));
    check(files["a"], 2, 11);
    analyzer.open(files["b"], use("b"));
    check(files["b"], 2, 11);
    analyzer.open(shared_uri, common);
    check(shared_uri, 1, 7);
    analyzer.open(files["c"], use("c"));
    const auto edit = provide_rename(analyzer, rename_run_at(files["c"], 2, 11));
    CHECK(edit.changes->size() == 2);
    CHECK_FALSE(edit.changes->contains(shared_uri));
}

namespace {

/// Projects that each have a user of `` `CHK `` and a filelist, indexed.
struct MacroProjects {
    TempTree tree;
    Analyzer analyzer;
    std::vector<ProjectCompilationInputs> projects;
    std::vector<std::string> all;

    explicit MacroProjects(const std::string& name) : tree(name) {}

    static std::string use(const std::string& header) {
        return "`include \"" + header + "\"\nmodule m;\n  `CHK(1)\nendmodule\n";
    }
    /// Adds the project @p name, whose filelist names @p files of it.
    void add(const std::string& name, const std::map<std::string, std::string>& files) {
        const auto root = tree.write(name + "/lazyverilog.toml", "[design]\n").parent_path();
        ProjectCompilationInputs project{root, {}, false};
        for (const auto& [file, text] : files) {
            const auto path = tree.write(name + "/" + file, text).string();
            if (!file.ends_with(".svh"))
                project.files.push_back(path);
            all.push_back(path);
        }
        projects.push_back(std::move(project));
    }
    void index() {
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
        analyzer.set_project_compilation_inputs(projects);
        analyzer.set_extra_files(all);
        analyzer.wait_for_background_index_idle();
    }
    std::string open(const std::string& file) {
        const auto path = tree.root / file;
        std::ifstream in(path, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        analyzer.open(uri_from_path(path), text.str());
        return uri_from_path(path);
    }
    /// The files, by the root of the tree, that references and a rename from the use
    /// of `` `CHK `` in @p file are in.
    void check(const std::string& file, const std::set<std::string>& want) {
        CAPTURE(file);
        const auto uri = open(file);
        std::set<std::string> uris, referred, changed;
        for (const auto& each : want)
            uris.insert(uri_from_path(tree.root / each));
        for (const auto& ref : analyzer.find_references(uri, 2, 4, true))
            referred.insert(ref.uri);
        CHECK(referred == uris);
        const auto edit = provide_rename(analyzer, rename_run_at(uri, 2, 4));
        for (const auto& [at, edits] : *edit.changes)
            changed.insert(at);
        CHECK(changed == uris);
    }
};

} // namespace

TEST_CASE("a macro each project defines for itself is one of each",
          "[project-root][module-proximity][rename-complete]") {
    MacroProjects two("macro-of-each");
    for (const std::string name : {"a", "b"})
        two.add(name, {{"chk.svh", "`define CHK(x) assert final (x);\n"},
                       {"m.sv", MacroProjects::use("chk.svh")}});
    two.index();
    // The other project closed, then open.
    two.check("a/m.sv", {"a/chk.svh", "a/m.sv"});
    two.check("b/m.sv", {"b/chk.svh", "b/m.sv"});
    two.check("a/m.sv", {"a/chk.svh", "a/m.sv"});
}

TEST_CASE("a macro of a header two projects share is one of both",
          "[project-root][module-proximity][rename-complete]") {
    // The header is in no project; `c` has one of its own.
    MacroProjects three("macro-of-both");
    const auto shared =
        three.tree.write("shared/chk.svh", "`define CHK(x) assert final (x);\n").string();
    for (const std::string name : {"a", "b"})
        three.add(name, {{"m.sv", MacroProjects::use("../shared/chk.svh")}});
    three.add("c", {{"chk.svh", "`define CHK(x) assert final (x);\n"},
                    {"m.sv", MacroProjects::use("chk.svh")}});
    three.index();
    const std::set<std::string> both{"shared/chk.svh", "a/m.sv", "b/m.sv"};
    three.check("a/m.sv", both);
    three.check("b/m.sv", both);
    three.check("c/m.sv", {"c/chk.svh", "c/m.sv"});
}

TEST_CASE("rename: a macro another project uses without a definition is refused",
          "[project-root][rename-complete]") {
    // `b` defines no CHK: what it has can only be the one of `a`.
    MacroProjects two("macro-borrowed");
    two.add("a", {{"chk.svh", "`define CHK(x) assert final (x);\n"},
                  {"m.sv", MacroProjects::use("chk.svh")}});
    two.add("b", {{"m.sv", "module m;\n\n  `CHK(1)\nendmodule\n"}});
    two.index();
    try {
        provide_rename(two.analyzer, rename_run_at(two.open("a/m.sv"), 2, 4));
        FAIL("a macro was renamed under another project that uses it");
    } catch (const RenameRefused& e) {
        CHECK(std::string(e.what()).find("another project") != std::string::npos);
    }
    // Asked from `b`, it is the one go-to-definition finds, wherever it is used.
    two.check("b/m.sv", {"a/chk.svh", "a/m.sv", "b/m.sv"});
}

namespace {

/// One indexed file under proj/ (with a lazyverilog.toml), opened.
std::string open_one_project_file(Analyzer& analyzer, const TempTree& tree,
                                  const std::string& relative, const std::string& text) {
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto path = tree.write("proj/" + relative, text);
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({path.string()});
    analyzer.wait_for_background_index_idle();
    const auto uri = uri_from_path(path);
    analyzer.open(uri, text);
    return uri;
}

} // namespace

TEST_CASE("rename: a new method in a class extending an unindexed base is renamed",
          "[rename][override-chain]") {
    // uvm-core not in the filelist.  Nothing says my_helper overrides anything,
    // so it renames as it always did; a `super.build_phase` does say so.
    const std::string text = "class my_test extends uvm_test;\n" // 0
                             "  function void my_helper();\n"    // 1
                             "  endfunction\n"                   // 2
                             "  function void build_phase();\n"  // 3
                             "    super.build_phase();\n"        // 4
                             "    my_helper();\n"                // 5
                             "  endfunction\n"                   // 6
                             "endclass\n";
    TempTree tree("override-chain-unindexed");
    Analyzer analyzer;
    const auto uri = open_one_project_file(analyzer, tree, "t.sv", text);

    const auto edit = provide_rename(analyzer, rename_run_at(uri, 1, 18));
    CHECK(edit_starts(edit, uri) == std::set<std::pair<int, int>>{{1, 16}, {5, 4}});

    try {
        provide_rename(analyzer, rename_run_at(uri, 3, 18));
        FAIL("an override of an unindexed base was renamed");
    } catch (const RenameRefused& e) {
        CHECK(std::string(e.what()).find("uvm_test") != std::string::npos);
    }
}

TEST_CASE("rename: buffers under no project rename their override chain",
          "[rename][override-chain]") {
    // No lazyverilog.toml anywhere: there is no project to protect.
    TempTree tree("override-chain-no-project");
    const auto base = tree.write("b/base.sv", kOverrideBase);
    const auto derived = tree.write("b/derived.sv", kOverrideDerived);
    Analyzer analyzer;
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.open(uri_from_path(base), std::string(kOverrideBase));
    const auto uri = uri_from_path(derived);
    analyzer.open(uri, std::string(kOverrideDerived));

    const auto edit = provide_rename(analyzer, rename_run_at(uri, 1, 33));
    CHECK(edit_starts(edit, uri_from_path(base)) == std::set<std::pair<int, int>>{{1, 24}});
    CHECK(edit_starts(edit, uri).size() == 4);
}

TEST_CASE("rename: an override chain keeps to its own package's class",
          "[rename][override-chain]") {
    // pa::drv and pb::drv share a bare name; only pb's is in the chain.
    const std::string a_text = "package pa;\n"
                               "class drv;\n"
                               "  virtual function void run();\n"
                               "  endfunction\n"
                               "endclass\n"
                               "endpackage\n";
    const std::string b_text = "package pb;\n"                       // 0
                               "class drv;\n"                        // 1
                               "  virtual function void run();\n"    // 2
                               "  endfunction\n"                     // 3
                               "endclass\n"                          // 4
                               "class child extends drv;\n"          // 5
                               "  virtual function void run();\n"    // 6
                               "  endfunction\n"                     // 7
                               "endclass\n"                          // 8
                               "endpackage\n";
    TempTree tree("override-chain-packages");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto a = tree.write("proj/a/pa.sv", a_text);
    const auto b = tree.write("proj/b/pb.sv", b_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({a.string(), b.string()});
    analyzer.wait_for_background_index_idle();
    const auto uri = uri_from_path(b);
    analyzer.open(uri, b_text);

    for (const auto& [line, col] : {std::pair{6, 25}, std::pair{2, 25}}) {
        CAPTURE(line, col);
        const auto edit = provide_rename(analyzer, rename_run_at(uri, line, col));
        CHECK(edit_starts(edit, uri) == std::set<std::pair<int, int>>{{2, 24}, {6, 24}});
        CHECK(edit_starts(edit, uri_from_path(a)).empty());
    }
}

TEST_CASE("rename: a handle of a class that only inherits the method is in the chain",
          "[rename][override-chain]") {
    const std::string text = "class c1 #(type T = int);\n"   // 0
                             "  virtual function void m();\n" // 1
                             "  endfunction\n"               // 2
                             "endclass\n"                    // 3
                             "class c2 extends c1 #(int);\n" // 4
                             "endclass\n"                    // 5
                             "class c3 extends c2;\n"        // 6
                             "  function void m();\n"        // 7
                             "    super.m();\n"              // 8
                             "  endfunction\n"               // 9
                             "endclass\n"                    // 10
                             "module top;\n"                 // 11
                             "  c2 h;\n"                     // 12
                             "  initial h.m();\n"            // 13
                             "endmodule\n";
    TempTree tree("override-chain-inherited-handle");
    Analyzer analyzer;
    const auto uri = open_one_project_file(analyzer, tree, "d.sv", text);

    // The same edit wherever the rename starts.
    const std::set<std::pair<int, int>> want = {{1, 24}, {7, 16}, {8, 10}, {13, 12}};
    for (const auto& [line, col] : {std::pair{1, 24}, std::pair{7, 16}, std::pair{13, 12}}) {
        CAPTURE(line, col);
        CHECK(edit_starts(provide_rename(analyzer, rename_run_at(uri, line, col)), uri) == want);
        // documentHighlight walks up from each occurrence instead of down.
        std::set<std::pair<int, int>> highlighted;
        for (const auto& ref : analyzer.find_references(uri, line, col, true, true))
            highlighted.emplace(ref.line, ref.col);
        CHECK(highlighted == want);
    }
}

TEST_CASE("rename: an override chain in a UVM include layout keeps to its package",
          "[rename][override-chain]") {
    // Two packages include a same-named drv from one directory; child is pb's.
    // Its `super.run` must resolve through pb, not the first drv by path.
    const std::string drv = "class drv;\n"
                            "  virtual function void run();\n"
                            "  endfunction\n"
                            "endclass\n";
    const std::string child = "class child extends drv;\n"     // 0
                              "  virtual function void run();\n" // 1
                              "    super.run();\n"               // 2
                              "  endfunction\n"                  // 3
                              "endclass\n";
    TempTree tree("override-chain-uvm-layout");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto pa_drv = tree.write("proj/pa_drv.svh", drv);
    const auto pb_drv = tree.write("proj/pb_drv.svh", drv);
    const auto ch = tree.write("proj/pb_child.svh", child);
    const auto pa = tree.write("proj/pa_pkg.sv", "package pa;\n`include \"pa_drv.svh\"\nendpackage\n");
    const auto pb = tree.write(
        "proj/pb_pkg.sv",
        "package pb;\n`include \"pb_drv.svh\"\n`include \"pb_child.svh\"\nendpackage\n");
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pa.string(), pb.string()});
    analyzer.wait_for_background_index_idle();
    const auto uri = uri_from_path(ch);
    analyzer.open(uri, child);

    const auto edit = provide_rename(analyzer, rename_run_at(uri, 1, 25));
    CHECK(edit_starts(edit, uri) == std::set<std::pair<int, int>>{{1, 24}, {2, 10}});
    CHECK(edit_starts(edit, uri_from_path(pb_drv)) == std::set<std::pair<int, int>>{{1, 24}});
    CHECK(edit_starts(edit, uri_from_path(pa_drv)).empty());
    CHECK(analyzer.find_references(uri, 1, 25, true, true).size() == 2);
}

TEST_CASE("rename: an explicit import outranks a wildcard in an override chain",
          "[rename][override-chain]") {
    // `import pa::*; import pb::drv;` -- `drv` is pb's.
    const std::string pa_text =
        "package pa;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string pb_text =
        "package pb;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string top_text = "module top;\n"        // 0
                                 "  import pa::*;\n"    // 1
                                 "  import pb::drv;\n"  // 2
                                 "  drv h;\n"           // 3
                                 "  initial h.run();\n" // 4
                                 "endmodule\n";
    TempTree tree("override-chain-explicit-import");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto pa = tree.write("proj/pa.sv", pa_text);
    const auto pb = tree.write("proj/pb.sv", pb_text);
    const auto top = tree.write("proj/top.sv", top_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pa.string(), pb.string(), top.string()});
    analyzer.wait_for_background_index_idle();
    const auto pb_uri = uri_from_path(pb);
    analyzer.open(pb_uri, pb_text);
    const auto top_uri = uri_from_path(top);

    const auto edit = provide_rename(analyzer, rename_run_at(pb_uri, 2, 25));
    CHECK(edit_starts(edit, pb_uri) == std::set<std::pair<int, int>>{{2, 24}});
    CHECK(edit_starts(edit, top_uri) == std::set<std::pair<int, int>>{{4, 12}});

    const auto pa_uri = uri_from_path(pa);
    analyzer.open(pa_uri, pa_text);
    const auto pa_edit = provide_rename(analyzer, rename_run_at(pa_uri, 2, 25));
    CHECK(edit_starts(pa_edit, pa_uri) == std::set<std::pair<int, int>>{{2, 24}});
    CHECK(edit_starts(pa_edit, top_uri).empty());
}

TEST_CASE("rename: a module after a package's class is not in that package",
          "[rename][override-chain]") {
    // top.sv's package pa ends before module top, which imports pb: its
    // `drv h` is pb's even though pa's class foo is the last class above.
    const std::string drv = "class drv;\n  virtual function void run();\n  endfunction\nendclass\n";
    const std::string pb_text = "package pb;\n" + drv + "endpackage\n";
    const std::string top_text = "package pa;\n"           // 0
                                 "`include \"a_drv.svh\"\n" // 1
                                 "class foo;\n"             // 2
                                 "endclass\n"               // 3
                                 "endpackage\n"             // 4
                                 "module top;\n"            // 5
                                 "  import pb::*;\n"        // 6
                                 "  drv h;\n"               // 7
                                 "  initial h.run();\n"     // 8
                                 "endmodule\n";
    TempTree tree("override-chain-module-after-package");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto a_drv = tree.write("proj/a_drv.svh", drv);
    const auto pb = tree.write("proj/pb.sv", pb_text);
    const auto top = tree.write("proj/top.sv", top_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pb.string(), top.string()});
    analyzer.wait_for_background_index_idle();
    const auto pb_uri = uri_from_path(pb);
    analyzer.open(pb_uri, pb_text);

    const auto edit = provide_rename(analyzer, rename_run_at(pb_uri, 2, 24));
    CHECK(edit_starts(edit, pb_uri) == std::set<std::pair<int, int>>{{2, 24}});
    CHECK(edit_starts(edit, uri_from_path(top)) == std::set<std::pair<int, int>>{{8, 12}});
    CHECK(edit_starts(edit, uri_from_path(a_drv)).empty());
}

TEST_CASE("rename: a call site starts the chain from the class its own occurrence means",
          "[rename][override-chain]") {
    // pa is nearer by path, but `import pb::drv` names pb's class: renaming
    // from `h.run` renames pb's chain and always includes the cursor.
    const std::string pa_text =
        "package pa;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string pb_text =
        "package pb;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string top_text = "module top;\n"        // 0
                                 "  import pa::*;\n"    // 1
                                 "  import pb::drv;\n"  // 2
                                 "  drv h;\n"           // 3
                                 "  initial h.run();\n" // 4
                                 "endmodule\n";
    TempTree tree("override-chain-call-site");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto pa = tree.write("proj/pa.sv", pa_text);
    const auto pb = tree.write("proj/b/pb.sv", pb_text);
    const auto top = tree.write("proj/top.sv", top_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pa.string(), pb.string(), top.string()});
    analyzer.wait_for_background_index_idle();
    const auto top_uri = uri_from_path(top);
    analyzer.open(top_uri, top_text);

    // The answer must not depend on which files are open: go to definition
    // opens pa.sv, whose `run` the cursor's definition may name.
    const auto check = [&] {
        const auto edit = provide_rename(analyzer, rename_run_at(top_uri, 4, 13));
        CHECK(edit_starts(edit, top_uri) == std::set<std::pair<int, int>>{{4, 12}});
        CHECK(edit_starts(edit, uri_from_path(pb)) == std::set<std::pair<int, int>>{{2, 24}});
        CHECK(edit_starts(edit, uri_from_path(pa)).empty());
        std::set<std::pair<int, int>> highlighted;
        for (const auto& ref : analyzer.find_references(top_uri, 4, 13, true, true))
            highlighted.emplace(ref.line, ref.col);
        CHECK(highlighted == std::set<std::pair<int, int>>{{4, 12}});
    };
    SECTION("only top.sv open") { check(); }
    SECTION("pa.sv open too") {
        analyzer.open(uri_from_path(pa), pa_text);
        check();
    }
    SECTION("pa.sv and pb.sv open too") {
        analyzer.open(uri_from_path(pa), pa_text);
        analyzer.open(uri_from_path(pb), pb_text);
        check();
    }
}

TEST_CASE("definition: a same-named class follows the asking file's imports",
          "[definition][override-chain][module-proximity]") {
    // pa.sv is nearer to top.sv by path, but top imports pb: `drv` and
    // `h.run` are pb's, and rename agrees from either end.  b/user.sv, nearer
    // to pb, imports pa: the other direction.
    const std::string pa_text =
        "package pa;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string pb_text =
        "package pb;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n";
    const std::string top_text = "module top;\n"        // 0
                                 "  import pb::*;\n"    // 1
                                 "  drv h;\n"           // 2
                                 "  initial h.run();\n" // 3
                                 "endmodule\n";
    const std::string user_text = "module user;\n"       // 0
                                  "  import pa::*;\n"    // 1
                                  "  drv h;\n"           // 2
                                  "  initial h.run();\n" // 3
                                  "endmodule\n";
    TempTree tree("definition-import-ranking");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto pa = tree.write("proj/pa.sv", pa_text);
    const auto pb = tree.write("proj/b/pb.sv", pb_text);
    const auto top = tree.write("proj/top.sv", top_text);
    const auto user = tree.write("proj/b/user.sv", user_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pa.string(), pb.string(), top.string(), user.string()});
    analyzer.wait_for_background_index_idle();
    const auto pa_uri = uri_from_path(pa);
    const auto pb_uri = uri_from_path(pb);
    const auto top_uri = uri_from_path(top);
    const auto user_uri = uri_from_path(user);
    analyzer.open(top_uri, top_text);
    analyzer.open(user_uri, user_text);

    const auto lands = [&](const std::string& uri, int line, int col) {
        const auto def = analyzer.definition_of(uri, line, col);
        REQUIRE(def);
        return std::pair{def->uri, def->line};
    };
    CHECK(lands(top_uri, 2, 3) == std::pair{pb_uri, 1});
    CHECK(lands(top_uri, 3, 13) == std::pair{pb_uri, 2});
    CHECK(lands(user_uri, 2, 3) == std::pair{pa_uri, 1});
    CHECK(lands(user_uri, 3, 13) == std::pair{pa_uri, 2});

    // Go to definition opens pb.sv; renaming there must edit what renaming
    // from the call site does.
    analyzer.open(pb_uri, pb_text);
    const auto from_call = provide_rename(analyzer, rename_run_at(top_uri, 3, 13));
    const auto from_def = provide_rename(analyzer, rename_run_at(pb_uri, 2, 25));
    for (const auto* edit : {&from_call, &from_def}) {
        CHECK(edit_starts(*edit, top_uri) == std::set<std::pair<int, int>>{{3, 12}});
        CHECK(edit_starts(*edit, pb_uri) == std::set<std::pair<int, int>>{{2, 24}});
        CHECK(edit_starts(*edit, pa_uri).empty());
        CHECK(edit_starts(*edit, user_uri).empty());
    }
}

TEST_CASE("definition: an unimported same-named class does not hide an imported typedef",
          "[definition][module-proximity]") {
    // pa and pb both declare class cfg; the use imports neither in its own
    // scope, but pc's typedef.  The use is the `cfg c;` in @p top_text.
    const auto check = [](const std::string& top_text) {
        TempTree tree("definition-import-ranking-typedef");
        tree.write("proj/lazyverilog.toml", "[design]\n");
        const auto pc = tree.write("proj/pc.sv", "package pc;\n  typedef int cfg;\nendpackage\n");
        const auto pa =
            tree.write("proj/x/pa.sv", "package pa;\nclass cfg;\nendclass\nendpackage\n");
        const auto pb =
            tree.write("proj/x/pb.sv", "package pb;\nclass cfg;\nendclass\nendpackage\n");
        tree.write("proj/end.svh", "endmodule\n");
        // Both put their import below any line the uses below are on.
        tree.write("proj/imports.svh", std::string(49, '\n') + "`define IMPORTS import pc::*;\n");
        tree.write("proj/import_body.svh", std::string(49, '\n') + "import pc::*;\n");
        const auto top = tree.write("proj/top.sv", top_text);
        Analyzer analyzer;
        analyzer.set_project_index_publish_debounce_ms(0);
        analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
        analyzer.set_extra_files({pc.string(), pa.string(), pb.string(), top.string()});
        analyzer.wait_for_background_index_idle();
        const auto top_uri = uri_from_path(top);
        analyzer.open(top_uri, top_text);

        const auto use = top_text.find("cfg c;");
        const auto line_start = top_text.rfind('\n', use) + 1; // npos + 1 == 0
        const auto line = (int)std::count(top_text.begin(), top_text.begin() + use, '\n');
        const auto def = analyzer.definition_of(top_uri, line, (int)(use - line_start));
        REQUIRE(def);
        CHECK(def->uri == uri_from_path(pc));
        CHECK(def->line == 1);
    };
    SECTION("no class imported") {
        check("module top;\n  import pc::*;\n  cfg c;\nendmodule\n");
    }
    SECTION("a class imported only in another module") {
        check("module a;\n  import pb::*;\nendmodule\n"
              "module b;\n  import pc::*;\n  cfg c;\nendmodule\n");
    }
    SECTION("a class imported after the use") {
        check("module b;\n  import pc::*;\n  cfg c;\n  import pb::*;\nendmodule\n");
    }
    // A line range alone cannot tell design units that share a line apart.
    SECTION("a class imported in an earlier module on the same line") {
        check("module a; import pb::*; endmodule module b; import pc::*; cfg c; endmodule\n");
    }
    SECTION("a class imported later on the same line") {
        check("module b; import pc::*; cfg c; import pb::*; endmodule\n");
    }
    // The unit ends where the asking file spells its end, not in an expansion.
    SECTION("a class imported in a module ended by a macro") {
        check("`define END endmodule\n"
              "module a;\n  import pb::*;\n`END\n"
              "module b;\n  import pc::*;\n  cfg c;\nendmodule\n");
    }
    SECTION("a class imported in a module ended by a macro on the same line") {
        check("`define END endmodule\n"
              "module a; import pb::*; `END module b; import pc::*; cfg c; endmodule\n");
    }
    SECTION("a class imported in a module ended by an include") {
        check("module a;\n  import pb::*;\n`include \"end.svh\"\n"
              "module b;\n  import pc::*;\n  cfg c;\nendmodule\n");
    }
    SECTION("an import in a module ended by an include reaches its uses") {
        // The header's `endmodule` is on its line 1, above the import.
        check("\n\nmodule b;\n  import pc::*;\n  cfg c;\n`include \"end.svh\"\n");
    }
    // The import starts where the asking file spells it, not at the define.
    SECTION("an import written by a macro defined further down a header") {
        check("`include \"imports.svh\"\nmodule b;\n  `IMPORTS\n  cfg c;\nendmodule\n");
    }
    SECTION("an import written by an include") {
        check("module b;\n`include \"import_body.svh\"\n  cfg c;\nendmodule\n");
    }
    SECTION("a file-scope import written by an include") {
        check("`include \"import_body.svh\"\nmodule b;\n  cfg c;\nendmodule\n");
    }
    SECTION("a class imported in a module ended by an include on the same line") {
        check("module a; import pb::*; `include \"end.svh\" module b; import pc::*; cfg c; "
              "endmodule\n");
    }
}

TEST_CASE("definition: an inherited member follows the imported class's own base",
          "[definition][override-chain][module-proximity]") {
    // pa's drv (nearer) declares run; pb's drv only inherits it from pb's base.
    const std::string pb_text = "package pb;\n"                        // 0
                                "class base;\n"                        // 1
                                "  virtual function void run();\n"     // 2
                                "  endfunction\n"                      // 3
                                "endclass\n"                           // 4
                                "class drv extends base;\n"            // 5
                                "endclass\n"                           // 6
                                "endpackage\n";
    const std::string top_text = "module top;\n"        // 0
                                 "  import pb::*;\n"    // 1
                                 "  drv h;\n"           // 2
                                 "  initial h.run();\n" // 3
                                 "endmodule\n";
    TempTree tree("definition-import-ranking-inherited");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto pa = tree.write(
        "proj/pa.sv",
        "package pa;\nclass drv;\n  virtual function void run();\n  endfunction\nendclass\nendpackage\n");
    const auto pb = tree.write("proj/b/pb.sv", pb_text);
    const auto top = tree.write("proj/top.sv", top_text);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_extra_files({pa.string(), pb.string(), top.string()});
    analyzer.wait_for_background_index_idle();
    const auto pb_uri = uri_from_path(pb);
    const auto top_uri = uri_from_path(top);
    analyzer.open(top_uri, top_text);

    const auto def = analyzer.definition_of(top_uri, 3, 13);
    REQUIRE(def);
    CHECK(def->uri == pb_uri);
    CHECK(def->line == 2);
    const auto edit = provide_rename(analyzer, rename_run_at(top_uri, 3, 13));
    CHECK(edit_starts(edit, pb_uri) == std::set<std::pair<int, int>>{{2, 24}});
    CHECK(edit_starts(edit, uri_from_path(pa)).empty());
}

TEST_CASE("the ranked candidate files keep the shards they point to", "[module-proximity]") {
    // An index worker can replace a shard while a request walks its candidates:
    // they are the request's to read until it lets go, and nobody's after.
    TempTree tree("ranked-files-own-shards");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto lib = tree.write("proj/lib.sv", "class lib_c;\nendclass\n");
    const std::string lib_uri = uri_from_path(lib);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({lib.string()});
    analyzer.wait_for_background_index_idle();
    const std::string uri = uri_from_path(tree.write("proj/top.sv", "module top; endmodule\n"));
    analyzer.open(uri, "module top; endmodule\n");

    auto ranked = analyzer.ranked_extra_files(*analyzer.get_state(uri));
    REQUIRE(ranked->size() == 1);
    const std::weak_ptr<const SyntaxIndex> old = ranked->front()->index;
    tree.write("proj/lib.sv", "class lib_c;\n  int added;\nendclass\n");
    analyzer.refresh_changed_extra_files({lib_uri});
    analyzer.wait_for_background_index_idle();
    analyzer.wait_for_index_cache_writes_idle();
    REQUIRE(!old.expired());
    CHECK(ranked->front()->index == old.lock());
    CHECK(ranked->front()->uri == lib_uri);
    ranked.reset();
    CHECK(old.expired());
}

TEST_CASE("references: the override class table does not pin replaced shards",
          "[rename][override-chain]") {
    // A reload replaces every shard.  The table built for an earlier
    // class-method request must not keep the old set alive.
    TempTree tree("override-chain-table-pins");
    tree.write("proj/lazyverilog.toml", "[design]\n");
    const auto base = tree.write("proj/base.sv", kOverrideBase);
    const auto derived = tree.write("proj/derived.sv", kOverrideDerived);
    Analyzer analyzer;
    const std::string uri = open_override_chain(analyzer, base, derived);
    const std::string base_uri = uri_from_path(base);

    std::weak_ptr<const SyntaxIndex> old_base;
    {
        const auto snapshot = analyzer.extra_index_snapshot_ptr();
        for (const auto& shard : *snapshot)
            if (shard.uri == base_uri)
                old_base = shard.index;
    }
    REQUIRE(!old_base.expired());
    REQUIRE(analyzer.find_references(uri, 1, 33, true, true).size() == 4);

    tree.write("proj/base.sv", std::string(kOverrideBase) + "\n");
    analyzer.refresh_changed_extra_files({base_uri});
    analyzer.wait_for_background_index_idle();
    {
        const auto snapshot = analyzer.extra_index_snapshot_ptr();
        REQUIRE(snapshot);
    }
    // The old shard's own cache write may still be queued and holds it; that
    // pin ends with the write, not with the reload.
    analyzer.wait_for_index_cache_writes_idle();
    CHECK(old_base.expired());
    // And the next request still answers from the new shard.
    CHECK(analyzer.find_references(uri, 1, 33, true, true).size() == 4);
}

// Hints and lint ask after every edit, so the names of the whole project must not be read
// again for it.
TEST_CASE("the module a name means is found at the cost of the files that have the name",
          "[project-root][design-units][scaling]") {
    const auto asked = [](int files) {
        TempTree tree("units-cost-" + std::to_string(files));
        std::vector<std::string> paths{tree.write("rtl/leaf.sv", "module leaf(input a); endmodule\n").string()};
        for (int i = 0; i < files; ++i)
            paths.push_back(tree.write("rtl/m" + std::to_string(i) + ".sv",
                                       "module m" + std::to_string(i) + "(input a); endmodule\n")
                                .string());
        const auto uri = uri_from_path(tree.root / "rtl/top.sv");
        const std::string text = "module top; leaf u(.a(1'b0)); endmodule\n";
        Analyzer analyzer;
        analyzer.set_extra_files(paths);
        analyzer.open(uri, text);
        analyzer.wait_for_background_index_idle();
        double spent = 0;
        for (int edit = 1; edit <= 20; ++edit) {
            analyzer.change(uri, text + std::string(edit, '\n'));
            const auto state = analyzer.get_parsed_state(uri);
            REQUIRE(state);
            spent += scaling::cost([&] {
                DesignUnits units(analyzer, state);
                CHECK(units.find("leaf"));
            });
        }
        return spent;
    };
    scaling::check("design unit after an edit, ten times the files", 3, 1,
                   [&] { return asked(60); }, [&] { return asked(600); });
}

TEST_CASE("rename: an `include` a parse did not follow is of the file the search finds",
          "[rename][rename-complete]") {
    // `inc` is searched, `b/sub` is not, though it is nearer and has a file of that name.
    const auto macro = [](const std::string& name) {
        return "`define S2(a) assign a = " + name + ";\n";
    };
    const bool listed = GENERATE(false, true); // by others that follow each
    TempTree tree("include-search");
    tree.write("lazyverilog.toml", "[design]\n");
    const auto found = tree.write("inc/defs.svh", macro("sig"));
    const auto nearer = tree.write("b/sub/defs.svh", macro("other"));
    Analyzer::NotIndexed rest;
    if (!listed)
        rest.files = {found.string(), nearer.string()};
    std::vector<std::string> files{
        tree.write("b/x.sv", "module x(input logic sig, other, output logic q);\n`ifdef OFF\n"
                             "`include \"defs.svh\"\n`S2(q)\n`endif\nendmodule\n").string()};
    if (listed) {
        files.push_back(tree.write("b/sub/y.sv", "`include \"defs.svh\"\n").string());
        files.push_back(tree.write("inc/z.sv", "`include \"defs.svh\"\n").string());
    }
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_root_resolver(std::make_shared<ProjectRootResolver>());
    analyzer.set_parse_inputs_for_root(tree.root, {}, {(tree.root / "inc").string()});
    analyzer.set_project_config({}, {}, files);
    analyzer.wait_for_background_index_idle();
    const auto sig = renamed_from(analyzer, tree, "b/x.sv", "sig", rest);
    REQUIRE(sig.size() == 1);
    CAPTURE(listed, *sig.begin());
    CHECK(sig.begin()->find("S2") != std::string::npos); // refused: the macro says `sig`
    CHECK(renamed_from(analyzer, tree, "b/x.sv", "other", rest) == std::set<std::string>{"b/x.sv"});
}

TEST_CASE("rename: a macro is renamed in a buffer whose edit is being read", "[rename]") {
    TempTree tree("macro-pending");
    const auto user = tree.write("a.sv", "`define WIDTH 8\nmodule a; int x = `WIDTH; endmodule\n");
    const std::string text = "module b; int y = `WIDTH; endmodule\n";
    const auto other = uri_from_path(tree.write("b.sv", text));
    Analyzer analyzer;
    analyzer.open(other, text);
    std::ifstream in(user);
    analyzer.open(uri_from_path(user), std::string((std::istreambuf_iterator<char>(in)), {}));
    analyzer.set_parse_paused(true);
    analyzer.enqueue_parse(other, "\n" + text);
    std::thread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        analyzer.set_parse_paused(false);
    });
    const auto edit = provide_rename(analyzer, rename_run_at(uri_from_path(user), 0, 9));
    release.join();
    const auto starts = edit_starts(edit, other);
    REQUIRE(starts.size() == 1);
    CHECK(starts.begin()->first == 1);
}
