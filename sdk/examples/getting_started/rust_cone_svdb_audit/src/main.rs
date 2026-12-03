//! Small EDA Tool Example (~62 LOC): Safe Rust Fanin-Cone, Arrow & .svdb Auditor.
//! Consumes `libsvlang_sdk_c` purely through the safe `svlang-sdk` Rust crate.

use std::env;
use svlang_sdk::{Durability, Graph, Host};

const SV_RTL: &str = r#"
module u_timer(input logic pclk, input logic [15:0] load_q, output logic tim_irq);
  assign tim_irq = pclk & load_q[0];
endmodule
module soc_pmu_timer(input logic pclk, input logic [15:0] load_q, output logic irq_out);
  wire tim_irq_net;
  u_timer u_tim(.pclk(pclk), .load_q(load_q), .tim_irq(tim_irq_net));
  assign irq_out = tim_irq_net;
endmodule
"#;

const UPF_INTENT: &str = r#"
create_power_domain PD_AON -include_scope
create_power_domain PD_TIM -elements {u_tim}
"#;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let (maj, min) = svlang_sdk::abi_version();
    let mut host = Host::new()?;
    host.set_file("rtl/soc_pmu_timer.sv", SV_RTL, Durability::Low)?;
    host.set_file("power/soc.upf", UPF_INTENT, Durability::High)?;

    let snap = host.take_snapshot()?;
    let mut graph = snap.build_graph(Some("soc_pmu_timer"))?;
    let ent_before = graph.entity_count();

    // 1. Zero-copy Arrow C Data Interface export in Safe Rust
    let arrow = graph.export_entities_arrow()?;
    assert_eq!(arrow.row_count(), ent_before);
    assert_eq!(arrow.column_count(), 6);

    // 2. Apply non-destructive overlay & query fanin cone on irq_out
    let irq_id = graph
        .find_entity("/soc_pmu_timer/irq_out")?
        .expect("irq_out entity");
    graph.apply_overlay_str(irq_id, "rust_audit", "upf.power_domain", "domain", "PD_AON")?;
    let cone_json = graph.fanin_cone_json(irq_id, 4, 64, 4096)?;
    assert!(cone_json.contains("irq_out"));

    // 3. Immutable .svdb v2 persistence & reload round-trip
    let svdb_path = env::temp_dir().join("svlang_rust_audit.svdb");
    graph.save_svdb(&svdb_path)?;
    let reloaded = Graph::load_svdb(&svdb_path)?;
    assert_eq!(reloaded.entity_count(), ent_before);
    let _ = std::fs::remove_file(&svdb_path);

    println!(
        "RUST_TOOL_OK abi={}.{} entities={} arrow_cols={} svdb_roundtrip=1 cone_bytes={}",
        maj,
        min,
        ent_before,
        arrow.column_count(),
        cone_json.len()
    );
    Ok(())
}
