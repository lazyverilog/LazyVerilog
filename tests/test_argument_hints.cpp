// Parameter names on the calls of class code (#65).
//
// A fixture is the source as the editor shows it, each hint written as
// «name:» where it is drawn.  The hints are taken out, the rest is opened, and
// what the server answers is put back: the two texts must be equal, so a hint
// too many fails as well as one too few.
#include "analyzer.hpp"
#include "features/inlay_hints.hpp"
#include "formal_arguments.hpp"
#include "string_utils.hpp"
#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <climits>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

namespace {

namespace fs = std::filesystem;
using Files = std::vector<std::pair<std::string, std::string>>;

const std::string kOpen = "«";
const std::string kClose = "»";
const std::string kUri = "file:///tmp/lv_argument_hints/tb.sv";

/// Files of one test, in a directory of its own.
struct ClosedFiles {
    fs::path dir;
    std::vector<std::string> paths;

    explicit ClosedFiles(const Files& files) {
        static std::atomic<int> serial{0};
        dir = fs::temp_directory_path() /
              ("lv_argument_hints_" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
               std::to_string(serial++));
        for (const auto& [name, text] : files) {
            const auto path = dir / name;
            fs::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << text;
            paths.push_back(path.string());
        }
    }
    ~ClosedFiles() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string uri(const std::string& name) const { return uri_from_path((dir / name).string()); }
};

std::string without_hints(std::string text) {
    for (size_t open; (open = text.find(kOpen)) != std::string::npos;)
        text.erase(open, text.find(kClose, open) + kClose.size() - open);
    return text;
}

/// @p text with the argument hints @p hints drawn in; port hints are left out.
std::string with_hints(const std::string& text, const std::vector<lsInlayHint>& hints) {
    std::map<size_t, std::string, std::greater<>> at;
    for (const auto& hint : hints) {
        if (!hint.label.ends_with(":"))
            continue;
        CHECK(hint.kind.value_or(lsInlayHintKind::Type) == lsInlayHintKind::Parameter);
        CHECK(hint.paddingRight.value_or(false));
        at[lsp_position_to_byte_offset(text, hint.position.line, hint.position.character)] +=
            kOpen + hint.label + kClose;
    }
    auto out = text;
    for (const auto& [offset, drawn] : at)
        out.insert(offset, drawn);
    return out;
}

std::string shown(const Analyzer& analyzer, const std::string& uri, const std::string& text) {
    return with_hints(text, provide_inlay_hints(analyzer, uri, 0, INT_MAX - 1, nullptr,
                                                std::chrono::seconds(10)));
}

void check_open(Analyzer& analyzer, const std::string& expected, const std::string& uri = kUri) {
    const auto text = without_hints(expected);
    analyzer.open(uri, text);
    CHECK(shown(analyzer, uri, text) == expected);
}

void check(const std::string& expected) {
    Analyzer analyzer;
    check_open(analyzer, expected);
}

void check_with(const Files& files, const std::string& expected) {
    const ClosedFiles closed(files);
    Analyzer analyzer;
    analyzer.set_extra_files(closed.paths);
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, expected, closed.uri("tb.sv"));
}

/// The parts of UVM the fixtures use, declared as uvm-core declares them.
const std::string kUvm = R"(
package uvm_pkg;
  typedef enum { UVM_FRONTDOOR, UVM_BACKDOOR } uvm_door_e;
  typedef enum { UVM_LITTLE_ENDIAN, UVM_BIG_ENDIAN } uvm_endianness_e;
  typedef class uvm_component;
  typedef class uvm_reg;
  virtual class uvm_object;
    extern function new(string name = "");
    virtual function string get_name(); return ""; endfunction
  endclass
  function uvm_object::new(string name = "");
  endfunction
  class uvm_phase extends uvm_object;
    extern virtual function void raise_objection(uvm_object obj, string description = "", int count = 1);
  endclass
  virtual class uvm_component extends uvm_object;
    extern function new(string name, uvm_component parent);
    extern function void set_report_severity_id_verbosity(int severity, string id, int verbosity);
    extern function void set_config_int(string inst_name, string field_name, int value);
  endclass
  class uvm_component_registry #(type T = uvm_component, string Tname = "<unknown>");
    static function T create(string name, uvm_component parent, string contxt = "");
      T obj;
      return obj;
    endfunction
    static function void set_inst_override(int override_type, string inst_path, uvm_component parent = null);
    endfunction
  endclass
  class uvm_object_registry #(type T = uvm_object, string Tname = "<unknown>");
    static function T create(string name = "", uvm_component parent = null, string contxt = "");
      T obj;
      return obj;
    endfunction
  endclass
  class uvm_config_db #(type T = int);
    static function bit get(uvm_component cntxt, string inst_name, string field_name, inout T value);
      return 1;
    endfunction
    static function void set(uvm_component cntxt, string inst_name, string field_name, T value);
    endfunction
  endclass
  class uvm_sequence_item extends uvm_object;
    function new(string name = "uvm_sequence_item"); super.new(name); endfunction
  endclass
  class uvm_sequencer_base extends uvm_component;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
  endclass
  class uvm_sequence #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_sequence_item;
    REQ req;
    uvm_sequencer_base m_sequencer;
    function new(string name = "uvm_sequence"); super.new(name); endfunction
    virtual task start(uvm_sequencer_base sequencer, uvm_sequence_item parent_sequence = null,
                       int this_priority = -1, bit call_pre_post = 1);
    endtask
    virtual task start_item(uvm_sequence_item item, int set_priority = -1,
                            uvm_sequencer_base sequencer = null);
    endtask
  endclass
  class uvm_driver #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_component;
    REQ req;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
  endclass
  class uvm_reg_field extends uvm_object;
    extern function void configure(uvm_reg        parent,
                                   int unsigned   size,
                                   int unsigned   lsb_pos,
                                   string         access,
                                   bit            volatile,
                                   bit [63:0]     reset,
                                   bit            has_reset,
                                   bit            is_rand,
                                   bit            individually_accessible);
  endclass
  class uvm_reg_block extends uvm_object;
  endclass
  class uvm_reg extends uvm_object;
    extern function void configure(uvm_reg_block blk_parent, int regfile_parent = 0, string hdl_path = "");
    extern virtual task write(output int status, input bit [63:0] value,
                              input uvm_door_e path = UVM_FRONTDOOR, input int map = 0,
                              input uvm_sequence_item parent = null, input int prior = -1);
  endclass
  function bit uvm_re_match(string re, string str);
    return 0;
  endfunction
endpackage
)";

const std::string kMacros = R"(
`define uvm_object_utils(T) \
  typedef uvm_object_registry #(T, `"T`") type_id; \
  static function type_id get_type(); return null; endfunction
`define uvm_component_utils(T) \
  typedef uvm_component_registry #(T, `"T`") type_id; \
  static function type_id get_type(); return null; endfunction
)";

} // namespace

// ── UVM as it is written every day ───────────────────────────────────────────

TEST_CASE("argument hints: a UVM environment", "[inlay][arguments]") {
    check_with({{"uvm_pkg.sv", kUvm}}, kMacros + R"(
package my_pkg;
  import uvm_pkg::*;
  class my_item extends uvm_sequence_item;
    `uvm_object_utils(my_item)
    rand bit [31:0] addr;
    function new(string name = "my_item"); super.new(name); endfunction
  endclass
  class my_driver extends uvm_driver #(my_item);
    `uvm_component_utils(my_driver)
    virtual interface bus_if vif;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
      if (!uvm_config_db#(virtual bus_if)::get(this, «inst_name:»"", «field_name:»"vif", «value:»vif)) return;
      set_report_severity_id_verbosity(«severity:»0, «id:»"DRV", «verbosity:»300);
      set_config_int(«inst_name:»"*", «field_name:»"depth", «value:»4);
    endfunction
  endclass
  class my_env extends uvm_component;
    `uvm_component_utils(my_env)
    my_driver drv, extra[4];
    function new(string name = "env", uvm_component parent = null);
      super.new(name, parent);
      drv = new("drv", null);
      drv = new({name, "_drv"}, this);
    endfunction
    function void build_phase(uvm_phase phase);
      drv = my_driver::type_id::create("drv", this);
      foreach (extra[i]) extra[i] = my_driver::type_id::create($sformatf("extra%0d", i), this);
      uvm_config_db#(int)::set(null, «inst_name:»"uvm_test_top.*", «field_name:»"depth", «value:»8);
      my_driver::type_id::set_inst_override(«override_type:»1, «inst_path:»"a.b");
    endfunction
    task run_phase(uvm_phase phase);
      my_seq seq = my_seq::type_id::create("seq");
      phase.raise_objection(this);
      phase.raise_objection(this, «description:»"traffic", «count:»2);
      seq.start(null);
      seq.start(«sequencer:»drv, «parent_sequence:»null, «this_priority:»100);
    endtask
  endclass
  class my_seq extends uvm_sequence #(my_item);
    `uvm_object_utils(my_seq)
    task body();
      req = my_item::type_id::create("req");
      start_item(req);
      start_item(«item:»req, «set_priority:»100);
      start_item(«item:»req, .set_priority(100));
      start_item(«item:»req, , «sequencer:»null);
    endtask
  endclass
endpackage
)");
}

TEST_CASE("argument hints: a register model", "[inlay][arguments]") {
    check_with({{"uvm_pkg.sv", kUvm}}, R"(
package ral_pkg;
  import uvm_pkg::*;
  class ctrl_reg extends uvm_reg;
    rand uvm_reg_field en;
    function void build();
      en = new("en");
      en.configure(this, «size:»1, «lsb_pos:»0, «access:»"RW", «volatile:»0, «reset:»1'h0, «has_reset:»1, «is_rand:»1, «individually_accessible:»0);
      this.en.configure(
          this,
          «size:»8,
          «lsb_pos:»0,
          «access:»"RW",
          «volatile:»0,
          «reset:»'h0,
          «has_reset:»1,
          «is_rand:»1,
          «individually_accessible:»0
      );
    endfunction
  endclass
  class block extends uvm_reg_block;
    ctrl_reg ctrl, bank[4];
    task poke(int status, bit [63:0] value);
      ctrl.configure(this, «regfile_parent:»0, «hdl_path:»"u_ctrl");
      ctrl.write(status, value);
      ctrl.write(status, «value:»'h1, «path:»UVM_BACKDOOR, , this);
      ctrl.write(status, value, .parent(null));
      bank[2].write(status, «value:»1 << 4);
    endtask
  endclass
endpackage
)");
}

// ── What is left out as noise ────────────────────────────────────────────────

TEST_CASE("argument hints: an argument that names the formal gets none", "[inlay][arguments]") {
    check(R"(
class cfg_c; int addr; int reg_addr[4]; function int get_addr(); return 0; endfunction endclass
class c;
  int addr, m_addr, ADDR, target_addr, addr_mask, data;
  cfg_c cfg;
  function void go(int addr, int data); endfunction
  function void by_word(int reg_addr, int data); endfunction
  function void f(bit [31:0] words[4]);
    go(addr, «data:»1);
    go(this.addr, data);
    go(m_addr, data);
    go(ADDR, data);
    go(target_addr, data);
    go(cfg.addr, data);
    go(cfg.get_addr(), data);
    go(addr[3:0], data);
    go((addr), data);
    go(int'(addr), data);
    go(unsigned'(addr), data);
    go(addr_mask, data);
    go(«addr:»addr + 1, data);
    go(«addr:»data, «data:»addr);
    go(«addr:»words[0], data);
    by_word(cfg.reg_addr[1], data);
    by_word(«reg_addr:»addr, data);
    by_word(«reg_addr:»addr, «data:»regaddr);
    by_word(RegAddr, data);
    by_word(my_reg_addr_q, data);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: placeholders, long names and single arguments", "[inlay][arguments]") {
    check(R"(
class c;
  function int max(int a, int b); return a; endfunction
  function int pick(int x0, int x1, int which); return 0; endfunction
  function void one(int only); endfunction
  function void rest(int first, int second = 1); endfunction
  function void both(int first = 0, int second = 1); endfunction
  function void long_one(int exactly_twenty_four_char, int a_name_of_twenty_five_chrs); endfunction
  function void f();
    max(1, 2);
    pick(1, 2, «which:»3);
    one(1);
    rest(1);
    rest(, 1);
    both(, «second:»1);
    rest(«first:»1, «second:»2);
    long_one(«exactly_twenty_four_char:»1, «a_name_of_twenty_five_c…:»2);
    $display("%d %d", 1, 2);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: named arguments need none, and positional ones before them do",
          "[inlay][arguments]") {
    check(R"(
class c;
  function void go(int first, int second = 0, int third = 0); endfunction
  function void f();
    go(.first(1), .third(3));
    go(«first:»1, .third(3));
    go(«first:»1, .third(3), .second(2));
  endfunction
endclass
)");
}

TEST_CASE("argument hints: calls outside a class get none", "[inlay][arguments]") {
    check(R"(
package p;
  function automatic int mix(int left, int right); return left; endfunction
  function automatic int twice(int v); return mix(v, 2); endfunction
endpackage
class k; static function void go(int first, int second); endfunction endclass
module child(input a, output b); endmodule
module top;
  function int mix(int left, int right); return left; endfunction
  logic [7:0] w;
  assign w = mix(1, 2);
  child u(.a(w[0]), .b());
  initial k::go(1, 2);
endmodule
)");
}

TEST_CASE("argument hints: a class in a module, interface or program", "[inlay][arguments]") {
    check(R"(
program test;
  class k;
    function void go(int first, int second); endfunction
    function void f(); go(«first:»1, «second:»2); endfunction
  endclass
  k h = new;
  initial h.go(1, 2);
endprogram
)");
}

// ── Which subroutine is called ───────────────────────────────────────────────

TEST_CASE("argument hints: methods through handles, elements and super", "[inlay][arguments]") {
    check(R"(
class leaf_c;
  function new(int leaf_id, int leaf_kind); endfunction
  task go(int leaf_len, int leaf_gap); endtask
endclass
class base_c #(type T = int);
  T obj;
  function new(int base_id, int base_kind); endfunction
  virtual task go(int base_len, int base_gap); endtask
endclass
typedef leaf_c leaf_t;
class top_c extends base_c #(leaf_c);
  leaf_t leaves[$];
  static leaf_c shared;
  function new();
    super.new(«base_id:»1, «base_kind:»2);
    obj = new(«leaf_id:»1, «leaf_kind:»2);
    leaves[0] = new(«leaf_id:»1, «leaf_kind:»2);
  endfunction
  task go(int base_len, int base_gap);
    leaf_c local_leaf = new(«leaf_id:»3, «leaf_kind:»4);
    super.go(«base_len:»1, «base_gap:»2);
    this.go(«base_len:»1, «base_gap:»2);
    go(«base_len:»1, «base_gap:»2);
    obj.go(«leaf_len:»1, «leaf_gap:»2);
    leaves[1].go(«leaf_len:»1, «leaf_gap:»2);
    foreach (leaves[i]) leaves[i].go(«leaf_len:»i, «leaf_gap:»2);
    top_c::shared.go(«leaf_len:»1, «leaf_gap:»2);
    local_leaf.go(«leaf_len:»1, «leaf_gap:»2);
  endtask
endclass
)");
}

TEST_CASE("argument hints: extern methods", "[inlay][arguments]") {
    check(R"(
class c;
  extern function new(int id, int kind = 0);
  extern task go(int first, int second = 0);
  extern task run();
endclass
function c::new(int id, int kind = 0);
endfunction
task c::go(int first, int second = 0);
endtask
task c::run();
  c other = new(«id:»1, «kind:»2);
  go(«first:»1, «second:»2);
  this.go(«first:»1, «second:»2);
  other.go(«first:»1, «second:»2);
endtask
)");
}

TEST_CASE("argument hints: a bare name is the class's, the package's, then an import's",
          "[inlay][arguments]") {
    const Files lib{{"lib.sv", R"(
package lib_pkg;
  function void mix(int lib_a, int lib_b); endfunction
  function void only_lib(int lib_a, int lib_b); endfunction
  class base_c; function void inherited(int base_a, int base_b); endfunction endclass
endpackage
)"},
                    {"far.sv", R"(
package far_pkg;
  function void unseen(int far_a, int far_b); endfunction
endpackage
)"}};
    check_with(lib, R"(
package p;
  import lib_pkg::*;
  function void mix(int own_a, int own_b); endfunction
  function void inherited(int own_a, int own_b); endfunction
  class c extends base_c;
    function void f();
      mix(«own_a:»1, «own_b:»2);
      only_lib(«lib_a:»1, «lib_b:»2);
      inherited(«base_a:»1, «base_b:»2);
      unseen(1, 2);
      lib_pkg::mix(«lib_a:»1, «lib_b:»2);
      far_pkg::unseen(«far_a:»1, «far_b:»2);
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: a base class nobody declares may hide what the package has",
          "[inlay][arguments]") {
    check(R"(
package p;
  function void mix(int own_a, int own_b); endfunction
  class c extends unknown_c;
    function void own(int first, int second); endfunction
    function void f();
      mix(1, 2);
      own(«first:»1, «second:»2);
      p::mix(«own_a:»1, «own_b:»2);
      super.build(1, 2);
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: two imports of one name are a tie, an explicit one decides",
          "[inlay][arguments]") {
    const std::string packages = R"(
package a_pkg; function void mix(int a_one, int a_two); endfunction endpackage
package b_pkg; function void mix(int b_one, int b_two); endfunction endpackage
)";
    check(packages + R"(
package p; import a_pkg::*; import b_pkg::*;
  class c; function void f(); mix(1, 2); endfunction endclass
endpackage
)");
    check(packages + R"(
package p; import a_pkg::*; import b_pkg::mix;
  class c; function void f(); mix(«b_one:»1, «b_two:»2); endfunction endclass
endpackage
)");
}

TEST_CASE("argument hints: a nearer declaration hides an imported subroutine",
          "[inlay][arguments]") {
    const std::string lib = "package lib_pkg;\n"
                            "  function void mix(int lib_a, int lib_b); endfunction\n"
                            "  function void other(int lib_a, int lib_b); endfunction\n"
                            "endpackage\n";
    SECTION("the module's around the class") {
        check(lib + R"(
module top;
  import lib_pkg::*;
  function void mix(int own_a, int own_b); endfunction
  class c; function void f(); mix(1, 2); endfunction endclass
endmodule
)");
    }
    SECTION("the outer class's") {
        check(lib + R"(
package p;
  import lib_pkg::*;
  class outer;
    static function void mix(int own_a, int own_b); endfunction
    class inner; function void f(); mix(1, 2); endfunction endclass
  endclass
endpackage
)");
    }
    SECTION("the compilation unit's") {
        check(lib + R"(
import lib_pkg::*;
function void mix(int own_a, int own_b); endfunction
class c; function void f(); mix(1, 2); other(«lib_a:»1, «lib_b:»2); endfunction endclass
)");
    }
    SECTION("an import in the method") {
        // Its range in the index is the rest of the package, so `g` loses too.
        check(lib + R"(
package p;
  function void mix(int own_a, int own_b); endfunction
  class c;
    function void e(); mix(«own_a:»1, «own_b:»2); endfunction
    function void f(); import lib_pkg::*; mix(1, 2); endfunction
    function void g(); mix(1, 2); endfunction
  endclass
endpackage
)");
    }
}

TEST_CASE("argument hints: a class header sees its package's subroutines", "[inlay][arguments]") {
    const Files files{{"lib.sv", "package lib_pkg;\n"
                                 "  function void from_lib(int lib_a, int lib_b); endfunction\n"
                                 "endpackage\n"},
                      {"p.sv", "package p;\n  import lib_pkg::*;\n"
                               "  function void mix(int own_a, int own_b); endfunction\n"
                               "  `include \"c.svh\"\nendpackage\n"}};
    const std::string header = R"(class c;
  function void f();
    mix(«own_a:»1, «own_b:»2);
    from_lib(«lib_a:»1, «lib_b:»2);
  endfunction
endclass
)";
    auto on_disk = files;
    on_disk.emplace_back("c.svh", without_hints(header));
    const ClosedFiles closed(on_disk);
    Analyzer analyzer;
    analyzer.set_extra_files({closed.paths[0], closed.paths[1]});
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, header, closed.uri("c.svh"));
}

TEST_CASE("argument hints: classes of one name in two packages", "[inlay][arguments]") {
    const std::string vendor = R"(
package vend;
class agent;
  function new(string name, int vend_id); endfunction
  function void build(int vend_a, int vend_b); endfunction
  function void report(int vend_a, int vend_b); endfunction
endclass
endpackage
)";
    const std::string mine = R"(
package mine;
class agent extends vend::agent;
  function new(string name, int my_id); super.new(name, «vend_id:»1); endfunction
  function void build(int my_a, int my_b);
    super.build(«vend_a:»1, «vend_b:»2);
    build(«my_a:»1, «my_b:»2);
    report(«vend_a:»1, «vend_b:»2);
  endfunction
endclass
class env;
  agent a; vend::agent v;
  function void f();
    a = new("a", «my_id:»1);
    v = new("v", «vend_id:»1);
    a.build(«my_a:»1, «my_b:»2);
    v.build(«vend_a:»1, «vend_b:»2);
    a.report(«vend_a:»1, «vend_b:»2);
  endfunction
endclass
endpackage
)";
    SECTION("one file") { check(vendor + mine); }
    SECTION("the base closed") { check_with({{"vend.sv", vendor}}, mine); }
    SECTION("the base open") {
        Analyzer analyzer;
        analyzer.open("file:///tmp/lv_argument_hints/vend.sv", vendor);
        check_open(analyzer, mine);
    }
}

TEST_CASE("argument hints, definition: a comment's full stop is no member access",
          "[inlay][arguments][definition]") {
    const std::string text = R"(
class leaf_c; task go(int leaf_len, int leaf_gap); endtask endclass
class c;
  leaf_c leaf;
  task go(int own_len, int own_gap); endtask
  task run();
    // The same for the leaf.
    go(«own_len:»1, «own_gap:»2);
    leaf // see "leaf.
      // and the other one.
      .go(«leaf_len:»1, «leaf_gap:»2);
    leaf. // done.
      go(«leaf_len:»1, «leaf_gap:»2);
    $display("// leaf.");
    go(«own_len:»1, «own_gap:»2);
  endtask
endclass
)";
    check(text);
    Analyzer analyzer;
    analyzer.open(kUri, without_hints(text));
    const auto found = analyzer.definition_of(kUri, 7, 5);
    REQUIRE(found.has_value());
    CHECK(found->line == 4);
}

TEST_CASE("argument hints: a queue's own methods are not its elements'", "[inlay][arguments]") {
    // The type found for `many` is item_c: no telling the two apart, so none.
    check(R"(
class item_c;
  function void insert(int item_pos, int item_val); endfunction
  function void f(); insert(«item_pos:»1, «item_val:»2); this.insert(«item_pos:»1, «item_val:»2); endfunction
endclass
typedef item_c item_q[$];
class holder_c; item_c kept[$]; endclass
class c;
  item_c one, many[$], fixed[4], grid[2][3], by_name[string];
  item_q named;
  holder_c holder;
  function void f(item_c formal[$]);
    item_c here[$];
    one.insert(1, 2);
    many[0].insert(1, 2);
    fixed[0].insert(1, 2);
    grid[0][1].insert(1, 2);
    by_name["a"].insert(1, 2);
    holder.kept[0].insert(1, 2);
    many.insert(0, one);
    this.many.insert(0, one);
    named.insert(0, one);
    here.insert(0, one);
    formal.insert(0, one);
    holder.kept.insert(0, one);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: parameterized classes and locals that hide members",
          "[inlay][arguments]") {
    // Inside box_c, `T` is its default: an override keeps the names (LRM 8.20).
    check(R"(
class a_c; task go(int a_len, int a_gap); endtask endclass
class b_c; task go(int b_len, int b_gap); endtask endclass
class box_c #(type T = a_c, int N = 1);
  T item;
  typedef box_c #(T, N) this_t;
  static function this_t make(string label, int count); return null; endfunction
  function void f(); item.go(«a_len:»1, «a_gap:»2); endfunction
endclass
class wrap_c #(type BASE = a_c) extends BASE;
  function void f(); go(«a_len:»1, «a_gap:»2); super.go(«a_len:»1, «a_gap:»2); endfunction
endclass
class c;
  a_c h;
  box_c #(b_c) boxed;
  box_c #(.N(2)) plain;
  function void f(b_c h);
    h.go(«b_len:»1, «b_gap:»2);
    this.h.go(«a_len:»1, «a_gap:»2);
    begin
      a_c h;
      h.go(«a_len:»1, «a_gap:»2);
    end
    boxed.item.go(«b_len:»1, «b_gap:»2);
    plain.item.go(«a_len:»1, «a_gap:»2);
    boxed = box_c #(b_c)::make(«label:»"x", «count:»2);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: a typedef only a closed file declares", "[inlay][arguments]") {
    check_with({{"lib.sv", R"(
package lib_pkg;
  class leaf_c;
    int depth[2][2];
    task go(int leaf_len, int depth); endtask
    static task all(int leaf_len, int leaf_gap); endtask
  endclass
  class agent_c; typedef leaf_c part_t; part_t part; endclass
  typedef leaf_c leaf_t;
endpackage
)"}},
               R"(
package p;
  import lib_pkg::*;
  class c extends agent_c;
    lib_pkg::leaf_t leaf;
    part_t mine;
    agent_c agent;
    task f(string s);
      leaf.go(«leaf_len:»1, «depth:»2);
      part.go(«leaf_len:»1, «depth:»2);
      mine.go(«leaf_len:»1, leaf.depth[0][1]);
      agent.part.go(«leaf_len:»1, «depth:»2);
      agent_c::part_t::all(«leaf_len:»1, «leaf_gap:»2);
      $display("a \"// b.", s); mine.go(«leaf_len:»1, «depth:»2);
    endtask
  endclass
endpackage
)");
}

TEST_CASE("argument hints: included files are not this one", "[inlay][arguments]") {
    // The included call stands on line 3, column 4 of its own file, as one does here.
    const std::string call = "class inc_c;\n  function void go(int inc_a, int inc_b); endfunction\n"
                             "  function void f();\n    go(1, 2);\n  endfunction\nendclass\n";
    const ClosedFiles files({{"inc.svh", call}});
    Analyzer analyzer;
    check_open(analyzer,
               "`include \"inc.svh\"\n"
               "class c; inc_c h; function void go(int own_a, int own_b); endfunction\n"
               "  function void f();\n"
               "    go(«own_a:»1, «own_b:»2);\n"
               "    h.go(«inc_a:»1, «inc_b:»2);\n"
               "  endfunction\nendclass\n",
               files.uri("tb.sv"));
}

TEST_CASE("argument hints: a callee that is not known shows nothing", "[inlay][arguments]") {
    check(R"(
class other_c; task go(int first, int second); endtask function new(int a_id, int a_kind); endfunction endclass
interface clk_if; task apply_reset(int width, int gap = 0); endtask endinterface
class c;
  virtual clk_if vif; // the index does not hold an interface's subroutines
  missing_c m;
  mailbox #(int) mbx;
  event ev;
  covergroup cg with function sample(int first, int second); endgroup
  function other_c get(int which, int how); return null; endfunction
  function new(); cg = new(1, 2); endfunction
  task run();
    vif.apply_reset(10, 2);
    m.go(1, 2);
    m = new(1, 2);
    undeclared.go(1, 2);
    undeclared(1, 2);
    mbx.put(1, 2);
    get(«which:»1, «how:»2).go(1, 2);
    missing_pkg::go(1, 2);
    missing_c#(3)::go(1, 2);
  endtask
endclass
)");
}

// ── Calls that do not fit what was found ─────────────────────────────────────

TEST_CASE("argument hints: a call that does not fit the declaration shows nothing",
          "[inlay][arguments]") {
    check(R"(
class c;
  function void go(int first, int second, int third = 0); endfunction
  task old_style; input int first; input int second; endtask
  function void f();
    go(1, 2, 3, 4);
    go(1, .unknown(2), .second(3));
    go(, 1);
    old_style(1, 2);
    go(«first:»1, «second:»2);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: a call being typed, and what stands around it", "[inlay][arguments]") {
    const auto file = [](const std::string& typed) {
        return "class c;\n"
               "  function void go(int first, int second, int third = 0); endfunction\n"
               "  function void f();\n"
               "    go(«first:»1, «second:»2);\n    " +
               typed + "\n    go(«first:»3, «second:»4);\n  endfunction\nendclass\n";
    };
    for (const std::string typed :
         {"go()", "go(1);", "go(1, );", "go(, 2);", "h.go(1, 2);", "x = ;", "x = new(1, 2);"}) {
        INFO(typed);
        check(file(typed));
    }
    // An unclosed list takes in the call on the next line, whole.
    for (const std::string typed : {"go(", "go(1,"}) {
        INFO(typed);
        check(file(typed));
    }
    // These take a part of it: `go go(3, 4)` declares, `h.` goes on with `go`.
    for (const std::string typed : {"go", "go(1", "go(1, 2", "h."}) {
        INFO(typed);
        auto expected = file(typed);
        for (const std::string hint : {"«first:»3", "«second:»4"})
            expected.replace(expected.find(hint), hint.size(), hint.substr(hint.size() - 1));
        check(expected);
    }
}

TEST_CASE("argument hints: broken code answers without a crash", "[inlay][arguments]") {
    const std::string text = without_hints(R"(
package p;
class b; function new(string name, int kind); endfunction endclass
class c extends b;
  b h[4];
  function new(string name, int kind); super.new(name, 1); h[0] = new("h", 2); endfunction
  task run(); fork h[1].go(1, 2); join_none foreach (h[i]) h[i] = b::new("x", i); endtask
endclass
endpackage
)");
    for (size_t cut = 0; cut < text.size(); cut += 3) {
        Analyzer analyzer;
        analyzer.open(kUri, text.substr(0, cut));
        CHECK_NOTHROW(provide_inlay_hints(analyzer, kUri, 0, 100));
        auto holed = text;
        holed.erase(cut, 7);
        analyzer.change(kUri, holed);
        CHECK_NOTHROW(provide_inlay_hints(analyzer, kUri, 0, 100, nullptr,
                                          std::chrono::seconds(10)));
    }
}

// ── Macros, conditional code, positions ──────────────────────────────────────

TEST_CASE("argument hints: calls in and around macros", "[inlay][arguments]") {
    check(R"(
`define WIDTH 8
`define PAIR 1, 2
`define SECOND , 2
`define CALL go(1, 2);
`define CHECK(EXPR) if (!(EXPR)) $error("no"); else if (EXPR) ok = 1;
`define ON(OBJ, ARGS) OBJ.go ARGS
`define RUN(F) F(1, 2);
`define WITH(V) go(V, 7);
class c;
  bit ok;
  function bit go(int first, int second); return 1; endfunction
  function void f();
    go(«first:»`WIDTH, «second:»`WIDTH + 1);
    go(`PAIR);
    go(1 `SECOND);
    `CALL
    `CHECK(go(«first:»1, «second:»2))
    `CHECK(go(«first:»3, «second:»4) && ok)
    `CHECK(go(«first:»`WIDTH, «second:»4))
    `ON(this, (1, 2));
    `RUN(go)
    `WITH(3)
  endfunction
endclass
)");
}

TEST_CASE("argument hints: a method written by a macro", "[inlay][arguments]") {
    const std::string macros = R"(
`define PORT_COMMON(ID) function new(string name, int ID``_size); endfunction
)";
    const std::string classes = R"(
class one_port; `PORT_COMMON(one)
endclass
)";
    const std::string use = R"(
class c;
  one_port p;
  function void f(); p = new("p", «one_size:»3); endfunction
endclass
)";
    check(macros + classes + use);
    // Two classes have it from one line with different formals.
    check(macros + classes + "class two_port; `PORT_COMMON(two)\nendclass\n" + R"(
class c;
  one_port p;
  function void f(); p = new("p", 3); endfunction
endclass
)");
    check_with({{"ports.sv", macros + classes}}, use);
    check_with({{"macros.svh", macros}, {"ports.sv", "`include \"macros.svh\"\n" + classes}}, use);
}

TEST_CASE("argument hints: only the branch of an `ifdef that is taken", "[inlay][arguments]") {
    check(R"(
`define FAST
class c;
  function void go(int first,
`ifdef FAST
    int fast_gap,
`else
    int slow_gap, int slow_len,
`endif
    int last); endfunction
  function void f();
`ifdef FAST
    go(«first:»1, «fast_gap:»2, «last:»3);
`else
    go(1, 2, 3, 4);
`endif
    go(«first:»1,
`ifdef SLOW
       2, 3,
`else
       «fast_gap:»4,
`endif
       «last:»5);
  endfunction
endclass
)");
}

TEST_CASE("argument hints: CRLF, tabs and characters of several bytes", "[inlay][arguments]") {
    std::string text = R"(
class c;
	function void go(string first, int second); endfunction
	function void f();
		go(«first:»"한글 😀", «second:»2); go(«first:»"é", «second:»3);
		/* 한 */ go(
			«first:»"a",
			«second:»2
		);
	endfunction
endclass
)";
    check(text);
    for (size_t at = 0; (at = text.find('\n', at)) != std::string::npos; at += 2)
        text.replace(at, 1, "\r\n");
    check(text);
}

TEST_CASE("argument hints: nested calls and arguments of every shape", "[inlay][arguments]") {
    check(R"sv(
class c;
  int q[$];
  function int go(int first, int second); return 0; endfunction
  function void all(int data[], ref int refs[$], input string text = "a,b)", bit [7:0] mask = {4'h1, 4'h2}); endfunction
  function void f();
    go(«first:»go(«first:»1, «second:»2), «second:»go(«first:»3, «second:»4));
    all(«data:»'{1, 2}, «refs:»q, «text:»"x", «mask:»8'hff);
    if (go(«first:»-1, «second:»q.size()) > 0) q = '{go(«first:»1, «second:»2)};
    assert (go(«first:»1, «second:»2)) else go(«first:»1, «second:»2);
  endfunction
  constraint k { go(«first:»1, «second:»2) == 0; }
  int init = go(«first:»1, «second:»2);
endclass
)sv");;
}

// ── The request ──────────────────────────────────────────────────────────────

TEST_CASE("argument hints: only the lines asked for", "[inlay][arguments]") {
    const std::string text = "class c;\n"
                             "  function void go(int first, int second); endfunction\n"
                             "  function void f();\n"
                             "    go(1, 2);\n"
                             "    go(3,\n"
                             "       4);\n"
                             "    go(5, 6);\n"
                             "  endfunction\n"
                             "endclass\n";
    Analyzer analyzer;
    analyzer.open(kUri, text);
    const auto lines = [&](int from, int to) {
        std::vector<int> out;
        for (const auto& hint : provide_inlay_hints(analyzer, kUri, from, to))
            out.push_back(hint.position.line);
        return out;
    };
    CHECK(lines(0, 100) == std::vector<int>{3, 3, 4, 5, 6, 6});
    CHECK(lines(4, 4) == std::vector<int>{4});
    CHECK(lines(5, 5) == std::vector<int>{5});
    CHECK(lines(5, 6) == std::vector<int>{5, 6, 6});
    CHECK(lines(0, 2).empty());
    CHECK(lines(7, 100).empty());
}

TEST_CASE("argument hints: turned off, the port hints stay", "[inlay][arguments]") {
    Analyzer analyzer;
    analyzer.open(kUri, "module child(input a); endmodule\n"
                        "module top; child u(.a(1'b0)); endmodule\n"
                        "class c; function void go(int first, int second); endfunction\n"
                        "function void f(); go(1, 2); endfunction endclass\n");
    CHECK(provide_inlay_hints(analyzer, kUri, 0, 100).size() == 4);
    CHECK(provide_inlay_hints(analyzer, kUri, 0, 100, nullptr, std::chrono::milliseconds(0), false)
              .size() == 2);
}

TEST_CASE("argument hints: an unsaved change in another open file is seen", "[inlay][arguments]") {
    const std::string use = "class c; lib_c h; function void f(); h.go(«first:»1, «second:»2); "
                            "endfunction endclass\n";
    const std::string renamed = "class c; lib_c h; function void f(); h.go(«uno:»1, «dos:»2); "
                                "endfunction endclass\n";
    const std::string lib =
        "class lib_c; function void go(int first, int second); endfunction endclass\n";
    const ClosedFiles files({{"lib.sv", lib}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    const auto uri = files.uri("tb.sv");
    check_open(analyzer, use, uri);
    analyzer.open(files.uri("lib.sv"), lib);
    CHECK(shown(analyzer, uri, without_hints(use)) == use);
    analyzer.change(files.uri("lib.sv"), "class lib_c; function void go(int uno, int dos); "
                                         "endfunction endclass\n");
    analyzer.get_parsed_state(files.uri("lib.sv"), std::chrono::seconds(10));
    CHECK(shown(analyzer, uri, without_hints(renamed)) == renamed);
}

// ── Cost ─────────────────────────────────────────────────────────────────────

namespace {

/// Fastest of @p runs asking for the hints of a register model of @p registers
/// classes right after an edit, against the closed UVM.
double fastest_register_model_ms(int registers, int runs) {
    const ClosedFiles closed({{"uvm_pkg.sv", kUvm}});
    Analyzer analyzer;
    analyzer.set_extra_files(closed.paths);
    analyzer.wait_for_background_index_idle();
    std::string text = "package ral_pkg;\nimport uvm_pkg::*;\n";
    for (int i = 0; i < registers; ++i)
        text += "class reg_" + std::to_string(i) + " extends uvm_reg;\n"
                "  rand uvm_reg_field f" + std::to_string(i) + ";\n"
                "  function void build();\n"
                "    this.f" + std::to_string(i) +
                ".configure(this, 8, 0, \"RW\", 0, 8'h0, 1, 1, 0);\n"
                "    uvm_re_match(\"a*\", \"b\");\n"
                "  endfunction\nendclass\n";
    text += "endpackage\n";
    const auto uri = closed.uri("ral.sv");
    analyzer.open(uri, text);
    double fastest = 1e9;
    for (int run = 0; run < runs; ++run) {
        text += "\n";
        analyzer.change(uri, text);
        REQUIRE(analyzer.get_parsed_state(uri, std::chrono::seconds(60)));
        const auto start = std::chrono::steady_clock::now();
        const auto hints = provide_inlay_hints(analyzer, uri, 0, INT_MAX - 1);
        fastest = std::min(fastest, std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - start)
                                        .count());
        REQUIRE(hints.size() == size_t(registers) * 10);
    }
    return fastest;
}

} // namespace

TEST_CASE("argument hints: a register model costs what its length does",
          "[inlay][arguments][scaling]") {
    constexpr int kSmall = 150, kLarge = 1200, kRuns = 5;
    const double small = fastest_register_model_ms(kSmall, kRuns);
    const double large = fastest_register_model_ms(kLarge, kRuns);
    std::cout << "\n[argument hint scaling] registers " << kSmall << " -> " << kLarge << ": "
              << small << " -> " << large << " ms (ratio " << large / small << ")\n";
    // 8 when each call costs the same; a walk of the file per call is 64.
    CHECK(large / small < 24.0);
}

// ── Reading a port list ──────────────────────────────────────────────────────

TEST_CASE("formal arguments: names and defaults of a port list", "[arguments]") {
    const auto read = [](std::string_view ports) {
        std::string out;
        const auto formals = formal_arguments(ports);
        if (!formals)
            return std::string("unknown");
        for (const auto& formal : *formals)
            out += formal.name + (formal.has_default ? "= " : " ");
        return out;
    };
    CHECK(read("") == "");
    CHECK(read("()") == "");
    CHECK(read("( )") == "");
    CHECK(read("(int a, b)") == "a b ");
    CHECK(read("(const ref bit [7:0] data[$], input my_c #(int, 3) h = null)") == "data h= ");
    CHECK(read("(string s = \"a, b) = \\\" c\", int n = f(1, 2))") == "s= n= ");
    CHECK(read("(int a, // first, or not\n int b /* , c */)") == "a b ");
    CHECK(read("(int q[string][3:0])") == "q ");
    CHECK(read("(int a, \\odd-name )") == "unknown");
    CHECK(read("(int a, )") == "unknown");
    CHECK(read("(int a") == "unknown");
    CHECK(read("(int a /* open)") == "unknown");
    CHECK(read("(string s = \"open)") == "unknown");
    CHECK(read("(int a])") == "unknown");
    CHECK(read("(int a[(])") == "unknown");

    const auto of_signature = [](std::string_view signature) {
        const auto formals = formal_arguments_of_signature(signature, "f");
        return formals ? (int)formals->size() : -1;
    };
    CHECK(of_signature("```\nfunction int f(\n    int a,\n    int b\n)\n```") == 2);
    CHECK(of_signature("```\ntask f()\n```") == 0);
    CHECK(of_signature("```\ntask f\n```") == 0);
    CHECK(of_signature("```\ntask g(int a)\n```") == -1);
    CHECK(of_signature("```\ntask f(\n    int a, // x,\n    y\n)\n```") == -1);
}
