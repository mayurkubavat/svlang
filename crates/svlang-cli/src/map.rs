//! `svlang map`: the component tree of a UVM testbench, as text or JSON.
//!
//!     svlang map [--json] [--bench N] [--include-library] [--] <compile options>

use std::collections::HashSet;
use std::process::ExitCode;

use svlang_lint::json::quote_str;
use svlang_model::{Class, Design};

struct Opts {
    json: bool,
    bench: usize,
    include_library: bool,
    compile: Vec<String>,
}

fn parse(raw_args: &[String]) -> Result<Opts, Option<String>> {
    let mut o = Opts { json: false, bench: 0, include_library: false, compile: vec![] };
    let mut args = raw_args.iter();
    while let Some(a) = args.next() {
        match a.as_str() {
            "--json" => o.json = true,
            "--include-library" => o.include_library = true,
            "--bench" => {
                o.bench =
                    args.next().and_then(|n| n.parse().ok()).ok_or_else(|| Some("--bench needs a count".into()))?;
            }
            "--" => {
                o.compile.extend(args.cloned());
                break;
            }
            "-h" | "--help" => return Err(None),
            _ => o.compile.push(a.clone()),
        }
    }
    if o.compile.is_empty() {
        return Err(Some("no sources given".into()));
    }
    Ok(o)
}

fn tree_text(d: &Design, c: &Class, inst: &str, depth: usize, seen: &mut HashSet<u32>, out: &mut String) {
    out.push_str(&format!(
        "{}{} : {} ({}) {}:{}\n",
        "  ".repeat(depth),
        inst,
        c.name,
        c.uvm.as_str(),
        d.file_name(c.loc),
        c.loc.line
    ));
    if !seen.insert(c.id) {
        return;
    }
    for (p, t) in d.child_components(c) {
        tree_text(d, t, &p.name, depth + 1, seen, out);
    }
    seen.remove(&c.id);
}

fn tree_json(d: &Design, c: &Class, inst: &str, seen: &mut HashSet<u32>) -> String {
    let mut kids = Vec::new();
    if seen.insert(c.id) {
        for (p, t) in d.child_components(c) {
            kids.push(tree_json(d, t, &p.name, seen));
        }
        seen.remove(&c.id);
    }
    format!(
        "{{\"instance\":{},\"class\":{},\"role\":\"{}\",\"file\":{},\"line\":{},\"children\":[{}]}}",
        quote_str(inst),
        quote_str(&c.name),
        c.uvm.as_str(),
        quote_str(d.file_name(c.loc)),
        c.loc.line,
        kids.join(",")
    )
}

/// Executes the `svlang map` subcommand to print a UVM testbench component tree
/// as text or JSON, or run `--bench N` timing measurements.
pub fn run(raw_args: &[String]) -> ExitCode {
    let o = match parse(raw_args) {
        Ok(o) => o,
        Err(None) => {
            println!("usage: svlang map [--json] [--bench N] [--include-library] [--] <compile options>");
            return ExitCode::SUCCESS;
        }
        Err(Some(e)) => {
            eprintln!("svlang map: {e}");
            eprintln!("usage: svlang map [--json] [--bench N] [--include-library] [--] <compile options>");
            return ExitCode::from(2);
        }
    };

    if o.bench > 0 {
        return bench(&o);
    }

    let d = match svlang_model::load(&o.compile) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("svlang map: {e}");
            return ExitCode::from(3);
        }
    };
    let roots: Vec<&Class> = d
        .classes()
        .iter()
        .filter(|c| c.uvm == svlang_model::UvmKind::Test && !c.is_virtual)
        .filter(|c| o.include_library || !(c.is_library || c.name.starts_with("uvm_")))
        .collect();
    let mut seen = HashSet::new();
    if o.json {
        let tests: Vec<String> = roots.iter().map(|c| tree_json(&d, c, "uvm_test_top", &mut seen)).collect();
        println!(
            "{{\"schema\":\"svlang-map/1\",\"compile_errors\":{},\"classes\":{},\"tests\":[{}]}}",
            d.compile_errors(),
            d.classes().len(),
            tests.join(",")
        );
    } else {
        let mut out = String::new();
        for c in &roots {
            tree_text(&d, c, "uvm_test_top", 0, &mut seen, &mut out);
        }
        if roots.is_empty() {
            out.push_str("no uvm_test classes found\n");
        }
        print!("{out}");
        eprintln!("svlang map: {} classes, {} compile errors", d.classes().len(), d.compile_errors());
    }
    ExitCode::SUCCESS
}

fn median_f64(mut v: Vec<f64>) -> f64 {
    if v.is_empty() {
        return 0.0;
    }
    v.sort_by(f64::total_cmp);
    v[v.len() / 2]
}

fn fmt_json_f64(val: f64, prec: usize) -> String {
    if val.is_finite() {
        format!("{val:.prec$}")
    } else {
        "null".into()
    }
}

#[allow(clippy::too_many_arguments)]
fn format_bench_json(
    runs: usize,
    classes: usize,
    members: usize,
    parse: f64,
    elab: f64,
    model: f64,
    copy: f64,
    wall: f64,
) -> String {
    let cpp = parse + elab + model;
    let (copy_pct, wall_over_cpp_pct) =
        if cpp > 0.0 && cpp.is_finite() { (copy / cpp * 100.0, (wall - cpp) / cpp * 100.0) } else { (0.0, 0.0) };
    format!(
        "{{\"runs\":{},\"classes\":{},\"members\":{},\"parse_ms\":{},\"elaborate_ms\":{},\"model_ms\":{},\
\"copy_ms\":{},\"setup_ms\":{},\"wall_ms\":{},\"cpp_ms\":{},\"copy_pct\":{},\"wall_over_cpp_pct\":{}}}",
        runs,
        classes,
        members,
        fmt_json_f64(parse, 1),
        fmt_json_f64(elab, 1),
        fmt_json_f64(model, 1),
        fmt_json_f64(copy, 2),
        fmt_json_f64(wall - cpp - copy, 1),
        fmt_json_f64(wall, 1),
        fmt_json_f64(cpp, 1),
        fmt_json_f64(copy_pct, 2),
        fmt_json_f64(wall_over_cpp_pct, 2)
    )
}

fn bench(o: &Opts) -> ExitCode {
    type Row = (svlang_model::Timings, f64, usize, usize);
    let mut rows: Vec<Row> = Vec::new();
    for _ in 0..o.bench {
        let start = std::time::Instant::now();
        let d = match svlang_model::load(&o.compile) {
            Ok(d) => d,
            Err(e) => {
                eprintln!("svlang map: {e}");
                return ExitCode::from(3);
            }
        };
        let wall = start.elapsed().as_secs_f64() * 1e3;
        let t = d.timings();
        let members: usize = d.classes().iter().map(|c| c.properties.len() + c.methods.len()).sum();
        rows.push((t, wall, d.classes().len(), members));
    }
    let med = |f: &dyn Fn(&Row) -> f64| median_f64(rows.iter().map(f).collect());
    let parse = med(&|r| r.0.parse_ms);
    let elab = med(&|r| r.0.elaborate_ms);
    let model = med(&|r| r.0.model_ms);
    let copy = med(&|r| r.0.copy_ms);
    let wall = med(&|r| r.1);
    println!("{}", format_bench_json(o.bench, rows[0].2, rows[0].3, parse, elab, model, copy, wall));
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn median_handles_nan_without_panicking() {
        let m = median_f64(vec![f64::NAN, 1.0, 2.0]);
        assert!(m.is_finite());
    }

    #[test]
    fn bench_json_guards_zero_cpp_and_non_finite_values() {
        let zero = format_bench_json(1, 0, 0, 0.0, 0.0, 0.0, 0.0, 0.5);
        assert!(!zero.contains("NaN") && !zero.contains("inf"), "invalid JSON on cpp == 0: {zero}");
        let parsed = svlang_lint::json::parse(&zero).expect("zero-cpp bench JSON must parse");
        assert_eq!(parsed.get("copy_pct"), &svlang_lint::json::Json::Num(0.0));
        assert_eq!(parsed.get("wall_over_cpp_pct"), &svlang_lint::json::Json::Num(0.0));

        let non_finite = format_bench_json(1, 0, 0, f64::NAN, 0.0, 0.0, f64::INFINITY, 1.0);
        assert!(!non_finite.contains("NaN") && !non_finite.contains("inf"), "invalid JSON: {non_finite}");
        let parsed2 = svlang_lint::json::parse(&non_finite).expect("non-finite bench JSON must parse");
        assert!(parsed2.get("parse_ms").is_null());
        assert!(parsed2.get("copy_ms").is_null());
    }
}
