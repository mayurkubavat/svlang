// IEEE 1800-2023 Clauses 6–7 advanced mixed data types:
// forward typedef enum/struct/union, typedef-backed enum base type, parameterized
// enum name ranges (E_BASE[N], E_HI[1:N]), nested anonymous packed struct/union,
// tagged union with unpacked struct payloads + queues/assoc arrays, member type(s.addr)
// passed as a type parameter, and unpacked structs containing class & vif handles.
package mix_types_pkg;
  typedef enum state_e;
  typedef struct hdr_s;
  typedef union pay_u;

  typedef logic [2:0] u3_t;
  typedef enum u3_t {
    ST_IDLE = 3'd0,
    ST_OP[2:4] = 3'd1,
    ST_DONE = 3'd7
  } state_e;

  typedef union packed {
    logic [15:0] raw;
    struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } bytes;
  } pay_u;

  typedef struct packed {
    state_e          st;
    pay_u            pay;
    logic [1:0][3:0] nibs;
  } hdr_s;

  typedef struct {
    int    x = 1;
    string name = "ok";
  } meta_t;

  typedef union tagged {
    void   None;
    meta_t Some;
  } opt_meta_t;

  typedef opt_meta_t  opt_q_t[$];
  typedef meta_t      meta_aa_t[string];
  typedef logic [7:0] byte_grid_t[2][4];
endpackage

interface mix_simple_if;
  logic sig;
endinterface

class mix_item_c;
  int v;
endclass

module mix_leaf #(
  parameter type T = logic [7:0]
) (
  input  T a,
  output T b
);
  assign b = a;
endmodule

module mixed_data_types_advanced #(
  parameter int N = 3
) (
  input  mix_types_pkg::hdr_s in_h,
  output logic [7:0]          hi_o,
  output logic [15:0]         mix_o
);
  import mix_types_pkg::*;

  typedef enum logic [3:0] {
    E_BASE[N]   = 4'd0,
    E_HI[1:N]   = 4'd8
  } param_e;

  typedef struct packed {
    struct packed {
      logic [3:0] a;
      logic [3:0] b;
    } lo;
    union packed {
      logic [7:0] raw;
      struct packed {
        logic [3:0] x;
        logic [3:0] z;
      } nib;
    } hi;
  } nested_mix_t;

  nested_mix_t m;
  type(in_h.pay.bytes.hi) hi_pipe;

  mix_leaf #(type(in_h.pay.bytes.hi)) u_leaf (
    .a(in_h.pay.bytes.hi),
    .b(hi_pipe)
  );

  always_comb begin
    m.lo.a   = E_BASE0;
    m.lo.b   = E_HI1;
    m.hi.raw = 8'hA5;
  end

  assign hi_o  = hi_pipe;
  assign mix_o = m;

  typedef struct {
    mix_item_c            obj;
    virtual mix_simple_if vif;
    int                   arr[];
  } bundle_t;

  mix_simple_if u_if();
  opt_q_t       q;
  meta_aa_t     aa;
  byte_grid_t   g;
  bundle_t      b;

  initial begin
    automatic opt_meta_t o = tagged Some '{x: 5, name: "hi"};
    q.push_back(o);
    aa["k"] = '{x: 9, name: "v"};
    g[0][0] = 8'h33;
    b.obj = new();
    b.vif = u_if;
    b.arr = new[4];
  end
endmodule
