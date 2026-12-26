# Diagram

**Commands:** `:Diagram` (Neovim), `LazyVerilog: Diagram of Current File` (VS Code)

Draws the modules of the current buffer as ASCII art: ports, instances, always blocks and the wires
between them. It draws the text in the editor, saved or not, and works while the code is incomplete.

```text
                     +-----------------------------------------------------------+
                     | module cpu_top                                            |
i_clk -------------->| clock, rising edge -> u_rf, regs                          |
i_rst_n ------------>| async reset, active low -> u_rf, regs                     |
                     |                                                           |
                     |      +--------------------------+                         |
                     |      | u_dec : decoder          |                         |
i_instr[31:0] ======>|=====>| instr                 op |=== op[3:0] ==+          |
i_valid ------------>|----->| valid                 we |--- we -------|-----+    |
                     |      +--------------------------+              |     |    |
                     |                                                |     |    |
                     |      +--------------------------+              |     |    |
                     |      | u_alu : alu              |              |     |    |
                     |      |                       op |<== op[3:0] ==+     |    |
                     |      |                        a |<== a[31:0] ====+   |    |
                     |      |                        b |<== b[31:0] ====|=+ |    |
                     |      |                        y |=== y[31:0] ====|=|=|=+  |
                     |      +--------------------------+                | | | |  |
                     |                                                  | | | |  |
                     |      +--------------------------+                | | | |  |
                     |      | u_rf : regfile           |                | | | |  |
                     |      | clock clk <- i_clk       |                | | | |  |
                     |      | reset rst_n <- i_rst_n   |                | | | |  |
                     |      |                       we |<-- we ---------|-|-+ |  |
                     |      |                        d |<== wb[31:0] =+ | |   |  |
                     |      |                       qa |=== a[31:0] ==|=+ |   |  |
                     |      |                       qb |=== b[31:0] ==|===+   |  |
                     |      +--------------------------+              |       |  |
                     |                                                |       |  |
                     |      +--------------------------+              |       |  |
                     |      | regs                     |              |       |  |
                     |      | @(posedge i_clk,         |              |       |  |
                     |      |   negedge i_rst_n)       |              |       |  |
                     |      |                          |<== y[31:0] ==|=======+  |
                     |      |                          |=== wb[31:0] =+==========|===> o_data[31:0]
                     |      +--------------------------+                         |
                     +-----------------------------------------------------------+
  one wire, two names: o_data = wb
```

## Reading it

| Drawn | Meaning |
|-------|---------|
| `---`, `===` | One bit; a bus or a typed signal |
| `--->\|`, `\|<---` | The block reads the wire |
| `\|---` | The block drives the wire |
| `<->`, `-?-` | Both directions; the direction is not known |
| `+` | The wires are joined. A line is the whole signal: `n[7:0]` and `n[15:8]` are on one, and the labels show the bits |
| `-\|-` | The wires cross and are **not** joined |
| `>u_alu`, `<u_alu` | The wire goes to, or comes from, that block. It is named because there was no room to draw it |
| `name*` | The signal is part of an expression in the connection |
| `+3` after a wire | Three more wires between the same blocks |
| `&3` after a block name | Three more ends on this wire |
| `(no driver)`, `(not read)` | Nothing in this module drives, or reads, the wire. In a narrow window: `(undriven)`, `(unread)` |
| `.name` in a block | A signal inside the instance that this module uses by its hierarchical name |

- Input ports are on the left, and are repeated beside every block that reads them. All other wires
  are on the right.
- Blocks are in source order. Always blocks with the same clock and edges are one `regs` block, and
  the `assign`s and combinational always blocks are one `comb` block.
- A block inside `generate` shows its condition or loop.
- Every module of the file is drawn, in source order. The view starts at the one under the cursor.

## Clocks, resets, FIFOs and synchronizers

These come from the code, never from a signal's name:

| Shown | When |
|-------|------|
| `clock` | The signal's edge triggers an always block, here or inside an instance |
| `reset` | An asynchronous reset: its edge is in the event list and the block tests it first. The reset branch is the `if`, or the `else` when the normal case comes first: `negedge rst_n` with `if (rst_n) q <= d; else q <= 0;`. The test may compare with a parameter that the module gives a number: `if (rst_n != ACTIVE)` with `parameter ACTIVE = 1'b0`. That number is used even where an instance overrides the parameter |
| `reset or load` | The same, but the reset branch takes a signal and not only constants, so it may be an asynchronous load. Also when the normal case comes first and the test compares with something whose value the module does not give as a number, such as a parameter of a package or `1 - 1` |
| `edge and test contradict` | The constants are where the reset is not active: `negedge rst` with `if (rst) q <= 0; else q <= d;`, or the other way round. Also `negedge rst` with `if (rst)` and no `else`. When both branches take only constants, as in a state machine, the `else` is taken as the reset and no contradiction is shown |
| `FIFO` | A memory with a write and a read pointer that each step under their own condition, and logic that compares the pointers or counts the entries, in a module that does little else |
| `has a FIFO` | The same in a module that does more, such as a UART or a cache |
| `N flops in a row` | Flops that only pass a signal on, one to the next |
| `N flops in a row: a -> b` | The same, and the signal comes from a register on another clock. Both clocks come from outside the module |
| `synchronizer?` | A guess: such a chain of one bit between two clocks. The code does not say whether the clocks are related. A bus never gets this mark, because two flops do not make a bus safe |

Clocks and resets are listed at the top of the module and in each block, and are not drawn as wires.
A clock has a row for each edge; `both edges` lists only blocks that use both themselves.
A synchronous reset cannot be told from an enable, so it is drawn as an ordinary wire.

## What is left out

The diagram fits the width of the window (at least 80 columns), so a large module is summed up:
wires with the same ends become one line, long names are cut with `..`, and only the first 60 blocks
are drawn. The lines below each module say what was left out. `:Diagram full` draws every wire on
its own, with whole names and up to 4000 blocks. A wire with many ends that has no line of its own
shows six of them beside a block, and all of them below the module.

Those lines also name everything that could not be resolved:

- modules that were not found, whose ports have no known direction
- outputs that nothing drives, and names that are not declared
- signals of other modules, and arguments of subroutines that were not found
- what a module inside this one shares with it
- code that an `` `ifdef `` leaves out
- syntax errors, after which parts may be missing

The diagram is made from the syntax and the project's index, without elaboration: both branches of a
`generate if` are drawn, and parameters are shown as written.

Each element of an array of interfaces (`bus[0]`, `bus[1]`) has a line of its own. Elements are told
apart by how they are written, and lines that may be one element meet only at the block of the array:

- two loops over one array, such as `bus[i]` for the drivers and `bus[j]` for the readers, are two
  lines, so there is no line from a driver to its reader. With `i` in both loops there are two lines
  named `bus[i]`
- `bus[i]` in a loop and `bus[0]` are two lines, and so are `bus[0]` and `bus[N]`
- the whole array, `.b(bus)`, is a line of its own

Where a loop reaches an element that another line stands for, a line below the module says so:

- `these lines may be one element: bus[i] and bus[j]`
- `these lines may be one element: bus[i] in 2 generate blocks`, for two loops with the same `i`

It is left out when the file does not give the numbers to tell, as for `bus[0]` and `bus[N]`,
and for an array with more than 32 such elements.

Known limits:

- An undriven part of a bus is not reported when another part is driven.
- Two instances of one name in two branches of a `generate` have the same name in lists. Their blocks
  show the conditions.
- An `` `ifdef `` in the port list of a module leaves the ports of its positional instances without a
  direction. The lines below the diagram say so.
- Renamed ports such as `.ext(inner)` in an old-style header are drawn as `-?-`.

## Neovim

| Command | Description |
|---------|-------------|
| `:Diagram` | Draw the buffer and go to the module under the cursor |
| `:Diagram full` | Draw every wire on its own |
| `:Diagram [full] <module>` | Go to that module |

| Key | Action |
|-----|--------|
| `<CR>` | Go to the block in the source |
| `d` | Go to the definition of the instance's module |
| `f` | Switch between the overview and full |
| `r` | Draw again after an edit |
| `q` | Close |

`require("lazyverilog").diagram({ full = true, module = "cpu_top" })` does the same from Lua.

Highlight groups, all linked with `default = true`: `LazyVerilogDiagramTitle`,
`LazyVerilogDiagramModule`, `LazyVerilogDiagramMark`, `LazyVerilogDiagramWarn`,
`LazyVerilogDiagramNote`.

## VS Code

| Command | Description |
|---------|-------------|
| `LazyVerilog: Diagram of Current File` | Draw the file beside the editor |
| `LazyVerilog: Diagram of Current File (Every Wire)` | Draw every wire on its own |

Go to Definition (`F12`) on an instance offers its place in the source and its module. `lazyverilog.diagramWidth` (default `120`)
sets the columns the overview fits into.
