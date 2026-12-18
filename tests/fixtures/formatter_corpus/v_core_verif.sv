// Processor-core verification code: functions, tasks, classes, constraints
// and coverage in the style [syntax-coverage] finds in the cva6 and
// cv32e40p testbenches.  Written for this corpus; no line is copied.
package v_verif_pkg;
  typedef enum bit [1:0] {OP_LOAD, OP_STORE, OP_AMO} op_e;

  typedef struct {
    op_e         op;
    bit   [63:0] addr;
    int unsigned size;
  } txn_t;

  class v_cfg #(type addr_t = bit [63:0]);
    static int unsigned instances;
    addr_t              base;
    function new(addr_t base = '0);
      this.base = base;
      instances++;
    endfunction
  endclass

  class v_txn;
    rand op_e         op;
    rand bit   [63:0] addr;
    rand int unsigned size;
    bit               is_amo;
    v_cfg #(bit [63:0]) cfg;

    constraint c_size {
      size inside {1, 2, 4, 8};
      if (op == OP_AMO) {
        size >= 4;
        addr % size == 0;
      } else if (op == OP_STORE) {
        size <= 8;
      }
      solve op before size;
    }

    function new(string name = "v_txn");
      cfg = new(64'h8000_0000);
      if (cfg == null) $fatal(1, "no cfg");
    endfunction

    function automatic string describe();
      string kind;
      case (op)
        OP_LOAD:  return "load";
        OP_STORE: begin
          kind = $sformatf("store/%0d", size);
          return kind;
        end
        default:  return op.name();
      endcase
    endfunction : describe

    function bit aligned(bit [63:0] a, int unsigned s);
      bit [63:0] off;
      off = a & (64'(s) - 1);
      if (off != 0 && s > 1) return 1'b0;
      return this.cfg != null && a >= this.cfg.base;
    endfunction

    task automatic drive(ref txn_t q[$], input int unsigned n = 1);
      txn_t t;
      repeat (n) begin
        t.op   = op;
        t.addr = addr + (q.size() << 3);
        t.size = (size > 0) ? size : 1;
        q.push_back(t);
      end
    endtask
  endclass

  class v_cov;
    v_txn tr;
    covergroup cg_txn with function sample (v_txn t);
      option.per_instance = 1;
      cp_op: coverpoint t.op;
      cp_size: coverpoint t.size {
        bins narrow[2] = {[1 : 2]};
        bins wide[]     = {[4 : 8]} with (item % 4 == 0);
        illegal_bins zero = {0};
      }
      cp_align: coverpoint t.aligned(t.addr, t.size) == 1'b1;
      cx_op_size: cross cp_op, cp_size {
        ignore_bins amo_narrow = binsof (cp_op) intersect {OP_AMO} && binsof (cp_size.narrow);
      }
    endgroup

    function new();
      cg_txn = new();
    endfunction

    function void sample(v_txn t);
      if (t != null && !t.is_amo) cg_txn.sample(t);
    endfunction
  endclass
endpackage
