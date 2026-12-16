module select_byte (
  input  logic       sel,
  input  logic [7:0] data_i,
  output logic [7:0] data_o
);
  always_comb begin
    if (sel) begin
      data_o = data_i;
    end
  end
endmodule
