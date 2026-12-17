// Good: constant wildcard patterns in `casez` and `case (1'b1)` for dynamic priority decode.
module good_casez_const_item (
  input  logic [3:0] sel,
  input  logic       req_a,
  input  logic       req_b,
  output logic [1:0] grant,
  output logic [1:0] prio
);
  localparam logic [3:0] MASK_HI = 4'b1???;
  localparam logic [1:0] PFX     = 2'b01;

  always_comb begin
    casez (sel)
      MASK_HI:       prio = 2'b11;
      {PFX, 2'b??}:  prio = 2'b10;
      4'b001?:       prio = 2'b01;
      default:       prio = 2'b00;
    endcase
  end

  always_comb begin
    case (1'b1)
      req_a:   grant = 2'b01;
      req_b:   grant = 2'b10;
      default: grant = 2'b00;
    endcase
  end
endmodule
