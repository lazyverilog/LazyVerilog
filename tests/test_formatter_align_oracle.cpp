// Each aligner decides from the tokens around it which lines are its own: a
// declaration, a port, an assignment.  slang's parser decides from the
// grammar.  For every corpus file slang parses cleanly, this formats the file
// with no aligner on and with one aligner on, and checks that every token
// whose blanks or line moved sits inside a syntax node that aligner owns.
// `axil_in_ifs[i].awready = r;` padded as a declaration (#237) moves tokens of
// an ExpressionStatement under var_declaration.align, and fails here.
// (docs/dev/formatter-contracts.md)
#include <catch2/catch_test_macros.hpp>

#include "config.hpp"
#include "features/formatter_lexer.hpp"
#include "features/formatter_renderer.hpp"
#include "formatter_corpus.hpp"
#include "formatter_corpus_tree.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using slang::syntax::SyntaxKind;
using slang::syntax::SyntaxNode;

// The syntax nodes a source token sits in, innermost first.
using Ancestors = std::vector<SyntaxKind>;

void collect(const SyntaxNode& node, const slang::SourceManager& sm, slang::BufferID buffer,
             std::vector<SyntaxKind>& stack, std::map<size_t, Ancestors>& out) {
    stack.push_back(node.kind);
    for (size_t i = 0; i < node.getChildCount(); ++i) {
        if (const SyntaxNode* child = node.childNode(i)) {
            collect(*child, sm, buffer, stack, out);
            continue;
        }
        const slang::parsing::Token tok = node.childToken(i);
        if (!tok || tok.isMissing())
            continue;
        const slang::SourceLocation loc = tok.location();
        if (sm.isMacroLoc(loc) || !sm.isFileLoc(loc) || loc.buffer() != buffer)
            continue;
        out[loc.offset()] = Ancestors(stack.rbegin(), stack.rend());
    }
    stack.pop_back();
}

bool has(const Ancestors& a, std::initializer_list<SyntaxKind> kinds) {
    return std::any_of(a.begin(), a.end(),
                       [&](SyntaxKind k) { return std::find(kinds.begin(), kinds.end(), k) != kinds.end(); });
}

struct Aligner {
    const char* name;
    std::function<void(FormatOptions&)> enable;
    // The syntax a token this aligner moves must sit in.
    std::function<bool(const Ancestors&)> owns;
};

const std::vector<Aligner>& aligners() {
    static const std::vector<Aligner> table = {
        {"var_declaration", [](FormatOptions& o) { o.var_declaration.align = true; },
         [](const Ancestors& a) {
             return has(a, {SyntaxKind::DataDeclaration, SyntaxKind::NetDeclaration,
                            SyntaxKind::UserDefinedNetDeclaration, SyntaxKind::GenvarDeclaration,
                            SyntaxKind::ClassPropertyDeclaration, SyntaxKind::StructUnionMember});
         }},
        {"port_declaration", [](FormatOptions& o) { o.port_declaration.align = true; },
         [](const Ancestors& a) {
             return has(a, {SyntaxKind::PortDeclaration, SyntaxKind::ImplicitAnsiPort, SyntaxKind::ExplicitAnsiPort,
                            SyntaxKind::AnsiPortList, SyntaxKind::NonAnsiPortList});
         }},
        {"statement", [](FormatOptions& o) { o.statement.align = true; },
         [](const Ancestors& a) {
             // A coverpoint's `bins b = {...};` and a cross's `bins b =
             // binsof(...)` align like assignments.
             return has(a, {SyntaxKind::ExpressionStatement, SyntaxKind::ContinuousAssign,
                            SyntaxKind::CoverageBins, SyntaxKind::BinsSelection, SyntaxKind::CoverageOption,
                            SyntaxKind::ProceduralAssignStatement, SyntaxKind::ProceduralForceStatement,
                            SyntaxKind::ParameterDeclarationStatement});
         }},
        {"instance", [](FormatOptions& o) { o.instance.align = true; },
         [](const Ancestors& a) {
             return has(a, {SyntaxKind::HierarchyInstantiation, SyntaxKind::PrimitiveInstantiation});
         }},
        {"enum_declaration", [](FormatOptions& o) { o.enum_declaration.align = true; },
         [](const Ancestors& a) { return has(a, {SyntaxKind::EnumType}); }},
        {"modport", [](FormatOptions& o) { o.modport.align = true; },
         [](const Ancestors& a) { return has(a, {SyntaxKind::ModportDeclaration}); }},
    };
    return table;
}

struct Rendered {
    svfmt::TokenStream tokens;
    svfmt::RenderTrace trace;
};

Rendered render(const std::string& text, const FormatOptions& opts) {
    Rendered r;
    r.tokens = svfmt::TokenCollector(text, opts).collect();
    svfmt::run_format_passes(r.tokens, opts);
    svfmt::render_tokens(r.tokens, &r.trace);
    return r;
}

// Where token `i` lands relative to what precedes it: the blanks before it on
// its line, or its column when it starts a line.  Not its line number: an
// aligner that puts parameter overrides a line each moves every line below.
std::pair<bool, int> placement(const Rendered& r, size_t i) {
    size_t p = i;
    while (p-- > 0)
        if (r.trace.line[p] >= 0 && !svfmt::is_passthrough(r.tokens[p]))
            break;
    if (p == static_cast<size_t>(-1) || r.trace.line[p] != r.trace.line[i] ||
        r.tokens[p].lex.text.find('\n') != std::string::npos)
        return {true, r.trace.column[i]};
    return {false, r.trace.column[i] - r.trace.column[p] - svfmt::token_width(r.tokens[p])};
}

std::string line_of(const std::string& text, size_t off) {
    const size_t bol = text.rfind('\n', off == 0 ? 0 : off - 1);
    const size_t start = bol == std::string::npos ? 0 : bol + 1;
    const size_t eol = text.find('\n', off);
    return text.substr(start, (eol == std::string::npos ? text.size() : eol) - start);
}

} // namespace

TEST_CASE("each aligner moves only tokens of the syntax it aligns", "[formatter][align-oracle]") {
    // One finding per aligner and source line; the first few of each shape.
    std::vector<std::string> findings;
    std::set<std::string> shapes;
    int checked_files = 0;
    int checked_external = 0;
    for (const lvtest::CorpusFile& f : lvtest::corpus()) {
        // With its own directory and lazyverilog.f's include dirs and
        // defines, as a project compiles it: a file that includes a header
        // parses too.
        const lvtest::CorpusTree parsed = lvtest::parse_corpus_file(f);
        if (!parsed.clean)
            continue;
        const auto& tree = parsed.tree;
        ++checked_files;
        checked_external += f.external;
        std::map<size_t, Ancestors> ancestors;
        std::vector<SyntaxKind> stack;
        collect(tree->root(), tree->sourceManager(), parsed.buffer, stack, ancestors);

        const FormatOptions base_opts;
        const Rendered base = render(f.text, base_opts);
        for (const Aligner& a : aligners()) {
            FormatOptions opts;
            a.enable(opts);
            const Rendered on = render(f.text, opts);
            if (on.tokens.size() != base.tokens.size()) {
                findings.push_back(std::string(a.name) + ": token count changed in " + f.name);
                continue;
            }
            std::set<int> reported;
            for (size_t i = 0; i < on.tokens.size(); ++i) {
                const svfmt::Tok& t = on.tokens[i];
                if (!svfmt::is_code_token(t) || svfmt::is_passthrough(t) || on.trace.line[i] < 0 ||
                    !t.lex.range.start().valid())
                    continue;
                if (placement(on, i) == placement(base, i))
                    continue;
                const size_t off = t.lex.range.start().offset();
                const auto it = ancestors.find(off);
                // Inactive `ifdef branches and macro bodies have no syntax node.
                if (it == ancestors.end() || a.owns(it->second))
                    continue;
                const int src_line = static_cast<int>(std::count(f.text.begin(), f.text.begin() + off, '\n'));
                if (!reported.insert(src_line).second)
                    continue;
                // The innermost statement or member the token is in names the shape.
                std::string where;
                for (SyntaxKind k : it->second) {
                    const std::string name(slang::syntax::toString(k));
                    if (name.find("Statement") != std::string::npos || name.find("Declaration") != std::string::npos ||
                        name.find("Member") != std::string::npos || name.find("Item") != std::string::npos ||
                        name.find("Assign") != std::string::npos) {
                        where = name;
                        break;
                    }
                }
                const std::string shape = std::string(a.name) + "/" + where + "/" + t.lex.text;
                if (!shapes.insert(shape).second || findings.size() >= 80)
                    continue;
                findings.push_back(std::string(a.name) + " moved `" + t.lex.text + "` in " + where + " -- " + f.name +
                                   ":" + std::to_string(src_line + 1) + ": " + line_of(f.text, off));
            }
        }
    }
    INFO("files checked: " << checked_files);
    std::string text;
    for (const auto& m : findings) text += m + "\n";
    INFO(text);
    // Nearly every repo file parses with its include dirs and defines; the
    // few that do not are fragments.  Far fewer means the inputs broke.
    CHECK(checked_files - checked_external >= 80);
    // Many external files use a macro or header from another directory and
    // do not parse with their own; ibex, cva6 and cv32e40p leave about 830
    // that do.  Far fewer means the corpus did not load.
    if (lvtest::external_corpus())
        CHECK(checked_external >= 100);
    CHECK(findings.empty());
}
