// Bad: assigning 4-state signals/expressions to 2-state targets in synthesizable RTL
// silently converts 'x'/'z' to '0'.
module child_4s (
  input  logic [7:0] d_i,
  output logic [7:0] q_o
);
  assign q_o = d_i;
endmodule

module bad_4s_to_2s (
  input  logic       clk,
  input  logic [7:0] data_i,
  output logic [7:0] data_o
);
  bit [7:0] comb_b;
  bit [7:0] reg_b;
  bit [7:0] cont_b;
  bit [7:0] port_b;

  assign cont_b = data_i;

  always_comb begin
    comb_b = data_i & 8'hFF;
  end

  always_ff @(posedge clk) begin
    reg_b <= data_i;
  end

  child_4s u_child (
    .d_i (data_i),
    .q_o (port_b)
  );

  assign data_o = comb_b ^ reg_b ^ cont_b ^ port_b;
endmodule
