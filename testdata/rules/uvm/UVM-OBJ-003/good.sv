// Testcase: UVM-OBJ-003 good.sv
// Properly balanced objection control flow
`include "uvm_mock.svh"

class good_obj_test extends uvm_test;
  `uvm_component_utils(good_obj_test)

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  task run_phase(uvm_phase phase);
    int status = 0;
    phase.raise_objection(this);

    if (status != 0) begin
      `uvm_error("TEST", "Fatal configuration error encountered")
      // Do not return directly; fall through or drop objection first
    end else begin
      #10;
    end

    phase.drop_objection(this);
  endtask
endclass

class good_timed_test extends uvm_test;
  `uvm_component_utils(good_timed_test)

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  // The drop sits inside a timed statement; it still balances the raise.
  task main_phase(uvm_phase phase);
    phase.raise_objection(this);
    #100 phase.drop_objection(this);
  endtask
endclass

// A comment mentioning drop_objection directly above a statement after
// fork..join_none + for/break must never trigger a phantom objection drop.
class good_comment_trivia_test extends uvm_test;
  `uvm_component_utils(good_comment_trivia_test)
  bit done;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  function void cancel_all();
  endfunction

  task bg_worker();
    #10;
  endtask

  task run_phase(uvm_phase phase);
    phase.raise_objection(this);
    fork
      bg_worker();
    join_none
    for (int i = 0; i < 10; i++) begin
      #1;
      if (done) break;
    end
    // Clean up background tasks before drop_objection
    cancel_all();
    // Drop the phase objection cleanly
    phase.drop_objection(this);
  endtask
endclass
