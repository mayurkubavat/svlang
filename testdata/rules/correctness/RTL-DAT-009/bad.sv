// Bad: synthesizable RTL module ports declared with 2-state types silently convert 'x'/'z' to '0'.
typedef struct packed {
  bit [3:0] tag;
  bit       valid;
} meta_2s_t;

module bad_two_state_ports (
  input  logic     clk,
  input  bit       en_i,
  input  int       count_i,
  input  meta_2s_t meta_i,
  output byte      status_o
);
  always_ff @(posedge clk) begin
    if (en_i) begin
      status_o <= count_i[7:0] ^ {3'b0, meta_i};
    end
  end
endmodule
