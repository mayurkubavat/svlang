# Rust SDK (`svlang`)

The `svlang` umbrella crate (`crates/svlang`) re-exports the pure-Rust IEEE 1800-2023 compiler pipeline and RTL/SVA lowering backends behind a unified `Driver` and `Compilation` API with zero external crate dependencies.

```bash
cargo add svlang
```

Full generated rustdoc is published at [docs.rs/svlang](https://docs.rs/svlang) or built locally via `cargo doc --workspace --no-deps --open`.

## Re-Exported Modules

| Module | Underlying Crate | Key Types |
| :--- | :--- | :--- |
| `svlang::source` | `sv-source` | `FileList`, simulator `-f`/`-F` parsing, `$VAR` expansion, `+incdir+`, `+define+`, `-G` |
| `svlang::lexer` | `sv-lexer` | Lossless `Token`, `TokenKind`, trivia preservation |
| `svlang::preprocessor` | `sv-preprocessor` | Clause 22 macro/include expansion, `Origin`, `overlay` |
| `svlang::syntax` | `sv-syntax` | Lossless `Tree`, `SyntaxKind`, `parse_files`, `parse_unit` |
| `svlang::semantic` | `sv-semantic` | `ElaboratedDesign`, `ExprBinder`, `SvaBinder`, `Design`, `CVal`, `SemaChecks` |
| `svlang::netlist` | `sv-netlist` | `Netlist`, `LowerConfig`, `LowerOutcome`, `blast_memories` |
| `svlang::btor2` | `sv-btor2` | Btor2 transition system writer |
| `svlang::aiger` | `sv-aiger` | Bit-blasted AIGER (`.aig` / `.aag`) writer |
| `svlang::yosys` | `sv-yosys` | Yosys word-level JSON writer |

## Quickstart (`Driver` & `Compilation`)

```rust
use svlang::{Driver, LowerConfig, SyntaxKind};

fn main() -> Result<(), svlang::Error> {
    let comp = Driver::new()
        .define("WIDTH", Some("16".into()))
        .add_source(
            "counter.sv",
            "module counter #(parameter int W = `WIDTH) (\n\
               input  logic         clk,\n\
               input  logic         rst_n,\n\
               output logic [W-1:0] q\n\
             );\n\
               always_ff @(posedge clk or negedge rst_n) begin\n\
                 if (!rst_n) q <= '0;\n\
                 else        q <= q + 1'b1;\n\
               end\n\
             endmodule\n",
        )
        .top("counter")
        .compile()?;

    let (diags, elab) = comp.check();
    assert!(diags.is_empty());

    for tree in comp.trees() {
        let count = tree
            .preorder()
            .into_iter()
            .filter(|&n| tree.kind(n) == SyntaxKind::ModuleDecl)
            .count();
        println!("modules={count}");
    }

    println!("{}", elab.hierarchy.join("\n"));

    let netlist = comp.lower_netlist(&LowerConfig::default()).unwrap_netlist();
    let model = svlang::btor2::write(&netlist, &svlang::btor2::Options::default())
        .expect("btor2 lowering");
    println!("states={} btor2_bytes={}", netlist.states.len(), model.btor2.len());
    Ok(())
}
```

## Compiling Simulator Arguments

Use `Compilation::from_args` to ingest an existing simulator filelist directly:

```rust
let comp = svlang::Compilation::from_args(["-f", "sim/rtl.f", "-top", "soc_top"])?;
for diag in comp.diagnostics() {
    eprintln!("{diag}");
}
```

## Runnable Examples

Source examples live under [`crates/svlang/examples/`](https://github.com/mayurkubavat/svlang/tree/main/crates/svlang/examples):

```bash
cargo run -p svlang --example custom_linter
cargo run -p svlang --example elab_hierarchy
cargo run -p svlang --example rtl_netlist
```
