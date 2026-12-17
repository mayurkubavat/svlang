// Good: 4-state targets preserve X-propagation in synthesizable RTL;
// known constants, explicit 2-state casts, case equality, and testbench/class code are allowed.
module child_4s (
  input  logic [7:0] d_i,
  output logic [7:0] q_o
);
  assign q_o = d_i;
endmodule

module good_4s_to_2s #(
  parameter int WIDTH = 8
) (
  input  logic [WIDTH-1:0] clk_en_i,
  input  logic             clk,
  input  logic [WIDTH-1:0] data_i,
  output logic [WIDTH-1:0] data_o
);
  localparam logic [7:0] MASK = 8'h0F;

  logic [WIDTH-1:0] comb_l;
  logic [WIDTH-1:0] reg_l;
  logic [WIDTH-1:0] port_l;
  bit   [7:0]       const_b;
  bit               eq_flag;
  bit   [7:0]       explicit_b;
  int               idx_w;

  assign const_b    = MASK;
  assign eq_flag    = (data_i === 8'hA5);
  assign explicit_b = bit'(data_i[0]) ? 8'h01 : 8'h00;

  always_comb begin
    comb_l = data_i & clk_en_i;
    idx_w  = $clog2(WIDTH);
    for (int i = 0; i < WIDTH; i = i + 1) begin
      comb_l[i] = data_i[i];
    end
  end

  always_ff @(posedge clk) begin
    reg_l <= data_i;
  end

  child_4s u_child (
    .d_i (data_i),
    .q_o (port_l)
  );

  assign data_o = comb_l ^ reg_l ^ port_l ^ const_b ^ explicit_b ^ {7'b0, eq_flag} ^ idx_w[7:0];
endmodule

module tb_harness;
  logic [7:0] dut_sig;
  bit   [7:0] tb_copy;
  initial begin
    dut_sig = 8'h5A;
    tb_copy = dut_sig;
  end
endmodule
