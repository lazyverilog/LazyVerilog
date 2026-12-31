# AutoInst

**Code action.** Fills in the port connections of a module instance. Put the cursor on an
instance with missing or incomplete connections.

```systemverilog
// before
m_fifo u_fifo ();

// after AutoInst
m_fifo u_fifo (
    .i_clk   (i_clk  ),
    .i_rst_n (i_rst_n),
    .i_data  (i_data ),
    .o_data  (o_data )
);
```

The module must be defined in the current file or the [filelist](../design/index.md).

Connections you already wrote are kept as they are: expressions, constants, macros, open ports
(`.o_data()`) and comments. `.i_clk`, `.*` and positional connections are written out by name. A
connection to a port the module no longer has is removed, unless an `` `ifdef `` in the module may bring the
port back in another build: then nothing is changed.

```systemverilog
// before
m_fifo u_fifo (.i_data({hi, lo[3:0]}), .o_data()); // the fifo

// after AutoInst
m_fifo u_fifo (
    .i_clk   (i_clk        ),
    .i_rst_n (i_rst_n      ),
    .i_data  ({hi, lo[3:0]}),
    .o_data  (             )
); // the fifo
```

When an instance cannot be rewritten exactly, nothing is changed, and the menu shows
`AutoInst: cannot expand m_fifo: <reason>`: for example an `` `ifdef `` between the connections, a syntax
error, a port connected twice, or several instances on the line and the cursor on none of them.

```toml
[autoinst]
use_named_arguments = true
```

| Section | Option | Default | Description |
|---------|--------|---------|-------------|
| `autoinst` | `use_named_arguments` | `true` | Generate `.port(signal)` instead of positional connections |

## Positional connections

With `use_named_arguments = false` the connections are written in the order of the module's port list,
laid out by the [formatter](../formatter/options.md):

```systemverilog
// before
m_fifo u_fifo (.i_data(wr_data));

// after AutoInst
m_fifo u_fifo(
  i_clk,
  i_rst_n,
  wr_data,
  o_data
);
```

- Connections you already wrote are kept, named or positional, whole expressions included, and named
  ones move to the position of their port. A port you left open (`.o_data()`, or a blank between two
  commas) stays open. Comments move with their connection.
- `.*` becomes the signals named like the ports.
- Only the connections change. Parameters, attributes, array dimensions and the other instances of the
  statement stay.

A positional list that is wrong still compiles, so when the order is not certain nothing is changed.
The menu then shows `AutoInst: no positional connections for m_fifo: <reason>`; choose it to read the
whole reason in a message. That happens when:

- the port list contains an `` `ifdef `` or an `` `include ``, or an `` `ifdef `` chooses between two
  declarations of the module, in one file or in two files of the project;
- an `` `ifdef `` chooses the module the instance is of;
- a macro writes a port, a port name or a comma of the port list, or stands there and writes nothing:
  another build may define it with other ports;
- a `translate_off` or `translate_on` comment (also `synthesis_off`, `synthesis_on`) is in the port list
  or between the connections;
- the module's header has a syntax error or an unknown macro, lists a port twice, or does not list every
  port (`module m();` with the ports declared in the body: run [AutoArg](../autoarg/index.md) first);
- the module is declared in several files of the project with different ports;
- a port you did not connect has no name (`module m (a[3:0]);`);
- the instance is incomplete or has a syntax error, mixes named and positional connections, connects a
  port twice or one the module does not have, or has more connections than ports;
- there is an `` `ifdef ``, an attribute, or a macro that writes more than one expression, between the
  connections;
- an input has a default value and `.port()` or `.*` would no longer mean the same: a blank position
  takes the default, `.port()` does not.

Things to look at yourself:

- An input with a default value that the instance does not mention is connected to the signal of its
  name, as with named connections. It no longer has its default then.
- When an `` `ifdef `` chooses between two `` `include `` lines, only the file that is included is known. If
  the other one declares the module with another port order, AutoInst cannot tell.
- A macro for a direction, type, width or default is accepted as it is in this build: AutoInst does not
  notice if another build's version of it writes a whole port, or if a macro there hides the difference
  in another way (an empty macro inside a macro, a module name or a whole module written by one).

[AutoWire](../autowire/index.md) and inlay hints read named connections
only. Run AutoWire while the connections are still named. `[lint.instance].module_instantiation_style =
"named"` warns about positional instances.
