// IEEE 1800-2023 positive conformance: nested `rand` sub-object cross-constraints
// (§18.4, §18.5.8), parameterized class mixin `typedef` chains across package,
// module, and block scopes (§8.15, §8.25), concrete `class` inside an `interface`
// referencing outer interface signals across dual instances (Annex A.1.6, §6.22,
// §23.8–23.9), typed constructor calls `D::new(args)` (§8.8), and ANSI interface
// & modport ports after directional ports including comma-chained headers (§23.2.2.3).

package ieee2023_oop_pkg;
    virtual class addr_policy;
        rand bit [7:0] addr;
    endclass

    class high_region_policy extends addr_policy;
        constraint c_high { addr >= 8'hC0; addr[0] == 1'b1; }
    endclass

    class crv_txn;
        rand addr_policy pol;
        rand bit [7:0] addr;
        constraint c_bind { addr == pol.addr; }
    endclass

    class base_txn;
        int id;
        function new(int id = 0);
            this.id = id;
        endfunction
        virtual function string describe();
            return $sformatf("id=%0d", id);
        endfunction
    endclass

    class ts_mixin #(type BASE = base_txn) extends BASE;
        int ts;
        function new(int id = 0, int ts = 0);
            super.new(id);
            this.ts = ts;
        endfunction
        virtual function string describe();
            return $sformatf("%s@%0d", super.describe(), ts);
        endfunction
    endclass

    class tag_mixin #(type BASE = base_txn) extends BASE;
        string tag;
        function new(int id = 0, int ts = 0, string tag = "");
            super.new(id, ts);
            this.tag = tag;
        endfunction
        virtual function string describe();
            return $sformatf("[%s]%s", tag, super.describe());
        endfunction
    endclass

    typedef ts_mixin#(base_txn) pkg_ts_t;
    typedef tag_mixin#(pkg_ts_t) pkg_full_t;

    virtual class bfm_proxy;
        pure virtual task drive(input logic [7:0] v);
        pure virtual function logic [7:0] peek();
    endclass

    class ctor_base;
        int v;
        function new(int x = 0);
            v = x;
        endfunction
    endclass

    class ctor_derived extends ctor_base;
        function new(int x = 0);
            super.new(x + 1);
        endfunction
    endclass
endpackage

interface ieee2023_bus_if(input logic clk);
    logic [7:0] data;
    logic a, b;

    modport mp(input a, output b);

    class concrete_bfm extends ieee2023_oop_pkg::bfm_proxy;
        virtual task drive(input logic [7:0] v);
            @(posedge clk);
            data <= v;
        endtask
        virtual function logic [7:0] peek();
            return data;
        endfunction
    endclass

    concrete_bfm bfm = new();
endinterface

module ieee2023_if_child(
    input logic clk,
    ieee2023_bus_if b1, b2,
    ieee2023_bus_if.mp b3
);
    always_ff @(posedge clk) begin
        b1.b <= b1.a;
        b2.b <= b2.a;
        b3.b <= b3.a;
    end
endmodule

module ieee2023_oop_interface_and_crv_top;
    import ieee2023_oop_pkg::*;

    logic clk = 1'b0;
    ieee2023_bus_if u_if0(clk);
    ieee2023_bus_if u_if1(clk);
    ieee2023_bus_if u_if2(clk);

    ieee2023_if_child u_child(clk, u_if0, u_if1, u_if2.mp);

    typedef ts_mixin#(base_txn) mod_ts_t;
    typedef tag_mixin#(mod_ts_t) mod_full_t;

    initial begin
        typedef ts_mixin#(base_txn) blk_ts_t;
        typedef tag_mixin#(blk_ts_t) blk_full_t;

        automatic crv_txn t = new();
        automatic high_region_policy p = new();
        automatic pkg_full_t pf = new(1, 10, "PKG");
        automatic mod_full_t mf = new(2, 20, "MOD");
        automatic blk_full_t bf = new(3, 30, "BLK");
        automatic bfm_proxy p0 = u_if0.bfm;
        automatic bfm_proxy p1 = u_if1.bfm;
        automatic ctor_base cb = ctor_derived::new(7);

        t.pol = p;
        void'(t.randomize());
        $display("%s %s %s %0d", pf.describe(), mf.describe(), bf.describe(), cb.v);
        p0.drive(8'hAA);
        p1.drive(8'h55);
    end
endmodule
