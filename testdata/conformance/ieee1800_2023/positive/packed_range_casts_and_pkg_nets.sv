// IEEE 1800-2023 §6.24.1 & §7.4.1 (typecasts inside packed ranges)
// and §6.7 & §23.2.2.2 (wire/tri/uwire package-scoped & parameterized class types).
package net_cast_pkg;
  typedef logic [7:0] byte_t;
  typedef int unsigned u32_t;

  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } pair_t;

  class vec_cfg #(parameter int W = 8);
    typedef logic [W-1:0] vec_t;
  endclass
endpackage

module packed_range_casts_and_pkg_nets #(
  parameter int W = 8
) (
  input  wire net_cast_pkg::byte_t  din,
  output wire net_cast_pkg::pair_t  dout,
  output logic [int'(W)-1:0]        cast_int_o,
  output logic [unsigned'(W)-1:0]   cast_uns_o,
  output logic [signed'(W)-1:0]     cast_sgn_o,
  output logic [8'(W)-1:0]          cast_sz_o,
  output logic [int unsigned'(W)-1:0] cast_multi_o,
  output logic [logic [7:0]'(W)-1:0]  cast_vec_o,
  output logic [net_cast_pkg::u32_t'(W)-1:0] cast_pkg_o
);
  wire  net_cast_pkg::byte_t            w_byte;
  tri   net_cast_pkg::pair_t            w_pair;
  uwire net_cast_pkg::vec_cfg#(8)::vec_t w_cls_vec;

  assign w_byte      = din;
  assign w_cls_vec   = w_byte;
  assign w_pair      = w_cls_vec;
  assign dout        = w_pair;
  assign cast_int_o   = w_byte;
  assign cast_uns_o   = w_byte;
  assign cast_sgn_o   = w_byte;
  assign cast_sz_o    = w_byte;
  assign cast_multi_o = w_byte;
  assign cast_vec_o   = w_byte;
  assign cast_pkg_o   = w_byte;
endmodule
