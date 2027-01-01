#pragma once

#include "syntax_index.hpp"

#include <slang/syntax/SyntaxFwd.h>

#include <map>
#include <string>

namespace slang {
class SourceManager;
}

/// The type of a signal, and the dimensions behind its name.
struct SignalType {
    TypeText type;
    std::string unpacked;
};

/// What the code inside a module says with the parameters it has, as the code around one
/// instance says it.  They mean nothing out there: `output T q` of `sub #(.T(req_t)) u`
/// is a `req_t`.
class OutsideInstance {
  public:
    /// @p given: the `#(...)` of the instance, or null.
    OutsideInstance(const ModuleEntry& module,
                    const slang::syntax::ParameterValueAssignmentSyntax* given,
                    const slang::SourceManager& sm);

    SignalType operator()(const SignalType& inside) const {
        return {said(inside.type), said({{}, inside.unpacked}).packed};
    }

  private:
    TypeText said(const TypeText& inside) const;

    std::map<std::string, std::string, std::less<>> values_;
    std::map<std::string, TypeText, std::less<>> types_;
};
