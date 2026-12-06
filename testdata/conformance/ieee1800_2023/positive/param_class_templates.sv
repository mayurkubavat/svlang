// IEEE 1800-2023 Clause 8 parameterized class templates:
// forward typedef class, default specialization C#()::, out-of-body parameterized
// methods C#(T, N)::m, scoped base extension, mixin extends BASE, nested parameterized
// classes, parameterized interface class + implements, and class-scoped struct casts.
package tpl_pkg;
  typedef class Box;

  class Base #(type T = int);
    T val;
    function new(T x = '0);
      val = x;
    endfunction
  endclass

  class Box #(type T = int, parameter int N = 4);
    typedef T elem_t;
    static int COUNT = N;
    T items[N];
    extern function elem_t at(int idx);
    extern static function int len();
  endclass

  function Box::elem_t Box#(T, N)::at(int idx);
    return items[idx];
  endfunction

  function int Box#(T, N)::len();
    return N;
  endfunction

  interface class ICodec #(type T = int);
    pure virtual function T decode(logic [31:0] raw);
  endclass

  class Mixin #(type BASE = Base#(int), parameter int TAG = 8) extends BASE;
    class Inner #(type U = logic [TAG-1:0]);
      U payload;
    endclass
    Inner#() in_obj;
    function new();
      super.new();
      in_obj = new();
    endfunction
  endclass

  class Derived #(type T = int) extends Mixin#(Base#(int), 8) implements ICodec#(T);
    virtual function T decode(logic [31:0] raw);
      return T'(raw);
    endfunction
  endclass

  class Cfg #(parameter int W = 8);
    typedef struct packed {
      logic [W-1:0] addr;
      logic [3:0]   tag;
    } req_t;
  endclass
endpackage

module param_class_templates (
  input  logic [11:0] raw_i,
  output logic [7:0]  addr_o
);
  import tpl_pkg::*;

  Cfg#(8)::req_t req_v;
  assign req_v  = Cfg#(8)::req_t'(raw_i);
  assign addr_o = req_v.addr;

  Box#()::elem_t default_e;
  Box#(logic [7:0], 8) b8;
  Derived#(int) d_obj;

  initial begin
    int total;
    default_e = 0;
    b8 = new();
    d_obj = new();
    total = Box#()::COUNT + Box#(logic [7:0], 8)::COUNT;
    $display("%0d %0d", total, d_obj.decode(32'h12));
  end
endmodule
