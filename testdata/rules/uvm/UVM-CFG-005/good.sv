// Testcase: UVM-CFG-005 good.sv
// Properly matched cross-component uvm_config_db types
`include "uvm_mock.svh"

class good_driver_c extends uvm_component;
  `uvm_component_utils(good_driver_c)
  int timeout_val;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    void'(uvm_config_db#(int)::get(this, "", "timeout_ns", timeout_val));
  endfunction
endclass

class good_test_c extends uvm_component;
  `uvm_component_utils(good_test_c)
  good_driver_c drv;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  function void build_phase(uvm_phase phase);
    int timeout_val = 5000;
    super.build_phase(phase);
    uvm_config_db#(int)::set(this, "*", "timeout_ns", timeout_val);
    drv = good_driver_c::type_id::create("drv", this);
  endfunction
endclass

// Wrappers that forward a field-name variable configure no particular
// field: their different types are not a mismatch.
class good_cfg_wrappers_c extends uvm_component;
  `uvm_component_utils(good_cfg_wrappers_c)

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction : new

  function void set_int(string field_name, int value);
    uvm_config_db#(int)::set(this, "", field_name, value);
  endfunction : set_int

  function bit get_str(string field_name, inout string value);
    return uvm_config_db#(string)::get(this, "", field_name, value);
  endfunction : get_str
endclass : good_cfg_wrappers_c

// Cross-component bit configuration with 1'b1 literal matches specialization T=bit.
class good_bit_scb_c extends uvm_scoreboard;
  `uvm_component_utils(good_bit_scb_c)
  bit check_sram;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    void'(uvm_config_db#(bit)::get(this, "", "check_sram", check_sram));
  endfunction
endclass

class good_bit_env_c extends uvm_env;
  `uvm_component_utils(good_bit_env_c)
  good_bit_scb_c scb;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    uvm_config_db#(bit)::set(this, "*", "check_sram", 1'b1);
    scb = good_bit_scb_c::type_id::create("scb", this);
  endfunction
endclass
