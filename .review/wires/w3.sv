// interfaces, .*, .name, params, arrays
module w3 (input logic clk, go, input logic [7:0] d, output logic seen, output logic [7:0] q, input logic [3:0] i, output logic [3:0] o, output logic [3:0] yy);
  bus_if b (.clk);
  bus_if arr [2] (.clk(clk));
  drv u_d (.b(b), .go);
  drv u_d2 (.b(b.m), .go(go));
  mon u_m (.b, .seen);
  mon u_m2 (.b(arr[1]), .seen());
  wire ck = clk;
  sub u_star (.*);
  par #(.W(4)) u_p (.*);
  bit1 u_ar [3:0] (.a(i), .y(yy));
endmodule
