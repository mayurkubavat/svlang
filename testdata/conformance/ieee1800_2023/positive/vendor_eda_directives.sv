// IEEE 1800-2023 §22.10–§22.14 and legacy Verilog-2001 / EDA vendor compiler directives.
`celldefine
`begin_keywords "1800-2023"
`unconnected_drive pull1
`suppress_faults
`enable_portfaults
`accelerate
`delay_mode_path
`delay_mode_distributed
`delay_mode_unit
`delay_mode_zero
`default_decay_time 10
`default_trireg_strength 100
`expand_vectornets
`noexpand_vectornets
`autoexpand_vectornets
`uselib dir=/tmp/vendor_cell_lib

/* verilator lint_off WIDTH */
module vendor_eda_directives (
  input  wire a,
  output wire y
);
  assign y = a;
endmodule
/* verilator lint_on WIDTH */

`noaccelerate
`disable_portfaults
`nosuppress_faults
`nounconnected_drive
`end_keywords
`endcelldefine
