// IEEE 1800-2023 negative conformance (Policy A): `class_new` is only legal on
// the RHS of a variable declaration or blocking assignment (Annex A.2.4, A.6.2,
// A.6.5, A.8.2–A.8.4, §8.7), not as a bare `return` value or call argument.

class box_item;
    int v;
    function new(int x = 0);
        v = x;
    endfunction
    static function box_item make_illegal(int x);
        return new(x);
    endfunction
endclass

class box_log;
    function void append(box_item b);
    endfunction
endclass

module class_new_expr_errors_top;
    initial begin
        automatic box_log log = new();
        log.append(new(42));
    end
endmodule
