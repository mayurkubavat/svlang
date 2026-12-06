// IEEE 1800-2023 Clause 34 protected envelopes (`pragma protect key_block/data_block),
// legacy Verilog/EDA `protect/`endprotect and `protected/`endprotected blocks,
// and synthesis translate_off/translate_on + full_case/parallel_case pragmas.
`pragma resetall
module protect_envelopes_and_pragmas (
  input  logic [1:0] sel,
  input  logic       a,
  output logic       y
);
`pragma protect version = 2
`pragma protect begin_protected
`pragma protect encrypt_agent = "VendorTool"
`pragma protect key_keyowner = "Vendor"
`pragma protect key_method = "rsa"
`pragma protect key_block
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA
`pragma protect data_method = "aes128-cbc"
`pragma protect encoding = (enctype="base64", line_length=64, bytes=32)
`pragma protect data_block
SGVsbG8gV29ybGQhIFRoaXMgaXMgZW5jcnlwdGVkIHBheWxvYWQgMTIzNDU2Nzg=
+/==invalid$$$tokens@@@not_sv_syntax!!!
`pragma protect end_protected

`protect
  @@@legacy_encrypted_vendor_blob_not_valid_sv###
`endprotect

`protected
  !@#$%^&*legacy_protected_blob_lines
`endprotected

  /* synopsys full_case parallel_case */
  always_comb begin
    case (sel) // synthesis full_case
      2'b00:   y = a;
      2'b01:   y = ~a;
      default: y = 1'b0;
    endcase
  end

  // synopsys translate_off
  real sim_only_time = 1.5;
  initial $display("sim_only_time=%f", sim_only_time);
  // synopsys translate_on

  /* synthesis translate_off */
  string sim_only_tag = "dbg";
  /* synthesis translate_on */

  `pragma translate_off
  int pragma_only_cnt = 0;
  `pragma translate_on
endmodule
