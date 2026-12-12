//! IEEE 1800-2005 through IEEE 1800-2023 conformance and [`EditionPolicy`] test suite.

use svlang::{Compilation, DiagnosticStage, Driver, EditionPolicy, KeywordVersion, LrmFeature};

#[test]
fn edition_policy_disables_older_editions_and_begin_keywords() {
    // Table-driven constructors & runtime + compile-time mask intersection.
    let min_2012 = EditionPolicy::min_edition(KeywordVersion::V1800_2012);
    assert!(!min_2012.is_edition_enabled(KeywordVersion::V1364_1995));
    assert!(!min_2012.is_edition_enabled(KeywordVersion::V1364_2005));
    assert!(!min_2012.is_edition_enabled(KeywordVersion::V1800_2005));
    assert!(!min_2012.is_edition_enabled(KeywordVersion::V1800_2009));
    assert_eq!(min_2012.is_edition_enabled(KeywordVersion::V1800_2012), cfg!(feature = "edition-2012"));
    assert_eq!(min_2012.is_edition_enabled(KeywordVersion::V1800_2017), cfg!(feature = "edition-2017"));
    assert!(min_2012.is_edition_enabled(KeywordVersion::V1800_2023));

    let only_2023 = EditionPolicy::sv2023_only();
    assert_eq!(only_2023.default_edition, KeywordVersion::V1800_2023);
    assert!(only_2023.is_edition_enabled(KeywordVersion::V1800_2023));
    assert!(!only_2023.is_edition_enabled(KeywordVersion::V1800_2017));
    assert!(!only_2023.is_edition_enabled(KeywordVersion::V1800_2012));
    assert!(!only_2023.is_edition_enabled(KeywordVersion::V1800_2005));

    let no_2005 = EditionPolicy::all().disable(KeywordVersion::V1800_2005);
    assert!(!no_2005.is_edition_enabled(KeywordVersion::V1800_2005));
    assert!(no_2005.is_edition_enabled(KeywordVersion::V1800_2023));

    let no_triple = EditionPolicy::sv2023_only().disable_feature(LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS);
    assert!(!no_triple.supports(KeywordVersion::V1800_2023, LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS));
    assert!(no_triple.supports(KeywordVersion::V1800_2023, LrmFeature::SV2023_ARRAY_MAP));

    // `begin_keywords "1800-2005" produces a clear diagnostic when disabled.
    let src_2005 = r#"
`begin_keywords "1800-2005"
module m_2005;
    logic x;
endmodule
`end_keywords
"#;
    for policy in [min_2012, only_2023, no_2005] {
        let comp = Driver::new()
            .edition_policy(policy)
            .add_source("disabled_2005.sv", src_2005)
            .compile()
            .expect("compilation should complete with diagnostics");
        assert!(
            comp.diagnostics()
                .iter()
                .any(|d| d.stage == DiagnosticStage::Preprocessor
                    && d.message.contains("1800-2005 is disabled by the active EditionPolicy")),
            "expected disabled EditionPolicy diagnostic for 1800-2005 under {policy:?}, got {:?}",
            comp.diagnostics()
        );
    }

    // `begin_keywords "1800-2023" succeeds under all three policies.
    let src_2023 = r#"
`begin_keywords "1800-2023"
module m_2023 (
    input  logic a,
    output logic y
);
    assign y = a;
endmodule
`end_keywords
"#;
    for policy in [min_2012, only_2023, no_2005] {
        let comp = Driver::new()
            .edition_policy(policy)
            .add_source("enabled_2023.sv", src_2023)
            .compile()
            .expect("1800-2023 must compile");
        assert!(comp.diagnostics().is_empty(), "unexpected diagnostics for {policy:?}: {:?}", comp.diagnostics());
    }

    // Policy default_edition controls keyword recognition when no `begin_keywords is active.
    if cfg!(feature = "edition-2005") {
        let comp = Driver::new()
            .edition_policy(EditionPolicy::only(KeywordVersion::V1800_2005))
            .add_source(
                "default_2005.sv",
                "module m_def2005; logic checker, let, unique0, nettype, implements, soft; endmodule\n",
            )
            .compile()
            .expect("default 1800-2005 edition should compile");
        assert!(comp.diagnostics().is_empty(), "unexpected diagnostics: {:?}", comp.diagnostics());
    }
}

#[test]
fn sv2005_keyword_isolation_alias_and_extern() {
    if !cfg!(feature = "edition-2005") {
        return;
    }

    let src = r#"
`default_nettype none
`begin_keywords "1800-2005"

extern module ext_leaf (input wire a, output wire y);

module ext_leaf (input wire a, output wire y);
    assign y = a;
endmodule

module sv2005_top (
    input  wire in_a,
    output wire out_y
);
    // Keywords introduced in 1800-2009 / 1800-2012 are legal identifiers under 1800-2005.
    logic checker;
    logic let;
    logic unique0;
    logic nettype;
    logic implements;
    logic soft;

    wire alias_a;
    wire alias_b;
    alias alias_a = alias_b;
    assign alias_a = in_a;

    ext_leaf u_leaf (.a(alias_b), .y(out_y));

    initial begin
        checker = 1'b0;
        let = 1'b1;
        unique0 = checker ^ let;
        nettype = unique0;
        implements = nettype;
        soft = implements;
    end
endmodule

package sv2005_std_pkg;
    class runner;
        std::semaphore sem;
        function new();
            sem = new(1);
        endfunction
    endclass
endpackage

`end_keywords
`default_nettype wire
"#;
    let comp = Compilation::from_source("sv2005_conformance.sv", src);
    let (diags, _elab) = comp.check();
    assert!(diags.is_empty(), "expected 0 diagnostics for IEEE 1800-2005 conformance, got {diags:?}");
}

#[test]
fn sv2009_checker_let_unique0_package_export_and_sva_ltl() {
    if !cfg!(feature = "edition-2009") {
        return;
    }

    let src = r#"
`begin_keywords "1800-2009"

package pkg_base;
    localparam int BASE_W = 8;
    typedef logic [BASE_W-1:0] byte_t;
endpackage

package pkg_reexport;
    import pkg_base::*;
    export pkg_base::*;
    localparam int EXTRA_W = BASE_W + 1;
endpackage

checker proto_chk (
    input logic clk,
    input logic rst_n,
    input logic req,
    input logic gnt
);
    default disable iff (!rst_n);

    let active_req(r) = (r === 1'b1);

    property p_ltl_response;
        @(posedge clk) active_req(req) implies s_eventually gnt;
    endproperty

    property p_ltl_until;
        @(posedge clk) req |-> (req until gnt);
    endproperty

    property p_ltl_next;
        @(posedge clk) accept_on (!rst_n) (req |-> nexttime strong(gnt));
    endproperty

    a_resp:  assert property (p_ltl_response);
    a_until: assert property (p_ltl_until);
    a_next:  assert property (p_ltl_next);
endchecker

module sv2009_top (
    input  logic       clk,
    input  logic       rst_n,
    input  logic       req,
    input  logic       gnt,
    input  logic [1:0] sel,
    output logic [7:0] out_v
);
    import pkg_reexport::*;

    // Keywords introduced in 1800-2012 remain legal identifiers under 1800-2009.
    logic nettype;
    logic implements;
    logic interconnect;
    logic soft;

    byte_t val;

    always_comb begin
        nettype = req;
        implements = gnt;
        interconnect = nettype & implements;
        soft = interconnect;
        val = '0;
        unique0 case (sel)
            2'b00: val = 8'h11;
            2'b01: val = 8'h22;
            2'b10: val = 8'h33;
        endcase
        out_v = soft ? val : 8'h00;
    end

    proto_chk u_chk (.clk(clk), .rst_n(rst_n), .req(req), .gnt(gnt));
endmodule

`end_keywords
"#;
    let comp = Compilation::from_source("sv2009_conformance.sv", src);
    let (diags, _elab) = comp.check();
    assert!(diags.is_empty(), "expected 0 diagnostics for IEEE 1800-2009 conformance, got {diags:?}");
}

#[test]
fn sv2012_interface_class_nettype_interconnect_and_constraints() {
    if !cfg!(feature = "edition-2012") {
        return;
    }

    let pos_src = r#"
`begin_keywords "1800-2012"

package sv2012_pkg;
    interface class readable_if;
        pure virtual function int read_val();
    endclass

    interface class writable_if;
        pure virtual function void write_val(int v);
    endclass

    interface class rw_if extends readable_if, writable_if;
        pure virtual function bit is_ready();
    endclass

    class reg_item implements rw_if;
        rand int unsigned addr;
        rand int unsigned tag;
        rand int unsigned slot;
        int storage;

        constraint c_soft_addr {
            soft addr inside {[0:255]};
        }
        constraint c_unique_ids {
            unique { addr, tag, slot };
        }

        virtual function int read_val();
            return storage;
        endfunction

        virtual function void write_val(int v);
            storage = v;
        endfunction

        virtual function bit is_ready();
            return 1'b1;
        endfunction
    endclass
endpackage

module sv2012_top (
    input  logic clk,
    output logic done
);
    typedef struct {
        real voltage;
        real current;
    } analog_t;

    function automatic analog_t resolve_analog(input analog_t drivers[]);
        analog_t res;
        res.voltage = 0.0;
        res.current = 0.0;
        foreach (drivers[i]) begin
            res.voltage += drivers[i].voltage;
            res.current += drivers[i].current;
        end
        return res;
    endfunction

    nettype analog_t resolved_analog_t with resolve_analog;
    resolved_analog_t bus_net;
    interconnect [3:0] ic_bus;

    assign done = clk;
endmodule

`end_keywords
"#;
    let pos_comp = Compilation::from_source("sv2012_pos.sv", pos_src);
    let (pos_diags, _elab) = pos_comp.check();
    assert!(pos_diags.is_empty(), "expected 0 diagnostics for IEEE 1800-2012 positive test, got {pos_diags:?}");

    // Negative interface class conformance checks (IEEE 1800-2012 Clause 8.26):
    // 1. An interface class cannot contain data member properties.
    let neg_data_member = r#"
package neg_ic_member_pkg;
    interface class bad_ic;
        int illegal_field;
        pure virtual function void ping();
    endclass
endpackage
"#;
    let neg_comp1 = Compilation::from_source("sv2012_neg_ic_member.sv", neg_data_member);
    let (neg_diags1, _) = neg_comp1.check();
    assert!(
        !neg_diags1.is_empty(),
        "expected diagnostic for data member inside interface class, got none"
    );

    // 2. A class cannot `extends` an interface class (must use `implements`).
    let neg_extends_ic = r#"
package neg_ic_extends_pkg;
    interface class my_ic;
        pure virtual function void ping();
    endclass
    class bad_impl extends my_ic;
        virtual function void ping();
        endfunction
    endclass
endpackage
"#;
    let neg_comp2 = Compilation::from_source("sv2012_neg_ic_extends.sv", neg_extends_ic);
    let (neg_diags2, _) = neg_comp2.check();
    assert!(
        !neg_diags2.is_empty(),
        "expected diagnostic for non-interface class extending an interface class, got none"
    );
}

#[test]
fn sv2017_deferred_assertions_and_casts() {
    if !cfg!(feature = "edition-2017") {
        return;
    }

    let src = r#"
`begin_keywords "1800-2017"

module sv2017_top (
    input  logic [7:0]  in_a,
    input  logic [7:0]  in_b,
    input  logic        valid,
    output logic [15:0] out_sum
);
    typedef logic [15:0] word16_t;

    logic [15:0] wide_a;
    logic [15:0] wide_b;
    int signed   s_val;

    always_comb begin
        wide_a  = word16_t'(in_a);
        wide_b  = 16'(in_b);
        s_val   = int'(signed'(in_a)) + int'(unsigned'(in_b));
        out_sum = wide_a + wide_b + word16_t'(s_val);

        a_obs:   assert #0 (!valid || (out_sum >= wide_a));
        m_obs:   assume #0 (in_a == in_a);
        c_obs:   cover  #0 (valid && (out_sum != 16'h0));

        a_final: assert final (!valid || (wide_a == {8'd0, in_a}));
        m_final: assume final (in_b == in_b);
        c_final: cover  final (valid);
    end
endmodule

`end_keywords
"#;
    let comp = Compilation::from_source("sv2017_conformance.sv", src);
    let (diags, _elab) = comp.check();
    assert!(diags.is_empty(), "expected 0 diagnostics for IEEE 1800-2017 conformance, got {diags:?}");
}

#[test]
fn sv2023_triple_quote_overrides_weak_ref_array_map_and_type_ops() {
    let src = r#"
`begin_keywords "1800-2023"

`define FEAT_A 1
`define FEAT_C 1
`ifdef ((FEAT_A && !FEAT_B) || FEAT_C)
localparam int COND_OK = 1;
`else
localparam int COND_OK = 0;
`endif

package sv2023_pkg;
    typedef struct packed {
        logic [7:0] lo;
        logic [7:0] hi;
    } pair_t;

    typedef union soft packed {
        logic [15:0] word;
        logic [7:0]  low_byte;
    } soft_u_t;

    class base_item;
        int id;
        function new(int init_id = 0);
            id = init_id;
        endfunction
        virtual function :initial int compute(int x);
            return x + id;
        endfunction
    endclass

    class mid_item extends base_item;
        function new(default);
        endfunction
        virtual function :extends int compute(int x);
            return super.compute(x) * 2;
        endfunction
    endclass

    class :final leaf_item extends mid_item;
        rand int unsigned weight_sel;
        constraint c_dist_default {
            weight_sel dist { [0:3] := 1, default :/ 2 };
        }
        function :final int compute(int x);
            return super.compute(x) + 1;
        endfunction
    endclass

    function automatic string banner();
        return """IEEE 1800-2023
"triple-quoted"
multiline string""";
    endfunction

    function automatic int run_sv2023_helpers();
        leaf_item obj = new(5);
        weak_reference #(leaf_item) wr = new(obj);
        int src_arr[4] = '{1, 2, 3, 4};
        int doubled[$];
        doubled = src_arr.map(x) with (x * 2);
        return (wr.get() != null) ? (doubled.size() + obj.compute(1)) : 0;
    endfunction
endpackage

module typed_box #(
    parameter type struct ST = sv2023_pkg::pair_t
) (
    input  ST    in_s,
    output logic same_type
);
    ST other_s;
    localparam bit SAME = (type(in_s) == type(other_s));
    if (!SAME) begin
        $error("expected identical types");
    end
    assign other_s   = in_s;
    assign same_type = SAME;
endmodule

module sv2023_top (
    input  logic [15:0] in_word,
    output logic        ok
);
    import sv2023_pkg::*;

    pair_t p_in;
    soft_u_t u_val;
    logic box_ok;

    assign p_in  = pair_t'(in_word);
    assign u_val.word = in_word;

    typed_box #(.ST(pair_t)) u_box (
        .in_s(p_in),
        .same_type(box_ok)
    );

    assign ok = box_ok & (COND_OK == 1) & (u_val.low_byte[0] | 1'b1);
endmodule

`end_keywords
"#;
    let comp = Compilation::from_source("sv2023_conformance.sv", src);
    let (diags, _elab) = comp.check();
    assert!(diags.is_empty(), "expected 0 diagnostics for IEEE 1800-2023 conformance, got {diags:?}");
}
