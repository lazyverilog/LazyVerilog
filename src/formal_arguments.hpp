#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// One formal of a function or task, as a call needs it: what to name an
/// argument, and whether the call may leave it out.
struct FormalArgument {
    std::string name;
    bool has_default{false};

    bool operator==(const FormalArgument&) const = default;
};

/// Reads MethodEntry::params, a port list as written with its parentheses:
/// `(int a, ref b[$], string s = "x,y")`.  Empty text is a declaration without
/// one.  Nothing when a formal's name cannot be told.
std::optional<std::vector<FormalArgument>> formal_arguments(std::string_view ports);

/// The same from ValueEntry::signature, for the subroutine @p name.
std::optional<std::vector<FormalArgument>>
formal_arguments_of_signature(std::string_view signature, std::string_view name);
