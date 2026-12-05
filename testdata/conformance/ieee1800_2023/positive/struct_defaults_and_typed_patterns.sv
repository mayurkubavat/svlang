// IEEE 1800-2023 §7.2.2 (unpacked struct default member initializers),
// §10.9 (typed & size-casted assignment patterns in expressions and localparams),
// and §11.3.6 (assignment operators in expressions).
package struct_pat_pkg;
  typedef struct {
    int         a = 1;
    logic [7:0] b = 8'hFF;
  } cfg_t;

  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } pair_t;
endpackage

module struct_defaults_and_typed_patterns (
  input  logic [3:0] in_hi,
  input  logic [3:0] in_lo,
  output logic [7:0] out_pair,
  output logic [3:0] out_sized
);
  import struct_pat_pkg::*;

  localparam pair_t P_LOCAL = pair_t'{hi: 4'hA, lo: 4'h5};
  localparam struct_pat_pkg::pair_t P_SCOPED = struct_pat_pkg::pair_t'{4'h7, 4'h3};
  localparam logic [3:0] P_SIZED = 4'{1'b1, 1'b0, 1'b1, 1'b0};

  typedef struct {
    int x = 10;
    int y = 20;
  } local_cfg_t;

  cfg_t       pkg_cfg;
  local_cfg_t mod_cfg;
  pair_t      p_comb;
  int         arr[4];
  int         ia, ib, ic;

  always_comb begin
    p_comb = struct_pat_pkg::pair_t'{hi: in_hi, lo: in_lo};
    if (p_comb == pair_t'{default: 4'h0}) begin
      p_comb = P_LOCAL;
    end else if (p_comb == P_SCOPED) begin
      p_comb = pair_t'{4'hF, 4'h0};
    end
  end

  assign out_pair  = p_comb;
  assign out_sized = P_SIZED ^ 4'{1'b0, 1'b1, 1'b0, 1'b1};

  initial begin
    pkg_cfg = '{a: 42};
    mod_cfg = '{x: 5};
    arr     = int'{1, 2, 3, 4};
    ia      = (ib = (ic = 5));
    if ((ia += 2) > 0) begin
      ib = (ia -= 1);
    end
  end
endmodule
