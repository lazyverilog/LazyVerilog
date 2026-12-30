#include "index_cache.hpp"
#include "name_graph.hpp"

#include "string_utils.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <system_error>
#include <unordered_map>

namespace fs = std::filesystem;

namespace {

// ─────────────────────────────────────────────────────────────────────────────
// Format
//
// Bumping kFormatVersion invalidates every stored shard, which is the intended
// way to ship a change to any of the structures below.  The static_asserts at
// the bottom of this file exist so that adding a field to one of them fails to
// compile until someone has decided whether it is serialized and bumped this.
constexpr uint32_t kMagic = 0x5849564c;  // "LVIX", little end first
// 10: an includer's shard no longer carries a file-scope class from its headers.
// 11: classes carry their parameters and their extends arguments.
// 12: a call through an inherited method on an in-shard class records its class member.
// 13: imports carry start and end columns.
// 14: built by slang v12.1, whose parser fixes can change what a shard holds.
// 15: macro usages and `undef sites come from slang's macro references.
// 16: macro usages written inside another macro's arguments are recorded.
// 17: positions after a `line directive are the lines of the file as written.
// 18: a declaration in an unnamed generate block has only the block's identity.
// 19: a macro-body declaration in an unnamed generate block has the block's identity.
// 20: an unterminated `include name keeps its last character (slang patch).
// 21: built by slang v12.2, with the macro argument concat loop patched.
// 22: only used on a branch, never on main.
// 23: modules carry their header port order, files the modules an `ifdef skips.
// 24: a constructor written by a macro is named `new`, not the invocation.
// 25: modules carry what their body proves about clocks, resets and FIFOs.
// 26: the reset branch of a flop may be the `else`.
// 27: a reset compared with `1'h1` or `1'd0` has a level.
// 28: a file's shard as an `include`d header is a file apart from its own shard,
//     keyed on the includer's config.  A 27 cache can hold one role's shard
//     under the other's name.
// 29: was on main with nothing of its own.
// 30: classes carry the interface classes they implement.
// 31: names a file writes that no occurrence lists.
// 32: the name graph of a file instead of its occurrences; where macros are written.
// 33: a checksum; `export *::*`.
// 40: every place that names a macro, not only what the parse saw.
// 41: the same bytes, parsed with macros whose parameter list goes on after a `\`.
// 42: the words the text of its macros writes, what it can `include`,
// and the call that wrote a declaration.
// 43: the digest of the text a shard was read from.
// 44: a `.*` that nobody read, one in the text of a macro, and one that connects nothing.
// 45: an `include` in a scope that another file opened.
constexpr uint32_t kFormatVersion = 45;
// Written and compared in native byte order, like every other number here --
// which means it cannot, on its own, detect the foreign-endian file it is named
// for: kMagic above is a native u32 too and already fails first on one.  It is
// kept as a second constant in the fixed-size header so that a future change to
// the byte order has an obvious place to be signalled from, not because it is
// carrying a check of its own today.
constexpr uint32_t kByteOrderMark = 0x01020304;

// ─────────────────────────────────────────────────────────────────────────────
// Hashing
//
// xxHash64, implemented here rather than taken from slang's detail:: namespace.
// A digest decides whether cached work is reused, so it has to stay stable
// across dependency bumps; slang's is an internal that is free to change and
// would silently turn every shard into a miss.
constexpr uint64_t kPrime1 = 11400714785074694791ULL;
constexpr uint64_t kPrime2 = 14029467366897019727ULL;
constexpr uint64_t kPrime3 = 1609587929392839161ULL;
constexpr uint64_t kPrime4 = 9650029242287828579ULL;
constexpr uint64_t kPrime5 = 2870177450012600261ULL;

uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

uint64_t read64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t read32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t round64(uint64_t acc, uint64_t input) {
    acc += input * kPrime2;
    acc = rotl64(acc, 31);
    return acc * kPrime1;
}

uint64_t merge_round(uint64_t acc, uint64_t val) {
    acc ^= round64(0, val);
    return acc * kPrime1 + kPrime4;
}

uint64_t xxhash64(std::string_view data, uint64_t seed) {
    const auto* p = reinterpret_cast<const uint8_t*>(data.data());
    const auto* const end = p + data.size();
    uint64_t h;

    if (data.size() >= 32) {
        const auto* const limit = end - 32;
        uint64_t v1 = seed + kPrime1 + kPrime2;
        uint64_t v2 = seed + kPrime2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - kPrime1;
        do {
            v1 = round64(v1, read64(p));
            p += 8;
            v2 = round64(v2, read64(p));
            p += 8;
            v3 = round64(v3, read64(p));
            p += 8;
            v4 = round64(v4, read64(p));
            p += 8;
        } while (p <= limit);

        h = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        h = merge_round(h, v1);
        h = merge_round(h, v2);
        h = merge_round(h, v3);
        h = merge_round(h, v4);
    }
    else {
        h = seed + kPrime5;
    }

    h += static_cast<uint64_t>(data.size());

    while (p + 8 <= end) {
        h ^= round64(0, read64(p));
        h = rotl64(h, 27) * kPrime1 + kPrime4;
        p += 8;
    }
    if (p + 4 <= end) {
        h ^= static_cast<uint64_t>(read32(p)) * kPrime1;
        h = rotl64(h, 23) * kPrime2 + kPrime3;
        p += 4;
    }
    while (p < end) {
        h ^= static_cast<uint64_t>(*p) * kPrime5;
        h = rotl64(h, 11) * kPrime1;
        ++p;
    }

    h ^= h >> 33;
    h *= kPrime2;
    h ^= h >> 29;
    h *= kPrime3;
    h ^= h >> 32;
    return h;
}

// ─────────────────────────────────────────────────────────────────────────────
// Writer
//
// Strings go through a table: the names, types and scopes of a shard's entries
// repeat heavily, and writing them inline would make the cache larger and slower
// to read.
class Writer {
public:
    void u8(uint8_t v) { raw(&v, sizeof(v)); }
    void u32(uint32_t v) { raw(&v, sizeof(v)); }
    void u64(uint64_t v) { raw(&v, sizeof(v)); }
    void i32(int32_t v) { raw(&v, sizeof(v)); }
    void boolean(bool v) { u8(v ? 1 : 0); }
    void digest(const IndexCache::Digest& d) {
        u64(d.lo);
        u64(d.hi);
    }

    /// Intern @p s and write its table index.
    void str(std::string_view s) {
        const auto [it, inserted] = string_ids_.try_emplace(std::string(s), strings_.size());
        if (inserted)
            strings_.emplace_back(s);
        u32(static_cast<uint32_t>(it->second));
    }

    template <typename T, typename F> void seq(const std::vector<T>& items, F&& write_one) {
        u32(static_cast<uint32_t>(items.size()));
        for (const auto& item : items)
            write_one(item);
    }

    /// Body first, string table second: interning happens while the body is
    /// written, so the table is only complete once it is done.
    std::string finish(const std::string& header) const {
        std::string table;
        {
            Writer tw;
            tw.u32(static_cast<uint32_t>(strings_.size()));
            for (const auto& s : strings_) {
                tw.u32(static_cast<uint32_t>(s.size()));
                tw.raw(s.data(), s.size());
            }
            table = tw.buffer_;
        }
        std::string body;
        body.reserve(header.size() + table.size() + buffer_.size() + 2 * sizeof(uint64_t));
        body += header;
        Writer len;
        len.u64(0); // the checksum of what follows
        len.u64(static_cast<uint64_t>(table.size()));
        body += len.buffer_;
        body += table;
        body += buffer_;
        const auto from = header.size() + sizeof(uint64_t);
        Writer sum;
        sum.u64(xxhash64(std::string_view(body).substr(from), 0));
        body.replace(header.size(), sizeof(uint64_t), sum.buffer_);
        return body;
    }

    /// A number that is mostly small, or ~0 for none.
    void small(uint32_t v) {
        for (++v; v >= 0x80; v >>= 7)
            u8(uint8_t(v | 0x80));
        u8(uint8_t(v));
    }

    void raw(const void* data, size_t size) {
        buffer_.append(static_cast<const char*>(data), size);
    }

    const std::string& buffer() const { return buffer_; }

private:
    std::string buffer_;
    std::vector<std::string> strings_;
    std::unordered_map<std::string, size_t> string_ids_;
};

/// Cap on what a length field may reserve before a single element of the run has
/// been read back successfully.
///
/// Checking a count against the bytes remaining bounds it by the file, not by
/// the allocation: an element is many bytes wide, so a corrupt count can still
/// ask for sizeof(element) times the shard up front -- 248x for a run of
/// ValueEntry.  Growing from a cap instead is amortised, reaches a real shard's
/// size in a few reallocations, and is unmeasurable next to the parse the cache
/// exists to skip.
constexpr uint32_t kMaxPrereserve = 1024;

/// Every read is bounds-checked and sets a sticky failure flag rather than
/// throwing.  A corrupt or truncated shard has to degrade to a cache miss, and
/// the alternative — trusting a length field read out of a file that may be
/// half-written — is a way to allocate 2^32 strings from a stray byte.
class Reader {
public:
    Reader(std::string_view bytes) : bytes_(bytes) {}

    uint8_t u8() { return read<uint8_t>(); }
    uint32_t u32() { return read<uint32_t>(); }
    uint64_t u64() { return read<uint64_t>(); }
    int32_t i32() { return read<int32_t>(); }
    bool boolean() { return u8() != 0; }
    IndexCache::Digest digest() {
        IndexCache::Digest d;
        d.lo = u64();
        d.hi = u64();
        return d;
    }

    /// As Writer::small() wrote it.
    uint32_t small() {
        uint32_t v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            const auto byte = u8();
            v |= uint32_t(byte & 0x7f) << shift;
            if (!(byte & 0x80))
                return v - 1;
        }
        failed_ = true;
        return 0;
    }
    void fail() { failed_ = true; }
    std::string_view rest() const { return bytes_.substr(offset_); }
    /// The number the next u32() reads.
    uint32_t peek_u32() {
        const auto at = offset_;
        const auto v = u32();
        if (!failed_)
            offset_ = at;
        return v;
    }

    /// A length-prefixed string written outside the string table.
    std::string_view raw_str() {
        const auto size = u32();
        if (failed_ || size > remaining()) {
            failed_ = true;
            return {};
        }
        const auto value = bytes_.substr(offset_, size);
        offset_ += size;
        return value;
    }

    std::string_view str() {
        const auto id = u32();
        if (id >= strings_.size()) {
            failed_ = true;
            return {};
        }
        return strings_[id];
    }

    /// A SourceFileID, checked against the file table it was written against.
    ///
    /// Every entry that carries one reads it through here, so the invariant
    /// holds for all fourteen of them rather than for whichever three someone
    /// remembered to scan afterwards -- and a fifteenth cannot be added without
    /// it, because `r.u32()` into a `file_id` is now the visibly wrong spelling.
    ///
    /// Checked here rather than in a pass over the finished index because the
    /// file table is deserialized first, so the answer is already available: it
    /// replaces three full scans (one of them over `references`, which is
    /// millions of entries on a real design) with one comparison per field.
    ///
    /// An out-of-range id is a corrupt shard, which is a cache miss.  Serving it
    /// would hand the request path a URI belonging to a different file.
    SourceFileID file_id() {
        const auto id = u32();
        if (id != kInvalidSourceFileID && id >= file_table_size_) {
            failed_ = true;
            return kInvalidSourceFileID;
        }
        return id;
    }

    /// Size of the table `file_id()` validates against.  Set once, immediately
    /// after `source_files` is read and before any entry that references it.
    void set_file_table_size(size_t size) { file_table_size_ = size; }

    /// Read a count, then that many elements.  The count is checked against the
    /// bytes remaining before anything is reserved: a element is at least one
    /// byte, so a count larger than what is left cannot be honest.
    ///
    /// That bounds the count by the file, not the allocation: an element is many
    /// bytes wide, so a corrupt count can still ask for sizeof(T) times the
    /// shard up front -- 248x for a ValueEntry run.  Reserve in bounded steps
    /// instead.  A real shard reaches its size in a few growths, which is
    /// amortised and unmeasurable next to the parse it replaces, and a corrupt
    /// one fails on its first element either way.
    template <typename T, typename F> std::vector<T> seq(F&& read_one) {
        std::vector<T> items;
        const auto count = u32();
        if (failed_ || count > remaining())
            return (failed_ = true, items);
        items.reserve(std::min(count, kMaxPrereserve));
        for (uint32_t i = 0; i < count && !failed_; ++i)
            items.push_back(read_one());
        return items;
    }

    bool read_string_table() {
        const auto table_size = u64();
        if (failed_ || table_size > remaining())
            return false;
        const auto table = bytes_.substr(offset_, table_size);
        offset_ += table_size;

        Reader tr(table);
        const auto count = tr.u32();
        if (tr.failed_ || count > tr.remaining())
            return false;
        strings_.reserve(std::min(count, kMaxPrereserve));
        for (uint32_t i = 0; i < count; ++i) {
            const auto size = tr.u32();
            if (tr.failed_ || size > tr.remaining())
                return false;
            strings_.push_back(table.substr(tr.offset_, size));
            tr.offset_ += size;
        }
        return true;
    }

    bool failed() const { return failed_; }
    size_t remaining() const { return bytes_.size() - offset_; }

private:
    template <typename T> T read() {
        T v{};
        if (remaining() < sizeof(T)) {
            failed_ = true;
            return v;
        }
        std::memcpy(&v, bytes_.data() + offset_, sizeof(T));
        offset_ += sizeof(T);
        return v;
    }

    std::string_view bytes_;
    size_t offset_{0};
    std::vector<std::string_view> strings_;
    size_t file_table_size_{0};
    bool failed_{false};
};

// ─────────────────────────────────────────────────────────────────────────────
// Entry codecs

void write_port(Writer& w, const PortEntry& p) {
    w.str(p.name);
    w.u32(p.file_id);
    w.str(p.direction);
    w.str(p.type);
    w.str(p.decl_type);
    w.str(p.signal_decl_type);
    w.str(p.default_value);
    w.i32(p.line);
    w.i32(p.col);
}

PortEntry read_port(Reader& r) {
    PortEntry p;
    p.name = r.str();
    p.file_id = r.file_id();
    p.direction = r.str();
    p.type = r.str();
    p.decl_type = r.str();
    p.signal_decl_type = r.str();
    p.default_value = r.str();
    p.line = r.i32();
    p.col = r.i32();
    return p;
}

void write_modport(Writer& w, const ModportEntry& m) {
    w.str(m.name);
    w.u32(m.file_id);
    w.i32(m.line);
    w.i32(m.col);
}

ModportEntry read_modport(Reader& r) {
    ModportEntry m;
    m.name = r.str();
    m.file_id = r.file_id();
    m.line = r.i32();
    m.col = r.i32();
    return m;
}

void write_module(Writer& w, const ModuleEntry& m) {
    w.str(m.name);
    w.u32(m.file_id);
    w.i32(m.line);
    w.i32(m.col);
    w.i32(m.header_semi_line);
    w.i32(m.header_semi_col);
    w.boolean(m.has_port_list);
    w.boolean(m.ansi_port_list);
    w.boolean(m.port_list_has_ports);
    w.i32(m.port_list_close_line);
    w.i32(m.port_list_close_col);
    w.seq(m.ports, [&](const PortEntry& p) { write_port(w, p); });
    w.seq(m.modports, [&](const ModportEntry& mp) { write_modport(w, mp); });
    w.u8(static_cast<uint8_t>(m.port_order.status));
    w.seq(m.port_order.slots, [&](const PortSlot& slot) {
        w.str(slot.name);
        w.boolean(slot.has_default);
    });
    w.seq(m.facts.edges, [&](const PortEdge& edge) {
        w.str(edge.port);
        w.u8(edge.roles);
    });
    w.seq(m.facts.handed_over, [&](const PortHandOver& hand_over) {
        w.str(hand_over.port);
        w.str(hand_over.module);
        w.i32(hand_over.position);
    });
    w.u8(static_cast<uint8_t>(m.facts.pattern));
    w.str(m.facts.depth);
    w.str(m.facts.chain_in);
    w.str(m.facts.chain_out);
    w.str(m.facts.chain_clock);
    // port_by_name is rebuilt on load: it is a lookup over `ports`, so storing
    // it would let the file disagree with itself.
}

ModuleEntry read_module(Reader& r) {
    ModuleEntry m;
    m.name = r.str();
    m.file_id = r.file_id();
    m.line = r.i32();
    m.col = r.i32();
    m.header_semi_line = r.i32();
    m.header_semi_col = r.i32();
    m.has_port_list = r.boolean();
    m.ansi_port_list = r.boolean();
    m.port_list_has_ports = r.boolean();
    m.port_list_close_line = r.i32();
    m.port_list_close_col = r.i32();
    m.ports = r.seq<PortEntry>([&] { return read_port(r); });
    m.modports = r.seq<ModportEntry>([&] { return read_modport(r); });
    m.port_order.status = static_cast<PortOrderStatus>(r.u8());
    m.port_order.slots = r.seq<PortSlot>([&] {
        PortSlot slot;
        slot.name = r.str();
        slot.has_default = r.boolean();
        return slot;
    });
    m.facts.edges = r.seq<PortEdge>([&] {
        PortEdge edge;
        edge.port = r.str();
        edge.roles = r.u8();
        return edge;
    });
    m.facts.handed_over = r.seq<PortHandOver>([&] {
        PortHandOver hand_over;
        hand_over.port = r.str();
        hand_over.module = r.str();
        hand_over.position = r.i32();
        return hand_over;
    });
    m.facts.pattern = static_cast<ModulePattern>(r.u8());
    m.facts.depth = r.str();
    m.facts.chain_in = r.str();
    m.facts.chain_out = r.str();
    m.facts.chain_clock = r.str();
    for (size_t i = 0; i < m.ports.size(); ++i)
        m.port_by_name.try_emplace(m.ports[i].name, i);
    return m;
}

void write_connection(Writer& w, const NamedPortConn& c) {
    w.str(c.port_name);
    w.str(c.signal_name);
    w.u32(c.file_id);
    w.i32(c.line);
    w.i32(c.col);
    w.i32(c.hint_col);
}

NamedPortConn read_connection(Reader& r) {
    NamedPortConn c;
    c.port_name = r.str();
    c.signal_name = r.str();
    c.file_id = r.file_id();
    c.line = r.i32();
    c.col = r.i32();
    c.hint_col = r.i32();
    return c;
}

void write_instance(Writer& w, const InstanceEntry& i) {
    w.str(i.module_name);
    w.str(i.instance_name);
    w.str(i.parent_module);
    w.u32(i.file_id);
    w.i32(i.line);
    w.i32(i.start_line);
    w.i32(i.end_line);
    w.seq(i.connections, [&](const NamedPortConn& c) { write_connection(w, c); });
}

InstanceEntry read_instance(Reader& r) {
    InstanceEntry i;
    i.module_name = r.str();
    i.instance_name = r.str();
    i.parent_module = r.str();
    i.file_id = r.file_id();
    i.line = r.i32();
    i.start_line = r.i32();
    i.end_line = r.i32();
    i.connections = r.seq<NamedPortConn>([&] { return read_connection(r); });
    return i;
}

void write_field(Writer& w, const FieldEntry& f) {
    w.str(f.name);
    w.str(f.type);
    w.u32(f.file_id);
    w.i32(f.line);
    w.i32(f.col);
}

FieldEntry read_field(Reader& r) {
    FieldEntry f;
    f.name = r.str();
    f.type = r.str();
    f.file_id = r.file_id();
    f.line = r.i32();
    f.col = r.i32();
    return f;
}

void write_method(Writer& w, const MethodEntry& m) {
    w.str(m.name);
    w.str(m.return_type);
    w.str(m.params);
    w.boolean(m.is_task);
    w.u32(m.file_id);
    w.i32(m.line);
    w.i32(m.col);
}

MethodEntry read_method(Reader& r) {
    MethodEntry m;
    m.name = r.str();
    m.return_type = r.str();
    m.params = r.str();
    m.is_task = r.boolean();
    m.file_id = r.file_id();
    m.line = r.i32();
    m.col = r.i32();
    return m;
}

void write_class(Writer& w, const ClassEntry& c) {
    w.str(c.name);
    w.u32(c.file_id);
    w.str(c.base_class);
    w.str(c.parent_scope);
    w.seq(c.fields, [&](const FieldEntry& f) { write_field(w, f); });
    w.seq(c.methods, [&](const MethodEntry& m) { write_method(w, m); });
    w.i32(c.line);
    w.i32(c.col);
    const auto write_param = [&](const ClassParamEntry& p) {
        w.str(p.name);
        w.str(p.value);
    };
    w.seq(c.params, write_param);
    w.seq(c.base_args, write_param);
}

ClassEntry read_class(Reader& r) {
    ClassEntry c;
    c.name = r.str();
    c.file_id = r.file_id();
    c.base_class = r.str();
    c.parent_scope = r.str();
    c.fields = r.seq<FieldEntry>([&] { return read_field(r); });
    c.methods = r.seq<MethodEntry>([&] { return read_method(r); });
    c.line = r.i32();
    c.col = r.i32();
    const auto read_param = [&] {
        ClassParamEntry p;
        p.name = r.str();
        p.value = r.str();
        return p;
    };
    c.params = r.seq<ClassParamEntry>(read_param);
    c.base_args = r.seq<ClassParamEntry>(read_param);
    return c;
}

void write_enum_member(Writer& w, const EnumMemberEntry& e) {
    w.str(e.name);
    w.u32(e.file_id);
    w.i32(e.line);
    w.i32(e.col);
}

EnumMemberEntry read_enum_member(Reader& r) {
    EnumMemberEntry e;
    e.name = r.str();
    e.file_id = r.file_id();
    e.line = r.i32();
    e.col = r.i32();
    return e;
}

void write_typedef(Writer& w, const TypedefEntry& t) {
    w.str(t.name);
    w.str(t.resolved);
    w.str(t.parent_scope);
    w.u32(t.file_id);
    w.boolean(t.is_enum);
    w.boolean(t.is_struct);
    w.seq(t.enum_members, [&](const EnumMemberEntry& e) { write_enum_member(w, e); });
    w.seq(t.fields, [&](const FieldEntry& f) { write_field(w, f); });
    w.i32(t.line);
    w.i32(t.col);
}

TypedefEntry read_typedef(Reader& r) {
    TypedefEntry t;
    t.name = r.str();
    t.resolved = r.str();
    t.parent_scope = r.str();
    t.file_id = r.file_id();
    t.is_enum = r.boolean();
    t.is_struct = r.boolean();
    t.enum_members = r.seq<EnumMemberEntry>([&] { return read_enum_member(r); });
    t.fields = r.seq<FieldEntry>([&] { return read_field(r); });
    t.line = r.i32();
    t.col = r.i32();
    return t;
}

void write_macro(Writer& w, const MacroEntry& m) {
    w.str(m.name);
    w.u32(m.file_id);
    w.boolean(m.is_function_like);
    w.seq(m.params, [&](const std::string& p) { w.str(p); });
    w.i32(m.line);
    w.i32(m.col);
    w.str(m.body);
}

MacroEntry read_macro(Reader& r) {
    MacroEntry m;
    m.name = r.str();
    m.file_id = r.file_id();
    m.is_function_like = r.boolean();
    m.params = r.seq<std::string>([&] { return std::string(r.str()); });
    m.line = r.i32();
    m.col = r.i32();
    m.body = r.str();
    return m;
}

void write_value(Writer& w, const ValueEntry& v) {
    w.str(v.name);
    w.str(v.type);
    w.str(v.kind);
    w.str(v.parent_scope);
    w.str(v.generate_label);
    w.str(v.default_value);
    w.u32(v.file_id);
    w.i32(v.scope_start_line);
    w.i32(v.scope_end_line);
    w.i32(v.line);
    w.i32(v.col);
    w.str(v.signature);
}

ValueEntry read_value(Reader& r) {
    ValueEntry v;
    v.name = r.str();
    v.type = r.str();
    v.kind = r.str();
    v.parent_scope = r.str();
    v.generate_label = r.str();
    v.default_value = r.str();
    v.file_id = r.file_id();
    v.scope_start_line = r.i32();
    v.scope_end_line = r.i32();
    v.line = r.i32();
    v.col = r.i32();
    v.signature = r.str();
    return v;
}

void write_import(Writer& w, const ImportEntry& i) {
    w.str(i.package_name);
    w.str(i.symbol_name);
    w.boolean(i.wildcard);
    w.str(i.parent_scope);
    w.u32(i.file_id);
    w.i32(i.start_line);
    w.i32(i.end_line);
    w.i32(i.start_col);
    w.i32(i.end_col);
}

ImportEntry read_import(Reader& r) {
    ImportEntry i;
    i.package_name = r.str();
    i.symbol_name = r.str();
    i.wildcard = r.boolean();
    i.parent_scope = r.str();
    i.file_id = r.file_id();
    i.start_line = r.i32();
    i.end_line = r.i32();
    i.start_col = r.i32();
    i.end_col = r.i32();
    return i;
}

void write_macro_reference(Writer& w, const MacroReference& e) {
    w.str(e.name);
    w.u32(e.file_id);
    w.i32(e.line);
    w.i32(e.col);
    w.i32(e.end_col);
    w.boolean(e.defines);
}

MacroReference read_macro_reference(Reader& r) {
    MacroReference e;
    e.name = r.str();
    e.file_id = r.file_id();
    e.line = r.i32();
    e.col = r.i32();
    e.end_col = r.i32();
    e.defines = r.boolean();
    return e;
}

void write_scoped_map(Writer& w, const std::unordered_map<std::string, size_t>& map) {
    w.u32(static_cast<uint32_t>(map.size()));
    for (const auto& [key, index] : map) {
        w.str(key);
        w.u32(static_cast<uint32_t>(index));
    }
}

/// Read a scoped-name map, dropping any entry whose index does not address
/// @p bound.  These map into `classes` / `typedefs` / `values`, and an entry
/// pointing past the end of its table would be read as a symbol on the request
/// path.  A shard that disagrees with itself this way is rejected outright by
/// the caller; the bound check here is what makes that detectable.
bool read_scoped_map(Reader& r, size_t bound, std::unordered_map<std::string, size_t>& out) {
    const auto count = r.u32();
    if (r.failed() || count > r.remaining())
        return false;
    out.reserve(std::min(count, kMaxPrereserve));
    for (uint32_t i = 0; i < count; ++i) {
        const auto key = r.str();
        const auto index = r.u32();
        if (r.failed() || index >= bound)
            return false;
        out.try_emplace(std::string(key), index);
    }
    return true;
}

// A field added to any of these without a matching codec update would be
// silently dropped from every cached shard, which surfaces as a symbol that
// resolves before a restart and not after.  Freeze the sizes: a change here is
// a compile error that points at this file, and the fix is to serialize the new
// field and bump kFormatVersion.
//
// The numbers are libstdc++ on a 64-bit target, and only that.  std::string,
// std::vector and std::unordered_map are all laid out differently by libc++ and
// by MSVC's STL -- ImportEntry is 96 bytes under libc++ against 120 here, and
// SyntaxIndex 640 against 800 -- so a single number cannot hold everywhere this
// ships.  Asserting one unconditionally did not catch a dropped field on macOS
// or Windows; it stopped those builds from compiling at all, from the commit
// that introduced the cache onwards.
//
// Restricting the guard costs nothing it was doing.  Its job is to make adding
// a field to an indexed entry a compile error until someone has decided whether
// it is serialized, and whoever adds one builds on a target that checks it --
// as does CI, on four of its seven jobs.
#if defined(__GLIBCXX__) && !defined(_WIN32)
static_assert(sizeof(void*) == 8, "the entry sizes below are 64-bit libstdc++");

static_assert(sizeof(PortEntry) == 208, "PortEntry changed: update codec + kFormatVersion");
static_assert(sizeof(ModportEntry) == 48, "ModportEntry changed: update codec + kFormatVersion");
static_assert(sizeof(PortSlot) == 40, "PortSlot changed: update codec + kFormatVersion");
static_assert(sizeof(PortEdge) == 40, "PortEdge changed: update codec + kFormatVersion");
static_assert(sizeof(PortHandOver) == 72, "PortHandOver changed: update codec + kFormatVersion");
static_assert(sizeof(ModuleFacts) == 184, "ModuleFacts changed: update codec + kFormatVersion");
static_assert(sizeof(ModuleEntry) == 384, "ModuleEntry changed: update codec + kFormatVersion");
static_assert(sizeof(SkippedModuleEntry) == 40, "SkippedModuleEntry changed: update codec + kFormatVersion");
static_assert(sizeof(NamedPortConn) == 80, "NamedPortConn changed: update codec + kFormatVersion");
static_assert(sizeof(InstanceEntry) == 136, "InstanceEntry changed: update codec + kFormatVersion");
static_assert(sizeof(FieldEntry) == 80, "FieldEntry changed: update codec + kFormatVersion");
static_assert(sizeof(MethodEntry) == 112, "MethodEntry changed: update codec + kFormatVersion");
static_assert(sizeof(ClassParamEntry) == 64, "ClassParamEntry changed: update codec + kFormatVersion");
static_assert(sizeof(ClassEntry) == 208, "ClassEntry changed: update codec + kFormatVersion");
static_assert(sizeof(EnumMemberEntry) == 48, "EnumMemberEntry changed: update codec + kFormatVersion");
static_assert(sizeof(TypedefEntry) == 160, "TypedefEntry changed: update codec + kFormatVersion");
static_assert(sizeof(MacroEntry) == 104, "MacroEntry changed: update codec + kFormatVersion");
static_assert(sizeof(ValueEntry) == 248, "ValueEntry changed: update codec + kFormatVersion");
static_assert(sizeof(ImportEntry) == 128, "ImportEntry changed: update codec + kFormatVersion");
// A field added into existing padding leaves sizeof() unchanged: the asserts
// catch a layout change, not every field change.
static_assert(sizeof(MacroReference) == 56, "MacroReference changed: update codec + kFormatVersion");
static_assert(sizeof(names::Expr) == 16, "names::Expr changed: update codec + kFormatVersion");
static_assert(sizeof(names::Scope) == 24, "names::Scope changed: update codec + kFormatVersion");
static_assert(sizeof(names::Decl) == 56, "names::Decl changed: update codec + kFormatVersion");
static_assert(uint8_t(names::Role::Unhandled) < 32, "names::Role no longer fits its bits");
static_assert(sizeof(names::Use) == 28, "names::Use changed: update codec + kFormatVersion");
static_assert(sizeof(names::Import) == 24, "names::Import changed: update codec + kFormatVersion");
static_assert(sizeof(names::Pasted) == 24, "names::Pasted changed: update codec + kFormatVersion");
static_assert(sizeof(names::Graph) == 296, "names::Graph changed: update codec + kFormatVersion");
static_assert(sizeof(SyntaxIndex) == 936, "SyntaxIndex changed: update codec + kFormatVersion");
#endif

/// @p path in a spelling the OS will open even when it is long.
///
/// Windows refuses a path of MAX_PATH (260) characters or more unless it
/// carries the `\\?\` prefix, and an RTL tree a few vendor directories deep
/// gets there: the shard name alone is the basename plus 37 characters, and a
/// write goes through a temporary 37 characters longer still.  @p reserve is
/// what the caller will append.  Elsewhere the path is returned unchanged.
fs::path openable_path(const fs::path& path, size_t reserve = 0) {
#ifdef _WIN32
    constexpr size_t kMaxPath = 260;
    const auto& native = path.native();
    if (native.size() + reserve < kMaxPath || native.starts_with(L"\\\\"))
        return path; // shortcut: UNC paths keep the limit, upgrade if a user hits it
    std::error_code ec;
    auto absolute = fs::absolute(path, ec);
    if (ec)
        return path;
    return fs::path(L"\\\\?\\" + absolute.lexically_normal().make_preferred().native());
#else
    (void)reserve;
    return path;
#endif
}

/// Said once per process: a cache that cannot write is not an error worth a
/// line per file, but saying nothing left a project that reparsed itself on
/// every launch with no hint why.
void report_unwritable(std::string_view what, const fs::path& path) {
    static std::atomic<bool> reported{false};
    if (reported.exchange(true, std::memory_order_relaxed))
        return;
    std::cerr << "[lazyverilog] index cache: cannot " << what << ' ' << path.string()
              << "; continuing without cached shards\n";
}

/// What a shard's temporary adds to its final path: '.', 32 hex digits, ".tmp".
constexpr size_t kTempSuffixLength = 37;
/// The longest name created inside a cache directory before the shard itself:
/// ".gitignore".  Directory creation has its own, lower limit (248).
constexpr size_t kDirectoryReserve = 12;

/// fs::create_directories() for a directory that may be long.  libstdc++'s
/// version stats every ancestor of a `\\?\` path, `\\?\C:` included, and that
/// one fails, so on Windows each component is created on its own -- in a
/// spelling openable_path() chose for that component's length.
bool create_cache_directories(const fs::path& directory) {
    std::error_code ec;
#ifdef _WIN32
    const auto absolute = fs::absolute(directory, ec);
    if (ec)
        return false;
    fs::path built;
    for (const auto& part : absolute) {
        built /= part;
        if (built == absolute.root_path() || built == absolute.root_name())
            continue;
        fs::create_directory(openable_path(built, kDirectoryReserve), ec);
    }
#else
    fs::create_directories(directory, ec);
#endif
    return fs::is_directory(openable_path(directory, kDirectoryReserve), ec);
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────

IndexCache::Digest IndexCache::digest_bytes(std::string_view bytes) {
    // Two seeds rather than one hash of two halves: an input that collides
    // under one seed has no reason to collide under the other.
    return Digest{xxhash64(bytes, 0), xxhash64(bytes, 0x9e3779b97f4a7c15ULL)};
}

IndexCache::Digest IndexCache::digest_source_buffer(std::string_view buffer) {
    if (!buffer.empty() && buffer.back() == '\0')
        buffer.remove_suffix(1);
    return digest_bytes(buffer);
}

std::optional<IndexCache::Digest> IndexCache::digest_file(const fs::path& path) {
    // A path that is not an ordinary file has no digest, and saying so is the
    // whole answer: the caller treats nullopt as "cannot key a shard on this",
    // which is the correct outcome for a directory or a FIFO standing where a
    // source file used to be.  See read_file_text_optional() for why this
    // cannot be a plain ifstream, and for why it costs one path lookup rather
    // than a stat and an open.
    const auto bytes = read_file_text_optional(path);
    if (!bytes)
        return std::nullopt;
    return digest_bytes(*bytes);
}

IndexCache::Digest IndexCache::config_digest(const std::vector<std::string>& defines,
                                             const std::vector<fs::path>& include_dirs) {
    // Order matters to the preprocessor -- a later `define wins, and include
    // directories are searched in order -- so the digest is over the sequence
    // as given, not over a sorted or de-duplicated view of it.  The separator
    // keeps ["AB", "C"] from hashing the same as ["A", "BC"].
    std::string joined;
    for (const auto& define : defines) {
        joined += define;
        joined += '\n';
    }
    joined += "\x1e";
    for (const auto& dir : include_dirs) {
        joined += dir.string();
        joined += '\n';
    }
    // The negotiated position encoding, because a shard stores columns in it.
    //
    // This is not a parse input like the two above -- the same bytes parse to
    // the same declarations either way -- but it decides what a stored column
    // *means*, and a shard cannot be converted after the fact: it keeps no
    // source text, which is the reason positions are converted at index time in
    // the first place (see lsp_position.hpp).  So a cache written for a UTF-16
    // session must not be served to a UTF-8 one, and keying it here is what
    // makes the switch a miss rather than an off-by-a-few-columns answer that
    // only shows up on lines with non-ASCII text.
    joined += "\x1e";
    joined += position_encoding_name(negotiated_position_encoding());
    return digest_bytes(joined);
}

std::string IndexCache::Digest::hex() const {
    std::array<char, 33> text{};
    std::snprintf(text.data(), text.size(), "%016llx%016llx",
                  static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi));
    return std::string(text.data());
}

fs::path IndexCache::directory_for(const fs::path& project_root) {
    return project_root / ".cache" / "lazyverilog" / "index";
}

std::optional<IndexCache> IndexCache::open(const fs::path& project_root) {
    if (project_root.empty())
        return std::nullopt;

    auto directory = directory_for(project_root);
    if (!create_cache_directories(directory)) {
        report_unwritable("create", directory);
        return std::nullopt;
    }

    // Same courtesy clangd extends: the cache lives inside the project, so it
    // would otherwise show up in `git status` for everyone who runs the server.
    const auto ignore = openable_path(directory, kDirectoryReserve) / ".gitignore";
    std::error_code ec;
    if (!fs::exists(ignore, ec)) {
        std::ofstream out(ignore, std::ios::binary);
        if (out)
            out << "# Generated by lazyverilog.\n*\n";
    }
    return IndexCache(std::move(directory));
}

std::optional<IndexCache> IndexCache::open_fallback() {
    auto base = user_cache_directory();
    if (!base)
        return std::nullopt;

    auto directory = *base / "lazyverilog" / "index";
    if (!create_cache_directories(directory)) {
        report_unwritable("create", directory);
        return std::nullopt;
    }

    // No .gitignore here, unlike open(): this directory is the user's own cache
    // and is not inside anyone's repository.  Writing one would be litter in a
    // place that exists precisely so we do not litter.
    return IndexCache(std::move(directory));
}

std::optional<fs::path> IndexCache::implicit_directory_for(const fs::path& root) {
    auto base = user_cache_directory();
    if (!base)
        return std::nullopt;
    std::array<char, 17> hex{};
    std::snprintf(hex.data(), hex.size(), "%016llx",
                  static_cast<unsigned long long>(digest_bytes(root.string()).lo));
    return *base / "lazyverilog" / "i" / hex.data();
}

std::optional<IndexCache> IndexCache::open_implicit(const fs::path& root) {
    auto directory = implicit_directory_for(root);
    if (!directory)
        return std::nullopt;
    if (!create_cache_directories(*directory)) {
        report_unwritable("create", *directory);
        return std::nullopt;
    }
    const auto label = *directory / "root.txt";
    std::error_code ec;
    if (!fs::exists(label, ec)) {
        std::ofstream out(label, std::ios::binary);
        if (out)
            out << root.string() << "\n";
    }
    return IndexCache(std::move(*directory));
}

IndexCacheStorage::IndexCacheStorage(std::shared_ptr<const ProjectRootResolver> resolver)
    : resolver_(std::move(resolver)) {}

std::shared_ptr<IndexCacheStorage> IndexCacheStorage::for_root(fs::path project_root) {
    auto storage = std::make_shared<IndexCacheStorage>(nullptr);
    storage->fixed_root_ = std::move(project_root);
    return storage;
}

const IndexCache* IndexCacheStorage::for_uri(std::string_view uri) const {
    // Resolved outside the lock.  The walk stats directories, which on a shared
    // filesystem is a round trip, and every worker indexing a file in the same
    // tree would otherwise queue behind whichever one is waiting.  The resolver
    // has its own cache and its own lock.
    std::string key = kFallbackKey;
    std::optional<ProjectInfo> info;
    if (fixed_root_) {
        info = ProjectInfo{*fixed_root_};
        key = fixed_root_->string();
    } else if (resolver_) {
        info = resolver_->project_info(path_from_file_uri(std::string(uri)),
                                      ProjectRootResolver::PathKind::File);
        // Implicit keyed apart: a toml written at an implicit root later makes
        // the same directory an explicit project with its shards in the tree.
        if (info)
            key = (info->implicit ? "implicit:" : "") + info->source_root.string();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = caches_.find(key);
    if (it == caches_.end()) {
        // Opening creates a directory and may write a .gitignore, which is
        // filesystem work done under the lock.  It happens once per project,
        // not once per file, and the alternative -- opening outside the lock --
        // has two workers create the same directory and one of them discard a
        // cache the other is already handing out.
        auto opened = std::make_unique<std::optional<IndexCache>>(
            !info            ? IndexCache::open_fallback()
            : info->implicit ? IndexCache::open_implicit(info->source_root)
                             : IndexCache::open(info->source_root));
        it = caches_.emplace(std::move(key), std::move(opened)).first;
    }
    return it->second->has_value() ? &it->second->value() : nullptr;
}

std::vector<const IndexCache*> IndexCacheStorage::opened() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<const IndexCache*> result;
    result.reserve(caches_.size());
    for (const auto& [key, cache] : caches_) {
        if (cache->has_value())
            result.push_back(&cache->value());
    }
    return result;
}

/// How many configs' Header shards of one live file a sweep keeps.  A header
/// is read with one config per project that includes it; more than this is a
/// define being changed back and forth, whose old shards are worth one parse.
constexpr size_t kHeaderConfigsKept = 8;

/// @p uri's basename and a hash of @p hashed, joined by @p separator: the part
/// of a shard's name both roles share the shape of.
static std::string shard_stem(std::string_view uri, std::string_view hashed,
                              std::string_view separator) {
    // Basename for a human reading the directory, path hash for uniqueness:
    // two files with the same name in different directories are the normal
    // case in an RTL tree, not an edge case.
    const auto path = path_from_file_uri(std::string(uri));
    auto name = fs::path(path).filename().string();
    if (name.empty())
        name = "shard";

    // Both halves of the digest.  With only the low 64 bits, two files sharing
    // a basename and a truncated hash map to one shard: each launch overwrites
    // the other's, so both miss forever, and nothing anywhere says why.  The
    // extra 16 characters of filename buy that away.
    const auto hash = IndexCache::digest_bytes(hashed);
    std::array<char, 33> hex{};
    std::snprintf(hex.data(), hex.size(), "%016llx%016llx",
                  static_cast<unsigned long long>(hash.lo),
                  static_cast<unsigned long long>(hash.hi));
    return name + std::string(separator) + std::string(hex.data());
}

std::string IndexCache::header_shard_prefix(std::string_view uri) const {
    // A header shard hashes the URI with a role suffix no URI contains, and
    // its name says `.h` for the reader: the two roles of one file are two
    // shards, see ShardRole.  The config follows, so each includer config has
    // a file of its own.
    return shard_stem(uri, std::string(uri) + "\n#header", ".h.") + ".";
}

fs::path IndexCache::shard_path(std::string_view uri, ShardRole role, const Digest& config) const {
    const auto name = role == ShardRole::Own ? shard_stem(uri, uri, ".")
                                             : header_shard_prefix(uri) + config.hex();
    return openable_path(directory_ / (name + ".idx"), kTempSuffixLength);
}

std::optional<IndexCache::Loaded> IndexCache::load(std::string_view uri, ShardRole role,
                                                   const Digest& config) const {
    const auto bytes = read_file_text_or_empty(shard_path(uri, role, config));
    if (bytes.empty())
        return std::nullopt;
    return deserialize_index_shard(bytes);
}

size_t IndexCache::prune_missing_sources(const std::unordered_set<std::string>& live_uris) const {
    // By shard name, so the check below is a lookup rather than a read.
    std::unordered_set<std::string> live_names;
    std::unordered_set<std::string> live_header_prefixes;
    live_names.reserve(live_uris.size());
    live_header_prefixes.reserve(live_uris.size());
    for (const auto& uri : live_uris) {
        live_names.insert(shard_path(uri, ShardRole::Own, Digest{}).filename().string());
        live_header_prefixes.insert(header_shard_prefix(uri));
    }
    // A live file's Header shards, one per config, newest first after the
    // sweep: all but the newest kHeaderConfigsKept go.
    std::unordered_map<std::string, std::vector<std::pair<fs::file_time_type, fs::path>>>
        live_headers;
    // The prefix a Header shard's name has, if it is one: everything up to the
    // config's 32 hex digits and ".idx".
    const auto live_header_prefix = [&](const std::string& name) -> const std::string* {
        constexpr size_t kConfigAndExtension = 32 + 4;
        if (name.size() <= kConfigAndExtension)
            return nullptr;
        const auto it = live_header_prefixes.find(name.substr(0, name.size() - kConfigAndExtension));
        return it == live_header_prefixes.end() ? nullptr : &*it;
    };

    // Header only: magic, version, byte order, then the length-prefixed URI.
    // Enough for any path a filesystem will hand back, and a short read simply
    // leaves the shard alone.
    constexpr size_t kHeaderBytes = 3 * sizeof(uint32_t) + sizeof(uint32_t) + 4096;

    // The error_code overloads throughout, including the increment.  A
    // range-for over a directory_iterator uses the *throwing* `operator++`
    // whatever the constructor was given, so a directory that becomes
    // unreadable part way through -- a shared filesystem blinking, a checkout
    // removing the tree underneath -- threw std::filesystem_error out of a
    // thread function.  Advancing by hand keeps the whole sweep on the
    // "report, do not throw" side its every other step is already on.
#ifdef _WIN32
    // MinGW's directory iterator resolves its path into a MAX_PATH buffer and,
    // past it, quietly lists the *current* directory instead -- `\\?\` or not.
    // Sweeping that would be reading, and possibly deleting, the wrong files.
    // shortcut: a cache this deep is never swept, upgrade to FindFirstFileW if
    // stale shards there become a complaint.
    if (openable_path(directory_, kDirectoryReserve) != directory_)
        return 0;
#endif
    std::error_code ec;
    size_t removed = 0;
    fs::directory_iterator it(directory_, ec);
    const fs::directory_iterator done;
    for (; !ec && it != done; it.increment(ec)) {
        const auto& entry = *it;
        if (entry.path().extension() != ".idx")
            continue;
        const auto filename = entry.path().filename().string();
        if (live_names.contains(filename))
            continue;
        if (const auto* prefix = live_header_prefix(filename)) {
            std::error_code time_ec;
            const auto written = fs::last_write_time(entry.path(), time_ec);
            if (!time_ec)
                live_headers[*prefix].emplace_back(written, entry.path());
            continue;
        }
        // Anything but an ordinary file is not a shard, and reading one would
        // throw out of basic_filebuf rather than fail the stream -- the same
        // trap read_file_text_optional() exists for.
        std::error_code kind_ec;
        if (!entry.is_regular_file(kind_ec) || kind_ec)
            continue;

        std::string head(kHeaderBytes, '\0');
        try {
            std::ifstream in(entry.path(), std::ios::binary);
            if (!in)
                continue;
            in.read(head.data(), static_cast<std::streamsize>(head.size()));
            head.resize(static_cast<size_t>(in.gcount()));
        } catch (const std::exception&) {
            continue;
        }

        Reader r(head);
        if (r.u32() != kMagic) {
            // Not ours.  Something else's file in our directory is not ours to
            // delete either.
            continue;
        }
        if (r.u32() != kFormatVersion) {
            // Ours, and dead: a shard of another version can never be a hit, so
            // nothing will ever rewrite or read it.  Without this, every format
            // bump strands the whole previous cache in the user's checkout --
            // and a change to how shards are *named*, like widening the hash
            // above, strands it under the current version too.
            std::error_code stale_ec;
            if (fs::remove(entry.path(), stale_ec))
                ++removed;
            continue;
        }
        if (r.u32() != kByteOrderMark)
            continue;
        const auto uri = r.raw_str();
        if (r.failed() || uri.empty())
            continue;

        // Only a file that is definitely gone.  An unreadable directory, a
        // permission error, a filesystem that is briefly unavailable -- all of
        // those report an error rather than absence, and none of them is a
        // reason to throw away work.
        const auto path = path_from_file_uri(std::string(uri));
        std::error_code exists_ec;
        if (fs::exists(path, exists_ec) || exists_ec)
            continue;

        std::error_code remove_ec;
        if (fs::remove(entry.path(), remove_ec))
            ++removed;
    }
    for (auto& [prefix, shards] : live_headers) {
        if (shards.size() <= kHeaderConfigsKept)
            continue;
        std::ranges::sort(shards, [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = kHeaderConfigsKept; i < shards.size(); ++i) {
            std::error_code remove_ec;
            if (fs::remove(shards[i].second, remove_ec))
                ++removed;
        }
    }
    return removed;
}

void IndexCache::store(std::string_view uri, const Key& key, const SyntaxIndex& index,
                       bool stands_alone, ShardRole role) const {
    const auto final_path = shard_path(uri, role, key.config);

    // Recorded from the argument rather than trusted from the caller's key:
    // the shard's name is derived from this same string, so the two cannot
    // disagree about which file the shard is for.
    auto stored_key = key;
    stored_key.uri = std::string(uri);

    // Unique temporary name, then rename.  Workers write shards concurrently
    // and a reader may be another process entirely; rename is what makes a
    // shard appear whole or not at all.
    //
    // The name has to be unique across *processes*, not just across this
    // process's workers: two servers on one project (two editors, or an editor
    // and a second window) index it at the same time, and a counter that starts
    // at zero in every process gives them both the same temporary.  Both then
    // open it with trunc and write into one inode, and whichever renames first
    // publishes the interleaving.  A torn shard that still parses is the worst
    // outcome this cache has -- it passes the magic, the version, the string
    // table and every bounds check, and is served as a real index -- so the
    // salt is drawn once per process and mixed into every name.
    static const uint64_t process_salt = [] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }();
    static std::atomic<uint64_t> counter{0};
    std::array<char, 33> suffix{};
    std::snprintf(suffix.data(), suffix.size(), "%016llx%016llx",
                  static_cast<unsigned long long>(process_salt),
                  static_cast<unsigned long long>(counter.fetch_add(1, std::memory_order_relaxed)));
    auto temp_path = final_path;
    temp_path += "." + std::string(suffix.data()) + ".tmp";

    {
        std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            report_unwritable("write", temp_path);
            return;
        }
        const auto bytes = serialize_index_shard(stored_key, index, stands_alone);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            out.close();
            std::error_code ec;
            fs::remove(temp_path, ec);
            report_unwritable("write", temp_path);
            return;
        }
    }

    std::error_code ec;
    fs::rename(temp_path, final_path, ec);
    if (ec) {
        fs::remove(temp_path, ec);
        report_unwritable("publish", final_path);
    }
}

// ─────────────────────────────────────────────────────────────────────────────

/// The name graph.  Its tables refer to each other and to its strings by index;
/// read_names() lets through no index that is out of range.
static void write_names(Writer& w, const names::Graph& g) {
    w.seq(g.strings, [&](const std::string& s) { w.str(s); });
    w.seq(g.files, [&](const std::string& s) { w.str(s); });
    w.seq(g.exprs, [&](const names::Expr& e) {
        w.u8(uint8_t(e.kind));
        w.small(e.name);
        w.small(e.base);
        w.small(e.args);
    });
    w.seq(g.scopes, [&](const names::Scope& s) {
        w.u8(uint8_t(s.kind));
        w.small(s.name);
        w.small(s.parent);
        w.small(s.base);
        w.small(s.implements);
        w.boolean(s.is_interface);
    });
    w.seq(g.decls, [&](const names::Decl& d) {
        w.u8(uint8_t(d.kind));
        w.small(d.name);
        w.small(d.scope);
        w.small(d.type);
        w.small(d.inner);
        w.u8(d.dims);
        w.small(d.keys);
        w.u8(uint8_t((d.is_virtual ? 1 : 0) | (d.is_static ? 2 : 0) |
                     (d.is_extern ? 4 : 0) | (d.has_default ? 8 : 0) | (d.made ? 16 : 0)));
        w.u8(d.place);
        w.small(d.macro);
        w.small(d.file);
        w.small(uint32_t(d.line));
        w.small(uint32_t(d.col));
        w.small(uint32_t(d.call_line));
        w.small(uint32_t(d.call_col));
    });
    w.seq(g.uses, [&](const names::Use& u) {
        w.u8(uint8_t((u.made ? 128 : 0) | uint8_t(u.role) << 2 | uint8_t(u.form)));
        w.small(u.name);
        w.small(u.scope);
        w.small(u.qualifier);
        w.small(u.macro);
        w.small(uint32_t(u.line));
        w.small(uint32_t(u.col));
    });
    w.seq(g.imports, [&](const names::Import& i) {
        w.small(i.scope);
        w.small(i.package);
        w.small(i.item);
        w.boolean(i.exported);
        w.small(uint32_t(i.line));
        w.small(uint32_t(i.col));
    });
    w.seq(g.specialized, [&](const names::Specialized& s) {
        w.small(s.expr);
        w.small(s.scope);
    });
    w.seq(g.includes, [&](const names::Included& i) {
        w.small(i.file);
        w.small(i.scope);
        w.small(i.leaves);
    });
    w.seq(g.goes_on, [&](const names::Opened& o) {
        w.small(o.file);
        w.small(o.scope);
        w.boolean(o.in_branch);
    });
    w.small(g.leaves);
    w.seq(g.unexpanded, [&](const std::string& s) { w.str(s); });
    w.seq(g.pasted, [&](const names::Pasted& p) {
        w.small(uint32_t(p.line));
        w.small(uint32_t(p.col));
        w.small(p.name);
        w.small(uint32_t(p.call_line));
        w.small(uint32_t(p.call_col));
        w.small(p.offset);
    });
}

static std::shared_ptr<const names::Graph> read_names(Reader& r) {
    auto graph = std::make_shared<names::Graph>();
    auto& g = *graph;
    const auto below = [&](size_t size, bool optional) {
        const auto id = r.small();
        if (id >= size && !(optional && id == names::kNone))
            r.fail();
        return id;
    };
    const auto kind = [&](auto last) {
        const auto value = r.u8();
        if (value > uint8_t(last))
            r.fail();
        return static_cast<decltype(last)>(value);
    };
    g.strings = r.seq<std::string>([&] { return std::string(r.str()); });
    g.files = r.seq<std::string>([&] { return std::string(r.str()); });
    const auto file = [&] { return below(g.files.size(), false); };
    const auto text = [&](bool optional) { return below(g.strings.size(), optional); };
    const auto count = [&](size_t& size) { // of the table that is read next
        size = r.peek_u32();
    };
    size_t exprs = 0, scopes = 0;
    count(exprs);
    // What an entry refers to in its own table stands before it: no cycle.
    size_t at = 0;
    g.exprs = r.seq<names::Expr>([&] {
        names::Expr e;
        e.kind = kind(names::ExprKind::Other);
        e.name = text(true);
        // Of a Scope expression a scope, whose table is not read yet.
        e.base = e.kind == names::ExprKind::Scope ? r.small() : below(at, true);
        e.args = below(at, true);
        ++at;
        return e;
    });
    count(scopes);
    if (scopes == 0)
        r.fail();
    at = 0;
    g.scopes = r.seq<names::Scope>([&] {
        names::Scope s;
        s.kind = kind(names::ScopeKind::Elsewhere);
        s.name = text(true);
        s.parent = below(at++, true);
        s.base = below(exprs, true);
        s.implements = below(exprs, true);
        s.is_interface = r.boolean();
        return s;
    });
    for (const auto& e : g.exprs)
        if (e.kind == names::ExprKind::Scope && e.base >= scopes)
            r.fail();
    g.decls = r.seq<names::Decl>([&] {
        names::Decl d;
        d.kind = kind(names::DeclKind::Iterator);
        d.name = text(false);
        d.scope = below(scopes, false);
        d.type = below(exprs, true);
        d.inner = below(scopes, true);
        d.dims = r.u8();
        d.keys = below(exprs, true);
        const auto flags = r.u8();
        d.is_virtual = flags & 1;
        d.is_static = flags & 2;
        d.is_extern = flags & 4;
        d.has_default = flags & 8;
        d.made = flags & 16;
        d.place = r.u8();
        d.macro = text(true);
        d.file = file();
        d.line = int(r.small());
        d.col = int(r.small());
        d.call_line = int(r.small());
        d.call_col = int(r.small());
        return d;
    });
    g.uses = r.seq<names::Use>([&] {
        names::Use u;
        const auto made_and_how = r.u8();
        const auto how = made_and_how & 127;
        u.made = made_and_how & 128;
        if ((how >> 2) > uint8_t(names::Role::Unhandled) ||
            (how & 3) > uint8_t(names::Form::ImplicitPortValue))
            r.fail();
        u.role = names::Role(how >> 2);
        u.form = names::Form(how & 3);
        u.name = text(u.role == names::Role::Unwritten);
        u.scope = below(scopes, false);
        u.qualifier = below(exprs, true);
        u.macro = text(true);
        u.line = int(r.small());
        u.col = int(r.small());
        return u;
    });
    g.imports = r.seq<names::Import>([&] {
        names::Import i;
        i.scope = below(scopes, false);
        i.package = text(true);
        i.item = text(true);
        i.exported = r.boolean();
        i.line = int(r.small());
        i.col = int(r.small());
        return i;
    });
    g.specialized = r.seq<names::Specialized>([&] {
        names::Specialized s;
        s.expr = below(exprs, false);
        s.scope = below(scopes, false);
        return s;
    });
    g.includes = r.seq<names::Included>([&] {
        names::Included i;
        i.file = file();
        i.scope = below(scopes, false);
        i.leaves = text(true);
        return i;
    });
    g.goes_on = r.seq<names::Opened>([&] {
        names::Opened o;
        o.file = file();
        o.scope = below(scopes, false);
        o.in_branch = r.boolean();
        return o;
    });
    g.leaves = text(true);
    g.unexpanded = r.seq<std::string>([&] { return std::string(r.str()); });
    g.pasted = r.seq<names::Pasted>([&] {
        names::Pasted p;
        p.line = int(r.small());
        p.col = int(r.small());
        p.name = text(true);
        p.call_line = int(r.small());
        p.call_col = int(r.small());
        p.offset = r.small();
        return p;
    });
    return graph;
}

std::string serialize_index_shard(const IndexCache::Key& key, const SyntaxIndex& index,
                                  bool stands_alone) {
    std::string header;
    {
        Writer h;
        h.u32(kMagic);
        h.u32(kFormatVersion);
        h.u32(kByteOrderMark);
        // The shard's own URI, length-prefixed and written raw rather than
        // through the string table.  A sweep for shards whose file is gone has
        // to learn which file each one is for, and the table sits after this --
        // megabytes of it on a large shard.  Here it is a fixed-size read.
        h.u32(static_cast<uint32_t>(key.uri.size()));
        h.raw(key.uri.data(), key.uri.size());
        header = h.buffer();
    }

    Writer w;
    w.boolean(stands_alone);
    w.digest(key.content);
    w.digest(key.config);
    w.u32(static_cast<uint32_t>(key.dependencies.size()));
    for (const auto& [dep_uri, dep_digest] : key.dependencies) {
        w.str(dep_uri);
        w.digest(dep_digest);
    }
    w.seq(key.include_resolutions, [&](const IncludeResolution& resolution) {
        w.str(resolution.from_uri);
        w.str(resolution.spelling);
        w.boolean(resolution.is_system);
        w.str(resolution.resolved_uri);
    });

    w.seq(index.source_files, [&](const std::string& s) { w.str(s); });
    w.seq(index.include_dependencies, [&](const std::string& s) { w.str(s); });
    w.seq(index.modules, [&](const ModuleEntry& m) { write_module(w, m); });
    w.seq(index.skipped_modules, [&](const SkippedModuleEntry& m) {
        w.str(m.name);
        w.u32(m.file_id);
    });
    w.seq(index.instances, [&](const InstanceEntry& i) { write_instance(w, i); });

    w.u32(static_cast<uint32_t>(index.interface_names.size()));
    for (const auto& name : index.interface_names)
        w.str(name);
    w.u32(static_cast<uint32_t>(index.package_names.size()));
    for (const auto& name : index.package_names)
        w.str(name);
    w.u32(static_cast<uint32_t>(index.package_symbols.size()));
    for (const auto& [package, symbols] : index.package_symbols) {
        w.str(package);
        w.seq(symbols, [&](const std::string& s) { w.str(s); });
    }

    w.seq(index.classes, [&](const ClassEntry& c) { write_class(w, c); });
    w.seq(index.typedefs, [&](const TypedefEntry& t) { write_typedef(w, t); });
    w.seq(index.macros, [&](const MacroEntry& m) { write_macro(w, m); });
    w.seq(index.values, [&](const ValueEntry& v) { write_value(w, v); });
    w.seq(index.imports, [&](const ImportEntry& i) { write_import(w, i); });
    w.seq(index.macro_references,
          [&](const MacroReference& e) { write_macro_reference(w, e); });
    w.boolean(index.lists_unlisted_names);
    w.seq(index.unlisted_names, [&](const std::string& name) { w.str(name); });
    w.seq(index.macro_words, [&](const std::string& word) { w.str(word); });
    w.seq(index.includes_named, [&](const std::string& name) { w.str(name); });
    w.u64(index.text_digest.first);
    w.u64(index.text_digest.second);

    w.boolean(index.names != nullptr);
    if (index.names)
        write_names(w, *index.names);

    // The scoped-lookup maps are stored, not re-derived.  Deriving them needs
    // the whole-tree knowledge the build had -- which scopes are packages, and
    // which class owns a typedef -- and a shard on its own does not have it.
    // See SyntaxIndex::split_by_source_file(), which carries them for the same
    // reason.
    write_scoped_map(w, index.package_value_by_scoped_name);
    write_scoped_map(w, index.package_type_by_scoped_name);
    write_scoped_map(w, index.package_class_by_scoped_name);

    return w.finish(header);
}

std::optional<IndexCache::Loaded> deserialize_index_shard(std::string_view bytes) {
    Reader r(bytes);
    if (r.u32() != kMagic || r.u32() != kFormatVersion || r.u32() != kByteOrderMark)
        return std::nullopt;

    IndexCache::Loaded loaded;
    auto& key = loaded.key;
    auto& index = loaded.index;

    const auto uri = r.raw_str();
    if (r.failed())
        return std::nullopt;
    key.uri = std::string(uri);
    // Nothing below, nor what reads the index, has to expect what no build wrote.
    if (const auto sum = r.u64(); r.failed() || sum != xxhash64(r.rest(), 0))
        return std::nullopt;

    if (!r.read_string_table())
        return std::nullopt;

    loaded.stands_alone = r.boolean();
    key.content = r.digest();
    key.config = r.digest();
    const auto dep_count = r.u32();
    if (r.failed() || dep_count > r.remaining())
        return std::nullopt;
    key.dependencies.reserve(dep_count);
    for (uint32_t i = 0; i < dep_count; ++i) {
        auto dep_uri = std::string(r.str());
        key.dependencies.emplace_back(std::move(dep_uri), r.digest());
    }
    key.include_resolutions = r.seq<IncludeResolution>([&] {
        IncludeResolution resolution;
        resolution.from_uri = r.str();
        resolution.spelling = r.str();
        resolution.is_system = r.boolean();
        resolution.resolved_uri = r.str();
        return resolution;
    });

    index.source_files = r.seq<std::string>([&] { return std::string(r.str()); });
    // Before any entry that names a file.  The table is written first precisely
    // so this is possible.
    r.set_file_table_size(index.source_files.size());
    index.include_dependencies = r.seq<std::string>([&] { return std::string(r.str()); });
    index.modules = r.seq<ModuleEntry>([&] { return read_module(r); });
    index.skipped_modules = r.seq<SkippedModuleEntry>([&] {
        SkippedModuleEntry m;
        m.name = r.str();
        m.file_id = r.file_id();
        return m;
    });
    index.instances = r.seq<InstanceEntry>([&] { return read_instance(r); });

    const auto read_name_set = [&](std::unordered_set<std::string>& out) {
        const auto count = r.u32();
        if (r.failed() || count > r.remaining())
            return false;
        out.reserve(std::min(count, kMaxPrereserve));
        for (uint32_t i = 0; i < count; ++i)
            out.insert(std::string(r.str()));
        return !r.failed();
    };
    if (!read_name_set(index.interface_names) || !read_name_set(index.package_names))
        return std::nullopt;

    const auto package_count = r.u32();
    if (r.failed() || package_count > r.remaining())
        return std::nullopt;
    for (uint32_t i = 0; i < package_count; ++i) {
        auto package = std::string(r.str());
        auto symbols = r.seq<std::string>([&] { return std::string(r.str()); });
        index.package_symbols.emplace(std::move(package), std::move(symbols));
    }

    index.classes = r.seq<ClassEntry>([&] { return read_class(r); });
    index.typedefs = r.seq<TypedefEntry>([&] { return read_typedef(r); });
    index.macros = r.seq<MacroEntry>([&] { return read_macro(r); });
    index.values = r.seq<ValueEntry>([&] { return read_value(r); });
    index.imports = r.seq<ImportEntry>([&] { return read_import(r); });
    index.macro_references =
        r.seq<MacroReference>([&] { return read_macro_reference(r); });
    index.lists_unlisted_names = r.boolean();
    index.unlisted_names = r.seq<std::string>([&] { return std::string(r.str()); });
    index.macro_words = r.seq<std::string>([&] { return std::string(r.str()); });
    index.includes_named = r.seq<std::string>([&] { return std::string(r.str()); });
    index.text_digest.first = r.u64();
    index.text_digest.second = r.u64();

    if (r.boolean())
        index.names = read_names(r);

    if (!read_scoped_map(r, index.values.size(), index.package_value_by_scoped_name) ||
        !read_scoped_map(r, index.typedefs.size(), index.package_type_by_scoped_name) ||
        !read_scoped_map(r, index.classes.size(), index.package_class_by_scoped_name))
        return std::nullopt;

    if (r.failed())
        return std::nullopt;

    // Rebuild what a build derives rather than records.  Same order and same
    // first-wins rule the build uses, so a loaded shard and a freshly built one
    // answer identically.
    index.source_file_ids.reserve(index.source_files.size());
    for (size_t i = 0; i < index.source_files.size(); ++i)
        index.source_file_ids.emplace(index.source_files[i], static_cast<SourceFileID>(i));
    for (size_t i = 0; i < index.modules.size(); ++i)
        index.module_by_name.try_emplace(index.modules[i].name, i);
    for (size_t i = 0; i < index.classes.size(); ++i)
        index.class_by_name.try_emplace(index.classes[i].name, i);
    for (size_t i = 0; i < index.typedefs.size(); ++i)
        index.typedef_by_name.try_emplace(index.typedefs[i].name, i);

    return loaded;
}
