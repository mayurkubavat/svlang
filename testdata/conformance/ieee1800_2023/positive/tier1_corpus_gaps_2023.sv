// IEEE 1800-2023 Tier-1 real-world corpus & LRM gaps tracked via known_gaps.json:
// - §3.14.2.2 timeunit/timeprecision in module body
// - §5.9 triple-quoted multiline strings
// - §6.20.2 real & $ parameters, §6.20.3 typed type parameters, §6.23 type(expr) decls
// - §6.24.1 const'(x), §8.25 C#(T)::item_t, §8.20/8.21 :initial/:extends/:final
// - §11.4.7 -> / <-> in properties, §15.5.4 wait_order ... else
// - §16.12/16.14/16.15 #-#, #=#, restrict property, cover sequence, bare default disable iff
// - §18.5.4/18.5.9 dist default, solve q.size() before x
// - §23.10 positional type-param override, §25.5 modport expr, §27.5 bare generate case, localparam in begin
package tier1_pkg;
  typedef enum logic [1:0] { S_IDLE = 2'd0, S_RUN = 2'd1 } state_e;
  typedef struct packed { logic [3:0] a; logic [3:0] b; } pair_s;

  class holder #(type T = int);
    typedef T item_t;
    rand int x;
    rand int q[];
    constraint c_dist { x dist { 0 := 1, [1:7] :/ 2, default :/ 1 }; }
    constraint c_solve { q.size() < 4; solve q.size() before x; }
    virtual function :initial void step(); endfunction
  endclass

  class :final child_holder extends holder#(int);
    virtual function :extends :final void step(); endfunction
  endclass
endpackage

interface tier1_if;
  logic [7:0] data;
  modport mon (input .lsb(data[0]), input data);
endinterface

module tier1_sub #(
  parameter type T = logic [7:0],
  parameter type enum E_T = tier1_pkg::state_e,
  parameter real SCALE = 1.5,
  parameter int  UNB   = $
) (
  input  T a,
  output T b
);
  assign b = a;
endmodule

module tier1_corpus_gaps_2023 #(
  parameter int MODE = 0
) (
  input  logic       clk,
  input  logic       rst,
  input  logic       req,
  input  logic       gnt,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  timeunit 1ns;
  timeprecision 1ps;

  default disable iff rst;

  type(din)                          same_w;
  tier1_pkg::holder#(logic [7:0])::item_t scoped_item;
  logic [15:0]                       wide_in, wide_out;
  tier1_if                           u_if();
  event                              e1, e2;

  tier1_sub #(logic [15:0]) u_pos_type (.a(wide_in), .b(wide_out));

  case (MODE)
    0: begin : g_m0
      localparam int K = 1;
      assign same_w = din ^ K[0];
    end
    default: assign same_w = din;
  endcase

  assign scoped_item = same_w;
  assign dout        = scoped_item;

  assert property (@(posedge clk) (req && !rst) -> gnt);
  cover property (@(posedge clk) req #-# gnt);
  cover property (@(posedge clk) req #=# gnt);
  cover sequence (@(posedge clk) req ##1 gnt);
  restrict property (@(posedge clk) !(req && rst));

  initial begin
    int c_val;
    automatic string multi = """line1
line2""";
    c_val = const'(din);
    wait_order (e1, e2) $display("%s %0d", multi, c_val); else $display("ooo");
  end
endmodule
