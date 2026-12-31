#include "dynamic_file_index.hpp"

#include <slang/syntax/SyntaxTree.h>

SyntaxIndex build_current_ast_structural_index(const DocumentState& state) {
    return state.tree ? SyntaxIndex::build(*state.tree, {}, IndexMacros::None) : SyntaxIndex{};
}

const SyntaxIndex& get_structural_index(const DocumentState& state) {
    std::call_once(state.structural_index_once_, [&state] {
        state.structural_index_cache_ = build_current_ast_structural_index(state);
    });
    return state.structural_index_cache_;
}

SyntaxIndex build_dynamic_file_index(const DocumentState& state) {
    // Restricted to this file, as its shard is: a header that N open files share is not
    // N copies of its declarations, rebuilt on each edit.  Its macros are listed though,
    // for completion: the header may be in no shard.
    return state.tree ? SyntaxIndex::build(*state.tree, state.uri, IndexMacros::Visible)
                      : SyntaxIndex{};
}

const SyntaxIndex& get_dynamic_index(const DocumentState& state) {
    std::call_once(state.dynamic_index_once_, [&state] {
        state.dynamic_index_cache_ = build_dynamic_file_index(state);
    });
    return state.dynamic_index_cache_;
}
