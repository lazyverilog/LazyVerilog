#include "config.hpp"
#include "implicit_project.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

/// Unique directory per test, removed on scope exit.
struct ScanTree {
    fs::path root;

    explicit ScanTree(const std::string& name) {
        root = fs::temp_directory_path() / ("lazyverilog-implicit-" + name);
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::canonical(root);
    }
    ~ScanTree() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    ScanTree(const ScanTree&) = delete;
    ScanTree& operator=(const ScanTree&) = delete;

    fs::path write(const std::string& relative, std::string_view contents = "") const {
        auto path = root / relative;
        fs::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out << contents;
        return path;
    }

    /// The spelling a scan reports for @p relative.
    std::string indexed(const std::string& relative) const {
        return normalize_filesystem_path(root / relative).string();
    }
};

bool has(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

} // namespace

TEST_CASE("implicit scan collects sources and skips tool output", "[implicit-project]") {
    ScanTree tree("skip");
    tree.write("rtl/top.sv");
    tree.write("rtl/legacy.v");
    tree.write("rtl/notes.txt");
    // No toml, so no [design].source_extensions: the defaults only (#215).
    tree.write("rtl/custom.sverilog");
    tree.write(".git/hooks/x.sv");
    tree.write(".cache/lazyverilog/y.sv");
    tree.write("build/gen.sv");
    tree.write("build-debug/gen.sv");
    tree.write("sim/obj_dir/Vtop.sv");
    tree.write("sim/xcelium.d/w.sv");
    tree.write("fpga/proj.runs/impl.v");
    tree.write("node_modules/pkg/a.sv");

    auto scan = scan_implicit_root(tree.root);

    CHECK_FALSE(scan.over_limit);
    CHECK(scan.files == std::vector<std::string>{tree.indexed("rtl/legacy.v"),
                                                 tree.indexed("rtl/top.sv")});
    CHECK(scan.file_sizes.size() == scan.files.size());
}

TEST_CASE("implicit scan prunes a subtree with its own lazyverilog.toml", "[implicit-project]") {
    ScanTree tree("prune");
    tree.write("rtl/top.sv");
    tree.write("ip/fifo/lazyverilog.toml", "[design]\n");
    tree.write("ip/fifo/rtl/fifo.sv");

    auto scan = scan_implicit_root(tree.root);

    CHECK(scan.files == std::vector<std::string>{tree.indexed("rtl/top.sv")});
}

TEST_CASE("implicit scan puts every header directory on the include path, sorted",
          "[implicit-project]") {
    ScanTree tree("incdir");
    tree.write("rtl/top.sv");
    tree.write("zeta/defs.svh");
    tree.write("include/pkg.vh");
    tree.write("include/more.svh");
    tree.write("alpha/iface.svi");

    auto scan = scan_implicit_root(tree.root);

    CHECK(scan.include_dirs ==
          std::vector<std::string>{normalize_filesystem_path(tree.root / "alpha").string(),
                                   normalize_filesystem_path(tree.root / "include").string(),
                                   normalize_filesystem_path(tree.root / "zeta").string()});
    // Headers are include-path facts, not sources of their own.
    CHECK(scan.files == std::vector<std::string>{tree.indexed("rtl/top.sv")});
}

TEST_CASE("an implicit scan is the same project until a file comes or goes",
          "[implicit-project]") {
    ScanTree tree("same-project");
    tree.write("rtl/a.sv", "module a; endmodule");
    tree.write("inc/defs.svh");
    const auto before = scan_implicit_root(tree.root);
    CHECK(before.headers == std::vector<std::string>{tree.indexed("inc/defs.svh")});
    CHECK(before.lists(tree.indexed("rtl/a.sv")));
    CHECK(before.lists(tree.indexed("inc/defs.svh")));
    CHECK_FALSE(before.lists(tree.indexed("rtl/b.sv")));

    tree.write("rtl/a.sv", "module a; wire longer; endmodule");
    tree.write("rtl/notes.txt");
    tree.write("build/copy.sv");
    CHECK(before.same_project(scan_implicit_root(tree.root)));

    SECTION("a source") {
        tree.write("rtl/b.sv");
    }
    SECTION("a header in a directory that has one") {
        tree.write("inc/more.svh");
    }
    SECTION("a .gitignore") {
        tree.write(".gitignore", "rtl/\n");
    }
    SECTION("a source that is gone") {
        fs::remove(tree.root / "rtl/a.sv");
    }
    CHECK_FALSE(before.same_project(scan_implicit_root(tree.root)));
}

TEST_CASE("a scan lists HDL files that are not indexed for their name", "[implicit-project]") {
    const ScanTree tmp("others");
    for (const auto* name : {"a.sv", "b.v", "c.svh", "d.vh", "e.svi", "f.inc", "g.vp", "h.svp",
                             "i.txt", "j.vlog", "sub/k.inc"})
        tmp.write(name, "");
    const auto names = [](const std::vector<std::string>& paths) {
        std::vector<std::string> result;
        for (const auto& path : paths)
            result.push_back(fs::path(path).filename().string());
        std::ranges::sort(result);
        return result;
    };
    using Names = std::vector<std::string>;
    CHECK(names(scan_implicit_root(tmp.root).others) == Names{"f.inc", "g.vp", "h.svp", "k.inc"});

    // A [design] with extensions of its own hides none of the usual ones.
    DesignConfig design;
    design.source_extensions = {".vlog"};
    design.header_extensions = {".svh"};
    ImplicitScanLimits limits;
    limits.explicit_root = &design;
    limits.top_only = true;
    const auto scan = scan_implicit_root(tmp.root, {}, limits);
    CHECK(names(scan.files) == Names{"j.vlog"});
    CHECK(names(scan.headers) == Names{"c.svh"});
    CHECK(names(scan.others) ==
          Names{"a.sv", "b.v", "d.vh", "e.svi", "f.inc", "g.vp", "h.svp"});
}

TEST_CASE("what an implicit scan leaves out by name alone", "[implicit-project]") {
    const std::vector<std::string> exclude{"vendor/**", "sim", "rtl/*_tb.sv"};
    for (const auto* path :
         {"build/a.sv", "rtl/build_x/a.sv", ".hidden/a.sv", "rtl/x.runs/y/a.sv", "vendor/ip/a.sv",
          "sim/a.sv", "rtl/top_tb.sv", "rtl/a.txt", "rtl/files.f"}) {
        INFO(path);
        CHECK(implicit_scan_skips(path, exclude));
    }
    for (const auto* path : {"a.sv", "rtl/a.v", "rtl/a.svh", "rtl/builder.sv", "rtl/sim/a.sv"}) {
        INFO(path);
        CHECK_FALSE(implicit_scan_skips(path, exclude));
    }
}

TEST_CASE("implicit scan gives up rather than truncating past a limit", "[implicit-project]") {
    ScanTree tree("limit");
    for (int i = 0; i < 5; ++i)
        tree.write("rtl/m" + std::to_string(i) + ".sv");

    ImplicitScanLimits limits;
    limits.max_source_files = 4;
    auto over = scan_implicit_root(tree.root, {}, limits);
    CHECK(over.over_limit);
    CHECK(over.files.empty());
    CHECK(over.include_dirs.empty());
    CHECK(over.over_limit_reason.find("4 source files") != std::string::npos);

    limits.max_source_files = 5;
    auto fits = scan_implicit_root(tree.root, {}, limits);
    CHECK_FALSE(fits.over_limit);
    CHECK(fits.files.size() == 5);

    ImplicitScanLimits entries;
    entries.max_dir_entries = 3;
    CHECK(scan_implicit_root(tree.root, {}, entries).over_limit);
}

TEST_CASE("an implicit scan past a limit asks once, and a yes scans without limits",
          "[implicit-project]") {
    ScanTree tree("consent");
    for (int i = 0; i < 5; ++i)
        tree.write("rtl/m" + std::to_string(i) + ".sv");
    ImplicitScanLimits limits;
    limits.max_source_files = 4;
    const std::string root = normalize_filesystem_path(tree.root).string();

    SECTION("yes") {
        ImplicitScanConsent consent;
        std::vector<std::string> asked;
        auto yes = [&](const std::string& reason) -> std::optional<bool> {
            asked.push_back(reason);
            return true;
        };
        auto scan = scan_implicit_root_with_consent(tree.root, {}, limits, consent, yes);
        CHECK_FALSE(scan.over_limit);
        CHECK(scan.files.size() == 5);
        REQUIRE(asked.size() == 1);
        CHECK(asked[0].find("4 source files") != std::string::npos);
        // Remembered for the session: the next scan of the root asks nothing.
        tree.write("rtl/m5.sv");
        scan = scan_implicit_root_with_consent(tree.root, {}, limits, consent, yes);
        CHECK(scan.files.size() == 6);
        CHECK(asked.size() == 1);
        CHECK(consent.answer(root) == std::optional<bool>(true));
    }
    SECTION("no") {
        ImplicitScanConsent consent;
        int asked = 0;
        auto no = [&](const std::string&) -> std::optional<bool> {
            ++asked;
            return false;
        };
        auto scan = scan_implicit_root_with_consent(tree.root, {}, limits, consent, no);
        CHECK(scan.over_limit);
        CHECK(scan.files.empty());
        scan = scan_implicit_root_with_consent(tree.root, {}, limits, consent, no);
        CHECK(scan.over_limit);
        CHECK(asked == 1);
    }
    SECTION("no chance to answer: shutting down") {
        ImplicitScanConsent consent;
        int asked = 0;
        auto gone = [&](const std::string&) -> std::optional<bool> {
            ++asked;
            return std::nullopt;
        };
        CHECK(scan_implicit_root_with_consent(tree.root, {}, limits, consent, gone).over_limit);
        // Not taken as an answer: a later scan asks again.
        CHECK_FALSE(consent.answer(root).has_value());
        CHECK(scan_implicit_root_with_consent(tree.root, {}, limits, consent, gone).over_limit);
        CHECK(asked == 2);
    }
    SECTION("a yes lifts the entry limit too") {
        ImplicitScanConsent consent;
        ImplicitScanLimits entries;
        entries.max_dir_entries = 3;
        auto yes = [&](const std::string&) -> std::optional<bool> { return true; };
        auto scan = scan_implicit_root_with_consent(tree.root, {}, entries, consent, yes);
        CHECK_FALSE(scan.over_limit);
        CHECK(scan.files.size() == 5);
    }
    SECTION("within the limits nothing is asked") {
        ImplicitScanConsent consent;
        limits.max_source_files = 5;
        bool asked = false;
        auto ask = [&](const std::string&) -> std::optional<bool> {
            asked = true;
            return true;
        };
        CHECK(scan_implicit_root_with_consent(tree.root, {}, limits, consent, ask).files.size() == 5);
        CHECK_FALSE(asked);
    }
}

TEST_CASE("a cancelled implicit scan gives up, unbounded or not", "[implicit-project]") {
    ScanTree tree("cancel");
    for (int i = 0; i < 3; ++i)
        tree.write("rtl/m" + std::to_string(i) + ".sv");
    std::atomic<bool> cancel{true};
    ImplicitScanLimits limits;
    limits.cancel = &cancel;
    CHECK(scan_implicit_root(tree.root, {}, limits).over_limit);
    limits.unbounded = true;
    auto scan = scan_implicit_root(tree.root, {}, limits);
    CHECK(scan.over_limit);
    CHECK(scan.files.empty());
    cancel = false;
    CHECK(scan_implicit_root(tree.root, {}, limits).files.size() == 3);
}

TEST_CASE("implicit scan order does not depend on directory listing order",
          "[implicit-project]") {
    ScanTree tree("order");
    tree.write("b/z.sv");
    tree.write("a/y.sv");
    tree.write("c/x.sv");
    tree.write("a/b/w.sv");

    auto first = scan_implicit_root(tree.root);
    auto sorted = first.files;
    std::sort(sorted.begin(), sorted.end());
    CHECK(first.files == sorted);
    CHECK(scan_implicit_root(tree.root).files == first.files);
}

TEST_CASE("implicit scan honours .gitignore directory names and extensions",
          "[implicit-project]") {
    ScanTree tree("gitignore");
    tree.write(".gitignore",
               "# generated\ngen/\n/scratch\n*.bak.sv\n*.v\n!keep/\nsrc/deep/path\n");
    tree.write("rtl/top.sv");
    tree.write("rtl/gen/auto.sv");
    tree.write("scratch/try.sv");
    tree.write("rtl/scratch/kept.sv");
    tree.write("rtl/old.bak.sv");
    // Excluded on Windows by the folded "*.v"; elsewhere ".V" is no source.
    tree.write("rtl/LEGACY.V");
    tree.write("rtl/sub/.gitignore", "local/\n");
    tree.write("rtl/sub/local/x.sv");
    tree.write("local/y.sv");

    auto scan = scan_implicit_root(tree.root);

    // `.bak.sv` has extension `.sv`: only a single-extension pattern is honoured.
    CHECK(scan.files == std::vector<std::string>{tree.indexed("local/y.sv"),
                                                 tree.indexed("rtl/old.bak.sv"),
                                                 tree.indexed("rtl/scratch/kept.sv"),
                                                 tree.indexed("rtl/top.sv")});
}

TEST_CASE("implicit scan applies exclude globs relative to the root", "[implicit-project]") {
    ScanTree tree("exclude");
    tree.write("rtl/top.sv");
    tree.write("rtl/tb/tb_top.sv");
    tree.write("vendor/ip/core.sv");
    tree.write("rtl/top_old.sv");

    auto scan = scan_implicit_root(tree.root, {"vendor/**", "**/tb", "**/*_old.sv"});

    CHECK(scan.files == std::vector<std::string>{tree.indexed("rtl/top.sv")});
}

TEST_CASE("implicit glob matching", "[implicit-project]") {
    CHECK(implicit_glob_match("*.sv", "a.sv"));
    CHECK_FALSE(implicit_glob_match("*.sv", "rtl/a.sv"));
    CHECK(implicit_glob_match("**/*.sv", "a.sv"));
    CHECK(implicit_glob_match("**/*.sv", "rtl/deep/a.sv"));
    CHECK(implicit_glob_match("gen/**", "gen/"));
    CHECK(implicit_glob_match("gen/**", "gen/x/y.sv"));
    CHECK_FALSE(implicit_glob_match("gen/**", "rtl/gen/x.sv"));
    CHECK(implicit_glob_match("rtl/?.sv", "rtl/a.sv"));
    CHECK_FALSE(implicit_glob_match("rtl/?.sv", "rtl/ab.sv"));
}

TEST_CASE("implicit project mode names round-trip", "[implicit-project]") {
    for (auto mode : {ImplicitProjectMode::Off, ImplicitProjectMode::Workspace,
                      ImplicitProjectMode::Auto})
        CHECK(parse_implicit_project_mode(implicit_project_mode_name(mode)) == mode);
    CHECK_FALSE(parse_implicit_project_mode("on").has_value());
}

TEST_CASE("implicit scan does not follow a symlinked directory", "[implicit-project]") {
    ScanTree tree("symlink");
    ScanTree outside("symlink-outside");
    tree.write("rtl/top.sv");
    outside.write("elsewhere.sv");
    std::vector<fs::path> links;
    // Removed before the trees: a link left behind, a junction above all, is
    // one remove_all() could follow.  fs::remove() takes only the link.
    struct RemoveLinks {
        std::vector<fs::path>& links;
        ~RemoveLinks() {
            std::error_code ec;
            for (const auto& link : links)
                fs::remove(link, ec);
        }
    } remove_links{links};
    const auto link = [&](const fs::path& target, const fs::path& at) {
        std::error_code ec;
        fs::create_directory_symlink(target, at, ec);
#ifdef _WIN32
        // A symlink needs a privilege a junction does not, and MinGW's
        // libstdc++ reports a junction as a plain directory.
        if (ec) {
            const auto command =
                "mklink /J \"" + at.string() + "\" \"" + target.string() + "\" >NUL";
            if (std::system(command.c_str()) == 0 && fs::exists(at))
                ec.clear();
        }
#endif
        if (!ec)
            links.push_back(at);
        return !ec;
    };
    if (!link(outside.root, tree.root / "linked") || !link(tree.root, tree.root / "rtl" / "loop"))
        SKIP("cannot create a directory link here");

    auto scan = scan_implicit_root(tree.root);

    CHECK_FALSE(scan.over_limit);
#ifdef _WIN32
    // MinGW's libstdc++ reports either link as a plain directory, so it is
    // walked into; the loop back to the root still ends, without a duplicate.
    CHECK(std::count(scan.files.begin(), scan.files.end(), tree.indexed("rtl/top.sv")) == 1);
    CHECK(std::none_of(scan.files.begin(), scan.files.end(), [](const std::string& file) {
        return file.find("loop") != std::string::npos;
    }));
#else
    CHECK(scan.files == std::vector<std::string>{tree.indexed("rtl/top.sv")});
#endif
}

// Scan cost has to stay linear in the tree: a structurally identical tree
// twice the size takes about twice as long, never quadratically longer.
// A ratio against the same machine, never an absolute time (CLAUDE.md).
TEST_CASE("implicit scan time scales linearly with the tree", "[implicit-project][scaling]") {
    const auto build = [](ScanTree& tree, int dirs) {
        for (int d = 0; d < dirs; ++d) {
            const auto dir = "d" + std::to_string(d) + "/";
            for (int f = 0; f < 10; ++f)
                tree.write(dir + "m" + std::to_string(f) + ".sv");
            tree.write(dir + "notes.txt");
            tree.write(dir + "defs.svh");
        }
    };
    constexpr int kFactor = 4;
    ScanTree small("scaling-n");
    ScanTree large("scaling-4n");
    constexpr int kSmallDirs = 120;
    build(small, kSmallDirs);
    build(large, kSmallDirs * kFactor);

    // Every scan must see the whole tree: a vanished or colliding temp tree
    // would otherwise time a different input and report a bogus ratio.
    const auto scan_cost = [](const fs::path& root, size_t sources) {
        std::optional<ImplicitScan> scan;
        const double cost = scaling::cost([&] { scan = scan_implicit_root(root); });
        REQUIRE_FALSE(scan->over_limit);
        REQUIRE(scan->files.size() == sources);
        return cost;
    };
    const size_t small_sources = kSmallDirs * 10; // build() writes 10 sources per dir
    const size_t large_sources = small_sources * kFactor;
    (void)scan_cost(small.root, small_sources); // warm the path memo for both trees
    (void)scan_cost(large.root, large_sources);
    // A step quadratic in the tree makes the large scan ~4x four small ones.
    scaling::check(
        "implicit scan", 1.7, kFactor, [&] { return scan_cost(small.root, small_sources); },
        [&] { return scan_cost(large.root, large_sources); });
}
