// IEEE 1800-2023 §6.21 negative conformance: variable declarations with
// inline initializers inside a static procedural block, task, or function
// must explicitly specify `static` or `automatic` lifetime.

class ok_cls_621;
  int ok_field = 1;
  function void ok_method();
    int ok_m = 2;
    void'(ok_m);
  endfunction
  static function void ok_static_method();
    int ok_sm = 3;
    void'(ok_sm);
  endfunction
  extern function void ok_oob_method();
endclass

function void ok_cls_621::ok_oob_method();
  int ok_oob = 4;
  void'(ok_oob);
endfunction

interface static_if_621;
  logic ok_if_var = 1'b0;
  initial begin
    int bad_if_init = 7;
    void'(bad_if_init);
  end
endinterface

module automatic auto_mod_621;
  initial begin
    int ok_auto_mod = 10;
    void'(ok_auto_mod);
  end

  function int ok_inherited_auto_fn();
    int ok_iaf = 11;
    return ok_iaf;
  endfunction

  function static int bad_explicit_static_fn();
    int bad_esf = 6;
    return bad_esf;
  endfunction
endmodule

module implicit_static_init_errors (
  input  logic a,
  output logic y
);
  // Legal module-level variable initializer.
  int ok_mod_var = 0;

  // Legal automatic subroutines.
  function automatic int ok_auto_fn();
    int ok_af = 1;
    return ok_af;
  endfunction

  task automatic ok_auto_tk();
    int ok_at = 2;
    void'(ok_at);
  endtask

  // Illegal: implicitly static function & task local initializers.
  function int bad_static_fn();
    int bad_fn_var = 4;
    return bad_fn_var;
  endfunction

  task bad_static_tk();
    int bad_tk_var = 5;
    void'(bad_tk_var);
  endtask

  initial begin
    // Legal forms inside a static procedural block:
    static int ok_s = 1;
    automatic int ok_a = 2;
    localparam int OK_LP = 3;
    const int ok_c = 4;
    int ok_uninit;
    // Illegal: implicitly static local initializer in `initial`.
    int bad_init_var = 1;
    for (int i = 0; i < 4; i++) begin
      ok_uninit = i + ok_s + ok_a + OK_LP + ok_c + bad_init_var;
    end
  end

  always_comb begin
    // Illegal: implicitly static local initializer in `always_comb`.
    int bad_comb_var = 2;
    y = a ^ bad_comb_var[0];
  end

  final begin
    // Illegal: implicitly static local initializer in `final`.
    int bad_final_var = 3;
    void'(bad_final_var);
  end
endmodule
