// Parameter names on the calls of class code (#65).
//
// A fixture is the source as the editor shows it, each hint written as
// «name:» where it is drawn.  The hints are taken out, the rest is opened, and
// what the server answers is put back: the two texts must be equal, so a hint
// too many fails as well as one too few.
#include "analyzer.hpp"
#include "features/inlay_hints.hpp"
#include "features/signature_help.hpp"
#include "formal_arguments.hpp"
#include "scaling.hpp"
#include "string_utils.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <climits>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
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
      if (!uvm_config_db#(virtual bus_if)::get(this, "", "vif", vif)) return;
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
      uvm_config_db#(int)::set(null, "uvm_test_top.*", "depth", 8);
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
      ctrl.write(status, «value:»'h1, UVM_BACKDOOR, , this);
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

TEST_CASE("argument hints: a base class nobody declares leaves what the package has",
          "[inlay][arguments]") {
    check(R"(
package p;
  function void mix(int own_a, int own_b); endfunction
  class c extends unknown_c;
    function void own(int first, int second); endfunction
    function void f();
      mix(«own_a:»1, «own_b:»2);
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
  class c; function void f(); mix(«own_a:»1, «own_b:»2); endfunction endclass
endmodule
)");
    }
    SECTION("the outer class's") {
        check(lib + R"(
package p;
  import lib_pkg::*;
  class outer;
    static function void mix(int own_a, int own_b); endfunction
    class inner; function void f(); mix(«own_a:»1, «own_b:»2); endfunction endclass
  endclass
endpackage
)");
    }
    SECTION("the compilation unit's") {
        check(lib + R"(
import lib_pkg::*;
function void mix(int own_a, int own_b); endfunction
class c; function void f(); mix(«own_a:»1, «own_b:»2); other(«lib_a:»1, «lib_b:»2); endfunction endclass
)");
    }
    SECTION("an import in the method") {
        check(lib + R"(
package p;
  function void mix(int own_a, int own_b); endfunction
  class c;
    function void e(); mix(«own_a:»1, «own_b:»2); endfunction
    function void f(); import lib_pkg::*; mix(«lib_a:»1, «lib_b:»2); endfunction
    function void g(); mix(«own_a:»1, «own_b:»2); endfunction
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

TEST_CASE("argument hints: a static call names the class of its package", "[inlay][arguments]") {
    const std::string packages = R"(
package vip_a;
  class cfg; static function int make(int lanes, int speed); return 0; endfunction static cfg shared; endclass
  class pool #(type T = int); static function int make(int depth, int width); return 0; endfunction endclass
endpackage
package vip_b;
  class cfg; static function int make(int timeout, int limit); return 0; endfunction static cfg shared; endclass
  cfg global_cfg;
  class pool #(type T = int); static function int make(int first, int last); return 0; endfunction endclass
endpackage
package both; import vip_b::*; export vip_b::*; endpackage
)";
    const std::string uses = R"(
package user;
  class u;
    function void f();
      void'(vip_a::cfg::make(«lanes:»1, «speed:»2));
      void'(vip_b::cfg::make(«timeout:»1, «limit:»2));
      void'(vip_a::pool #(int)::make(«depth:»1, «width:»2));
      void'(vip_b::pool #(int)::make(«first:»1, «last:»2));
      void'(vip_a::cfg::shared.make(«lanes:»1, «speed:»2));
      void'(vip_b::cfg::shared.make(«timeout:»1, «limit:»2));
      void'(vip_b::global_cfg.make(«timeout:»1, «limit:»2));
      void'(cfg::make(1, 2));
    endfunction
  endclass
endpackage
package importer;
  import vip_b::*;
  class u;
    function void f();
      void'(cfg::make(«timeout:»1, «limit:»2));
      void'(pool #(int)::make(«first:»1, «last:»2));
    endfunction
  endclass
endpackage
package through;
  import both::*;
  class u;
    function void f(); void'(cfg::make(«timeout:»1, «limit:»2)); endfunction
  endclass
endpackage
package own;
  import vip_a::*;
  class cfg extends vip_b::cfg;
    function void f();
      void'(make(«timeout:»1, «limit:»2));
      void'(cfg::make(«timeout:»1, «limit:»2));
      void'(super.make(«timeout:»1, «limit:»2));
      void'(own::cfg::make(«timeout:»1, «limit:»2));
    endfunction
  endclass
endpackage
)";
    check(packages + uses);
    check_with({{"vips.sv", packages}}, uses);
    // Each package `include`s its classes, as most do.
    const std::string a = "class cfg; static function int make(int lanes, int speed); return 0; "
                          "endfunction endclass\n";
    const std::string b = "class cfg; static function int make(int timeout, int limit); return 0; "
                          "endfunction endclass\n";
    check_with({{"a/cfg.svh", a},
                {"b/cfg.svh", b},
                {"a/pkg.sv", "package vip_a;\n`include \"cfg.svh\"\nendpackage\n"},
                {"b/pkg.sv", "package vip_b;\n`include \"cfg.svh\"\nendpackage\n"}},
               R"(
package user;
  import vip_b::*;
  class u;
    function void f();
      void'(vip_a::cfg::make(«lanes:»1, «speed:»2));
      void'(vip_b::cfg::make(«timeout:»1, «limit:»2));
      void'(cfg::make(«timeout:»1, «limit:»2));
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: a static call through typedefs of the package's class",
          "[inlay][arguments]") {
    check(R"(
package pa;
  class reg_c #(type T = int); static function T create(string label, int depth); endfunction endclass
  class item; typedef reg_c #(item) type_id; static function void go(int a_len, int a_gap); endfunction endclass
endpackage
package pb;
  class fab_c #(type T = int); static function T create(string title, int width); endfunction endclass
  class item; typedef fab_c #(item) type_id; static function void go(int b_len, int b_gap); endfunction endclass
  class more extends item; endclass
  typedef item item_t;
endpackage
package user;
  typedef pb::item item_t;
  class u #(type OPEN = pa::item);
    typedef pa::item mine_t;
    function void f();
      void'(pa::item::type_id::create(«label:»"x", «depth:»2));
      void'(pb::item::type_id::create(«title:»"x", «width:»2));
      void'(pb::more::type_id::create(«title:»"x", «width:»2));
      void'(item_t::type_id::create(«title:»"x", «width:»2));
      void'(mine_t::type_id::create(«label:»"x", «depth:»2));
      item_t::go(«b_len:»1, «b_gap:»2);
      pb::item_t::go(«b_len:»1, «b_gap:»2);
      pb::more::go(«b_len:»1, «b_gap:»2);
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("definition, signature help: a static call names the class of its package",
          "[definition][signature][arguments]") {
    const std::string text = "class reg_c #(type T = int); static function int make(int r); endfunction endclass package pa;\n"
                             "  class cfg; static function int make(int a_len); endfunction typedef reg_c #(cfg) kind_t; endclass\n"
                             "endpackage\n"
                             "package pb;\n"
                             "  class cfg; static function int make(int b_len); endfunction typedef reg_c #(cfg) kind_t; endclass\n"
                             "  class more extends cfg; typedef reg_c #(more) kind_t; endclass\n"
                             "endpackage\n"
                             "class user; import pb::*;\n"
                             "  pb::more::kind_t k;\n"
                             "  int v = pb::cfg::make(1);\n"
                             "  int w = pa::cfg::make(1);\n"
                             "  int x = pb::more::make(1);\n"
                             "  int y = pb::more::kind_t::make(1);\n"
                             "endclass\n";
    Analyzer analyzer;
    analyzer.open(kUri, text);
    const auto defined_at = [&](int line, const std::string& name) {
        std::istringstream lines(text);
        std::string content;
        for (int i = 0; i <= line; ++i)
            std::getline(lines, content);
        const auto found = analyzer.definition_of(kUri, line, (int)content.find(name) + 1);
        return found ? found->line : -1;
    };
    CHECK(defined_at(8, "kind_t") == 5);
    CHECK(defined_at(12, "kind_t") == 5); // not the one of its base
    CHECK(defined_at(9, "make") == 4);
    CHECK(defined_at(10, "make") == 1);
    CHECK(defined_at(11, "make") == 4);
    const auto label = [&](int line, int column) {
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = kUri;
        params.position = lsPosition(line, column);
        const auto help = provide_signature_help(analyzer, params);
        return help && !help->signatures.empty() ? help->signatures.front().label : std::string{};
    };
    CHECK(label(9, 24).find("b_len") != std::string::npos);
    CHECK(label(10, 24).find("a_len") != std::string::npos);
    CHECK(label(11, 25).find("b_len") != std::string::npos);
}

const std::string kItems = R"(
package lib;
  class item; virtual function void load(int addr, int data); endfunction
    static function void make(int lo, int hi); endfunction endclass
  class other; function void load(int x_pos, int y_pos); endfunction endclass
  class box #(type T = item); T t; function T get(); return t; endfunction endclass
  class drv #(type REQ = item, type RSP = REQ);
    REQ req; RSP rsp; REQ q[$]; box #(REQ) boxed; box #(box #(RSP)) deep;
    typedef REQ req_t; typedef box #(REQ) box_t;
    req_t typed; box_t tbox;
  endclass
endpackage
)";

TEST_CASE("argument hints: an inherited type parameter is what `extends` gives",
          "[inlay][arguments]") {
    const std::string uses = R"(
package tb;
  import lib::*;
  class wr extends lib::item; virtual function void load(int data, int addr); endfunction
    static function void make(int hi, int lo); endfunction endclass
  class wdrv extends drv #(wr);
    REQ copy; RSP answer; req_t other_name; box #(REQ) mine; box_t theirs;
    function void f(REQ arg);
      REQ here; req_t there; box #(RSP) near;
      req.load(«data:»1, «addr:»2); rsp.load(«data:»1, «addr:»2); q[0].load(«data:»1, «addr:»2);
      typed.load(«data:»1, «addr:»2); boxed.t.load(«data:»1, «addr:»2); tbox.t.load(«data:»1, «addr:»2);
      deep.t.t.load(«data:»1, «addr:»2);
      copy.load(«data:»1, «addr:»2); answer.load(«data:»1, «addr:»2); other_name.load(«data:»1, «addr:»2);
      mine.t.load(«data:»1, «addr:»2); theirs.t.load(«data:»1, «addr:»2);
      arg.load(«data:»1, «addr:»2); here.load(«data:»1, «addr:»2); there.load(«data:»1, «addr:»2);
      near.t.load(«data:»1, «addr:»2);
      REQ::make(«hi:»1, «lo:»2); req_t::make(«hi:»1, «lo:»2);
    endfunction
  endclass
  class mid #(type A = item, type B = other) extends drv #(.RSP(A), .REQ(B)); endclass
  class far extends mid #(wr);
    REQ copy; RSP answer;
    function void f();
      req.load(«x_pos:»1, «y_pos:»2); rsp.load(«data:»1, «addr:»2); deep.t.t.load(«data:»1, «addr:»2);
      copy.load(«x_pos:»1, «y_pos:»2); answer.load(«data:»1, «addr:»2);
    endfunction
  endclass
  class farther extends far;
    RSP last;
    function void f(); last.load(«data:»1, «addr:»2); boxed.t.load(«x_pos:»1, «y_pos:»2); endfunction
  endclass
  class plain extends drv;
    REQ copy;
    function void f(); copy.load(«addr:»1, «data:»2); endfunction
  endclass
  class env;
    wdrv w; far r; drv #(wr) g; drv #(.RSP(wr)) n; typedef drv #(wr) drv_t; drv_t t;
    function void f();
      w.req.load(«data:»1, «addr:»2); w.typed.load(«data:»1, «addr:»2); w.copy.load(«data:»1, «addr:»2);
      w.tbox.t.load(«data:»1, «addr:»2); r.answer.load(«data:»1, «addr:»2);
      g.typed.load(«data:»1, «addr:»2); g.boxed.t.load(«data:»1, «addr:»2); t.typed.load(«data:»1, «addr:»2);
      n.req.load(«addr:»1, «data:»2); n.rsp.load(«data:»1, «addr:»2);
    endfunction
  endclass
  class mixin #(type BASE = item) extends BASE;
    function void f(); load(«addr:»1, «data:»2); endfunction
  endclass
  class mixed extends mixin #(wr);
    function void f(); load(«data:»1, «addr:»2); super.load(«data:»1, «addr:»2); BASE::make(«hi:»1, «lo:»2); endfunction
  endclass
endpackage
)";
    check(kItems + uses);
    check_with({{"lib.sv", kItems}}, uses);
}

TEST_CASE("argument hints: a type means what it means where it is written",
          "[inlay][arguments]") {
    const std::string packages = R"(
package deep;
  class item; function void load(int d_one, int d_two); endfunction endclass
  class leaf; function void load(int l_one, int l_two); endfunction endclass
endpackage
package vip;
  import deep::leaf;
  class item; function void load(int v_one, int v_two); endfunction endclass
  class drv #(type REQ = item); REQ req; item own; leaf far; typedef item item_t; item_t typed; endclass
endpackage
)";
    const std::string uses = R"(
package tb;
  import vip::*;
  class item; function void load(int t_one, int t_two); endfunction endclass
  class leaf; function void load(int u_one, int u_two); endfunction endclass
  class wdrv extends vip::drv #(item);
    REQ copy; item_t inherited;
    function void f();
      req.load(«t_one:»1, «t_two:»2); copy.load(«t_one:»1, «t_two:»2);
      own.load(«v_one:»1, «v_two:»2); typed.load(«v_one:»1, «v_two:»2); inherited.load(«v_one:»1, «v_two:»2);
      far.load(«l_one:»1, «l_two:»2);
    endfunction
  endclass
  class dflt extends vip::drv;
    REQ copy;
    function void f(); req.load(«v_one:»1, «v_two:»2); copy.load(«v_one:»1, «v_two:»2); endfunction
  endclass
endpackage
)";
    check(packages + uses);
    check_with({{"vip.sv", packages}}, uses);
}

namespace {
// Two vendors, each with a class `agent` over one base.
const std::string kBasePackage = R"(package base_pkg;
  class bcfg;
    function new(int bn_a = 0, int bn_b = 0); endfunction
    function int set(int bc_a, int bc_b); return 0; endfunction
    static function int mk(int bm_a, int bm_b); return 0; endfunction
  endclass
  class base_agent; typedef bcfg cfg_t; endclass
endpackage
)";
const std::string kVendorConfig = R"(  class acfg extends bcfg;
    function new(int an_a = 0, int an_b = 0); endfunction
    function int set(int ac_a, int ac_b); return 0; endfunction
    static function int mk(int am_a, int am_b); return 0; endfunction
  endclass
)";
const std::string kInheritedTypedef = R"(package vip_b;
  import base_pkg::*;
  class agent extends base_agent;
    cfg_t field;
    function void run();
      cfg_t c;
      void'(c.set(«bc_a:»1, «bc_b:»2));
      void'(cfg_t::mk(«bm_a:»1, «bm_b:»2));
      c = new(«bn_a:»1, «bn_b:»2);
      void'(field.set(«bc_a:»1, «bc_b:»2));
    endfunction
  endclass
endpackage
package third;
  class more extends vip_b::agent;
    cfg_t m;
    function void run();
      void'(m.set(«bc_a:»1, «bc_b:»2));
      void'(field.set(«bc_a:»1, «bc_b:»2));
      void'(vip_b::agent::cfg_t::mk(«bm_a:»1, «bm_b:»2));
    endfunction
  endclass
endpackage
)";
} // namespace

TEST_CASE("argument hints: an inherited typedef is not another class's of the same name",
          "[inlay][arguments]") {
    const auto shown_beside = [](const std::string& vendor) {
        const ClosedFiles files({{"base.sv", kBasePackage}, {"vip_a.sv", vendor}});
        Analyzer analyzer;
        analyzer.set_extra_files(files.paths);
        analyzer.wait_for_background_index_idle();
        check_open(analyzer, kInheritedTypedef, files.uri("vip_b.sv"));
        // With the other vendor's file open too.
        analyzer.open(files.uri("vip_a.sv"), vendor);
        CHECK(shown(analyzer, files.uri("vip_b.sv"), without_hints(kInheritedTypedef)) ==
              kInheritedTypedef);
    };
    const std::string head = "package vip_a;\n  import base_pkg::*;\n" + kVendorConfig;
    shown_beside(head + "  class agent extends base_agent; typedef acfg cfg_t; endclass\nendpackage\n");
    shown_beside(head + "  class agent; typedef acfg cfg_t; endclass\nendpackage\n");
}

TEST_CASE("argument hints: an inherited typedef beside one a macro writes", "[inlay][arguments]") {
    // The other vendor's typedef comes from a macro, so it stands in no file
    // that declares an `agent`.
    const ClosedFiles files(
        {{"base.sv", kBasePackage},
         {"macros.svh", "`define CFG(T) typedef T cfg_t;\nclass macros_in_here; endclass\n"},
         {"agent.svh", "class agent extends base_agent;\n  `CFG(acfg)\nendclass\n"},
         {"vip_a.sv", "`include \"macros.svh\"\npackage vip_a;\n  import base_pkg::*;\n" + kVendorConfig +
                          "`include \"agent.svh\"\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[0], files.paths[3]});
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("vip_b.sv"), without_hints(kInheritedTypedef));
    const auto text = shown(analyzer, files.uri("vip_b.sv"), without_hints(kInheritedTypedef));
    INFO(text);
    CHECK(text.find("«a") == std::string::npos); // right or nothing
    CHECK(text == kInheritedTypedef);
}

TEST_CASE("definition, signature help: an inherited typedef is not another class's",
          "[definition][signature][arguments]") {
    const std::string vendor = "package vip_a;\n  import base_pkg::*;\n" + kVendorConfig +
                               "  class agent extends base_agent; typedef acfg cfg_t; endclass\nendpackage\n";
    const ClosedFiles files({{"base.sv", kBasePackage}, {"vip_a.sv", vendor}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    const auto text = without_hints(kInheritedTypedef);
    analyzer.open(files.uri("vip_b.sv"), text);
    std::istringstream lines(text);
    std::string content;
    int asked = 0;
    for (int line = 0; std::getline(lines, content); ++line) {
        for (const std::string call : {".set(", "::mk("}) {
            const auto at = content.find(call);
            if (at == std::string::npos)
                continue;
            INFO(content);
            const int name = (int)at + (call[0] == '.' ? 1 : 2);
            const auto found = analyzer.definition_of(files.uri("vip_b.sv"), line, name);
            REQUIRE(found.has_value());
            CHECK(found->uri == files.uri("base.sv"));
            lsTextDocumentPositionParams params;
            params.textDocument.uri.raw_uri_ = files.uri("vip_b.sv");
            params.position = lsPosition(line, (int)(at + call.size()));
            const auto help = provide_signature_help(analyzer, params);
            REQUIRE(help.has_value());
            REQUIRE_FALSE(help->signatures.empty());
            CHECK(help->signatures.front().label.find("int b") != std::string::npos);
            ++asked;
        }
    }
    CHECK(asked == 6);
}

TEST_CASE("argument hints: tasks of a virtual interface", "[inlay][arguments]") {
    const std::string bus = R"(interface bus_if #(int W = 8)(input logic clk);
  task drive(input int b_addr, input int b_data); endtask
  function int peek(int b_index, int b_bank); return 0; endfunction
endinterface
)";
    const auto use = [](const std::string& a, const std::string& b) {
        return "package user;\n  class cfg_c; virtual bus_if #(16) vif; endclass\n"
               "  class c #(type V = virtual bus_if);\n    virtual bus_if bus; cfg_c cfg;\n    task run();\n"
               "      bus.drive(" + a + "1, " + b + "2);\n      cfg.vif.drive(" + a + "1, " + b + "2);\n"
               "      bus.nothing(1, 2);\n    endtask\n  endclass\nendpackage\n";
    };
    const auto named = use("«b_addr:»", "«b_data:»");
    const auto none = use("", "");
    const auto with_files = [](std::vector<std::pair<std::string, std::string>> texts,
                               const std::string& expected) {
        const ClosedFiles files(std::move(texts));
        Analyzer analyzer;
        analyzer.set_extra_files(files.paths);
        analyzer.wait_for_background_index_idle();
        check_open(analyzer, expected, files.uri("use.sv"));
    };
    with_files({{"bus.sv", bus}}, named);
    check(bus + named);
    const ClosedFiles files({{"bus.sv", bus}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("bus.sv"), "// one\n// two\n" + bus);
    check_open(analyzer, named, files.uri("use.sv"));
    // Or its arguments renamed.
    Analyzer renamed;
    renamed.set_extra_files(files.paths);
    renamed.wait_for_background_index_idle();
    auto edited = bus;
    edited.replace(edited.find("b_addr"), 6, "c_addr");
    renamed.open(files.uri("bus.sv"), edited);
    check_open(renamed, use("«c_addr:»", "«b_data:»"), files.uri("use.sv"));
    // Two interfaces of the name, or a class of it: the nearest, and a class is no
    // interface.
    with_files({{"bus.sv", bus}, {"other.sv", "interface bus_if;\n\n  task drive(int o_a, int o_b); endtask\nendinterface\n"}},
               named);
    with_files({{"bus.sv", bus}, {"cls.sv", "package q; class bus_if; endclass endpackage\n"}}, named);
    with_files({{"bus.sv", bus},
                {"cls.sv", "package q; class bus_if; endclass endpackage\n"
                           "package r; class bus_if; endclass endpackage\n"}},
               named);
}

TEST_CASE("argument hints: a class's own struct hides a typedef of its base", "[inlay][arguments]") {
    check(R"(package p;
  class cfg; function void go(int c_len, int c_gap); endfunction endclass
  class base; typedef cfg item_t; endclass
  class same extends base; item_t i; function void f(); i.go(«c_len:»1, «c_gap:»2); endfunction endclass
  class own extends base;
    typedef struct { int x; } item_t;
    item_t i;
    function void f(); i.go(1, 2); endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: nested classes of one name in two classes of one name",
          "[inlay][arguments]") {
    const auto vendor = [](const std::string& p) {
        return "package vip_" + p + ";\n  class agent;\n    class node; function void go(int " + p +
               "_len, int " + p + "_gap); endfunction endclass\n    typedef node node_t;\n    node n;\n"
               "  endclass\nendpackage\n";
    };
    const std::string use = R"(package user;
  class c;
    vip_a::agent a; vip_a::agent::node an; vip_a::agent::node_t at;
    vip_b::agent b; vip_b::agent::node bn; vip_b::agent::node_t bt;
    function void f();
      a.n.go(«a_len:»1, «a_gap:»2); an.go(«a_len:»1, «a_gap:»2); at.go(«a_len:»1, «a_gap:»2);
      b.n.go(«b_len:»1, «b_gap:»2); bn.go(«b_len:»1, «b_gap:»2); bt.go(«b_len:»1, «b_gap:»2);
    endfunction
  endclass
endpackage
)";
    const ClosedFiles files({{"a.sv", vendor("a")}, {"b.sv", vendor("b")}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, use, files.uri("use.sv"));
    check(vendor("a") + vendor("b") + use); // all in one file
}

TEST_CASE("argument hints: the `type_id` a macro writes, seen by two indexes", "[inlay][arguments]") {
    // The open header and the package that includes it both know the typedef,
    // and need not spell it the same way.
    const std::string item = "class item extends base_item;\n  `UTILS(item)\nendclass\n";
    const ClosedFiles files(
        {{"macros.svh", "`define UTILS(T) `M_UTILS(T,T)\n"
                        "`define M_UTILS(T,S) \\\n  typedef reg_c #(T,`\"S`\") type_id; \\\n"
                        "  static function type_id get_type(); return type_id::get(); endfunction\n"},
         {"pkg.sv", "`include \"macros.svh\"\npackage lib;\n"
                    "class reg_c #(type T = int, string N = \"\");\n"
                    "  static function T create(string label, int depth); endfunction\nendclass\n"
                    "class base_item; endclass\n`include \"item.svh\"\n`include \"use.svh\"\nendpackage\n"},
         {"item.svh", item},
         {"use.svh", "class c; endclass\n"}});
    const std::string use = "class c;\n  function void f();\n"
                            "    item i = item::type_id::create(«label:»\"i\", «depth:»2);\n"
                            "  endfunction\nendclass\n";
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[1]});
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("item.svh"), item);
    analyzer.open(files.uri("macros.svh"), "`define UTILS(T) `M_UTILS(T,T)\n"
                        "`define M_UTILS(T,S) \\\n  typedef reg_c #(T,`\"S`\") type_id; \\\n"
                        "  static function type_id get_type(); return type_id::get(); endfunction\n");
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, use, files.uri("use.svh"));
}

TEST_CASE("definition: the `type_id` a macro writes, not the one of the base", "[definition][arguments]") {
    const ClosedFiles files(
        {{"macros.svh", "`define UTILS(T) \\\n  typedef reg_c #(T) type_id;\n"},
         {"pkg.sv", "`include \"macros.svh\"\npackage lib;\n"
                    "class reg_c #(type T = int); static function T create(string label); endfunction endclass\n"
                    "`include \"comp.svh\"\n`include \"part.svh\"\nendpackage\n"},
         {"comp.svh", "class comp; typedef reg_c #(comp) type_id; endclass\n"},
         {"part.svh", "class part extends comp;\n  `UTILS(part)\nendclass\n"}});
    const std::string use = "class c; lib::part h;\n  function void f(); h = lib::part::type_id::create(\"h\");"
                            " endfunction\nendclass\n";
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[1]});
    analyzer.wait_for_background_index_idle();
    analyzer.open(kUri, use);
    const auto found =
        analyzer.definition_of(kUri, 1, (int)std::string("  function void f(); h = lib::part::ty").size());
    REQUIRE(found.has_value());
    CHECK(found->uri == files.uri("macros.svh"));
}

TEST_CASE("definition: X::type_id::create with the file of X open too", "[definition][signature][arguments]") {
    // As UVM writes it: the base has a `type_id` of its own, with another
    // `create`, which is what is found when that of the class itself is not.
    const std::string item = "class item extends base_item;\n  `UTILS(item)\nendclass\n";
    const std::string macros = "`define UTILS(T) `M_UTILS(T,T)\n"
                               "`define M_UTILS(T,S) \\\n  typedef reg_c #(T,`\"S`\") type_id; \\\n"
                               "  static function type_id get_type(); return type_id::get(); endfunction\n"
                               "`define NAMED_UTILS(T) `M_UTILS(T,other)\n";
    const std::string use = "class seq;\n  function void f();\n"
                            "    item i = item::type_id::create(\"i\", 2);\n"
                            "  endfunction\nendclass\n";
    const ClosedFiles files(
        {{"macros.svh", macros},
         {"lib.sv", "`include \"macros.svh\"\npackage lib;\n"
                    "class reg_c #(type T = int, string N = \"\");\n"
                    "  static function T create(string label, int depth); endfunction\nendclass\n"
                    "class abs_c #(type T = int); static function T create(string other); endfunction endclass\n"
                    "class base_item; typedef abs_c #(base_item) type_id; endclass\n"
                    "endpackage\n"},
         {"agent_pkg.sv", "`include \"macros.svh\"\npackage agent_pkg;\nimport lib::*;\n"
                          "`include \"item.svh\"\n`include \"seq.svh\"\nendpackage\n"},
         {"item.svh", item},
         {"seq.svh", use}});
    const auto check = [&](Analyzer& analyzer) {
        const auto uri = files.uri("seq.svh");
        const std::string line = "    item i = item::type_id::cr";
        const auto found = analyzer.definition_of(uri, 2, (int)line.size());
        REQUIRE(found.has_value());
        CHECK(found->uri == files.uri("lib.sv"));
        CHECK(found->line == 3);
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position.line = 2;
        params.position.character = (int)(line + "eate(").size();
        const auto help = provide_signature_help(analyzer, params);
        REQUIRE(help.has_value());
        REQUIRE(help->signatures.size() == 1);
        CHECK(help->signatures[0].label.find("depth") != std::string::npos);
    };
    // The package alone in the filelist, then its headers too.
    const bool listed = GENERATE(false, true);
    CAPTURE(listed);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    std::vector<std::string> filelist{files.paths[1], files.paths[2]};
    if (listed)
        filelist.push_back(files.paths[3]);
    analyzer.set_extra_files(filelist);
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("seq.svh"), use);
    analyzer.wait_for_background_index_idle();
    check(analyzer);
    analyzer.open(files.uri("item.svh"), item);
    check(analyzer);
    // The buffer gets the macros of the package that includes it.  Both know the
    // `type_id` then, and do not space its type alike.
    analyzer.reparse_open_headers_missing_includer();
    analyzer.wait_for_background_index_idle();
    check(analyzer);
    check_open(analyzer,
               "class seq;\n  function void f();\n"
               "    item i = item::type_id::create(«label:»\"i\", «depth:»2);\n"
               "  endfunction\nendclass\n",
               files.uri("seq.svh"));
    // An edit not saved yet: now the two really differ.
    auto edited = item;
    edited.replace(edited.find("`UTILS"), 6, "`NAMED_UTILS");
    analyzer.open(files.uri("item.svh"), edited);
    check(analyzer);
    analyzer.close(files.uri("item.svh"));
    analyzer.wait_for_background_index_idle();
    check(analyzer);
}

TEST_CASE("definition: p_sequencer.x with the base sequence and the sequencer open", "[definition][signature][arguments]") {
    // `p_sequencer` is written by a macro into the base class.  Parsed alone,
    // the header of that class does not know the macro, and once it has been
    // open the index may hold what such a parse saw.
    const std::string base = "class base_seq extends lib_seq;\n  `DECLARE_P(top_sqr)\n  int other;\nendclass\n";
    const std::string sqr = "class sub_sqr; endclass\nclass top_sqr;\n  sub_sqr read_h;\n"
                            "  function void go(int p_len, int p_gap); endfunction\nendclass\n"
                            "class new_sqr;\n  sub_sqr read_h;\n"
                            "  function void go(int n_len, int n_gap); endfunction\nendclass\n";
    const std::string use = "class seq extends base_seq;\n  function void f();\n"
                            "    start(p_sequencer.read_h);\n    p_sequencer.go(1, 2);\n"
                            "  endfunction\nendclass\n";
    const ClosedFiles files(
        {{"macros.svh", "`define DECLARE_P(T) \\\n  T p_sequencer; \\\n"
                        "  virtual function void m_set(); endfunction\n"},
         {"lib.sv", "package lib;\nclass sub_base; endclass\nclass lib_seq;\n"
                    "  function void start(sub_base s); endfunction\nendclass\nendpackage\n"},
         {"env_pkg.sv", "package env_pkg;\n`include \"sqr.svh\"\nendpackage\n"},
         {"base_pkg.sv", "`include \"macros.svh\"\npackage base_pkg;\nimport lib::*;\n"
                         "import env_pkg::*;\n`include \"base.svh\"\nendpackage\n"},
         {"seq_pkg.sv", "package seq_pkg;\nimport lib::*;\nimport env_pkg::*;\n"
                        "import base_pkg::*;\n`include \"seq.svh\"\nendpackage\n"},
         {"sqr.svh", sqr},
         {"base.svh", base},
         {"seq.svh", use}});
    const auto uri = files.uri("seq.svh");
    // @p line is where the sequencer's class starts, @p formal one of its `go`.
    const auto check = [&](Analyzer& analyzer, int line, const std::string& formal) {
        const auto found =
            analyzer.definition_of(uri, 2, (int)std::string("    start(p_sequencer.re").size());
        REQUIRE(found.has_value());
        CHECK(found->uri == files.uri("sqr.svh"));
        CHECK(found->line == line + 1);
        const auto method =
            analyzer.definition_of(uri, 3, (int)std::string("    p_sequencer.g").size());
        REQUIRE(method.has_value());
        CHECK(method->uri == files.uri("sqr.svh"));
        CHECK(method->line == line + 2);
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = uri;
        params.position.line = 3;
        params.position.character = (int)std::string("    p_sequencer.go(").size();
        const auto help = provide_signature_help(analyzer, params);
        REQUIRE(help.has_value());
        REQUIRE(help->signatures.size() == 1);
        CHECK(help->signatures[0].label.find(formal) != std::string::npos);
    };
    // Waits for the parse of a buffer, which is not the publishing of its index.
    const auto open = [&](Analyzer& analyzer, const char* name, const std::string& text) {
        analyzer.open(files.uri(name), text);
        analyzer.definition_of(files.uri(name), 0, 0);
        analyzer.reparse_open_headers_missing_includer();
        analyzer.definition_of(files.uri(name), 0, 0);
    };
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    // The packages alone in the filelist, then the base's header too: its own
    // shard then comes before the package's.
    const bool listed = GENERATE(false, true);
    CAPTURE(listed);
    std::vector<std::string> filelist{files.paths[1], files.paths[2], files.paths[3],
                                      files.paths[4]};
    if (listed)
        filelist.push_back(files.paths[6]);
    analyzer.set_extra_files(filelist);
    analyzer.wait_for_background_index_idle();
    open(analyzer, "seq.svh", use);
    check(analyzer, 1, "p_gap");
    // Closed before it got the macros: only the package's copy has the member.
    analyzer.open(files.uri("base.svh"), base);
    analyzer.definition_of(files.uri("base.svh"), 0, 0);
    analyzer.wait_for_background_index_idle();
    analyzer.close(files.uri("base.svh"));
    analyzer.wait_for_background_index_idle();
    {
        INFO("closed without its macros");
        check(analyzer, 1, "p_gap");
    }
    open(analyzer, "base.svh", base);
    open(analyzer, "sqr.svh", sqr);
    analyzer.wait_for_background_index_idle();
    check(analyzer, 1, "p_gap");
    analyzer.close(files.uri("base.svh"));
    analyzer.close(files.uri("sqr.svh"));
    analyzer.wait_for_background_index_idle();
    {
        INFO("closed again");
        check(analyzer, 1, "p_gap");
    }
    // From here on the published index stays as the closing left it.
    analyzer.set_project_index_publish_debounce_ms(600000);
    open(analyzer, "base.svh", base);
    open(analyzer, "sqr.svh", sqr);
    {
        INFO("open again");
        check(analyzer, 1, "p_gap");
    }
    auto edited = base;
    edited.replace(edited.find("top_sqr"), 7, "new_sqr");
    open(analyzer, "base.svh", edited);
    {
        INFO("edited, not saved");
        check(analyzer, 5, "n_gap");
    }
}

TEST_CASE("definition: a macro's member of a closed header indexed without the macro", "[definition][signature][arguments]") {
    // The header parses without an error on its own, so its shard is of that
    // parse and has no `p_sequencer`.  Only the package's copy, which comes
    // after it, does.  The header is the nearer of the two to the caller, so the
    // lookup by name does not find it either.
    const std::string base = "class base_seq;\n`ifdef DECLARE_P\n  `DECLARE_P(top_sqr)\n`endif\nendclass\n";
    const std::string use = "class seq extends base_seq;\n  function void f();\n"
                            "    p_sequencer.go(1, 2);\n  endfunction\nendclass\n";
    const ClosedFiles files(
        {{"macros.svh", "`define DECLARE_P(T) T p_sequencer;\n"},
         {"base_pkg.sv", "`include \"macros.svh\"\npackage base_pkg;\n"
                         "class top_sqr; function void go(int p_len, int p_gap); endfunction endclass\n"
                         "`include \"seqs/base.svh\"\nendpackage\n"},
         {"seq_pkg.sv", "package seq_pkg;\nimport base_pkg::*;\n`include \"seqs/seq.svh\"\nendpackage\n"},
         {"seqs/base.svh", base},
         {"seqs/seq.svh", use}});
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({files.paths[1], files.paths[2]});
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("seqs/seq.svh"), use);
    analyzer.wait_for_background_index_idle();
    const std::string before = "    p_sequencer.go(";
    const auto found = analyzer.definition_of(files.uri("seqs/seq.svh"), 2, (int)before.size() - 2);
    REQUIRE(found.has_value());
    CHECK(found->uri == files.uri("base_pkg.sv"));
    CHECK(found->line == 2);
    lsTextDocumentPositionParams params;
    params.textDocument.uri.raw_uri_ = files.uri("seqs/seq.svh");
    params.position.line = 2;
    params.position.character = (int)before.size();
    const auto help = provide_signature_help(analyzer, params);
    REQUIRE(help.has_value());
    REQUIRE(help->signatures.size() == 1);
    CHECK(help->signatures[0].label.find("p_gap") != std::string::npos);
}

TEST_CASE("definition: what only the lookup by name finds is still found", "[definition][signature][arguments]") {
    // The package defines what the header asks for.  The header's own shard has
    // no `sqr` once it was parsed alone, and no macro writes it, so the class is
    // known and has no such member.
    const std::string base = "class base_seq;\n`ifdef WITH_SQR\n  top_sqr sqr;\n`endif\nendclass\n";
    const std::string use = "class seq extends base_pkg::base_seq;\n  function void f();\n"
                            "    sqr.go(1, 2);\n    sqr = new(1, 2);\n  endfunction\nendclass\n";
    const ClosedFiles files(
        {{"base_pkg.sv", "`define WITH_SQR\npackage base_pkg;\n"
                         "class top_sqr; function void go(int p_len, int p_gap); endfunction"
                         " function new(int n_len, int n_gap); endfunction endclass\n"
                         "`include \"base.svh\"\nendpackage\n"},
         {"seq_pkg.sv", "package seq_pkg;\n`include \"seq.svh\"\nendpackage\n"},
         {"base.svh", base},
         {"seq.svh", use}});
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_extra_files({files.paths[0], files.paths[1]});
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("base.svh"), base);
    analyzer.wait_for_background_index_idle();
    analyzer.close(files.uri("base.svh"));
    analyzer.open(files.uri("seq.svh"), use);
    analyzer.wait_for_background_index_idle();
    const auto found =
        analyzer.definition_of(files.uri("seq.svh"), 2, (int)std::string("    sqr.g").size());
    REQUIRE(found.has_value());
    CHECK(found->uri == files.uri("base_pkg.sv"));
    CHECK(found->line == 2);
    for (const auto& [line, before, formal] :
         {std::tuple{2, "    sqr.go(", "p_gap"}, std::tuple{3, "    sqr = new(", "n_gap"}}) {
        CAPTURE(line);
        lsTextDocumentPositionParams params;
        params.textDocument.uri.raw_uri_ = files.uri("seq.svh");
        params.position.line = line;
        params.position.character = (int)std::string(before).size();
        const auto help = provide_signature_help(analyzer, params);
        REQUIRE(help.has_value());
        REQUIRE(help->signatures.size() == 1);
        CHECK(help->signatures[0].label.find(formal) != std::string::npos);
    }
}

TEST_CASE("argument hints: a header open beside the file that uses it", "[inlay][arguments]") {
    // Alone it knows neither its package nor the macros that write its `new`.
    // The `new` of its base, which the header does show, is another one.
    const std::string header = "class part extends part_base;\n  `OBJECT_UTILS(part)\n"
                               "  function void go(int p_len, int p_gap); endfunction\nendclass\n";
    const ClosedFiles files(
        {{"part.svh", header},
         {"macros.svh", "`define OBJECT_UTILS(T) \\\n"
                        "  function new(int n_len, int n_gap); endfunction\n"},
         {"pkg.sv", "`include \"macros.svh\"\npackage lib;\n"
                    "  class reg_c #(type T = int); static function T create(string label, int depth);"
                    " endfunction endclass\n"
                    "  class part_base; function new(int b_len, int b_gap); endfunction endclass\n"
                    "`include \"part.svh\"\nendpackage\n"},
         {"far/part.svh", "class part; function void go(int f_len, int f_gap); endfunction endclass\n"},
         {"far/pkg.sv", "package lib;\n`include \"part.svh\"\nendpackage\n"}});
    const std::string use = R"(
package user;
  import lib::*;
  class c;
    part h;
    function void f();
      h = new(«n_len:»1, «n_gap:»2);
      h.go(«p_len:»1, «p_gap:»2);
    endfunction
  endclass
endpackage
)";
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[2], files.paths[4]}); // as a filelist: no headers
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, use, files.uri("tb.sv"));
    analyzer.open(files.uri("far/part.svh"), "class part; function void go(int f_len, int f_gap); endfunction endclass\n");
    analyzer.open(files.uri("part.svh"), header);
    analyzer.wait_for_background_index_idle();
    CHECK(shown(analyzer, files.uri("tb.sv"), without_hints(use)) == use);

    // An editor that restores its files opens them before the project is read.
    Analyzer restored;
    restored.open(files.uri("part.svh"), header);
    restored.open(files.uri("tb.sv"), without_hints(use));
    restored.wait_for_background_index_idle();
    restored.set_extra_files({files.paths[2], files.paths[4]});
    restored.wait_for_background_index_idle();
    CHECK(shown(restored, files.uri("tb.sv"), without_hints(use)) == use);
}

TEST_CASE("argument hints: an inherited nested class", "[inlay][arguments]") {
    check(R"(
package p;
  class outer; class node; function void go(int in_len, int in_gap); endfunction endclass node n; endclass
  class node; function void go(int out_len, int out_gap); endfunction endclass
  class outer2 extends outer;
    node w;
    function void f(); w.go(«in_len:»1, «in_gap:»2); n.go(«in_len:»1, «in_gap:»2); endfunction
  endclass
  class user;
    outer2 o; outer2::node s; node p;
    function void f(); o.w.go(«in_len:»1, «in_gap:»2); s.go(«in_len:»1, «in_gap:»2); p.go(«out_len:»1, «out_gap:»2); endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: names in an inline constraint are the object's", "[inlay][arguments]") {
    check(R"(
package p;
  class leaf_o; function int calc(int o_len, int o_gap); return 0; endfunction endclass
  class leaf_s; function int calc(int s_len, int s_gap); return 0; endfunction endclass
  class obj;
    rand int x; leaf_o cfg;
    function int calc(int obj_len, int obj_gap); return 0; endfunction
  endclass
  class seq;
    rand int x; leaf_s cfg; obj o;
    function int calc(int seq_len, int seq_gap); return 0; endfunction
    constraint c { x == calc(«seq_len:»1, «seq_gap:»2); }
    task f();
      int q[$], r[$], y;
      void'(o.randomize() with { x == calc(1, 2); x != cfg.calc(1, 2); x != this.calc(1, 2); });
      void'(o.randomize() with { x < local::calc(«seq_len:»1, «seq_gap:»2); x > local::cfg.calc(«s_len:»1, «s_gap:»2); });
      void'(o.randomize(x) with { x inside {[calc(1, 2):calc(3, 4)]}; });
      void'(o.randomize with { x == calc(1, 2); });
      void'(std::randomize(y) with { y == calc(«seq_len:»1, «seq_gap:»2); });
      void'(randomize() with { x == calc(«seq_len:»1, «seq_gap:»2); });
      void'(this.randomize() with { x == calc(«seq_len:»1, «seq_gap:»2); });
      r = q.find(it) with (it == calc(«seq_len:»1, «seq_gap:»2));
      y = calc(«seq_len:»1, «seq_gap:»2);
    endtask
  endclass
endpackage
)");
    check(R"(
`define DO_WITH(ITEM, CONSTRAINTS) begin void'(ITEM.randomize() with CONSTRAINTS); end
package p;
  class obj; function bit in_window(int first, int last); return 1; endfunction endclass
  class seq;
    obj req;
    function bit in_window(int base, int size); return 1; endfunction
    task body(); `DO_WITH(req, { in_window(0, 4096); }) endtask
  endclass
endpackage
)");
}

TEST_CASE("argument hints: calls every UVM user knows by heart get none", "[inlay][arguments]") {
    check_with({{"uvm_pkg.sv", kUvm}}, R"(
package p;
  import uvm_pkg::*;
  class c extends uvm_component;
    function void uvm_report_info(string id, string message, int verbosity = 0); endfunction
    function void show(int value, int radix, int width); endfunction
    function void f(int v);
      void'(uvm_config_db #(int)::get(this, "", "speed", v));
      uvm_config_db #(int)::set(null, "*", "speed", v + 1);
      uvm_pkg::uvm_config_db #(int)::set(null, "*", "speed", v + 1);
      uvm_report_info("ID", "text", 3);
      this.uvm_report_info("ID", "text", 3);
      show(«value:»3, UVM_HEX, «width:»4);
      show(«value:»3, uvm_pkg::UVM_HEX, «width:»4);
      set_report_severity_id_verbosity(«severity:»1, «id:»"ID", «verbosity:»2);
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: a method of what a static call returns", "[inlay][arguments]") {
    check(R"(
package u;
  class root; static function root get(); return null; endfunction
    function void set_timeout(int limit, bit overridable); endfunction endclass
  class one #(type T = root); static function T get(); return null; endfunction endclass
  class c;
    function void f();
      root::get().set_timeout(«limit:»1, «overridable:»0);
      u::root::get().set_timeout(«limit:»1, «overridable:»0);
      one #(root)::get().set_timeout(«limit:»1, «overridable:»0);
      nobody::get().set_timeout(1, 0);
      root::gone().set_timeout(1, 0);
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: two variables of one name whose scopes share a line",
          "[inlay][arguments]") {
    check(R"(
package p;
  class x_c; function void go(int x_len, int x_gap); endfunction endclass
  class y_c; function void go(int y_len, int y_gap); endfunction endclass
  class c;
    x_c m;
    function void f();
      x_c v;
      begin y_c v; end v.go(«x_len:»1, «x_gap:»2);
      begin y_c m; end m.go(«x_len:»1, «x_gap:»2);
      v.go(«x_len:»1, «x_gap:»2);
      begin
        y_c v;
        v.go(«y_len:»1, «y_gap:»2);
      end
      begin y_c w; w.go(«y_len:»1, «y_gap:»2); end
    endfunction
  endclass
endpackage
)");
}

TEST_CASE("argument hints: two ranges of one file in turn", "[inlay][arguments]") {
    const std::string text = "class c;\n"
                             "  function void go(int g_len, int g_gap); endfunction\n"
                             "  function void to(int t_len, int t_gap); endfunction\n"
                             "  function void f();\n"
                             "    go(1, 2);\n"
                             "    to(1, 2);\n"
                             "  endfunction\n"
                             "endclass\n";
    Analyzer analyzer;
    analyzer.open(kUri, text);
    const auto labels = [&](int first, int last) {
        std::string all;
        for (const auto& hint : provide_inlay_hints(analyzer, kUri, first, last, nullptr,
                                                    std::chrono::seconds(10)))
            all += hint.label;
        return all;
    };
    for (int round = 0; round < 2; ++round) {
        CHECK(labels(4, 4) == "g_len:g_gap:");
        CHECK(labels(5, 5) == "t_len:t_gap:");
        CHECK(labels(4, 5) == "g_len:g_gap:t_len:t_gap:");
    }
}

TEST_CASE("argument hints: a callee that is not known shows nothing", "[inlay][arguments]") {
    check(R"(
class other_c; task go(int first, int second); endtask function new(int a_id, int a_kind); endfunction endclass
interface clk_if; task apply_reset(int width, int gap = 0); endtask endinterface
class c;
  virtual clk_if vif;
  missing_c m;
  mailbox #(int) mbx;
  event ev;
  covergroup cg with function sample(int first, int second); endgroup
  function other_c get(int which, int how); return null; endfunction
  function new(); cg = new(1, 2); endfunction
  task run();
    vif.apply_reset(«width:»10, «gap:»2);
    m.go(1, 2);
    m = new(1, 2);
    undeclared.go(1, 2);
    undeclared(1, 2);
    mbx.put(1, 2);
    get(«which:»1, «how:»2).go(«first:»1, «second:»2);
    missing_pkg::go(1, 2);
    missing_c#(3)::go(1, 2);
  endtask
endclass
)");
}

TEST_CASE("argument hints: callees that need more than the name of a class", "[inlay][arguments]") {
    // Each of these showed nothing before the resolver was asked.
    check(R"(
package q;
  class r; function void set(int val, int bias); endfunction endclass
  r top;
endpackage
package p;
  import q::*;
  class act; function void go(int spd, int dir); endfunction endclass
  class cfg_t;
    act active; static cfg_t inst;
    function act get(); return active; endfunction
    function cfg_t me(); return this; endfunction
  endclass
  class outer #(type T = act);
    class nest extends T; function void own(int fst, int snd); endfunction endclass
  endclass
  class other; function void go(int wrong, int also); endfunction endclass
  class c extends outer #(act)::nest;
    cfg_t cfg; cfg_t arr[4];
    covergroup cg with function sample(int val, bit en); coverpoint val; endgroup
    function new(); cg = new; endfunction
    function void f();
      cg.sample(«val:»3, «en:»1);
      top.set(«val:»1, «bias:»2);
      cfg.get().go(«spd:»1, «dir:»2);
      arr[1].me().me().active.go(«spd:»1, «dir:»2);
      cfg_t::inst.active.go(«spd:»1, «dir:»2);
      super.go(«spd:»1, «dir:»2);
      own(«fst:»1, «snd:»2);
    endfunction
  endclass
endpackage
module m;
  import p::*;
  function automatic int calc(int left, int right); return 0; endfunction
  class d; function int f(); return calc(«left:»1, «right:»2); endfunction endclass
endmodule
)");
}

TEST_CASE("argument hints: a file that two packages include, or none", "[inlay][arguments]") {
    // Only one of the packages has the class; a file nothing includes yet sees
    // the only class of that name.
    const std::string use = "class c;\n  item h;\n"
                            "  function void f(); h.go(«len:»1, «gap:»2); endfunction\nendclass\n";
    const auto item = [](const std::string& package, const std::string& rest) {
        return "package " + package + ";\n" + rest + "endpackage\n";
    };
    const std::string cls = "class item; function void go(int len, int gap); endfunction endclass\n";
    const ClosedFiles files({{"a.sv", item("a", cls + "`include \"use.svh\"\n")},
                             {"b.sv", item("b", "`include \"use.svh\"\n")},
                             {"use.svh", without_hints(use)}});
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[0], files.paths[1]});
    analyzer.wait_for_background_index_idle();
    check_open(analyzer, use, files.uri("use.svh"));

    check_with({{"a.sv", item("a", cls)}}, use);
    const std::string wrong = "class item; function void go(int other, int one); endfunction endclass\n";
    check_with({{"a.sv", item("a", cls)}, {"b.sv", item("b", wrong)}}, without_hints(use));
}

TEST_CASE("argument hints: a header that two packages read differently", "[inlay][arguments]") {
    // The index has the first package's reading.
    const ClosedFiles files(
        {{"item.svh", "class item;\n`ifdef WITH_GO\n"
                      "  function void go(int len, int gap); endfunction\n`else\n"
                      "  function void go(int alt_len, int alt_gap); endfunction\n`endif\n"
                      "  function void both(int one, int other); endfunction\nendclass\n"},
         {"p.sv", "`define WITH_GO\npackage p;\n`include \"item.svh\"\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[1]});
    analyzer.wait_for_background_index_idle();
    check_open(analyzer,
               "`undef WITH_GO\npackage q;\n`include \"item.svh\"\nclass c;\n  item h;\n"
               "  function void f(); h.go(1, 2); h.both(«one:»1, «other:»2); endfunction\n"
               "endclass\nendpackage\n",
               files.uri("q.sv"));
}

TEST_CASE("argument hints: a macro of another file changes", "[inlay][arguments][rename]") {
    // What was read with the old definition must not answer for the new one: not
    // the hints once the background is done, and a rename at no time.
    const std::string use = "package q;\nclass c;\n  p::item h;\n"
                            "  function void f(); h.go(«len:»1, «gap:»2); endfunction\n"
                            "endclass\nendpackage\n";
    const auto definition = [](const std::string& what) { return "`define DECL(n) " + what + "\n"; };
    const auto first = definition("function void n(int len, int gap); endfunction");
    const ClosedFiles files({{"defs.svh", first},
                             {"item.sv", "package p;\nclass item;\n  `DECL(go)\nendclass\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    const auto uri = files.uri("use.sv"), defs = files.uri("defs.svh"), text = without_hints(use);
    analyzer.open(uri, text);
    analyzer.open(defs, first);
    const auto settled = [&] {
        shown(analyzer, uri, text);
        analyzer.wait_for_background_index_idle();
        return shown(analyzer, uri, text);
    };
    CHECK(settled() == use);
    const auto edits = [&] {
        std::string refusal;
        return analyzer.rename_locations(uri, 3, 23, "went", refusal).size();
    };
    CHECK(edits() == 2);

    analyzer.open(defs, definition("function void do_``n(int len, int gap); endfunction"));
    shown(analyzer, uri, text);
    CHECK(edits() == 0);
    CHECK(settled() == text);

    analyzer.open(defs, definition("function void n(int wide, int high); endfunction"));
    auto expected = use;
    expected.replace(expected.find("len"), 3, "wide");
    expected.replace(expected.find("gap"), 3, "high");
    CHECK(settled() == expected);

    analyzer.open(defs, first); // as it was
    CHECK(settled() == use);
    CHECK(edits() == 2);
    // The same text, a line further down.
    analyzer.open(defs, "\n" + first);
    CHECK(settled() == use);
}

TEST_CASE("argument hints: a macro header that only an open file includes changes on disk",
          "[inlay][arguments][rename]") {
    const std::string first = "`define DECL(n) function void n(int len, int gap); endfunction\n";
    const ClosedFiles files({{"defs.svh", first},
                             {"item.sv", "package p;\nclass item;\n  `DECL(go)\nendclass\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files({files.paths[1]});
    const auto uri = files.uri("use.sv");
    const std::string use = "package q;\nclass c;\n  p::item h;\n"
                            "  function void f(); h.go(«len:»1, «gap:»2); endfunction\n"
                            "endclass\nendpackage\n";
    const auto text = without_hints(use);
    analyzer.open(uri, text);
    analyzer.open(files.uri("scratch.sv"), "`include \"defs.svh\"\nmodule scratch; endmodule\n");
    const auto settled = [&] {
        analyzer.wait_for_background_index_idle();
        shown(analyzer, uri, text);
        analyzer.wait_for_background_index_idle();
        return shown(analyzer, uri, text);
    };
    CHECK(settled() == use);
    CHECK(analyzer.find_references(uri, 3, 23, true).size() == 2);

    std::ofstream(files.paths[0], std::ios::binary)
        << "`define DECL(n) function void do_``n(int len, int gap); endfunction\n";
    analyzer.refresh_changed_extra_files({files.uri("defs.svh")});
    CHECK(settled() == text);
    CHECK(analyzer.find_references(uri, 3, 23, true).size() < 2);
}

TEST_CASE("argument hints: a closed file whose expansion the parser gives up on is tried once",
          "[inlay][arguments]") {
    // Without the macro the file is a small one; with it, nested too deeply.
    const ClosedFiles files({{"defs.svh", "`define DEEP(n) int n = " + std::string(20000, '(') +
                                              "1" + std::string(20000, ')') + ";\n"},
                             {"deep.sv", "package p;\n  `DEEP(a)\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    const auto uri = files.uri("use.sv");
    const std::string use =
        "package q;\nclass c;\n  function void go(int len, int gap); endfunction\n"
        "  function void f(); go(«len:»1, «gap:»2); endfunction\nendclass\nendpackage\n";
    auto text = without_hints(use);
    analyzer.open(uri, text);
    analyzer.wait_for_background_index_idle();
    std::atomic<int> published{0};
    analyzer.set_project_index_publish_callback([&] { ++published; });
    // A client: it asks again whenever it is told that the hints may differ.
    const auto rounds = [&] {
        int asked = 0;
        for (int seen = -1; asked < 10 && seen != published; ++asked) {
            seen = published;
            shown(analyzer, uri, text);
            analyzer.wait_for_background_index_idle();
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // reported after idle
        }
        return asked;
    };
    CHECK(rounds() == 2);
    for (int edit = 0; edit < 3; ++edit) {
        analyzer.open(uri, text += "\n");
        CHECK(rounds() == 1);
    }
    CHECK(shown(analyzer, uri, text) == use + "\n\n\n");

    // A definition it can be read with is another try, made with the publish of
    // that definition: the first answer has it already.
    const int before = published;
    std::ofstream(files.paths[0], std::ios::binary) << "`define DEEP(n) int n;\n";
    analyzer.refresh_changed_extra_files({files.uri("defs.svh")});
    analyzer.wait_for_background_index_idle();
    // The index, and what was read again; both are reported after idle.
    for (int tries = 0; tries < 500 && published - before < 2; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(published - before == 2);
    CHECK(rounds() == 1);
}

TEST_CASE("argument hints: an open file whose expansion the parser gives up on is tried once",
          "[inlay][arguments]") {
    const ClosedFiles files({{"defs.svh", "`define DEEP(n) int n = " + std::string(20000, '(') +
                                              "1" + std::string(20000, ')') + ";\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    const auto uri = files.uri("use.sv");
    const std::string use = "package q;\n`DEEP(a)\nclass c;\n"
                            "  function void go(int len, int gap); endfunction\n"
                            "  function void f(); go(«len:»1, «gap:»2); endfunction\n"
                            "endclass\nendpackage\n";
    const auto text = without_hints(use);
    analyzer.open(uri, text);
    analyzer.wait_for_background_index_idle();
    std::ostringstream log;
    auto* const cerr = std::cerr.rdbuf(log.rdbuf());
    const auto first = shown(analyzer, uri, text);
    analyzer.open(files.uri("other.sv"), "module other; endmodule\n");
    const auto second = shown(analyzer, uri, text);
    std::cerr.rdbuf(cerr);
    CHECK(first == use);
    CHECK(second == use);
    size_t tries = 0;
    for (size_t at = 0; (at = log.str().find("cannot be read with its macros", at)) != std::string::npos; ++at)
        ++tries;
    CHECK(tries == 1);
}

TEST_CASE("argument hints: an edit that changes no macro expands nothing again",
          "[inlay][arguments]") {
    const std::string first = "`ifndef DEFS\n`define DEFS\n"
                              "`define DECL(n) function void n(int len, int gap); endfunction\n";
    const ClosedFiles files({{"defs.svh", first + "`endif\n"},
                             {"item.sv", "package p;\nclass item;\n  `DECL(go)\nendclass\nendpackage\n"}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    const auto uri = files.uri("use.sv"), defs = files.uri("defs.svh");
    const std::string text = "package q;\nclass c;\n  p::item h;\n"
                             "  function void f(); h.go(1, 2); endfunction\nendclass\nendpackage\n";
    analyzer.open(uri, text);
    analyzer.open(defs, first + "`endif\n");
    analyzer.wait_for_background_index_idle();
    std::atomic<int> published{0};
    analyzer.set_project_index_publish_callback([&] { ++published; });
    shown(analyzer, uri, text);
    analyzer.wait_for_background_index_idle();
    // Whether the hints after an edit had the background expand.  A publish is
    // reported after the index is idle, so one of the edit can come late.
    const auto expands = [&](const std::string& defines) {
        using namespace std::chrono_literals;
        for (int round = 0; round < 8; ++round) {
            analyzer.open(defs, defines + std::string(size_t(round), '\n'));
            analyzer.wait_for_background_index_idle();
            std::this_thread::sleep_for(20ms);
            published = 0;
            shown(analyzer, uri, text);
            analyzer.wait_for_background_index_idle();
            std::this_thread::sleep_for(20ms);
            if (published == 0)
                return false;
        }
        return true;
    };
    CHECK_FALSE(expands(first + "// more\n`endif\n"));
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
    old_style(«first:»1, «second:»2);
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

TEST_CASE("argument hints: classes that go round in circles", "[inlay][arguments]") {
    // Every class extends and parameterizes the others, so each name can be
    // looked up through all of them at every level.
    std::string text = "package p;\n";
    const std::string names = "abcdef";
    for (const char c : names) {
        text += std::string("class ") + c + " #(type T = a #(b #(c)), type U = T, type V = U) extends ";
        text += std::string(1, names[(c - 'a' + 1) % names.size()]) + " #(V, d #(T), U);\n";
        text += "  V h0; e #(T, U) h1; U::T h2;\n";
        text += "  function void f();\n    h0.go(1, 2); h1.h0.h2.go(1, 2); h2.h1.go(1, 2); go(1, 2);\n"
                "    T::V::go(1, 2); super.h0.go(1, 2); U::T::h0.go(1, 2);\n  endfunction\nendclass\n";
    }
    check(text + "endpackage\n");
}

TEST_CASE("argument hints: circles across files end", "[inlay][arguments]") {
    // Cut down from a random text that kept the server busy for good: each
    // level of the lookup asks for two more, and none is ever the end.
    const std::string first = "package s;\nimport p::*;\nclass c extends b #(a);\ntypedef b a;\n"
                              "endclass\nclass b extends c #(a);\ntypedef a #(c) b;\n";
    const std::string second = "package s;\nimport s::*;\nclass b #(type T = a::a) extends c::a;\n"
                               "function a::T f2(int x1y, int z1w); endfunction\n"
                               "function void go();\nh1 = new(1, 2);\nendclass\n"
                               "class a extends a::T;\ntypedef s::c T;\n";
    const ClosedFiles files({{"first.sv", first}, {"second.sv", second}});
    Analyzer analyzer;
    analyzer.set_extra_files(files.paths);
    analyzer.wait_for_background_index_idle();
    analyzer.open(files.uri("first.sv"), first);
    analyzer.open(files.uri("second.sv"), second);
    CHECK(shown(analyzer, files.uri("second.sv"), second) == second);
    CHECK(shown(analyzer, files.uri("first.sv"), first) == first);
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
  function void f(); p = new("p", «one_size:»3); endfunction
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

/// A register model of @p registers classes, open against the closed UVM.
struct RegisterModel {
    ClosedFiles closed{Files{{"uvm_pkg.sv", kUvm}}};
    Analyzer analyzer;
    size_t registers;
    std::string text = "package ral_pkg;\nimport uvm_pkg::*;\n";
    std::string uri = closed.uri("ral.sv");

    explicit RegisterModel(int count) : registers(size_t(count)) {
        analyzer.set_extra_files(closed.paths);
        analyzer.wait_for_background_index_idle();
        for (int i = 0; i < count; ++i)
            text += "class reg_" + std::to_string(i) +
                    " extends uvm_reg;\n"
                    "  rand uvm_reg_field f" +
                    std::to_string(i) +
                    ";\n"
                    "  function void build();\n"
                    "    this.f" +
                    std::to_string(i) +
                    ".configure(this, 8, 0, \"RW\", 0, 8'h0, 1, 1, 0);\n"
                    "    uvm_re_match(\"a*\", \"b\");\n"
                    "  endfunction\nendclass\n";
        text += "endpackage\n";
        analyzer.open(uri, text);
    }

    /// All its hints right after an edit.
    double hints_cost() {
        text += "\n";
        analyzer.change(uri, text);
        REQUIRE(analyzer.get_parsed_state(uri, std::chrono::seconds(60)));
        size_t hints = 0;
        const double cost = scaling::cost(
            [&] { hints = provide_inlay_hints(analyzer, uri, 0, INT_MAX - 1).size(); });
        REQUIRE(hints == registers * 10);
        return cost;
    }
};

} // namespace

TEST_CASE("argument hints: a register model costs what its length does",
          "[inlay][arguments][scaling]") {
    RegisterModel small(150), large(1200);
    // A walk of the file per call is 8.
    scaling::check(
        "argument hints", 3.0, 8, [&] { return small.hints_cost(); },
        [&] { return large.hints_cost(); });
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
