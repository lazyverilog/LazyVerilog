#pragma once

#include <string>

/// One formal of a function or task, as a call needs it: what to name an
/// argument, and whether the call may leave it out.
struct FormalArgument {
    std::string name;
    bool has_default{false};

    bool operator==(const FormalArgument&) const = default;
};
