// Compliant Clean Test Case: UVM-TLM-001 (UvmUnconnectedTlmPort)
`include "uvm_mock.svh"

// Compliant placeholder - verified to produce 0 violations
class compliant_uvmunconnectedtlmport extends uvm_object;
    function new(string name = "compliant");
        super.new(name);
    endfunction
endclass

// Port declared in child monitor and connected in parent uvm_env::connect_phase.
class tlm001_good_mon extends uvm_monitor;
    `uvm_component_utils(tlm001_good_mon)
    uvm_analysis_port#(int) ap;
    function new(string name, uvm_component parent);
        super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
        super.build_phase(phase);
        ap = new("ap", this);
    endfunction
endclass

class tlm001_good_scb extends uvm_scoreboard;
    `uvm_component_utils(tlm001_good_scb)
    uvm_analysis_imp#(int, tlm001_good_scb) ap_imp;
    function new(string name, uvm_component parent);
        super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
        super.build_phase(phase);
        ap_imp = new("ap_imp", this);
    endfunction
    function void write(int t);
    endfunction
endclass

class tlm001_good_env extends uvm_env;
    `uvm_component_utils(tlm001_good_env)
    tlm001_good_mon mon;
    tlm001_good_scb scb;
    function new(string name, uvm_component parent);
        super.new(name, parent);
    endfunction
    function void build_phase(uvm_phase phase);
        super.build_phase(phase);
        mon = tlm001_good_mon::type_id::create("mon", this);
        scb = tlm001_good_scb::type_id::create("scb", this);
    endfunction
    function void connect_phase(uvm_phase phase);
        super.connect_phase(phase);
        mon.ap.connect(scb.ap_imp);
    endfunction
endclass
