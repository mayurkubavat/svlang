// IEEE 1800-2023 §16.7, §16.8.1, §16.9.2:
// Parameterized SVA cycle delays (##D, ##(expr), ##pkg::D, ##[MIN:MAX], ##[MIN:$]),
// parameterized repetitions ([*D], [*1:MAX], [->1:MAX], [=D]), and $ formal pass-through.
package sva_delay_pkg;
  localparam int PKG_D = 2;
endpackage

module sva_param_delays_and_reps #(
  parameter int D     = 2,
  parameter int MIN_D = 1,
  parameter int MAX_D = 3
) (
  input logic clk,
  input logic rst_n,
  input logic req,
  input logic gnt
);
  sequence s_param_delay(int k);
    req ##k gnt;
  endsequence

  sequence s_unbounded_formal(max_cyc);
    req ##[0:max_cyc] gnt;
  endsequence

  a_single_param: assert property (@(posedge clk) disable iff (!rst_n) req |-> ##D gnt);
  a_expr_param:   assert property (@(posedge clk) disable iff (!rst_n) req |-> ##(D + 1) gnt);
  a_pkg_param:    assert property (@(posedge clk) disable iff (!rst_n) req |-> ##sva_delay_pkg::PKG_D gnt);
  a_range_param:  assert property (@(posedge clk) disable iff (!rst_n) req |-> ##[MIN_D:MAX_D] gnt);
  a_unb_param:    assert property (@(posedge clk) disable iff (!rst_n) req |-> ##[MIN_D:$] gnt);
  a_rep_consec:   assert property (@(posedge clk) disable iff (!rst_n) req |-> req[*D] ##1 gnt);
  a_rep_range:    assert property (@(posedge clk) disable iff (!rst_n) req |-> req[*1:MAX_D] ##1 gnt);
  a_rep_goto:     assert property (@(posedge clk) disable iff (!rst_n) req |-> gnt[->1:MAX_D]);
  a_rep_noncons:  assert property (@(posedge clk) disable iff (!rst_n) req |-> gnt[=D]);
  a_dollar_arg:   assert property (@(posedge clk) disable iff (!rst_n) s_unbounded_formal($));
  a_seq_call:     assert property (@(posedge clk) disable iff (!rst_n) s_param_delay(D));
endmodule
