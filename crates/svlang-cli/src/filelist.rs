//! `svlang filelist`: read a VCS/Xcelium file list, report what is wrong with
//! it, and write it back normalized.
//!
//!     svlang filelist [--dialect any|vcs|xcelium] [--json | --args] [--load] <options, e.g. -f top.f>

use std::path::PathBuf;
use std::process::ExitCode;

use svlang::source::{Dialect, FileList, Item, ProcessEnv, Severity};
use svlang_lint::json::quote_str;

fn origin_json<T>(i: &Item<T>) -> String {
    format!(
        "\"from\":{},\"line\":{}",
        quote_str(&i.origin.file.as_ref().map(|p| p.display().to_string()).unwrap_or_default()),
        i.origin.line
    )
}

fn paths_json(items: &[Item<PathBuf>]) -> String {
    let v: Vec<String> = items
        .iter()
        .map(|i| format!("{{\"path\":{},{}}}", quote_str(&i.value.display().to_string()), origin_json(i)))
        .collect();
    format!("[{}]", v.join(","))
}

fn to_json(fl: &FileList) -> String {
    let defines: Vec<String> = fl
        .effective_defines()
        .into_iter()
        .map(|(n, v)| match v {
            Some(v) => format!("{}:{}", quote_str(&n), quote_str(&v)),
            None => format!("{}:null", quote_str(&n)),
        })
        .collect();
    let strs = |items: &[Item<String>]| -> String {
        let v: Vec<String> =
            items.iter().map(|i| format!("{{\"value\":{},{}}}", quote_str(&i.value), origin_json(i))).collect();
        format!("[{}]", v.join(","))
    };
    let diags: Vec<String> = fl
        .diagnostics
        .iter()
        .map(|d| {
            format!(
                "{{\"severity\":\"{}\",\"message\":{},\"from\":{},\"line\":{}}}",
                if d.severity == Severity::Error { "error" } else { "warning" },
                quote_str(&d.message),
                quote_str(&d.origin.file.as_ref().map(|p| p.display().to_string()).unwrap_or_default()),
                d.origin.line
            )
        })
        .collect();
    let lists: Vec<String> = fl.lists.iter().map(|p| quote_str(&p.display().to_string())).collect();
    let exts: Vec<String> = fl.library_exts.iter().map(|e| quote_str(e)).collect();
    format!(
        "{{\"schema\":\"svlang-filelist/1\",\"lists\":[{}],\"sources\":{},\"include_dirs\":{},\"defines\":{{{}}},\
\"library_dirs\":{},\"library_files\":{},\"library_exts\":[{}],\"top\":{},\"timescale\":{},\
\"uvm\":{{\"requested\":{},\"home_or_version\":{}}},\"ignored\":{},\"diagnostics\":[{}]}}",
        lists.join(","),
        paths_json(&fl.sources),
        paths_json(&fl.include_dirs),
        defines.join(","),
        paths_json(&fl.library_dirs),
        paths_json(&fl.library_files),
        exts.join(","),
        strs(&fl.top),
        fl.timescale.as_ref().map(|t| quote_str(&t.value)).unwrap_or_else(|| "null".into()),
        fl.uvm.requested,
        fl.uvm.home_or_version.as_ref().map(|v| quote_str(v)).unwrap_or_else(|| "null".into()),
        strs(&fl.ignored),
        diags.join(",")
    )
}

/// Executes the `svlang filelist` subcommand to parse, validate, and normalize
/// simulator file lists.
pub fn run(raw_args: &[String]) -> ExitCode {
    let mut dialect = Dialect::Any;
    let (mut json, mut args_out, mut load) = (false, false, false);
    let mut rest = Vec::new();
    let mut it = raw_args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--json" => json = true,
            "--args" => args_out = true,
            "--load" => load = true,
            "--dialect" => {
                dialect = match it.next().map(String::as_str) {
                    Some("any") => Dialect::Any,
                    Some("vcs") => Dialect::Vcs,
                    Some("xcelium") | Some("xrun") => Dialect::Xcelium,
                    other => {
                        eprintln!("svlang filelist: unknown dialect {other:?} (any, vcs, xcelium)");
                        return ExitCode::from(2);
                    }
                }
            }
            "-h" | "--help" => {
                println!(
                    "usage: svlang filelist [--dialect any|vcs|xcelium] [--json | --args] [--load] <options, e.g. -f top.f>"
                );
                return ExitCode::SUCCESS;
            }
            _ => rest.push(a.clone()),
        }
    }
    if rest.is_empty() {
        eprintln!(
            "usage: svlang filelist [--dialect any|vcs|xcelium] [--json | --args] [--load] <options, e.g. -f top.f>"
        );
        return ExitCode::from(2);
    }
    let cwd = std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
    let fl = FileList::read_args(&rest, &cwd, dialect, &ProcessEnv);
    let mut problems = fl.has_errors();

    if json {
        println!("{}", to_json(&fl));
    } else if args_out {
        for a in fl.to_compile_args() {
            println!("{a}");
        }
    } else {
        println!(
            "{} file list(s): {} sources, {} include dirs, {} defines, {} library dirs, {} library files, {} ignored options",
            fl.lists.len(),
            fl.sources.len(),
            fl.include_dirs.len(),
            fl.effective_defines().len(),
            fl.library_dirs.len(),
            fl.library_files.len(),
            fl.ignored.len()
        );
        if fl.uvm.requested {
            println!(
                "UVM requested from the simulator{}",
                fl.uvm.home_or_version.as_ref().map(|v| format!(" ({v})")).unwrap_or_default()
            );
        }
    }
    for d in &fl.diagnostics {
        let sev = if d.severity == Severity::Error { "error" } else { "warning" };
        eprintln!("{}: {sev}: {}", d.origin, d.message);
    }

    if load {
        let args = fl.to_compile_args();
        match svlang_model::load(&args) {
            Ok(d) => {
                eprintln!(
                    "svlang filelist: loaded {} classes from {} files, {} compile errors",
                    d.classes().len(),
                    d.files().len().saturating_sub(1),
                    d.compile_errors()
                );
                problems |= d.compile_errors() > 0;
            }
            Err(e) => {
                eprintln!("svlang filelist: load failed: {e}");
                problems = true;
            }
        }
    }
    if problems {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}
