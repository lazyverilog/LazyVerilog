#pragma once

#include "features/diagram.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

/// Reads the wires back out of a drawn diagram, from its characters only.
///
/// What the picture says is what is checked against the model and against
/// slang's elaboration, so a wire that is right in the model and drawn wrong
/// is found.  Understands `full` pictures, where no name is shortened.
namespace diagram_trace {

struct Connection {
    std::string pin;   ///< empty for logic
    std::string name;  ///< net as written on the wire, selects included
    char dir{'?'};     ///< `i`, `o`, `b` or `?`, seen from the block
    int row{0};
    int rail{-1};      ///< connections with the same rail are joined
    std::string exit;  ///< output of the module it runs to
    bool left{false};
};

struct Block {
    std::string name;
    std::string type;
    bool logic{false};
    bool resolved{true};
    std::string head; ///< all lines above the pins
    std::vector<Connection> wires;
    std::vector<std::pair<std::string, std::string>> clocks; ///< pin, net
    std::vector<std::string> internal;
};

struct Module {
    std::string name;
    std::vector<Block> blocks;
    std::vector<std::pair<std::string, std::string>> passes; ///< input, output
    std::vector<std::pair<std::string, std::string>> same;   ///< a = b
    std::string notes;
    std::vector<std::string> errors; ///< what could not be read
};

inline std::string trim(std::string text) {
    const auto from = text.find_first_not_of(' ');
    if (from == std::string::npos)
        return {};
    return text.substr(from, text.find_last_not_of(' ') - from + 1);
}

inline std::vector<std::string> split_list(const std::string& text) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < text.size()) {
        const auto end = std::min(text.find(", ", at), text.size());
        out.push_back(trim(text.substr(at, end - at)));
        at = end + 2;
    }
    return out;
}

/// `data[7:0]`, `data.x`, `data*`, `data:type_t` -> `data`.  The name of an
/// interface or a generate scope has dots of its own, so @p known decides.
inline std::string net_name(std::string text, const std::set<std::string>& known) {
    if (const auto at = text.find('*'); at != std::string::npos)
        text.resize(at);
    std::string best;
    for (size_t at = 0; at <= text.size(); ++at)
        if ((at == text.size() || text[at] == '[' || text[at] == '.' || text[at] == ':') &&
            known.contains(text.substr(0, at)))
            best = text.substr(0, at);
    return best.empty() ? text.substr(0, text.find_first_of("[:")) : best;
}

class Reader {
public:
    Reader(const diagram::Picture& picture, size_t module)
        : picture_(picture), region_(picture.modules[module]),
          next_(module + 1 < picture.modules.size() ? picture.modules[module + 1].row
                                                    : int(picture.lines.size())) {}

    Module read() {
        out_.name = region_.name;
        const auto& frame = line(region_.row);
        border_left_ = int(frame.find('+'));
        border_right_ = int(frame.rfind('+'));
        int last = region_.row + 1;
        for (const auto& block : picture_.blocks) {
            if (block.row <= region_.row || block.end_row >= region_.end_row)
                continue;
            read_block(block);
            last = block.end_row;
        }
        for (int row = last + 1; row < region_.end_row; ++row)
            if (at(row, border_left_ + 1) == '-' || at(row, border_left_ + 1) == '=')
                out_.passes.emplace_back(gutter(row), exit_name(row));
        read_notes();
        return std::move(out_);
    }

private:
    const std::string& line(int row) const { return picture_.lines[size_t(row)]; }
    char at(int row, int col) const {
        const auto& text = line(row);
        return col >= 0 && size_t(col) < text.size() ? text[size_t(col)] : ' ';
    }
    void error(int row, const std::string& what) {
        out_.errors.push_back("row " + std::to_string(row + 1) + ": " + what);
    }

    /// The name left of the border.
    std::string gutter(int row) const {
        const auto text = line(row).substr(0, size_t(border_left_));
        const auto end = text.rfind(' ');
        return end == std::string::npos ? "" : trim(text.substr(0, end));
    }
    std::string exit_name(int row) const {
        return size_t(border_right_) + 1 < line(row).size()
                   ? trim(line(row).substr(size_t(border_right_) + 6))
                   : "";
    }

    static char dir_of(const std::string& glyph, bool left) {
        if (glyph.find('?') != std::string::npos)
            return '?';
        const bool in = left ? glyph.back() == '>' : glyph.front() == '<';
        const bool out = left ? glyph.front() == '<' : glyph.back() == '>';
        if (in && out)
            return 'b';
        // On the left an arrow points into the block; on the right a plain
        // run leaves it.
        return left ? (in ? 'i' : out ? 'o' : '?') : (in ? 'i' : 'o');
    }

    void read_block(const diagram::Region& region) {
        const auto& edge = line(region.row);
        const int box_left = int(edge.find('+', size_t(border_left_) + 1));
        const int box_right = int(edge.find('+', size_t(box_left) + 1));
        Block block;
        bool pins = false;
        std::string title;
        for (int row = region.row + 1; row < region.end_row; ++row) {
            const auto inside = trim(line(row).substr(size_t(box_left) + 1,
                                                      size_t(box_right - box_left - 1)));
            const bool left = at(row, border_left_ + 1) != ' ';
            const bool right = at(row, box_right + 1) != ' ';
            if (title.empty()) {
                title = inside;
                const auto colon = title.find(" : ");
                block.logic = colon == std::string::npos;
                block.name = block.logic ? title.substr(0, title.find(' ')) : title.substr(0, colon);
                block.type = block.logic ? "" : title.substr(colon + 3);
                block.head = title;
                continue;
            }
            if (!left && !right && !pins && block.logic && inside.starts_with(": ")) {
                block.logic = false; // the title goes on
                block.name = title;
                block.type = inside.substr(2);
                block.head += " " + inside;
                continue;
            }
            if (!left && !right) {
                if (inside.starts_with("internal: "))
                    block.internal = split_list(inside.substr(10));
                else if (!pins)
                    read_head(block, inside);
                continue;
            }
            pins = true;
            std::vector<std::string> names;
            std::istringstream words(inside);
            for (std::string word; words >> word;)
                names.push_back(word);
            if (!block.logic && names.size() != size_t(left) + size_t(right))
                error(row, "expected a pin name for each wire: " + inside);
            if (left) {
                Connection wire;
                wire.left = true;
                wire.row = row;
                wire.name = gutter(row);
                wire.pin = names.empty() ? "" : names.front();
                wire.dir = dir_of(line(row).substr(size_t(border_left_) + 1,
                                                   size_t(box_left - border_left_ - 1)),
                                  true);
                block.wires.push_back(std::move(wire));
            }
            if (right) {
                auto wire = follow(row, box_right + 1);
                wire.pin = names.empty() ? "" : names.back();
                block.wires.push_back(std::move(wire));
            }
        }
        block.resolved = block.head.find("(module not found)") == std::string::npos;
        out_.blocks.push_back(std::move(block));
    }

    static void read_head(Block& block, const std::string& text) {
        block.head += "\n" + text;
        for (const std::string word : {"clock ", "reset ", "clock+reset "}) {
            if (!text.starts_with(word))
                continue;
            const auto rest = text.substr(word.size());
            const auto arrow = rest.find(" <- ");
            block.clocks.emplace_back(rest.substr(0, arrow),
                                      arrow == std::string::npos ? rest : rest.substr(arrow + 4));
        }
    }

    Connection follow(int row, int col) {
        Connection wire;
        wire.row = row;
        wire.dir = dir_of(line(row).substr(size_t(col), 3), false);
        col += 4;
        // The label runs to a space before the wire goes on, or to the end.
        std::string label;
        while (true) {
            const char now = at(row, col);
            const char next = at(row, col + 1);
            if (now == ' ' && (next == '-' || next == '=' || next == ' ' || next == '|'))
                break;
            if (size_t(col) >= line(row).size())
                break;
            label += now;
            ++col;
        }
        wire.name = label.substr(0, label.find(' '));
        ++col;
        if (at(row, col) != '-' && at(row, col) != '=')
            return wire;
        for (; col < border_right_; ++col) {
            const char now = at(row, col);
            if (now == '+') {
                if (wire.rail >= 0)
                    error(row, "joins two rails");
                wire.rail = rail(row, col);
            } else if (now == ' ') {
                break;
            } else if (now != '-' && now != '=' && now != '|') {
                error(row, "unexpected character on a wire");
            }
        }
        if (col == border_right_)
            wire.exit = exit_name(row);
        else if (wire.rail < 0)
            error(row, "the wire ends nowhere");
        return wire;
    }

    /// The rail through (row, col): its top row and column as one number.
    int rail(int row, int col) const {
        while (row - 1 > region_.row && (at(row - 1, col) == '|' || at(row - 1, col) == '+'))
            --row;
        return row * 10000 + col;
    }

    void read_notes() {
        std::string all;
        for (int row = region_.end_row + 1; row < next_; ++row) {
            const auto& text = line(row);
            all += (text.starts_with("    ") ? " " : "\n") + trim(text);
        }
        out_.notes = all;
        const std::string title = "\none wire, two names: ";
        if (const auto from = all.find(title); from != std::string::npos) {
            const auto begin = from + title.size();
            for (const auto& item : split_list(all.substr(begin, all.find('\n', begin) - begin)))
                if (const auto equal = item.find(" = "); equal != std::string::npos)
                    out_.same.emplace_back(item.substr(0, equal), item.substr(equal + 3));
        }
    }

    const diagram::Picture& picture_;
    const diagram::Region& region_;
    int next_{0};
    int border_left_{0};
    int border_right_{0};
    Module out_;
};

inline Module trace(const diagram::Picture& picture, size_t module) {
    return Reader(picture, module).read();
}

} // namespace diagram_trace
