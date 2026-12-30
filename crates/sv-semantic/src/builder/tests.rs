//! Unit tests for [`Builder`] RAII ambient-state guards and specialization truncation tracking.

use std::cell::{Cell, RefCell};
use std::panic::{catch_unwind, AssertUnwindSafe};

use sv_syntax::NodeId;

use super::spec_resolve::{MAX_SPECS_PER_CLASS, MAX_SPEC_ROUNDS};
use super::{Builder, CellGuard, CollectConfig, FrameGuard, NodeRef, RefCellGuard, SetInsertGuard};
use crate::fx::FxSet;

#[test]
fn raii_guards_restore_on_early_return_and_panic() {
    // CellGuard: normal exit, nested restore, and panic unwind.
    let flag = Cell::new(false);
    {
        let _g1 = CellGuard::replace(&flag, true);
        assert!(flag.get());
        let res = catch_unwind(AssertUnwindSafe(|| {
            let _g2 = CellGuard::replace(&flag, false);
            assert!(!flag.get());
            panic!("simulated unwind");
        }));
        assert!(res.is_err());
        assert!(flag.get(), "inner guard must restore outer value on panic");
    }
    assert!(!flag.get(), "outer guard must restore original value on drop");

    // RefCellGuard: restore on early return and panic.
    let cell = RefCell::new(10u32);
    fn early_return_refcell(cell: &RefCell<u32>) -> u32 {
        let _g = RefCellGuard::replace(cell, 99);
        let v = *cell.borrow();
        v
    }
    assert_eq!(early_return_refcell(&cell), 99);
    assert_eq!(*cell.borrow(), 10);

    let res = catch_unwind(AssertUnwindSafe(|| {
        let _g = RefCellGuard::replace(&cell, 42);
        assert_eq!(*cell.borrow(), 42);
        panic!("simulated refcell unwind");
    }));
    assert!(res.is_err());
    assert_eq!(*cell.borrow(), 10);

    // FrameGuard: explicit pop disarms Drop; panic unwind pops automatically.
    let stack: RefCell<Vec<&'static str>> = RefCell::new(vec!["base"]);
    {
        let g = FrameGuard::push(&stack, "a");
        assert_eq!(*stack.borrow(), vec!["base", "a"]);
        assert_eq!(g.pop(), Some("a"));
    }
    assert_eq!(*stack.borrow(), vec!["base"]);

    let res = catch_unwind(AssertUnwindSafe(|| {
        let _g = FrameGuard::push(&stack, "temp");
        assert_eq!(*stack.borrow(), vec!["base", "temp"]);
        panic!("simulated frame unwind");
    }));
    assert!(res.is_err());
    assert_eq!(*stack.borrow(), vec!["base"]);

    // SetInsertGuard: rejects duplicates and removes entry on drop/panic.
    let visiting: RefCell<FxSet<NodeRef>> = RefCell::new(FxSet::default());
    let key = NodeRef { tree: 0, node: NodeId(7) };
    {
        let _g = SetInsertGuard::insert(&visiting, key).expect("first insert succeeds");
        assert!(SetInsertGuard::insert(&visiting, key).is_none(), "duplicate insert rejected");
        assert!(visiting.borrow().contains(&key));
    }
    assert!(!visiting.borrow().contains(&key));

    let res = catch_unwind(AssertUnwindSafe(|| {
        let _g = SetInsertGuard::insert(&visiting, key).expect("re-insert after drop succeeds");
        panic!("simulated set unwind");
    }));
    assert!(res.is_err());
    assert!(!visiting.borrow().contains(&key));
}

#[test]
fn builder_ambient_guards_rollback_on_panic() {
    let trees = [sv_syntax::parse_source("module m; endmodule\n", "t.sv", sv_syntax::Options::default())];
    let b = Builder::new(&trees).with_collect_config(CollectConfig::designs_only());
    assert!(b.config.collect_designs);
    assert!(!b.config.collect_block_consts);

    let key = NodeRef { tree: 0, node: NodeId(1) };
    let res = catch_unwind(AssertUnwindSafe(|| {
        let _k = b.enter_keying();
        let _s = b.enter_sig_off();
        let _i = b.enter_invalid_scope();
        b.eval.invalid.set(true);
        let _f = b.push_frame(Default::default());
        let _ft = b.push_ftypes(Default::default());
        let _ss = b.push_sig_scope();
        let _d = b.enter_dim_visiting(key).expect("dim insert");
        assert!(b.eval.keying.get());
        assert_eq!(b.eval.sig_off.get(), 1);
        assert!(b.eval.invalid.get());
        assert_eq!(b.eval.frames.borrow().len(), 1);
        assert_eq!(b.eval.ftypes.borrow().len(), 1);
        assert_eq!(b.eval.sig_scopes.borrow().len(), 1);
        assert!(b.eval.dim_visiting.borrow().contains(&key));
        panic!("unwind all builder guards");
    }));
    assert!(res.is_err());
    assert!(!b.eval.keying.get());
    assert_eq!(b.eval.sig_off.get(), 0);
    assert!(!b.eval.invalid.get());
    assert!(b.eval.frames.borrow().is_empty());
    assert!(b.eval.ftypes.borrow().is_empty());
    assert!(b.eval.sig_scopes.borrow().is_empty());
    assert!(!b.eval.dim_visiting.borrow().contains(&key));
}

#[test]
fn spec_fixpoint_tracks_non_truncated_and_cap_truncation() {
    // Non-truncated case: 3 distinct specializations.
    let small_src = "\
class C #(int N = 0);
  int x;
endclass
module top;
  C #(1) c1;
  C #(2) c2;
  C #(3) c3;
endmodule
";
    let trees = [sv_syntax::parse_source(small_src, "small.sv", sv_syntax::Options::default())];
    let mut b = Builder::new(&trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    assert!(!b.spec_truncated, "3 specializations should converge without truncation");
    assert_eq!(b.spec_counts.get(&0).copied(), Some(4)); // default (0) + 1, 2, 3

    // Per-class cap truncation: exceed MAX_SPECS_PER_CLASS (256).
    let mut cap_src = String::from("class C #(int N = 0);\n  int x;\nendclass\nmodule top;\n");
    for i in 1..=(MAX_SPECS_PER_CLASS + 4) {
        cap_src.push_str(&format!("  C #({i}) c_{i};\n"));
    }
    cap_src.push_str("endmodule\n");
    let trees = [sv_syntax::parse_source(&cap_src, "cap.sv", sv_syntax::Options::default())];
    let mut b = Builder::new(&trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    assert!(b.spec_truncated, "exceeding MAX_SPECS_PER_CLASS must set spec_truncated");
    assert_eq!(b.spec_counts.get(&0).copied(), Some(MAX_SPECS_PER_CLASS));
}

#[test]
fn spec_fixpoint_tracks_round_limit_truncation() {
    // Dependent integer specialization chain: each round adds Chain#(N + 1),
    // hitting MAX_SPEC_ROUNDS (32) before convergence.
    let src = "\
class Chain #(int N = 0);
  Chain #(N + 1) next;
endclass
module top;
  Chain #(0) root;
endmodule
";
    let trees = [sv_syntax::parse_source(src, "rounds.sv", sv_syntax::Options::default())];
    let mut b = Builder::new(&trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    assert!(b.spec_truncated, "hitting MAX_SPEC_ROUNDS ({MAX_SPEC_ROUNDS}) must set spec_truncated");
    assert_eq!(b.spec_counts.get(&0).copied(), Some(MAX_SPEC_ROUNDS + 1));
}
