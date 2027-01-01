#pragma once

#include "../analyzer.hpp"
#include "../syntax_index.hpp"

#include <cstdint>
#include <string>
#include <vector>

/// What `:Diagram` draws: the blocks of a module and the wires between them.
///
/// Read from the syntax tree of the open buffer; the ports of the instantiated
/// modules come from the index.  Nothing here is guessed: a direction, a name
/// or a module that cannot be resolved is carried as unresolved so that the
/// picture can say so.
namespace diagram {

enum class PinDir : uint8_t { In, Out, InOut, Unknown };
enum class PortDir : uint8_t { None, In, Out, InOut, Unknown };
enum class BlockKind : uint8_t { Instance, Interface, Registers, Latches, Comb, Procedural };

struct Net {
    std::string name;
    std::string range;  ///< `[7:0]`, or `:type_t` for a named type
    bool bus{false};    ///< more than a plain bit: a range, or a named type
    PortDir port{PortDir::None};
    std::string port_name; ///< outside name of a `.p(a)` port, when it differs
    bool declared{true};
    bool constant{false};  ///< has an initial value
    int line{0};
    /// The net a whole-signal `assign this = source;` takes it from, or -1.
    int source{-1};
};

struct Pin {
    int block{0};
    int net{0};
    PinDir dir{PinDir::Unknown};
    std::string name; ///< port of an instance; empty for logic
    std::string text; ///< what is connected, when it is not just the net
    bool path{false}; ///< `text` names the net or a part of it: `a[i+1]`, not `a+b`
    uint8_t roles{0}; ///< of EdgeRole
};

struct Block {
    BlockKind kind{BlockKind::Instance};
    std::string name;
    std::string type;    ///< the module, or what kind of logic it is
    std::string context; ///< the generate conditions and loops around it
    int line{0};         ///< 1-based, in the buffer
    bool resolved{true}; ///< the module was found
    std::string def_uri;
    int def_line{0};
    int def_col{0};
    std::vector<std::string> marks;
    std::vector<std::string> tied; ///< `pin=constant`
    std::vector<std::string> open_inputs;
    std::vector<std::string> open_others;
};

struct Module {
    std::string name;
    std::string keyword; ///< module, interface or program
    int line{0};
    int end_line{0};
    std::vector<int> ports; ///< into nets, in declaration order
    std::vector<Net> nets;
    std::vector<Block> blocks;
    std::vector<Pin> pins;
    std::vector<std::string> marks;
    std::vector<std::string> notes; ///< what the picture lacks, and why

    /// The net at the head of the whole-signal assigns behind @p net.
    int root(int net) const;
};

/// The modules, interfaces and programs @p state declares itself, in order.
std::vector<Module> read_modules(const Analyzer& analyzer,
                                 const std::shared_ptr<const DocumentState>& state);

} // namespace diagram
