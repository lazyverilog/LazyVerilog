#include "diagram.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <unordered_map>

/// The picture of one module:
///
///   i_data[7:0] =====>|=====>| d_i        q_o |== data_q[7:0] ==+
///                     |      +----------------+                 |
///                     |      | regs           |<= data_q[7:0] ==+
///   ports             border  blocks            wire names       rails
///
/// Blocks are stacked in source order.  What a block takes from an input of
/// the module is on its left, with the name of the port repeated beside each
/// block that uses it.  Every other wire is on the right: a horizontal run per
/// pin, joined by one vertical rail, and out through the border when it is an
/// output.  A wire without a free rail names its other ends instead.
namespace diagram {

namespace {

constexpr size_t kLeftRows = 12;      ///< inputs drawn beside a block, overview
constexpr size_t kBundle = 4;         ///< wires with equal ends drawn as one, overview
constexpr size_t kBlocks = 60;        ///< blocks drawn, overview
constexpr size_t kBlocksFull = 4000;  ///< blocks drawn, full
constexpr size_t kItem = 60;          ///< longest expression or condition written out
constexpr int kLanes = 12;
constexpr int kLanesFull = 24;
constexpr size_t kPeersFull = 6; ///< ends named beside a block; all are below

/// Keeps both ends of a name: RTL names differ in either.
std::string cut(const std::string& text, size_t width) {
    if (text.size() <= width)
        return text;
    if (width <= 4)
        return text.substr(0, width > 2 ? width - 2 : 0) + "..";
    const size_t tail = (width - 2) / 2;
    return text.substr(0, width - 2 - tail) + ".." + text.substr(text.size() - tail);
}

/// `g[0].w[1]` -> `g.w`.
std::string without_selects(std::string_view text) {
    std::string out;
    int depth = 0;
    for (const char c : text) {
        depth += c == '[';
        if (depth == 0)
            out += c;
        depth -= c == ']';
    }
    return out;
}

std::string ascii(std::string text) {
    for (char& c : text)
        if (c < 0x20 || c > 0x7e)
            c = '?';
    return text;
}

int round_up(size_t value, int step) { return (int(value) + step - 1) / step * step; }

std::string plus_more(size_t count) { return "+" + std::to_string(count); }

/// Three characters at a pin of a block, whose edge is to the left of them.
std::string right_glyph(PinDir dir, char wire) {
    switch (dir) {
        case PinDir::In: return {'<', wire, wire};
        case PinDir::Out: return {wire, wire, wire};
        case PinDir::InOut: return {'<', wire, '>'};
        default: return {wire, '?', wire};
    }
}

/// The same for a wire of @p width that reaches a block from the left.
std::string left_glyph(PinDir dir, char wire, size_t width) {
    std::string out(width, wire);
    if (dir == PinDir::In || dir == PinDir::InOut)
        out.back() = '>';
    if (dir == PinDir::Out || dir == PinDir::InOut)
        out.front() = '<';
    if (dir == PinDir::Unknown)
        out[width / 2] = '?';
    return out;
}

PinDir port_pin(PortDir dir) {
    switch (dir) {
        case PortDir::In: return PinDir::In;
        case PortDir::Out: return PinDir::Out;
        case PortDir::InOut: return PinDir::InOut;
        default: return PinDir::Unknown;
    }
}

class Drawing {
public:
    Drawing(const Module& module, const RenderOptions& options, Picture& picture)
        : m_(module), full_(options.full), width_(std::max(options.width, kMinWidth)),
          gap_(!options.full && width_ < 90 ? 3 : !options.full && width_ < 100 ? 4 : 6), picture_(picture) {}

    void draw() {
        sort_pins();
        make_wires();
        make_blocks();
        place();
        allocate_lanes();
        size_columns();
        paint();
        write_notes();
    }

private:
    /// A pin row on the right of a block.
    struct End {
        int pin{0};
        int block{0};
        PinDir dir{PinDir::Unknown};
        int row{-1};
    };

    struct Other {
        int block{0};
        PinDir dir{PinDir::Unknown};
        int count{0}; ///< pins of the block on this wire
    };

    /// One wire right of the blocks; several nets when they are bundled.
    struct Wire {
        std::vector<int> nets;
        std::vector<End> ends; ///< those that are drawn
        std::vector<std::pair<int, PinDir>> hidden; ///< ends at blocks that are not
        std::vector<int> outputs;                   ///< of nets[0]
        bool bus{false};
        int lane{-1};
        int exit{-1}; ///< the row it leaves the module in
        int clocked{0}; ///< clock and reset pins, which are written, not drawn
        bool undriven{false};
        std::vector<int> position;  ///< in ends, by the order they were added
        std::vector<Other> others;  ///< every (block, direction) once, by row
        std::vector<Other> drivers; ///< those of them that are no reader

        int top() const { return ends.front().row; }
        int bottom() const { return ends.back().row; }
        size_t reach() const { return ends.size() + hidden.size(); }
    };

    /// A name and the range or type behind it, which is dropped first where
    /// both do not fit: the kind of line already tells a bus from a bit.
    struct Label {
        std::string name;
        std::string range;

        size_t size() const { return name.size() + range.size(); }
    };

    struct LeftRow {
        Label name; ///< in the gutter
        std::string pin;
        PinDir dir{PinDir::In};
        PinDir outer{PinDir::In};
        bool bus{false};
    };

    struct Box {
        int block{0};
        std::vector<std::string> head;
        std::vector<LeftRow> left;
        std::vector<std::pair<int, int>> right; ///< wire, end
        std::vector<std::string> foot;
        int top{0};
        int bottom{0};
    };

    // ── Which pin is drawn where ─────────────────────────────────────────────

    const Net& net(int index) const { return m_.nets[size_t(index)]; }

    bool is_logic(int block) const {
        const auto kind = m_.blocks[size_t(block)].kind;
        return kind != BlockKind::Instance && kind != BlockKind::Interface;
    }

    bool from_left(int root) const {
        const auto port = net(root).port;
        return port != PortDir::None && port != PortDir::Out;
    }

    void sort_pins() {
        const size_t nets = m_.nets.size();
        root_.resize(nets);
        pins_of_.resize(nets);
        outputs_of_.resize(nets);
        pins_on_.resize(m_.blocks.size());
        for (size_t i = 0; i < nets; ++i)
            root_[i] = m_.root(int(i));
        for (const int port : m_.ports)
            if (net(port).port == PortDir::Out)
                outputs_of_[size_t(root_[size_t(port)])].push_back(port);
        // The one block that drives a net; kNobody and kSeveral say otherwise.
        constexpr int kNobody = -1, kSeveral = -2;
        std::vector<int> driver(nets, kNobody);
        for (const auto& pin : m_.pins) {
            auto& block = driver[size_t(root_[size_t(pin.net)])];
            if (pin.dir != PinDir::In)
                block = pin.dir == PinDir::Out && (block == kNobody || block == pin.block)
                            ? pin.block
                            : kSeveral;
        }
        for (size_t i = 0; i < m_.pins.size(); ++i) {
            const auto& pin = m_.pins[i];
            const int root = root_[size_t(pin.net)];
            // Registers that read themselves: true of nearly every one.  Not
            // when another block, or the outside, drives a part of the net.
            if (pin.dir == PinDir::In && !pin.roles && is_logic(pin.block) && !from_left(root) &&
                driver[size_t(root)] == pin.block)
                continue;
            pins_of_[size_t(root)].push_back(int(i));
            pins_on_[size_t(pin.block)].push_back(int(i));
        }
    }

    void make_wires() {
        const size_t limit = full_ ? kBlocksFull : kBlocks;
        shown_ = std::min(m_.blocks.size(), limit);
        wire_of_pin_.assign(m_.pins.size(), {-1, -1});

        using Key = std::pair<std::vector<std::pair<int, PinDir>>, size_t>;
        std::map<Key, std::vector<int>> alike;
        std::vector<std::pair<Key, int>> order;
        std::vector<char> seen(m_.nets.size(), 0);
        for (const auto& pin : m_.pins) {
            const int root = root_[size_t(pin.net)];
            if (std::exchange(seen[size_t(root)], 1) || from_left(root))
                continue;
            Key key;
            bool clocked = false;
            for (const int index : pins_of_[size_t(root)]) {
                const auto& other = m_.pins[size_t(index)];
                if (other.roles)
                    clocked = true;
                else
                    key.first.emplace_back(other.block, other.dir);
            }
            if (key.first.empty())
                continue;
            key.second = outputs_of_[size_t(root)].size();
            if (net(root).constant && std::all_of(key.first.begin(), key.first.end(), [](const auto& end) {
                    return end.second == PinDir::In;
                }))
                key.second += 500; // an initial value is no missing driver
            // Used by one block of logic only: a detail of that block.
            if (key.first.size() == 1 && !clocked && !key.second && is_logic(key.first[0].first) &&
                key.first[0].second == PinDir::Out && reads_itself(root, key.first[0].first)) {
                internal_[key.first[0].first].push_back(root);
                continue;
            }
            if (clocked) // never bundled
                key.second += 1000 + 1000 * size_t(root);
            std::sort(key.first.begin(), key.first.end());
            alike[key].push_back(root);
            order.emplace_back(std::move(key), root);
        }
        for (const auto& [key, root] : order) {
            const auto& group = alike[key];
            const bool bundle = !full_ && group.size() >= kBundle;
            if (bundle && group.front() != root)
                continue;
            add_wire(bundle ? group : std::vector<int>{root});
        }
    }

    bool reads_itself(int root, int block) const {
        // sort_pins() dropped the read; look at what it dropped.
        if (self_reads_.empty())
            for (const auto& pin : m_.pins)
                if (pin.dir == PinDir::In && !pin.roles)
                    self_reads_.emplace(pin.block, root_[size_t(pin.net)]);
        return self_reads_.contains({block, root});
    }

    void add_wire(const std::vector<int>& roots) {
        const int index = int(wires_.size());
        Wire wire;
        wire.nets = roots;
        wire.outputs = outputs_of_[size_t(roots[0])];
        wire.bus = roots.size() > 1 || net(roots[0]).bus;
        for (const int pin : sorted_pins(roots[0])) {
            const auto& entry = m_.pins[size_t(pin)];
            if (entry.roles) {
                ++wire.clocked;
            } else if (size_t(entry.block) >= shown_) {
                wire.hidden.emplace_back(entry.block, entry.dir);
            } else {
                wire_of_pin_[size_t(pin)] = {index, int(wire.ends.size())};
                wire.ends.push_back({pin, entry.block, entry.dir, -1});
            }
        }
        bundled_ = bundled_ || roots.size() > 1;
        if (!wire.ends.empty() || !wire.outputs.empty())
            wires_.push_back(std::move(wire));
    }

    /// Bundled nets have equal keys, so the n-th pins of all are alike.
    std::vector<int> sorted_pins(int root) const {
        auto pins = pins_of_[size_t(root)];
        std::stable_sort(pins.begin(), pins.end(), [&](int a, int b) {
            const auto& x = m_.pins[size_t(a)];
            const auto& y = m_.pins[size_t(b)];
            return std::pair(x.block, x.dir) < std::pair(y.block, y.dir);
        });
        return pins;
    }

    // ── What is written in the boxes ─────────────────────────────────────────

    Label wire_name(const Pin& pin) const {
        const auto& own = net(pin.net);
        if (pin.text.empty()) {
            const auto& root = net(root_[size_t(pin.net)]);
            return {root.name, root.range};
        }
        if (pin.text.starts_with(own.name) && pin.text.size() > own.name.size() &&
            (pin.text[own.name.size()] == '[' || pin.text[own.name.size()] == '.') &&
            pin.text.find_first_of(" ,{}?&|^~+*/<>=") == std::string::npos)
            return {own.name, pin.text.substr(own.name.size())};
        if (const auto label = path_label(own.name, pin.text); !label.name.empty())
            return label;
        part_ = true;
        return {net(root_[size_t(pin.net)]).name + "*", {}};
    }

    /// `g[0].w[1]` where the net is `g.w`: the name as written, whole and with
    /// the scope it is in, and the select or member behind it.  Empty when
    /// @p text is anything but the path of a net @p name.
    static Label path_label(const std::string& name, const std::string& text) {
        if (text.find_first_of(" ,{}?&|^~!+*/<>='\"()") != std::string::npos)
            return {};
        const auto plain = without_selects(name);
        Label out;
        int depth = 0;
        for (size_t at = 1; at <= text.size(); ++at) {
            depth += text[at - 1] == '[' ? 1 : text[at - 1] == ']' ? -1 : 0;
            if (depth || (at < text.size() && text[at] != '.' && text[at] != '['))
                continue;
            const auto head = without_selects(std::string_view(text).substr(0, at));
            if (!plain.ends_with(head) ||
                (plain.size() > head.size() && plain[plain.size() - head.size() - 1] != '.'))
                continue;
            // The select of `w[1]` stays behind the net `w`; that of `bus[1]`
            // is a part of the net's name.
            if (out.name.empty() || text[at - 1] != ']' || name.ends_with(text.substr(0, at)))
                out = {plain.substr(0, plain.size() - head.size()) + text.substr(0, at),
                       text.substr(at)};
        }
        return out;
    }

    static std::string clock_words(uint8_t roles) {
        if ((roles & kClockPosedge) && (roles & kClockNegedge))
            return "clock, both edges";
        return roles & kClockPosedge   ? "clock, rising edge"
               : roles & kClockNegedge ? "clock, falling edge"
                                       : "";
    }
    static std::string reset_words(uint8_t roles) {
        if (!(roles & (kResetHigh | kResetLow)))
            return "";
        // A reset sets constants; what takes a signal may load it instead.
        const std::string what = roles & kResetLoads ? "async reset or load, " : "async reset, ";
        if (roles & kResetContradicts)
            return what + "edge and test contradict";
        return what + ((roles & kResetHigh) && (roles & kResetLow) ? "both levels"
                       : roles & kResetHigh                       ? "active high"
                                                                  : "active low");
    }

    std::string list(const std::string& title, const std::vector<std::string>& items,
                     size_t most) const {
        std::string out = title;
        for (size_t i = 0; i < items.size(); ++i) {
            if (!full_ && i == most) {
                left_out_ = true;
                return out + ", " + plus_more(items.size() - i);
            }
            out += (i ? ", " : " ") + items[i];
        }
        return out;
    }

    std::string clip(const std::string& text) const {
        if (text.size() <= kItem)
            return text;
        clipped_ = true;
        return cut(text, kItem);
    }

    void make_blocks() {
        for (size_t i = 0; i < shown_; ++i) {
            const auto& block = m_.blocks[i];
            Box box;
            box.block = int(i);
            const bool logic = is_logic(int(i));
            // A title is never cut to keep a box narrow: it goes on below.
            const size_t line = 26;
            if (block.type.empty())
                box.head = {block.name};
            else if (block.name.size() + block.type.size() + 3 <= line)
                box.head = {block.name + (logic ? " " : " : ") + block.type};
            else if (!logic)
                box.head = {block.name, ": " + block.type};
            else {
                box.head = {block.name};
                for (std::string rest = block.type; !rest.empty();) {
                    const auto comma = rest.size() > line ? rest.find(", ") : std::string::npos;
                    box.head.push_back(rest.substr(0, comma == std::string::npos ? comma : comma + 1));
                    rest = comma == std::string::npos ? "" : "  " + rest.substr(comma + 2);
                }
            }
            if (!block.resolved)
                box.head.push_back("(module not found)");
            if (block.kind == BlockKind::Interface)
                box.head.push_back("[interface]");
            for (const auto& mark : block.marks) {
                // `2 flops in a row: clk_a -> clk_b (r to s2)` goes on below too.
                std::string rest = "[" + mark + "]";
                for (const std::string at : {": ", " ("})
                    if (const auto cut = rest.find(at);
                        !full_ && rest.size() > line && cut != std::string::npos) {
                        const size_t kept = cut + (at == ": " ? 1 : 0);
                        box.head.push_back(rest.substr(0, kept));
                        rest = "  " + rest.substr(cut + (at == ": " ? 2 : 1));
                    }
                box.head.push_back(rest);
            }
            if (!block.context.empty())
                box.head.push_back(clip(block.context));

            std::vector<LeftRow> left;
            for (const int index : pins_on_[i]) {
                const auto& pin = m_.pins[size_t(index)];
                const int root = root_[size_t(pin.net)];
                if (pin.roles) {
                    if (!logic) // registers have it in their title
                        box.head.push_back(clock_line(pin, root));
                    continue;
                }
                if (from_left(root)) {
                    left.push_back({wire_name(pin), pin.name, pin.dir, port_pin(net(root).port),
                                    net(root).bus});
                } else if (const auto [wire, end] = wire_of_pin_[size_t(index)]; wire >= 0) {
                    box.right.emplace_back(wire, end);
                }
            }
            if (!full_ && left.size() > kLeftRows) {
                const size_t more = left.size() - (kLeftRows - 1);
                const auto dir = left[kLeftRows - 1].dir;
                const bool same = std::all_of(left.begin() + kLeftRows - 1, left.end(),
                                              [&](const auto& row) { return row.dir == dir; });
                left.resize(kLeftRows - 1);
                left.push_back({{plus_more(more) + " more", {}}, logic ? "" : plus_more(more) + " more",
                                same ? dir : PinDir::Unknown, same ? dir : PinDir::Unknown, true});
                left_out_ = true;
            }
            box.left = std::move(left);

            if (!block.tied.empty()) {
                auto tied = block.tied;
                for (auto& item : tied)
                    item = clip(item); // any expression; a name is never cut here
                box.foot.push_back(list("tied:", tied, 4));
            }
            if (!block.open_inputs.empty())
                box.foot.push_back(list("open inputs:", block.open_inputs, 4));
            if (!block.open_others.empty())
                box.foot.push_back(list("open:", block.open_others, 4));
            if (const auto it = internal_.find(int(i)); it != internal_.end()) {
                std::vector<std::string> names;
                for (const int root : it->second)
                    names.push_back(net(root).name);
                box.foot.push_back(list("internal:", names, 4));
            }
            for (auto* lines : {&box.head, &box.foot})
                for (auto& line : *lines)
                    line = ascii(line);
            boxes_.push_back(std::move(box));
        }
    }

    std::string clock_line(const Pin& pin, int root) const {
        const bool clock = pin.roles & (kClockPosedge | kClockNegedge);
        const bool reset = pin.roles & (kResetHigh | kResetLow);
        const auto name = pin.text.empty() ? net(root).name : pin.text;
        std::string out = clock && reset             ? "clock+reset "
                          : clock                    ? "clock "
                          : pin.roles & kResetLoads ? "reset/load "
                                                     : "reset ";
        out += pin.name;
        if (name != pin.name)
            out += " <- " + clip(name);
        return out;
    }

    // ── Rows ─────────────────────────────────────────────────────────────────

    void place() {
        int row = 2; // the frame and the title
        make_clock_rows();
        row += int(clocks_.size());
        for (auto& box : boxes_) {
            ++row;
            box.top = row++;
            row += int(box.head.size());
            for (size_t i = 0; i < box.right.size(); ++i) {
                const auto [wire, end] = box.right[i];
                wires_[size_t(wire)].ends[size_t(end)].row = row + int(i);
            }
            row += int(std::max(box.left.size(), box.right.size())) + int(box.foot.size());
            box.bottom = row++;
        }
        ++row;
        for (auto& wire : wires_) {
            settle(wire);
            if (wire.outputs.empty())
                continue;
            // Out of the module beside what drives it.
            const auto rank = [](PinDir dir) {
                return dir == PinDir::Out ? 0 : dir == PinDir::In ? 2 : 1;
            };
            const End* best = nullptr;
            for (const auto& end : wire.ends)
                if (rank(end.dir) < 2 && (!best || rank(end.dir) < rank(best->dir)))
                    best = &end;
            if (best)
                wire.exit = best->row;
        }
        for (const int port : m_.ports) {
            const int root = root_[size_t(port)];
            if (net(port).port != PortDir::Out || !from_left(root))
                continue;
            passes_.push_back({root, port, row++});
        }
        last_ = passes_.empty() ? row - 1 : row;
    }

    /// Sorts the ends by row and sums them up: a bus may be on thousands of
    /// blocks, and each of them asks.
    void settle(Wire& wire) {
        std::sort(wire.ends.begin(), wire.ends.end(),
                  [](const End& a, const End& b) { return a.row < b.row; });
        wire.position.resize(wire.ends.size());
        std::map<std::pair<int, PinDir>, size_t> seen;
        const auto add = [&](int block, PinDir dir) {
            const auto [it, added] = seen.try_emplace({block, dir}, wire.others.size());
            if (added)
                wire.others.push_back({block, dir, 0});
            ++wire.others[it->second].count;
        };
        for (size_t i = 0; i < wire.ends.size(); ++i) {
            wire.position[size_t(wire_of_pin_[size_t(wire.ends[i].pin)].second)] = int(i);
            add(wire.ends[i].block, wire.ends[i].dir);
        }
        for (const auto& [block, dir] : wire.hidden)
            add(block, dir);
        for (const auto& other : wire.others)
            if (other.dir != PinDir::In)
                wire.drivers.push_back(other);
        wire.undriven = wire.drivers.empty();
    }

    struct ClockRow {
        Label port; ///< in the gutter; empty for a wire of the module
        bool bus{false};
        std::string text;
        std::vector<std::string> users;
        PinDir outer{PinDir::In};
    };

    /// A row for each edge of a clock and each kind of reset, in that order: a
    /// block is in the row of what it does itself.
    void make_clock_rows() {
        struct Signal { ///< `b.clk` and `b.rst_n` of one interface are two
            int root{0};
            const std::string* text{nullptr};
            std::map<int, uint8_t> users; ///< roles by block
            std::vector<int> order;
        };
        std::vector<Signal> signals;
        std::map<std::pair<int, std::string_view>, size_t> seen;
        for (const auto& pin : m_.pins) {
            if (!pin.roles)
                continue;
            const int root = root_[size_t(pin.net)];
            const auto [it, added] = seen.try_emplace({root, pin.text}, signals.size());
            if (added)
                signals.push_back({root, &pin.text, {}, {}});
            auto& signal = signals[it->second];
            const auto [user, first] = signal.users.try_emplace(pin.block, pin.roles);
            user->second |= pin.roles;
            if (first)
                signal.order.push_back(pin.block);
        }
        std::map<int, std::string> from_of; // `ck[0]`, `ck[1]` .. have the same drivers
        for (const auto& signal : signals) {
            const int root = signal.root;
            const bool port = from_left(root);
            auto& from = from_of[root];
            std::string head = !signal.text->empty() ? clip(*signal.text) + ": "
                               : port                ? ""
                                                     : net(root).name + net(root).range + ": ";
            if (!port && from.empty()) {
                std::vector<std::string> drivers;
                std::set<int> named;
                for (const int index : pins_of_[size_t(root)]) {
                    const auto& pin = m_.pins[size_t(index)];
                    if (!pin.roles && pin.dir != PinDir::In && named.insert(pin.block).second)
                        drivers.push_back(short_name(pin.block));
                }
                if (!drivers.empty())
                    from = list(", from", drivers, 3);
                else if (net(root).port == PortDir::None && !net(root).constant)
                    from = " (no driver)";
            }
            const auto add = [&](const std::string& words, auto&& words_of) {
                std::vector<std::string> users;
                for (const int block : signal.order)
                    if (words_of(signal.users.at(block)) == words)
                        users.push_back(short_name(block));
                if (!users.empty())
                    clocks_.push_back({port ? Label{net(root).name, net(root).range} : Label{},
                                       net(root).bus, ascii(head + words + from) + " -> ",
                                       std::move(users), port_pin(net(root).port)});
            };
            for (const int roles : {int(kClockPosedge), int(kClockNegedge), kClockPosedge | kClockNegedge})
                add(clock_words(uint8_t(roles)), clock_words);
            std::set<std::string> resets; // few, and sorted so that nothing moves
            for (const auto& [block, roles] : signal.users)
                if (const auto words = reset_words(roles); !words.empty())
                    resets.insert(words);
            for (const auto& words : resets)
                add(words, reset_words);
        }
    }

    // ── Rails ────────────────────────────────────────────────────────────────

    void allocate_lanes() {
        const int budget = full_ ? kLanesFull : std::clamp((width_ - 80) / 8 + 2, 2, kLanes);
        std::vector<int> order;
        for (size_t i = 0; i < wires_.size(); ++i)
            // An end that is not drawn has to be named, which a rail does not.
            if (wires_[i].ends.size() > 1 && wires_[i].hidden.empty())
                order.push_back(int(i));
        // The shortest first: those read best, and leave most room to others.
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            const auto& x = wires_[size_t(a)];
            const auto& y = wires_[size_t(b)];
            return std::pair(x.bottom() - x.top(), x.top()) <
                   std::pair(y.bottom() - y.top(), y.top());
        });
        std::vector<std::map<int, int>> lanes; // bottom by top
        for (const int index : order) {
            auto& wire = wires_[size_t(index)];
            for (int lane = 0; lane < budget && wire.lane < 0; ++lane) {
                if (size_t(lane) == lanes.size())
                    lanes.emplace_back();
                auto& used = lanes[size_t(lane)];
                auto next = used.lower_bound(wire.top());
                // Rails that end and start in rows next to each other look like one.
                if (next != used.end() && next->first <= wire.bottom() + 1)
                    continue;
                if (next != used.begin() && std::prev(next)->second >= wire.top() - 1)
                    continue;
                used.emplace(wire.top(), wire.bottom());
                wire.lane = lane;
            }
            if (wire.lane < 0)
                unrailed_ = true;
        }
        lanes_ = int(lanes.size());
    }

    // ── Labels ───────────────────────────────────────────────────────────────

    /// What is said behind the name of a wire: how many more it stands for, and
    /// that nothing drives or reads it.  @p brief where there is little room.
    std::string tail_of(const Wire& wire, const End& end, bool brief) const {
        std::string tail;
        if (wire.nets.size() > 1)
            tail = " " + plus_more(wire.nets.size() - 1);
        if (wire.undriven) {
            if (net(wire.nets[0]).constant) // bundled only with its like
                tail += brief ? " (init)" : " (initial value)";
            else
                tail += brief ? " (undriven)" : " (no driver)";
        } else if (wire.reach() == 1 && end.dir == PinDir::Out && wire.outputs.empty() &&
                   !wire.clocked) {
            tail += brief ? " (unread)" : " (not read)";
        }
        if (wire.clocked && end.dir != PinDir::In)
            tail += brief ? " (clk/rst)" : " (clock/reset)";
        return tail;
    }

    /// What is written on a wire beside a block, in at most @p width columns.
    std::string label(const Wire& wire, const End& end, size_t width) const {
        const auto& pin = m_.pins[size_t(end.pin)];
        const Label full = wire_name(pin);
        std::string tail = tail_of(wire, end, false);
        if (width < tail.size() + std::min<size_t>(full.name.size(), 8))
            tail = tail_of(wire, end, true);
        Peers all_peers;
        if (wire.lane < 0 && wire.reach() > 1)
            all_peers = peers_of(wire, end);
        const auto& peers = all_peers.names;
        if (peers.empty())
            return fit(full, int(width > tail.size() + 4 ? width - tail.size() : 4)) + tail;
        const auto name = ascii(full.name + full.range);
        std::string all;
        for (const auto& peer : peers)
            all += " " + peer;
        if (full_) {
            if (peers.size() == all_peers.count)
                return name + tail + all;
            uncounted_ = true;
            many_ends_.insert(&wire);
            return name + tail + all + " &" + std::to_string(all_peers.count - peers.size());
        }
        if (peers.size() == all_peers.count && name.size() + tail.size() + all.size() <= width)
            return name + tail + all;
        // Half for the name, the rest for as many of the others as fit.
        shortened_ = true;
        std::string out =
            fit(full, std::max(6, int(width / 2 - std::min(width / 4, tail.size())))) + tail;
        const auto others = [](size_t n) { return n ? " &" + std::to_string(n) : std::string{}; };
        uncounted_ = true;
        size_t count = 0;
        for (; count < peers.size(); ++count) {
            const size_t more = others(all_peers.count - count - 1).size();
            if (out.size() + 1 + peers[count].size() + more > width)
                break;
            out += " " + peers[count];
        }
        if (count == 0) {
            const size_t more = others(all_peers.count - 1).size();
            const size_t room = width > out.size() + 1 + more ? width - out.size() - 1 - more : 0;
            if (room >= 8) {
                out += " " + cut(peers[0], room);
                ++count;
            } else { // the name says more than three letters of a peer
                const auto rest = tail + others(all_peers.count);
                return fit(full, std::max(4, int(width) - int(rest.size()))) + rest;
            }
        }
        return out + others(all_peers.count - count);
    }

    /// Whether @p end is the only pin of its block and direction on @p wire.
    /// Such pins are in rows next to each other.
    static bool alone(const Wire& wire, const End& end) {
        const auto at = std::lower_bound(wire.ends.begin(), wire.ends.end(), end.row,
                                         [](const End& e, int row) { return e.row < row; });
        const auto same = [&](const End& e) { return e.block == end.block && e.dir == end.dir; };
        for (auto it = at; it != wire.ends.begin() && std::prev(it)->block == end.block; --it)
            if (same(*std::prev(it)))
                return false;
        for (auto it = std::next(at); it != wire.ends.end() && it->block == end.block; ++it)
            if (same(*it))
                return false;
        return true;
    }

    struct Peers {
        std::vector<std::string> names; ///< the first ones; more never fit
        size_t count{0};
    };

    /// `>u_alu`: goes there; `<u_dec`: comes from there.
    Peers peers_of(const Wire& wire, const End& end) const {
        // A reader wants to know the driver; the other readers are its business.
        const auto& others = end.dir == PinDir::In && !wire.undriven ? wire.drivers : wire.others;
        const auto itself = [&](const Other& other) {
            return other.block == end.block && other.dir == end.dir && other.count == 1;
        };
        Peers out;
        // Of a reader among drivers there is nothing to take out.
        out.count = others.size() - (&others == &wire.others && alone(wire, end) ? 1 : 0);
        for (const auto& other : others) {
            if (out.names.size() == (full_ ? kPeersFull : 32))
                break;
            if (itself(other))
                continue;
            const auto [block, dir] = std::pair(other.block, other.dir);
            const char* mark = dir == PinDir::In      ? ">"
                               : dir == PinDir::Out   ? "<"
                               : dir == PinDir::InOut ? "<>"
                                                      : "?";
            out.names.push_back(mark + short_name(block));
        }
        return out;
    }

    /// The last part of a name in a generate block, where no other block has it.
    std::string short_name(int block) const {
        if (leaves_.empty())
            for (const auto& entry : m_.blocks)
                ++leaves_[leaf(entry.name)];
        const auto& name = m_.blocks[size_t(block)].name;
        return ascii(!full_ && leaves_[leaf(name)] == 1 ? leaf(name) : name);
    }

    static std::string leaf(const std::string& name) {
        const auto dot = name.substr(0, name.find('[')).rfind('.');
        return dot == std::string::npos ? name : name.substr(dot + 1);
    }

    /// The outputs a wire leaves by; the range of the only one can be dropped.
    std::pair<Label, std::string> outer_name(const Wire& wire) const {
        const auto more =
            wire.nets.size() > 1 ? " " + plus_more(wire.nets.size() - 1) : std::string{};
        if (wire.outputs.size() == 1)
            return {port_label(wire.outputs[0]), more};
        std::string out;
        for (const int port : wire.outputs)
            out += (out.empty() ? "" : ", ") + port_text(port);
        return {{out, {}}, more};
    }

    Label port_label(int port) const {
        const auto& entry = net(port);
        return {entry.port_name.empty() ? entry.name : entry.port_name, entry.range};
    }
    std::string port_text(int port) const {
        const auto label = port_label(port);
        return label.name + label.range;
    }

    // ── Columns ──────────────────────────────────────────────────────────────

    void size_columns() {
        size_t left = 0, box = 16, zone = 0, right = 0;
        for (const auto& clock : clocks_)
            left = std::max(left, clock.port.size());
        for (const auto& entry : boxes_) {
            for (const auto* lines : {&entry.head, &entry.foot})
                for (const auto& line : *lines)
                    box = std::max(box, full_ ? line.size() : std::min<size_t>(line.size(), 48));
            for (size_t i = 0; i < std::max(entry.left.size(), entry.right.size()); ++i) {
                size_t inner = i < entry.left.size() ? entry.left[i].pin.size() : 0;
                if (i < entry.right.size())
                    inner += 2 + right_pin(entry.right[i]).size();
                box = std::max(box, inner);
            }
            for (const auto& row : entry.left)
                left = std::max(left, row.name.size());
        }
        size_t brief = 0; // what the shortest label with its remark takes
        for (const auto& wire : wires_) {
            for (const auto& end : wire.ends) {
                zone = std::max(zone, label(wire, end, 1000).size());
                brief = std::max(brief, tail_of(wire, end, true).size() +
                                            std::min<size_t>(wire_name(m_.pins[size_t(end.pin)]).size(), 4));
            }
            if (wire.exit >= 0)
                right = std::max(right, outer_name(wire).first.size() + outer_name(wire).second.size());
        }
        for (const auto& pass : passes_) {
            left = std::max(left, port_text(pass.input).size());
            right = std::max(right, port_text(pass.output).size());
        }
        shortened_ = uncounted_ = false;
        left_ = left ? round_up(left, 4) + 5 : 2;
        box_ = round_up(box, 4) + 4;
        zone_ = zone ? round_up(zone, 4) + 5 : 2;
        right_ = right ? round_up(right, 4) + 5 : 0;
        if (full_)
            return;
        const auto total = [&] {
            return left_ + 1 + gap_ + box_ + zone_ + 2 * lanes_ + 2 + 1 + right_;
        };
        const int zone_least = std::max(17, int(brief) + 5);
        // Below what reads well only where the window leaves no choice.
        for (int give = 0; total() > width_ && give <= 6;) {
            // The column that is widest above what it needs to stay readable.
            const int box_least = width_ >= 100 ? 28 : 20;
            const std::pair<int, int*> columns[] = {
                {left_ - 13 + give / 2, &left_},
                {box_ - box_least + give, &box_},
                {zone_ - zone_least, &zone_},
                {right_ - 13 + give / 2, &right_}};
            const auto widest = std::max_element(std::begin(columns), std::end(columns),
                                                 [](const auto& a, const auto& b) {
                                                     return a.first < b.first;
                                                 });
            if (widest->first <= 0) {
                give += 2;
                continue;
            }
            *widest->second -= std::min({4, widest->first, total() - width_});
        }
    }

    std::string right_pin(const std::pair<int, int>& at) const {
        const auto& wire = wires_[size_t(at.first)];
        const auto& pin = m_.pins[size_t(pin_at(at))];
        if (pin.name.empty() || wire.nets.size() < 2)
            return ascii(pin.name);
        return ascii(pin.name) + " " + plus_more(wire.nets.size() - 1);
    }

    /// The end of a wire by the row it was given in place(): sorting moved it.
    int pin_at(const std::pair<int, int>& at) const { return end_at(at).pin; }
    const End& end_at(const std::pair<int, int>& at) const {
        const auto& wire = wires_[size_t(at.first)];
        return wire.ends[size_t(wire.position[size_t(at.second)])];
    }

    // ── Paint ────────────────────────────────────────────────────────────────

    void put(int row, int col, const std::string& text) {
        auto& line = canvas_[size_t(row)];
        if (line.size() < size_t(col) + text.size())
            line.resize(size_t(col) + text.size(), ' ');
        std::copy(text.begin(), text.end(), line.begin() + col);
    }

    std::string fit(const std::string& text, int width) const {
        if (text.size() > size_t(std::max(width, 0)))
            shortened_ = true;
        return cut(text, size_t(std::max(width, 0)));
    }

    std::string fit(const Label& label, int width) const {
        const auto all = ascii(label.name + label.range);
        if (int(all.size()) <= width)
            return all;
        shortened_ = true;
        return cut(ascii(label.name), size_t(std::max(width, 0)));
    }

    /// A port beside the module.  Cut names keep both ends, and where those
    /// fit another cut port too, more of the end that tells them apart.
    std::string fit_port(const Label& label, int width) const {
        const auto usual = fit(label, width);
        auto name = ascii(label.name);
        if (width < 8 || name.size() <= size_t(width) || m_.ports.size() > 1000)
            return usual;
        const auto [it, added] = port_cuts_.try_emplace({name, width}, usual);
        if (!added)
            return it->second;
        const std::string star = name.ends_with('*') ? "*" : ""; // `name*`: in an expression
        name.resize(name.size() - star.size());
        const size_t room = size_t(width) - 2 - star.size();
        const auto only = [&](size_t tail) {
            const auto head = std::string_view(name).substr(0, room - tail);
            const auto end = std::string_view(name).substr(name.size() - tail);
            return std::none_of(m_.ports.begin(), m_.ports.end(), [&](int port) {
                const auto other = port_label(port).name;
                return other.size() > room + 2 && other != name && other.starts_with(head) &&
                       other.ends_with(end);
            });
        };
        for (size_t step = 0; step < room / 2; ++step)
            for (const size_t tail : {room / 2 + step, room / 2 - step})
                if (tail >= 1 && tail + 1 <= room && only(tail))
                    return it->second = name.substr(0, room - tail) + ".." +
                                        name.substr(name.size() - tail) + star;
        return usual;
    }

    void paint_left(int row, const Label& name, PinDir outer, bool bus) {
        const char wire = bus ? '=' : '-';
        const auto text = fit_port(name, left_ - 5);
        put(row, 0, text + " ");
        put(row, int(text.size()) + 1,
            left_glyph(outer, wire, size_t(left_) - text.size() - 1));
    }

    void paint_exit(int row, const Label& name, const std::string& more, bool bus) {
        put(row, border_ + 1,
            (bus ? "===> " : "---> ") + fit_port(name, right_ - 5 - int(more.size())) + more);
    }

    void paint() {
        const int box_left = left_ + 1 + gap_;
        const int box_right = box_left + box_ - 1;
        const int zone_left = box_right + 1;
        const int lane_left = zone_left + zone_;
        const int inner = box_ - 4;
        border_ = lane_left + 2 * lanes_ + 2;
        std::string title = m_.keyword + " " + m_.name;
        for (const auto& mark : m_.marks)
            title += " [" + mark + "]";
        title = ascii(title);
        // Room for the title and for the clocks below it, inside the window.
        const int wanted = left_ + int(std::max(title.size() + 3, std::min<size_t>(title.size() + 40, 60)));
        border_ = std::max(border_, full_ ? wanted : std::min(wanted, width_ - 1 - right_));

        canvas_.assign(size_t(last_) + 1, std::string(size_t(border_) + 1, ' '));
        for (int row = 1; row < last_; ++row) {
            put(row, left_, "|");
            put(row, border_, "|");
        }
        const std::string frame = "+" + std::string(size_t(border_ - left_ - 1), '-') + "+";
        put(0, left_, frame);
        put(last_, left_, frame);
        put(1, left_ + 2, fit(title, border_ - left_ - 3));

        for (size_t i = 0; i < clocks_.size(); ++i) {
            const int row = 2 + int(i);
            const auto& clock = clocks_[i];
            if (!clock.port.name.empty())
                paint_left(row, clock.port, clock.outer, clock.bus);
            // As many of the blocks as fit, and how many more.
            const size_t room = size_t(border_ - left_ - 3);
            std::string text = fit(clock.text, int(room) - 6);
            std::string all = clock.text;
            size_t count = 0;
            for (size_t u = 0; u < clock.users.size(); ++u) {
                const auto& user = clock.users[u];
                all += (u ? ", " : "") + user;
                const size_t rest = clock.users.size() - u - 1;
                const size_t more = rest ? 2 + plus_more(rest).size() : 0;
                if (count == u && text.size() + (u ? 2 : 0) + user.size() + more <= room) {
                    text += (u ? ", " : "") + user;
                    ++count;
                }
            }
            if (count < clock.users.size()) {
                text += (count ? ", " : "") + plus_more(clock.users.size() - count);
                left_out_ = true;
                if (full_) // nothing is left out of a full picture: all of them below
                    long_lines_.push_back((clock.port.name.empty() ? "" : clock.port.name + ": ") + all);
            }
            put(row, left_ + 2, text);
        }

        for (const auto& box : boxes_) {
            const std::string edge = "+" + std::string(size_t(box_ - 2), '-') + "+";
            put(box.top, box_left, edge);
            put(box.bottom, box_left, edge);
            for (int row = box.top + 1; row < box.bottom; ++row) {
                put(row, box_left, "|");
                put(row, box_right, "|");
            }
            int row = box.top + 1;
            const auto write = [&](const std::string& line) {
                if (int(line.size()) > inner)
                    shortened_ = true;
                put(row++, box_left + 2,
                    int(line.size()) > inner ? line.substr(0, size_t(inner - 2)) + ".." : line);
            };
            for (const auto& line : box.head)
                write(line);
            const int first = row;
            for (size_t i = 0; i < box.left.size(); ++i) {
                const auto& entry = box.left[i];
                const int at = first + int(i);
                paint_left(at, entry.name, entry.outer, entry.bus);
                put(at, left_ + 1, left_glyph(entry.dir, entry.bus ? '=' : '-', size_t(gap_)));
                const bool both = i < box.right.size() && !right_pin(box.right[i]).empty();
                const int other = both ? int(right_pin(box.right[i]).size()) : 0;
                const int room = both ? std::max(inner - 2 - other, (inner - 2) / 2) : inner;
                put(at, box_left + 2, fit(ascii(entry.pin), room));
            }
            for (size_t i = 0; i < box.right.size(); ++i) {
                const auto& end = end_at(box.right[i]);
                const auto& wire = wires_[size_t(box.right[i].first)];
                const auto pin = right_pin(box.right[i]);
                const int other = i < box.left.size() ? int(box.left[i].pin.size()) : 0;
                const int room =
                    other ? std::max(inner - 2 - other, (inner - 2) - (inner - 2) / 2) : inner;
                const auto text = fit(pin, room);
                put(end.row, box_right - 1 - int(text.size()), text);

                const char line = wire.bus ? '=' : '-';
                put(end.row, zone_left, right_glyph(end.dir, line));
                const auto name = label(wire, end, size_t(zone_ - 5));
                put(end.row, zone_left + 4, name);
                const int from = zone_left + 5 + int(name.size());
                const int to = end.row == wire.exit ? border_
                               : wire.lane >= 0     ? lane_left + 2 * wire.lane + 1
                                                    : from;
                if (to > from)
                    put(end.row, from, std::string(size_t(to - from), line));
                if (end.row == wire.exit)
                    paint_exit(end.row, outer_name(wire).first, outer_name(wire).second, wire.bus);
            }
            row = first + int(std::max(box.left.size(), box.right.size()));
            for (const auto& line : box.foot)
                write(line);
            Region region;
            const auto& block = m_.blocks[size_t(box.block)];
            region.name = block.name;
            region.row = base() + box.top;
            region.end_row = base() + box.bottom;
            region.line = region.end_line = block.line;
            region.def_uri = block.def_uri;
            region.def_line = block.def_line;
            region.def_col = block.def_col;
            picture_.blocks.push_back(std::move(region));
        }

        for (const auto& wire : wires_) {
            if (wire.lane < 0)
                continue;
            const int col = lane_left + 2 * wire.lane + 1;
            for (int row = wire.top(); row <= wire.bottom(); ++row)
                put(row, col, "|");
            for (const auto& end : wire.ends)
                put(end.row, col, "+");
        }

        for (const auto& pass : passes_) {
            const bool bus = net(pass.output).bus;
            paint_left(pass.row, port_label(pass.input), port_pin(net(pass.input).port), bus);
            put(pass.row, left_ + 1, std::string(size_t(border_ - left_ - 1), bus ? '=' : '-'));
            paint_exit(pass.row, port_label(pass.output), {}, bus);
        }

        Region region;
        region.name = m_.name;
        region.row = base();
        region.end_row = base() + last_;
        region.line = m_.line;
        region.end_line = m_.end_line;
        picture_.modules.push_back(std::move(region));
        for (auto& line : canvas_) {
            line.erase(line.find_last_not_of(' ') + 1);
            picture_.lines.push_back(std::move(line));
        }
    }

    int base() const { return int(picture_.lines.size()); }

    // ── Below the picture ────────────────────────────────────────────────────

    void note(std::string text) {
        text = ascii(std::move(text));
        // Wrapped at the window: nothing said here may be cut.
        const size_t room = size_t(width_) - 4;
        std::string indent = "  ";
        size_t from = 0;
        while (text.size() - from > room) {
            size_t at = text.rfind(' ', from + room);
            if (at == std::string::npos || at < from + room / 2)
                at = from + room;
            picture_.lines.push_back(indent + text.substr(from, at - from));
            from = text[at] == ' ' ? at + 1 : at;
            indent = "    ";
        }
        picture_.lines.push_back(indent + text.substr(from));
    }

    void write_notes() {
        for (const auto& line : long_lines_)
            note(line);
        std::vector<const Wire*> many;
        for (const auto& wire : wires_)
            if (many_ends_.contains(&wire))
                many.push_back(&wire);
        for (const auto* wire : many) {
            std::string text = net(wire->nets[0]).name + " is on:";
            std::set<int> named;
            for (const auto& end : wire->ends)
                if (named.insert(end.block).second)
                    text += (named.size() > 1 ? ", " : " ") + m_.blocks[size_t(end.block)].name;
            for (const auto& [block, dir] : wire->hidden)
                if (named.insert(block).second)
                    text += (named.size() > 1 ? ", " : " ") + m_.blocks[size_t(block)].name;
            note(text);
        }
        std::vector<std::string> same, unused, undriven;
        for (size_t i = 0; i < m_.nets.size(); ++i)
            if (net(int(i)).source >= 0)
                same.push_back(net(int(i)).name + " = " + net(net(int(i)).source).name);
        for (const int port : m_.ports) {
            const int root = root_[size_t(port)];
            const bool used = !pins_of_[size_t(root)].empty();
            if (net(port).port == PortDir::Out) {
                const bool driven =
                    from_left(root) || net(root).constant ||
                    std::any_of(pins_of_[size_t(root)].begin(), pins_of_[size_t(root)].end(),
                                [&](int pin) { return m_.pins[size_t(pin)].dir != PinDir::In; });
                if (!driven)
                    undriven.push_back(port_text(port));
                else if (net(root).constant && !used)
                    undriven.push_back(port_text(port) + " (initial value)");
            } else if (!used && outputs_of_[size_t(root)].empty()) {
                unused.push_back(port_text(port));
            }
        }
        std::vector<std::string> hidden;
        for (size_t i = shown_; i < m_.blocks.size(); ++i)
            hidden.push_back(m_.blocks[i].name);
        if (!hidden.empty())
            note(list(std::to_string(hidden.size()) + " more blocks are not drawn:", hidden, 12));
        // An output whose only driver is a block that is not drawn.
        std::vector<std::string> elsewhere;
        for (const auto& wire : wires_)
            if (!wire.outputs.empty() && wire.exit < 0 && !wire.hidden.empty()) {
                std::string from;
                for (const auto& [block, dir] : wire.hidden)
                    if (dir != PinDir::In && from.empty())
                        from = m_.blocks[size_t(block)].name;
                if (!from.empty())
                    for (const int root : wire.nets)
                        for (const int port : outputs_of_[size_t(root)])
                            elsewhere.push_back(port_text(port) + " from " + from);
            }
        std::vector<std::string> unseen; // inputs only such blocks use
        if (!hidden.empty())
            for (const int port : m_.ports) {
                const auto& pins = pins_of_[size_t(root_[size_t(port)])];
                if (from_left(root_[size_t(port)]) && net(port).port != PortDir::Out && !pins.empty() &&
                    std::all_of(pins.begin(), pins.end(), [&](int pin) {
                        return !m_.pins[size_t(pin)].roles &&
                               size_t(m_.pins[size_t(pin)].block) >= shown_;
                    }))
                    unseen.push_back(port_text(port));
            }
        if (!elsewhere.empty())
            note(list("outputs of blocks that are not drawn:", elsewhere, 12));
        if (!unseen.empty())
            note(list("ports only those blocks use:", unseen, 12));
        if (!undriven.empty())
            note(list("outputs without a driver:", undriven, 12));
        if (!unused.empty())
            note(list("ports no block uses:", unused, 12));
        if (!same.empty())
            note(list("one wire, two names:", same, 8));
        for (const auto& text : m_.notes)
            note(text);
        if (m_.blocks.empty() && passes_.empty())
            note("no instances or logic in this module");
        if (bundled_)
            note("+N on a wire: N more wires with the same ends; full draws each");
        if (part_)
            note("name*: part of an expression");
        if (unrailed_ || !hidden.empty())
            note(std::string(">x goes to x, <x comes from x: a wire that is named instead of drawn") +
                 (uncounted_ ? "; &N: N more ends" : ""));
        if (!full_ && (left_out_ || shortened_))
            note("..and +N: left out to fit; full shows all");
        if (clipped_)
            note("expressions over " + std::to_string(kItem) + " characters are cut with ..");
    }

    const Module& m_;
    const bool full_;
    const int width_;
    const int gap_; ///< from the border to the blocks
    Picture& picture_;

    std::vector<int> root_;
    std::vector<std::vector<int>> pins_of_; ///< by root net
    std::vector<std::vector<int>> pins_on_; ///< by block
    std::vector<std::vector<int>> outputs_of_;
    mutable std::set<std::pair<int, int>> self_reads_;
    mutable std::unordered_map<std::string, int> leaves_;
    mutable std::map<std::pair<std::string, int>, std::string> port_cuts_;
    std::map<int, std::vector<int>> internal_;
    std::vector<Wire> wires_;
    std::vector<std::pair<int, int>> wire_of_pin_; ///< wire, end before sorting
    size_t shown_{0};
    std::vector<Box> boxes_;
    std::vector<ClockRow> clocks_;
    struct Pass {
        int input, output, row;
    };
    std::vector<Pass> passes_;
    int last_{0};
    int lanes_{0};
    int left_{0}, box_{0}, zone_{0}, right_{0}, border_{0};
    std::vector<std::string> canvas_;
    std::vector<std::string> long_lines_;

    // What the picture used, for the notes below it.
    mutable bool part_{false};
    mutable std::set<const Wire*> many_ends_; ///< named in full below the picture
    mutable bool uncounted_{false}; ///< other ends of a wire are left out
    mutable bool shortened_{false};
    mutable bool left_out_{false};
    mutable bool clipped_{false};
    bool bundled_{false};
    bool unrailed_{false};
};

} // namespace

Picture render(const std::vector<Module>& modules, const RenderOptions& options) {
    Picture picture;
    if (modules.empty()) {
        picture.lines.push_back("No module, interface or program in this file.");
        return picture;
    }
    picture.lines.push_back("- one bit   = bus or type   + joined   -|- crosses, not joined");
    picture.lines.push_back("---| drives   <--| reads   <-> both   -?- direction not known");
    for (const auto& module : modules) {
        picture.lines.emplace_back();
        Drawing(module, options, picture).draw();
    }
    return picture;
}

} // namespace diagram
