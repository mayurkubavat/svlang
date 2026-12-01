// =============================================================================
// sample_alu.sv — Shared IEEE 1800-2023 RTL Fixture for svlang-sdk Examples
// =============================================================================
// Paired with `sample_power.upf`:
//   - `alu_top` sits in always-on domain `PD_TOP`
//   - `u_alu`   sits in switchable domain `PD_ALU` (outputs isolated by `iso_alu`)
//   - `u_out`   sits in always-on domain `PD_OUT`
// =============================================================================

module alu_core #(
  parameter int WIDTH = 32
) (
  input  logic [WIDTH-1:0] a,
  input  logic [WIDTH-1:0] b,
  input  logic [2:0]       op,
  output logic [WIDTH-1:0] result,
  output logic             zero
);
  always_comb begin
    unique case (op)
      3'b000:  result = a + b;
      3'b001:  result = a - b;
      3'b010:  result = a & b;
      3'b011:  result = a | b;
      3'b100:  result = a ^ b;
      default: result = '0;
    endcase
  end

  assign zero = (result == '0);
endmodule

module alu_out_stage #(
  parameter int WIDTH = 32
) (
  input  logic             clk,
  input  logic             rst_n,
  input  logic             en,
  input  logic [WIDTH-1:0] d_result,
  input  logic             d_zero,
  output logic [WIDTH-1:0] q_result,
  output logic             q_zero
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      q_result <= '0;
      q_zero   <= 1'b0;
    end else if (en) begin
      q_result <= d_result;
      q_zero   <= d_zero;
    end
  end
endmodule

module alu_top #(
  parameter int WIDTH = 32
) (
  input  logic             clk,
  input  logic             rst_n,
  input  logic             en,
  input  logic             iso_en,
  input  logic             pwr_en,
  input  logic [WIDTH-1:0] a,
  input  logic [WIDTH-1:0] b,
  input  logic [2:0]       op,
  output logic [WIDTH-1:0] y,
  output logic             zero_flag
);
  logic [WIDTH-1:0] alu_result;
  logic             alu_zero;

  alu_core #(
    .WIDTH(WIDTH)
  ) u_alu (
    .a      (a),
    .b      (b),
    .op     (op),
    .result (alu_result),
    .zero   (alu_zero)
  );

  alu_out_stage #(
    .WIDTH(WIDTH)
  ) u_out (
    .clk      (clk),
    .rst_n    (rst_n),
    .en       (en),
    .d_result (alu_result),
    .d_zero   (alu_zero),
    .q_result (y),
    .q_zero   (zero_flag)
  );
endmodule
