// Bad: non-constant case items in `casez` treat 'z' bits in dynamic signals as wildcards.
module bad_casez_var_item (
  input  logic [3:0] sel,
  input  logic [3:0] dyn_mask,
  input  logic       req_a,
  input  logic       req_b,
  output logic [1:0] grant
);
  always_comb begin
    casez (1'b1)
      req_a:   grant = 2'b01;
      req_b:   grant = 2'b10;
      default: grant = 2'b00;
    endcase
  end

  logic hit;
  always_comb begin
    casez (sel)
      dyn_mask: hit = 1'b1;
      default:  hit = 1'b0;
    endcase
  end
endmodule
