// IEEE 1800-2023 §7.2.2 & §7.3 negative conformance tests:
// Member default initializers are illegal on packed structs and on unions.
module struct_union_default_init_errors;
  typedef struct packed {
    logic [3:0] a = 4'h1;
    logic [3:0] b;
  } bad_packed_struct_t;

  typedef union {
    int a = 1;
    int b;
  } bad_unpacked_union_t;

  bad_packed_struct_t  ps;
  bad_unpacked_union_t uu;
endmodule
