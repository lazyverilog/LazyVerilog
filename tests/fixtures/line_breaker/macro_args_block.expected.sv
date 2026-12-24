// lb: column_limit=60 hand-edited
// A macro's arguments break as a call's do, in the block layout: the
// nested `#(` list too.
module m;
  `uvm_component_utils(
    my_agent #(
      CFG_T,
      DRIVER_T,
      HOST_DRIVER_T,
      SEQUENCER_T,
      MONITOR_T
    ),
    aaaa
  )
  initial
    uvm_component_utils(
      my_agent #(
        CFG_T,
        DRIVER_T,
        HOST_DRIVER_T,
        SEQUENCER_T,
        MONITOR_T
      ),
      aaaa
    );
endmodule
