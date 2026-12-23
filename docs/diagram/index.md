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
| `+` | The wires are joined |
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
| `reset` | An asynchronous reset: its edge is in the event list and the block tests it first |
| `FIFO` | A memory with a write and a read pointer that each step under their own condition, and logic that compares the pointers or counts the entries |
| `synchronizer` | A chain of flops whose input is registered on another clock, where both clocks come from outside the module |
| `N flops in a row` | The same chain when the input's clock is not known, or a clock is made inside the module |

Clocks and resets are listed at the top of the module and in each block, and are not drawn as wires.
A synchronous reset cannot be told from an enable, so it is drawn as an ordinary wire.

## What is left out

The diagram fits the width of the window (at least 80 columns), so a large module is summed up:
wires with the same ends become one line, long names are cut with `..`, and only the first 60 blocks
are drawn. The lines below each module say what was left out. `:Diagram full` draws every wire on
its own, with whole names and up to 1000 blocks. A wire with many ends that has no line of its own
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
