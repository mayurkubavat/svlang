// IEEE 1800-2023 Tier-2 negative semantic checks tracked via known_gaps.json:
// - §6.20.6: nonblocking assignment to const variable
// - §6.7.1: 2-state data type (int) on wire net
// - §12.7.3: modifying read-only foreach loop variable & duplicate foreach loop variable
// - §14.12: undeclared identifier in default clocking
// - §16.12.11 / §16.12.13: unbounded range on s_always / weak eventually
module semantic_gaps_2023 (
  input logic clk,
  input logic a
);
  const int C = 5;
  wire int bad_wire_2state;
  int arr[2][2];

  default clocking nonexistent_cb;

  always_ff @(posedge clk) begin
    C <= 1;
  end

  initial begin
    foreach (arr[i, i]) arr[i][0] = 0;
    foreach (arr[i, j]) begin
      i = i + 1;
    end
  end

  assert property (@(posedge clk) s_always [0:$] a);
  assert property (@(posedge clk) eventually [0:$] a);
endmodule
