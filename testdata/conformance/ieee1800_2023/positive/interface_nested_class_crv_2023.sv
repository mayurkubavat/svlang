// IEEE 1800-2023 M1 positive conformance: nested concrete classes declared
// inside an `interface` combining:
//   1. `override_super` (`:extends`, `super.new`, `super.method()`) + `crv_nested_rand`,
//   2. `override_super` + `crv_foreach_dist` (multidim `foreach` + `dist` + `default`),
//   3. legal `new(args)` factory return / call-arg handle passing + `crv_foreach_dist`.

package m1_if_crv_pkg;
  class sub_addr_cfg;
    rand bit [7:0] base_addr;
    rand bit [3:0] stride;
    constraint c_align { base_addr[1:0] == 2'b00; }
  endclass

  virtual class base_if_driver;
    int lane_id;
    function new(int id = 0);
      lane_id = id;
    endfunction
    virtual function :initial int score(int seed);
      return lane_id + seed;
    endfunction
    pure virtual task drive_word(input logic [7:0] w);
  endclass
endpackage

interface m1_crv_bus_if (input logic clk);
  import m1_if_crv_pkg::*;

  logic [7:0] bus_data;
  logic       bus_valid;

  // Corner 1: nested class inside interface + `override_super` + `crv_nested_rand`.
  class nested_rand_driver extends base_if_driver;
    rand sub_addr_cfg cfg;
    rand bit [7:0]    eff_addr;
    constraint c_nested_cross {
      eff_addr == cfg.base_addr + {4'd0, cfg.stride};
      eff_addr >= 8'h20;
    }

    function new(int id = 1);
      super.new(id);
      cfg = new();
    endfunction

    virtual function :extends int score(int seed);
      return super.score(seed) + int'(eff_addr);
    endfunction

    virtual task drive_word(input logic [7:0] w);
      @(posedge clk);
      bus_data  <= w;
      bus_valid <= 1'b1;
    endtask
  endclass

  // Corner 2: nested class inside interface + `override_super` + `crv_foreach_dist`.
  class foreach_dist_driver extends base_if_driver;
    rand bit [7:0] matrix[2][2];
    rand bit [3:0] mode_sel;
    constraint c_foreach_dist {
      foreach (matrix[i, j]) {
        matrix[i][j] dist { 8'h00 := 1, [8'h01:8'h0F] :/ 3, default :/ 1 };
      }
      mode_sel dist { 4'h0 := 2, [4'h1:4'h7] :/ 5 };
    }

    function new(int id = 2);
      super.new(id);
    endfunction

    virtual function :extends int score(int seed);
      return super.score(seed) + int'(matrix[0][0]) + int'(mode_sel);
    endfunction

    virtual task drive_word(input logic [7:0] w);
      @(posedge clk);
      bus_data  <= w ^ matrix[1][1];
      bus_valid <= 1'b1;
    endtask
  endclass

  // Corner 3: nested class inside interface + factory `new` arg/ret + `crv_foreach_dist`.
  class burst_item;
    rand bit [7:0] beats[4];
    rand bit [1:0] kind;
    int tag;

    constraint c_burst_dist {
      foreach (beats[k]) {
        beats[k] dist { 8'h00 := 1, [8'h10:8'h7F] :/ 4 };
      }
      kind dist { 2'd0 := 1, 2'd1 := 2, 2'd2 := 2, 2'd3 := 1 };
    }

    function new(int t = 0);
      tag = t;
    endfunction

    static function burst_item make_item(int t);
      burst_item obj = new(t);
      return obj;
    endfunction

    function int consume_item(burst_item other);
      return tag + other.tag + int'(beats[0]);
    endfunction
  endclass

  nested_rand_driver  u_nested_drv = new(1);
  foreach_dist_driver u_fdist_drv  = new(2);
endinterface

module m1_interface_nested_class_crv_top;
  logic clk = 1'b0;
  m1_crv_bus_if u_if(clk);

  initial begin
    automatic int s1;
    automatic int s2;
    automatic int s3;
    automatic m1_crv_bus_if::burst_item b0 = m1_crv_bus_if::burst_item::make_item(3);
    automatic m1_crv_bus_if::burst_item b1 = new(5);
    void'(u_if.u_nested_drv.randomize());
    void'(u_if.u_fdist_drv.randomize());
    void'(b0.randomize());
    s1 = u_if.u_nested_drv.score(10);
    s2 = u_if.u_fdist_drv.score(20);
    s3 = b0.consume_item(b1);
    $display("%0d %0d %0d", s1, s2, s3);
  end
endmodule
