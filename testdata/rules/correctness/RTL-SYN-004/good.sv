// Good: explicit slice matches 4-bit formal port width, and standalone library
// modules with default `parameter type T = logic` placeholders do not false-fire.
module leaf_w4 (
  input  logic [3:0] in_d,
  output logic [3:0] out_q
);
  assign out_q = in_d;
endmodule

module good_port_width (
  input  logic [7:0] wide_in,
  output logic [3:0] narrow_out
);
  leaf_w4 u_leaf (
    .in_d  (wide_in[3:0]),
    .out_q (narrow_out)
  );
endmodule

module param_type_leaf #(parameter type req_t = logic) (
  input req_t req_i
);
endmodule

module param_type_lib_mux #(
  parameter type req_t = logic,
  parameter int  N     = 2
) (
  input req_t [N-1:0] req_i
);
  param_type_leaf #(.req_t(logic [7:0])) u_leaf (.req_i(req_i[0]));
endmodule
