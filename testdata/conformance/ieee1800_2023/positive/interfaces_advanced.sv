// IEEE 1800-2023 Clause 25 advanced interface blocks:
// parameterized interfaces, interface arrays, generic interface/interface.mp ports,
// generate + clocking inside interface, extern forkjoin tasks, modport import/export
// prototypes, hierarchical interface method definitions, nested interfaces, and
// parameterized virtual interfaces with modports.
interface bus_adv_if #(
  parameter int W = 8,
  parameter bit HAS_CB = 1
) (
  input logic clk
);
  typedef logic [W-1:0] word_t;

  word_t data;
  logic  valid;

  extern forkjoin task broadcast(input int id);

  function word_t read_data(input int idx);
    return data + idx[W-1:0];
  endfunction

  interface inner_if;
    logic ready;
  endinterface
  inner_if u_inner();

  generate
    if (HAS_CB) begin : g_cb
      clocking cb @(posedge clk);
        input  valid;
        output data;
      endclocking
    end
  endgenerate

  modport master (
    output data,
    output valid,
    import function word_t read_data(input int idx),
    export task write_data(input int idx, input word_t val),
    import broadcast
  );
  modport slave (input data, input valid);
endinterface

module generic_if_consumer (interface b);
  logic v;
  assign v = b.valid;
endmodule

module generic_mp_consumer (interface.slave b);
  logic v;
  assign v = b.valid;
endmodule

module master_impl (bus_adv_if.master bus);
  task bus.write_data(input int idx, input logic [15:0] val);
    $display("write %0d %h", idx, val);
  endtask
  task bus.broadcast(input int id);
    $display("bcast %0d", id);
  endtask
endmodule

class vif_driver #(parameter int W = 8);
  virtual bus_adv_if #(W).slave vif;
  function new(virtual bus_adv_if #(W).slave v);
    vif = v;
  endfunction
endclass

module interfaces_advanced (input logic clk);
  bus_adv_if #(16, 1) lanes[2] (.clk(clk));
  bus_adv_if #(16, 1)::word_t probe_w;

  generic_if_consumer u_gen0 (.b(lanes[0]));
  generic_mp_consumer u_gen1 (.b(lanes[1].slave));
  master_impl         u_mst  (.bus(lanes[0].master));

  vif_driver #(16) drv;
  initial begin
    probe_w = lanes[0].data;
    drv = new(lanes[1].slave);
  end
endmodule
