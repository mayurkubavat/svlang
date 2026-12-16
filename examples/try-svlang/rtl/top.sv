module top (
  input  logic       enable,
  input  logic [7:0] payload,
  output logic [7:0] result
);
  logic [7:0] selected;

  select_byte u_select (
    .sel    (enable),
    .data_i (payload),
    .data_o (selected)
  );

  assign result = selected;
endmodule
