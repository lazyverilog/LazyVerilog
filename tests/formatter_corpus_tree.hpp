// A corpus file parsed the way a project compiles it, for the oracle tests
// that compare the formatter with the slang syntax tree.  See
// docs/dev/formatter-contracts.md.
#pragma once

#include "formatter_corpus.hpp"

#include <slang/parsing/Preprocessor.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceLocation.h>
#include <slang/text/SourceManager.h>
#include <slang/util/Bag.h>

#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace lvtest {

// The include directories and defines a corpus file is parsed with: its own
// directory, and the `+incdir+` / `+define+` lines of a lazyverilog.f beside
// it (relative to that directory).  tests/rtl/hpc60 has one: every file there
// includes its params.svh.
struct ParseInputs {
    std::vector<fs::path> incdirs;
    std::vector<std::string> defines;
};

inline ParseInputs parse_inputs_for(const CorpusFile& f) {
    ParseInputs in;
    if (f.path.empty())
        return in;
    const fs::path dir = fs::path(f.path).parent_path();
    in.incdirs.push_back(dir);
    std::ifstream list(dir / "lazyverilog.f");
    std::string line;
    while (std::getline(list, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        const size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos)
            continue;
        line = line.substr(start);
        auto take = [&](const std::string& prefix, auto&& add) {
            if (line.rfind(prefix, 0) != 0)
                return;
            // `+incdir+a+b` names several.
            std::string rest = line.substr(prefix.size());
            for (size_t pos = 0; pos <= rest.size();) {
                size_t end = rest.find('+', pos);
                if (end == std::string::npos)
                    end = rest.size();
                if (end > pos)
                    add(rest.substr(pos, end - pos));
                pos = end + 1;
            }
        };
        take("+incdir+", [&](const std::string& d) { in.incdirs.push_back((dir / d).lexically_normal()); });
        take("+define+", [&](const std::string& d) { in.defines.push_back(d); });
    }
    return in;
}

struct CorpusTree {
    // Its own: a path is assigned to a source manager once, and every oracle
    // parses the same files.  Declared first, it outlives the tree.
    std::shared_ptr<slang::SourceManager> sources;
    std::shared_ptr<slang::syntax::SyntaxTree> tree;
    // The file's own buffer: tokens from an included header are in others,
    // and their offsets are not the file's.
    slang::BufferID buffer;
    // No parse error: the oracles skip a file slang cannot parse.
    bool clean = false;
};

inline CorpusTree parse_corpus_file(const CorpusFile& f) {
    const ParseInputs in = parse_inputs_for(f);
    slang::parsing::PreprocessorOptions pp;
    pp.additionalIncludePaths = in.incdirs;
    pp.predefines = in.defines;
    slang::Bag options;
    options.set(pp);
    CorpusTree out;
    out.sources = std::make_shared<slang::SourceManager>();
    out.tree = slang::syntax::SyntaxTree::fromText(f.text, *out.sources, f.name, f.path, options);
    const auto ids = out.tree->getSourceBufferIds();
    if (!ids.empty())
        out.buffer = ids.front();
    out.clean = true;
    for (const auto& d : out.tree->diagnostics())
        out.clean = out.clean && !d.isError();
    return out;
}

} // namespace lvtest
