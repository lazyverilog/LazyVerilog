// Which syntax shapes the formatter corpus holds.  A shape is a parent node
// kind with one child node kind: `a[i].b` is a MemberAccessExpression over an
// ElementSelectExpression.  Node kinds alone hide gaps -- the corpus had
// member selects and element selects, never one over the other, and #237 hid
// there.  Run with LAZYVERILOG_FORMAT_CORPUS set, this lists the shapes the
// external corpus has and the repo corpus lacks, most frequent first, with a
// line that shows each; LAZYVERILOG_SYNTAX_COVERAGE_REPORT names a file to
// write the whole list to.  It fails on none: the list is what to add next.
// (docs/dev/formatter-contracts.md)
#include <catch2/catch_test_macros.hpp>

#include "formatter_corpus.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

using slang::syntax::SyntaxKind;
using slang::syntax::SyntaxNode;
using Shape = std::pair<SyntaxKind, SyntaxKind>;

struct Seen {
    int count = 0;
    std::string example;
};

std::string line_at(const std::string& text, size_t off) {
    const size_t bol = text.rfind('\n', off == 0 ? 0 : off - 1);
    const size_t start = bol == std::string::npos ? 0 : bol + 1;
    const size_t eol = text.find('\n', start);
    std::string line = text.substr(start, (eol == std::string::npos ? text.size() : eol) - start);
    const size_t lead = line.find_first_not_of(" \t");
    line = lead == std::string::npos ? std::string() : line.substr(lead);
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return line.size() > 120 ? line.substr(0, 117) + "..." : line;
}

void walk(const SyntaxNode& node, const slang::SourceManager& sm, const lvtest::CorpusFile& f,
          std::map<Shape, Seen>& out) {
    for (size_t i = 0; i < node.getChildCount(); ++i) {
        const SyntaxNode* child = node.childNode(i);
        if (!child)
            continue;
        Seen& s = out[{node.kind, child->kind}];
        if (s.count++ == 0) {
            const slang::parsing::Token tok = child->getFirstToken();
            const slang::SourceLocation loc = tok ? tok.location() : slang::SourceLocation();
            if (loc.valid() && sm.isFileLoc(loc) && !sm.isMacroLoc(loc))
                s.example = f.name + ": " + line_at(f.text, loc.offset());
        }
        walk(*child, sm, f, out);
    }
}

} // namespace

TEST_CASE("syntax shapes the formatter corpus lacks", "[formatter][syntax-coverage]") {
    std::map<Shape, Seen> repo, external;
    for (const lvtest::CorpusFile& f : lvtest::corpus()) {
        auto tree = slang::syntax::SyntaxTree::fromText(f.text);
        walk(tree->root(), tree->sourceManager(), f, f.external ? external : repo);
    }
    CHECK(repo.size() > 100);
    if (external.empty())
        return;

    std::vector<std::pair<Shape, Seen>> missing;
    for (const auto& [shape, seen] : external)
        if (!repo.count(shape))
            missing.push_back({shape, seen});
    std::sort(missing.begin(), missing.end(),
              [](const auto& a, const auto& b) { return a.second.count > b.second.count; });

    std::string text = "# Syntax shapes in the external corpus and not in the repo corpus\n\n"
                       "repo shapes: " + std::to_string(repo.size()) +
                       ", external shapes: " + std::to_string(external.size()) +
                       ", missing: " + std::to_string(missing.size()) + "\n\n"
                       "| count | parent | child | example |\n|---:|---|---|---|\n";
    for (const auto& [shape, seen] : missing) {
        std::string example = seen.example;
        for (char& c : example)
            if (c == '|')
                c = '/';
        text += "| " + std::to_string(seen.count) + " | " + std::string(slang::syntax::toString(shape.first)) +
                " | " + std::string(slang::syntax::toString(shape.second)) + " | `" + example + "` |\n";
    }
    if (const char* path = std::getenv("LAZYVERILOG_SYNTAX_COVERAGE_REPORT")) {
        std::ofstream out(path, std::ios::binary);
        out << text;
    }
    std::string top;
    for (size_t i = 0; i < missing.size() && i < 40; ++i)
        top += std::to_string(missing[i].second.count) + "  " +
               std::string(slang::syntax::toString(missing[i].first.first)) + " > " +
               std::string(slang::syntax::toString(missing[i].first.second)) + "  " + missing[i].second.example +
               "\n";
    WARN("repo shapes " << repo.size() << ", external " << external.size() << ", missing " << missing.size()
                        << "\n" << top);
}
