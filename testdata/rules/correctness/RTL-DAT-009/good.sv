// Good: synthesizable RTL module ports use 4-state types (`logic`, 4-state structs/enums).
typedef struct packed {
  logic [3:0] tag;
  logic       valid;
} meta_4s_t;

typedef enum logic [1:0] {
  ST_IDLE = 2'b00,
  ST_BUSY = 2'b01
} state_e;

module good_four_state_ports (
  input  logic       clk,
  input  logic       en_i,
  input  logic [31:0] count_i,
  input  meta_4s_t   meta_i,
  input  state_e     st_i,
  output logic [7:0] status_o
);
  always_ff @(posedge clk) begin
    if (en_i) begin
      status_o <= count_i[7:0] ^ {1'b0, st_i, meta_i};
    end
  end
endmodule

// Simulation-only harness modules are exempt.
module sim_bfm (
  input  bit       start_i,
  output int       done_cnt_o
);
  initial begin
    done_cnt_o = start_i ? 1 : 0;
  end
endmodule
