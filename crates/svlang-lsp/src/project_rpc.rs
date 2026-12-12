//! Custom DVT / Verissimo-style project, waiver, baseline, triage, and UVM
//! hierarchy JSON-RPC endpoints for `svlang-lsp`:
//! - `svlang/projectInfo`
//! - `svlang/initProject`
//! - `svlang/waiveFinding`
//! - `svlang/updateBaseline`
//! - `svlang/lintProject`
//! - `svlang/uvmHierarchy`
//! - `svlang/explainRule`

use std::collections::{BTreeMap, HashMap, HashSet};
use std::path::{Path, PathBuf};

use crate::index::SymKind;
use crate::json::{obj, Json};
use crate::text::{path_to_uri, uri_to_path, word_at, LineIndex};
use crate::workspace::{SymRef, Workspace};

fn range_coords(l0: u32, c0: u32, l1: u32, c1: u32) -> Json {
    obj(vec![
        ("start", obj(vec![("line", l0.into()), ("character", c0.into())])),
        ("end", obj(vec![("line", l1.into()), ("character", c1.into())])),
    ])
}

fn find_repo_config_in(root: &Path) -> Option<PathBuf> {
    for rel in svlang_lint::project::NAMES {
        let p = root.join(rel);
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

/// Resolves the active subproject root for `active_uri` when inside a multi-repo umbrella,
/// falling back to `default_root`.
pub fn active_project_root(ws: &Workspace, default_root: &Path, active_uri: Option<&str>) -> PathBuf {
    if let Some(u) = active_uri.filter(|s| !s.is_empty()) {
        let ap = uri_to_path(u);
        if let Some(proj) = ws.project_root_for_path(&ap) {
            if proj.starts_with(default_root) || default_root.as_os_str().is_empty() {
                return proj;
            }
        }
    }
    default_root.to_path_buf()
}

fn classify_compile_unit(ws: &Workspace, path: &Path, libraries: &[PathBuf]) -> &'static str {
    if libraries.iter().any(|l| path.starts_with(l)) || path.file_name().is_some_and(|n| n == "uvm_pkg.sv") {
        return "library";
    }
    if let Some(fid) = ws.file_id(path).or_else(|| path.canonicalize().ok().and_then(|c| ws.file_id(&c))) {
        let fx = ws.file(fid);
        if fx.symbols.iter().any(|s| s.kind == SymKind::Package) {
            return "package";
        }
        if fx.symbols.iter().any(|s| s.kind == SymKind::Interface)
            && !fx.symbols.iter().any(|s| s.kind == SymKind::Module)
        {
            return "interface";
        }
        if fx.symbols.iter().any(|s| matches!(s.kind, SymKind::Module | SymKind::Program | SymKind::Checker)) {
            return "module";
        }
    }
    "source"
}

/// `svlang/projectInfo`: summarizes active/discovered project configuration, `.f` filelists,
/// topological compile order, `+incdir+` paths, defines, top RTL modules, UVM tests, and
/// auto-linked external libraries (`$UVM_HOME`).
pub fn project_info(
    ws: &Workspace,
    libraries: &[PathBuf],
    default_root: &Path,
    editor: &svlang_lint::EditorOptions,
    p: &Json,
) -> Json {
    let active_uri = p.get("activeUri").as_str();
    let root = active_project_root(ws, default_root, active_uri);
    let project_name = root.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_else(|| "workspace".into());

    let repo_cfg = find_repo_config_in(&root).or_else(|| editor.config_path.clone().filter(|cp| cp.is_file()));
    let loaded_cfg = repo_cfg.as_ref().and_then(|p| svlang_lint::project::Config::load(p).ok());
    let allow_auto_discover = loaded_cfg.as_ref().map_or(repo_cfg.is_none(), |c| c.auto_discover);
    let disc = if allow_auto_discover {
        svlang_lint::init::discover(&root, &[])
    } else {
        svlang_lint::init::Discovery { root: root.clone(), ..Default::default() }
    };

    let req_target = p
        .get("target")
        .as_str()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .or(editor.target.as_deref().filter(|s| !s.is_empty()));

    let active_target_name: Option<String> = if let Some(cfg) = &loaded_cfg {
        cfg.active_target(req_target).map(|t| t.name.clone())
    } else {
        disc.active_target(req_target).map(|t| t.name.clone())
    };
    let default_target_name: Option<String> = if let Some(cfg) = &loaded_cfg {
        cfg.default_target.clone().or_else(|| cfg.targets.first().map(|t| t.name.clone()))
    } else {
        disc.default_target.clone()
    };

    let (mode, active_fls): (&str, Vec<String>) = if repo_cfg.is_some() {
        let fls = loaded_cfg
            .as_ref()
            .and_then(|c| c.active_target(req_target))
            .map(|t| t.filelists.clone())
            .unwrap_or_default();
        ("config", fls)
    } else if !editor.filelists.is_empty() {
        ("filelist", editor.filelists.clone())
    } else if !disc.filelists_rel.is_empty() {
        ("filelist", disc.filelists_rel.clone())
    } else {
        ("inferred", Vec::new())
    };

    // Build ordered compile-unit list from explicit config/filelists or AutoProject discovery.
    let mut compile_paths: Vec<PathBuf> = Vec::new();
    let mut include_paths: Vec<PathBuf> = Vec::new();
    let mut defines: Vec<String> = editor.defines.clone();
    let mut ed_with_target = editor.clone();
    if let Some(rt) = req_target {
        ed_with_target.target = Some(rt.to_string());
    }

    if let Ok(lint_ws) = svlang_lint::Workspace::open_with_editor(&root, &ed_with_target) {
        let args = lint_ws.compile_args_resolved();
        let fl = svlang::source::FileList::read_args(
            &args,
            &root,
            svlang::source::Dialect::Any,
            &svlang::source::ProcessEnv,
        );
        for s in &fl.sources {
            if !compile_paths.contains(&s.value) {
                compile_paths.push(s.value.clone());
            }
        }
        for inc in fl.include_dir_paths() {
            if !include_paths.contains(&inc) {
                include_paths.push(inc);
            }
        }
        for d in fl.preprocessor_defines() {
            if !defines.contains(&d) {
                defines.push(d);
            }
        }
    }
    if allow_auto_discover {
        for inc in disc.include_dir_paths() {
            if !include_paths.contains(&inc) {
                include_paths.push(inc);
            }
        }
    }

    let rel_to_root = |pb: &Path| -> String {
        let canon_r = root.canonicalize().unwrap_or_else(|_| root.clone());
        let canon_p = pb.canonicalize().unwrap_or_else(|_| pb.to_path_buf());
        match canon_p.strip_prefix(&canon_r) {
            Ok(r) if !r.as_os_str().is_empty() => r.to_string_lossy().replace('\\', "/"),
            _ => pb.to_string_lossy().replace('\\', "/"),
        }
    };

    let compile_json: Vec<Json> = compile_paths
        .iter()
        .take(500)
        .map(|cp| {
            let kind = classify_compile_unit(ws, cp, libraries);
            obj(vec![
                ("path", cp.to_string_lossy().into_owned().into()),
                ("relPath", rel_to_root(cp).into()),
                ("uri", path_to_uri(cp).into()),
                ("kind", kind.into()),
            ])
        })
        .collect();

    let all_fls_json: Vec<Json> = disc
        .all_filelists_rel
        .iter()
        .map(|fl_rel| {
            let full = root.join(fl_rel);
            let active = active_fls.iter().any(|a| a == fl_rel || root.join(a) == full);
            obj(vec![
                ("relPath", fl_rel.as_str().into()),
                ("path", full.to_string_lossy().into_owned().into()),
                ("uri", path_to_uri(&full).into()),
                ("active", active.into()),
            ])
        })
        .collect();

    let inc_json: Vec<Json> = include_paths
        .iter()
        .map(|inc| {
            obj(vec![
                ("relPath", rel_to_root(inc).into()),
                ("path", inc.to_string_lossy().into_owned().into()),
                ("uri", path_to_uri(inc).into()),
            ])
        })
        .collect();

    let libs_json: Vec<Json> = libraries
        .iter()
        .map(|lib| {
            let count = ws.files.iter().flatten().filter(|fx| fx.path.starts_with(lib)).count();
            let label = lib
                .file_name()
                .and_then(|n| if n == "src" { lib.parent().and_then(|p| p.file_name()) } else { Some(n) })
                .map(|n| n.to_string_lossy().into_owned())
                .unwrap_or_else(|| lib.display().to_string());
            obj(vec![
                ("label", label.into()),
                ("path", lib.to_string_lossy().into_owned().into()),
                ("uri", path_to_uri(lib).into()),
                ("fileCount", (count as u32).into()),
            ])
        })
        .collect();

    // Locate top modules & UVM tests in the indexed Workspace so clicking jumps straight to them.
    let sym_loc_json = |name: &str, kind: SymKind| -> Json {
        if let Some(&r) = ws.scopes_named(name, &[kind]).first() {
            let fx = ws.file(r.0);
            let sy = ws.sym(r);
            let (l0, c0) = fx.position(sy.sel_start);
            let (l1, c1) = fx.position(sy.sel_end);
            obj(vec![
                ("name", name.into()),
                ("uri", path_to_uri(&fx.path).into()),
                ("range", range_coords(l0, c0, l1, c1)),
            ])
        } else {
            obj(vec![("name", name.into())])
        }
    };

    let mut top_names: Vec<String> = disc.top_modules.clone();
    if let Some(cfg) = &loaded_cfg {
        for t in &cfg.targets {
            if let Some(tp) = &t.top {
                if !top_names.contains(tp) {
                    top_names.push(tp.clone());
                }
            }
        }
    }
    let tops_json: Vec<Json> = top_names.iter().map(|m| sym_loc_json(m, SymKind::Module)).collect();
    let uvm_tests_json: Vec<Json> = disc.uvm_tests.iter().map(|t| sym_loc_json(t, SymKind::Class)).collect();

    let targets_json: Vec<Json> = if let Some(cfg) = &loaded_cfg {
        cfg.targets
            .iter()
            .map(|t| {
                let is_act = active_target_name.as_deref() == Some(t.name.as_str());
                obj(vec![
                    ("name", t.name.clone().into()),
                    ("kind", t.kind.clone().into()),
                    ("top", t.top.clone().map(Into::into).unwrap_or(Json::Null)),
                    ("preset", t.preset.clone().map(Into::into).unwrap_or(Json::Null)),
                    ("active", is_act.into()),
                    ("filelists", Json::Arr(t.filelists.iter().cloned().map(Into::into).collect())),
                    ("sourceCount", (t.sources.len() as u32).into()),
                ])
            })
            .collect()
    } else {
        disc.targets
            .iter()
            .map(|t| {
                let is_act = active_target_name.as_deref() == Some(t.name.as_str());
                obj(vec![
                    ("name", t.name.clone().into()),
                    ("kind", t.kind.clone().into()),
                    ("top", t.top.clone().map(Into::into).unwrap_or(Json::Null)),
                    ("preset", t.preset.clone().into()),
                    ("active", is_act.into()),
                    ("filelists", Json::Arr(t.filelists_rel.iter().cloned().map(Into::into).collect())),
                    ("sourceCount", (t.sources_rel.len() as u32).into()),
                ])
            })
            .collect()
    };

    let col_entries = |rels: &[String]| -> Json {
        Json::Arr(
            rels.iter()
                .map(|r| {
                    let full = root.join(r);
                    obj(vec![
                        ("relPath", r.as_str().into()),
                        ("path", full.to_string_lossy().into_owned().into()),
                        ("uri", path_to_uri(&full).into()),
                    ])
                })
                .collect(),
        )
    };
    let collaterals_json = if let Some(cfg) = &loaded_cfg {
        obj(vec![
            ("rdl", col_entries(&cfg.collaterals_rdl)),
            ("ipxact", col_entries(&cfg.collaterals_ipxact)),
            ("sdc", col_entries(&cfg.collaterals_sdc)),
            ("upf", col_entries(&cfg.collaterals_upf)),
        ])
    } else {
        obj(vec![
            ("rdl", col_entries(&disc.rdl_files_rel)),
            ("ipxact", col_entries(&disc.ipxact_files_rel)),
            ("sdc", col_entries(&disc.sdc_files_rel)),
            ("upf", col_entries(&disc.upf_files_rel)),
        ])
    };

    let waiver_file = svlang_lint::project::resolve_collateral_file(&root, "waivers.json");
    let baseline_file = svlang_lint::project::resolve_collateral_file(&root, "baseline.json");
    let sv_file_count = if allow_auto_discover { disc.sv_files } else { compile_paths.len() };

    obj(vec![
        ("mode", mode.into()),
        ("autoDiscover", allow_auto_discover.into()),
        ("projectName", project_name.into()),
        ("root", root.to_string_lossy().into_owned().into()),
        ("configPath", repo_cfg.as_ref().map(|p| p.to_string_lossy().into_owned().into()).unwrap_or(Json::Null)),
        ("hasWaivers", waiver_file.is_file().into()),
        ("waiverPath", waiver_file.to_string_lossy().into_owned().into()),
        ("hasBaseline", baseline_file.is_file().into()),
        ("baselinePath", baseline_file.to_string_lossy().into_owned().into()),
        ("svFiles", (sv_file_count as u32).into()),
        ("activeTarget", active_target_name.map(Into::into).unwrap_or(Json::Null)),
        ("defaultTarget", default_target_name.map(Into::into).unwrap_or(Json::Null)),
        ("targets", Json::Arr(targets_json)),
        ("collaterals", collaterals_json),
        ("activeFilelists", Json::Arr(active_fls.into_iter().map(Into::into).collect())),
        ("discoveredFilelists", Json::Arr(all_fls_json)),
        ("includeDirs", Json::Arr(inc_json)),
        ("defines", Json::Arr(defines.into_iter().map(Into::into).collect())),
        ("topModules", Json::Arr(tops_json)),
        ("uvmTests", Json::Arr(uvm_tests_json)),
        ("compileOrder", Json::Arr(compile_json)),
        ("autoLinkedLibraries", Json::Arr(libs_json)),
        ("uvmNote", disc.uvm_note.into()),
    ])
}

/// `svlang/initProject`: pure-Rust `.svlang/` project & multi-target collateral materializer!
/// Supports:
/// - `format: "json"` (default): writes `.svlang/project.json` (`"auto_discover": false`),
///   `.svlang/generated/<target>.f` per discovered RTL/DV/FPV target, and `.svlang/generated/scan.json`
/// - `format: "filelist"`: writes `.svlang/generated/<target>.f` filelist(s) only
/// - `format: "py"`: writes `.svlang/config.py`
/// - `writeBaseline: true`: also generates `.svlang/baseline.json` across all targets in 1 step!
/// - `rawArgs`: optional simulator command string (`vcs -sverilog +incdir+...`) to import into `.svlang/generated/imported.f`!
pub fn init_project(
    ws: &Workspace,
    default_root: &Path,
    editor: &svlang_lint::EditorOptions,
    p: &Json,
) -> Result<Json, String> {
    let active_uri = p.get("activeUri").as_str();
    let root = active_project_root(ws, default_root, active_uri);
    if !root.is_dir() {
        return Err(format!("workspace root '{}' does not exist", root.display()));
    }
    let format = p.get("format").as_str().unwrap_or("json").trim();
    let overwrite = p.get("overwrite").as_bool().unwrap_or(false);
    let write_baseline = p.get("writeBaseline").as_bool().unwrap_or(false);
    let preset = p
        .get("preset")
        .as_str()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .or(editor.preset.as_deref().filter(|s| !s.is_empty()));

    let dot_dir = root.join(".svlang");
    let gen_dir = dot_dir.join("generated");
    let mut created: Vec<PathBuf> = Vec::new();
    let mut imported_rel_fl: Option<String> = None;

    // Optional: import raw simulator command (`vcs` / `xrun`) directly into `.svlang/generated/imported.f`.
    if let Some(raw_cmd) = p.get("rawArgs").as_str().map(str::trim).filter(|s| !s.is_empty()) {
        let mut tokens: Vec<String> = raw_cmd.split_whitespace().map(String::from).collect();
        if matches!(
            tokens.first().map(String::as_str),
            Some("vcs" | "xrun" | "irun" | "vlog" | "verilator" | "slang" | "svlang")
        ) {
            tokens.remove(0);
        }
        let parsed = svlang::source::FileList::read_args(
            &tokens,
            &root,
            svlang::source::Dialect::Any,
            &svlang::source::ProcessEnv,
        );
        let rel_to_gen = |pb: &Path| -> String {
            let cr = root.canonicalize().unwrap_or_else(|_| root.clone());
            let cp = pb.canonicalize().unwrap_or_else(|_| pb.to_path_buf());
            match cp.strip_prefix(&cr) {
                Ok(r) if !r.as_os_str().is_empty() => format!("../../{}", r.to_string_lossy().replace('\\', "/")),
                Ok(_) => "../..".into(),
                _ => pb.to_string_lossy().replace('\\', "/"),
            }
        };
        let mut fl_out = String::from("// Imported from simulator command by svlang\n\n");
        for inc in parsed.include_dir_paths() {
            fl_out.push_str(&format!("+incdir+{}\n", rel_to_gen(&inc)));
        }
        for def in parsed.preprocessor_defines() {
            fl_out.push_str(&format!("+define+{def}\n"));
        }
        for src in &parsed.sources {
            fl_out.push_str(&format!("{}\n", rel_to_gen(&src.value)));
        }
        std::fs::create_dir_all(&gen_dir).map_err(|e| format!("{}: {e}", gen_dir.display()))?;
        let fl_path = gen_dir.join("imported.f");
        std::fs::write(&fl_path, fl_out).map_err(|e| format!("{}: {e}", fl_path.display()))?;
        created.push(fl_path);
        imported_rel_fl = Some(".svlang/generated/imported.f".to_string());
    }

    let disc = svlang_lint::init::discover(&root, &[]);
    if created.is_empty() && disc.sv_files == 0 && disc.filelists_rel.is_empty() {
        return Err(format!("no SystemVerilog sources found under {}", root.display()));
    }

    if format == "filelist" {
        if created.is_empty() {
            std::fs::create_dir_all(&gen_dir).map_err(|e| format!("{}: {e}", gen_dir.display()))?;
            if disc.targets.is_empty() {
                let fl_path = gen_dir.join("project.f");
                if fl_path.exists() && !overwrite {
                    return Err(format!("{} already exists", fl_path.display()));
                }
                let fallback = svlang_lint::init::ProjectTarget {
                    name: "default".into(),
                    slug: "project".into(),
                    kind: "dv".into(),
                    top: disc.top_modules.first().cloned(),
                    preset: "default".into(),
                    filelists_rel: disc.filelists_rel.clone(),
                    sources_rel: disc.sources_rel.clone(),
                    include_dirs_rel: disc.include_dirs_rel.clone(),
                    defines: disc.defines.clone(),
                    subtree_rel: None,
                };
                let content = disc.render_target_filelist(&fallback, &editor.defines, "../../");
                std::fs::write(&fl_path, content).map_err(|e| format!("{}: {e}", fl_path.display()))?;
                created.push(fl_path);
            } else {
                for t in &disc.targets {
                    let fl_path = gen_dir.join(format!("{}.f", t.slug));
                    if fl_path.exists() && !overwrite {
                        return Err(format!("{} already exists", fl_path.display()));
                    }
                    let content = disc.render_target_filelist(t, &editor.defines, "../../");
                    std::fs::write(&fl_path, content).map_err(|e| format!("{}: {e}", fl_path.display()))?;
                    created.push(fl_path);
                }
            }
        }
        let uris: Vec<Json> = created.iter().map(|c| path_to_uri(c).into()).collect();
        let paths: Vec<Json> = created.iter().map(|c| c.to_string_lossy().into_owned().into()).collect();
        return Ok(obj(vec![
            ("ok", true.into()),
            ("created", Json::Arr(paths)),
            ("uris", Json::Arr(uris)),
            ("baselined", 0u32.into()),
        ]));
    }

    // Best-effort UVM house-naming inference (handles multi-TB projects cleanly).
    let naming = disc.infer_naming_for_discovery();
    std::fs::create_dir_all(&dot_dir).map_err(|e| format!("{}: {e}", dot_dir.display()))?;

    if format == "py" {
        let py_path = dot_dir.join("config.py");
        if py_path.exists() && !overwrite {
            return Err(format!("{} already exists", py_path.display()));
        }
        let text = svlang_lint::init::render_config(&disc, &naming);
        std::fs::write(&py_path, text).map_err(|e| format!("{}: {e}", py_path.display()))?;
        created.push(py_path);
    } else {
        let cfg_path = dot_dir.join("project.json");
        if cfg_path.exists() && !overwrite {
            return Err(format!("{} already exists", cfg_path.display()));
        }
        if let Some(imp_fl) = imported_rel_fl {
            let cfg_text =
                svlang_lint::init::render_config_json(&disc, &naming, preset, Some(std::slice::from_ref(&imp_fl)));
            std::fs::write(&cfg_path, cfg_text).map_err(|e| format!("{}: {e}", cfg_path.display()))?;
            created.insert(0, cfg_path);
        } else {
            let mut mat = disc.materialize_svlang_dir(&naming, preset, &editor.defines)?;
            // Put `.svlang/project.json` first in `created` so UI opens the manifest directly.
            if let Some(pos) = mat.iter().position(|p| p.ends_with("project.json")) {
                let pj = mat.remove(pos);
                mat.insert(0, pj);
            }
            created.extend(mat);
        }
    }

    let mut baselined = 0usize;
    if write_baseline {
        let mut ed_for_base = editor.clone();
        if let Some(pr) = preset {
            ed_for_base.preset = Some(pr.to_string());
        }
        if let Ok(lint_ws) = svlang_lint::Workspace::open_with_editor(&root, &ed_for_base) {
            let base_path = svlang_lint::project::resolve_collateral_file(&root, "baseline.json");
            if let Ok(n) = lint_ws.write_baseline(&base_path) {
                baselined = n;
                created.push(base_path);
            }
        }
    }

    let uris: Vec<Json> = created.iter().map(|c| path_to_uri(c).into()).collect();
    let paths: Vec<Json> = created.iter().map(|c| c.to_string_lossy().into_owned().into()).collect();
    Ok(obj(vec![
        ("ok", true.into()),
        ("created", Json::Arr(paths)),
        ("uris", Json::Arr(uris)),
        ("baselined", (baselined as u32).into()),
        ("svFiles", (disc.sv_files as u32).into()),
    ]))
}

/// `svlang/waiveFinding`: adds a surgical per-line or per-file external waiver to `.svlang-lint/waivers.json`.
pub fn waive_finding(ws: &Workspace, default_root: &Path, p: &Json) -> Result<Json, String> {
    let rule = p.get("rule").as_str().unwrap_or("").trim();
    if rule.is_empty() {
        return Err("missing 'rule' parameter".into());
    }
    let file_path = if let Some(u) = p.get("uri").as_str().filter(|s| !s.is_empty()) {
        uri_to_path(u)
    } else if let Some(fp) = p.get("path").as_str().filter(|s| !s.is_empty()) {
        PathBuf::from(fp)
    } else {
        return Err("missing 'uri' or 'path' parameter".into());
    };
    let line = p.get("line").as_u32().filter(|&l| l > 0);
    let reason = p.get("reason").as_str().unwrap_or("Waived in editor");
    let uri_str = path_to_uri(&file_path);
    let root = active_project_root(ws, default_root, Some(&uri_str));
    let (waiver_file, count) = svlang_lint::Workspace::append_waiver(&root, rule, &file_path, line, reason)?;
    Ok(obj(vec![
        ("ok", true.into()),
        ("waiverFile", waiver_file.to_string_lossy().into_owned().into()),
        ("uri", path_to_uri(&waiver_file).into()),
        ("count", (count as u32).into()),
    ]))
}

/// `svlang/updateBaseline`: snapshots all current project lint findings into `.svlang/baseline.json`.
pub fn update_baseline(
    ws: &Workspace,
    default_root: &Path,
    editor: &svlang_lint::EditorOptions,
    p: &Json,
) -> Result<Json, String> {
    let active_uri = p.get("activeUri").as_str();
    let root = active_project_root(ws, default_root, active_uri);
    let lint_ws = svlang_lint::Workspace::open_with_editor(&root, editor)?;
    let baseline_path = svlang_lint::project::resolve_collateral_file(&root, "baseline.json");
    if let Some(parent) = baseline_path.parent() {
        std::fs::create_dir_all(parent).map_err(|e| format!("{}: {e}", parent.display()))?;
    }
    let count = lint_ws.write_baseline(&baseline_path)?;
    Ok(obj(vec![
        ("ok", true.into()),
        ("baselineFile", baseline_path.to_string_lossy().into_owned().into()),
        ("uri", path_to_uri(&baseline_path).into()),
        ("baselined", (count as u32).into()),
    ]))
}

/// `svlang/explainRule`: returns Markdown documentation for a `DOM-GRP-NNN` rule ID.
pub fn explain_rule(p: &Json) -> Result<Json, String> {
    let rule = p.get("rule").as_str().unwrap_or("").trim();
    if rule.is_empty() {
        return Err("missing 'rule' parameter".into());
    }
    let text = svlang_lint::explain::explain(rule, false)?;
    Ok(obj(vec![("rule", rule.into()), ("explanation", text.into())]))
}

/// `svlang/lintProject`: runs a full project check and groups findings by Domain -> Rule -> Hits
/// for the VS Code **Lint Triage** Explorer tree view.
pub fn lint_project(
    ws: &Workspace,
    default_root: &Path,
    editor: &svlang_lint::EditorOptions,
    p: &Json,
) -> Result<Json, String> {
    let active_uri = p.get("activeUri").as_str();
    let root = active_project_root(ws, default_root, active_uri);
    let lint_ws = svlang_lint::Workspace::open_with_editor(&root, editor)?;
    let checked = lint_ws.check_all_project()?;

    struct RuleBucket {
        id: &'static str,
        name: &'static str,
        severity: &'static str,
        count: usize,
        fixable: usize,
        hits: Vec<Json>,
    }

    let mut line_cache: HashMap<String, (String, LineIndex)> = HashMap::new();
    let mut domains: BTreeMap<String, BTreeMap<&'static str, RuleBucket>> = BTreeMap::new();
    let (mut errors, mut warnings, mut infos) = (0u32, 0u32, 0u32);

    for f in &checked.findings {
        match f.severity {
            svlang_lint::Severity::Error => errors += 1,
            svlang_lint::Severity::Info => infos += 1,
            _ => warnings += 1,
        }
        let dom = f.rule.split('-').next().unwrap_or("SVL").to_string();
        let (file, line, col) = f.position_in(&checked.files);
        let canon = std::fs::canonicalize(file).unwrap_or_else(|_| PathBuf::from(file));
        let fname = canon.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();

        let (l0, c0, l1, c1) = {
            let entry = line_cache.entry(file.to_string()).or_insert_with(|| {
                let txt = svlang::syntax::overlay::read(Path::new(file)).unwrap_or_default();
                let idx = LineIndex::new(&txt);
                (txt, idx)
            });
            let l = line.saturating_sub(1);
            if entry.0.is_empty() {
                (l, col.saturating_sub(1), l, col)
            } else {
                let start = entry.1.offset(&entry.0, l, 0);
                let at = (start + col.saturating_sub(1)).min(entry.0.len() as u32);
                let end = match word_at(&entry.0, at) {
                    Some((a, b)) if a as u32 == at => b as u32,
                    _ => at + 1,
                };
                let (p0l, p0c) = entry.1.position(&entry.0, at);
                let (p1l, p1c) = entry.1.position(&entry.0, end);
                if p1l != p0l || p1c <= p0c {
                    (p0l, p0c, p0l, p0c + 1)
                } else {
                    (p0l, p0c, p1l, p1c)
                }
            }
        };

        let is_fixable = f.fixes.iter().any(|x| x.safety == svlang_lint::fix::FixSafety::Safe);
        let sev_str = f.severity.as_str();
        let rule_map = domains.entry(dom).or_default();
        let bucket = rule_map.entry(f.rule).or_insert_with(|| RuleBucket {
            id: f.rule,
            name: f.name,
            severity: sev_str,
            count: 0,
            fixable: 0,
            hits: Vec::new(),
        });
        bucket.count += 1;
        if is_fixable {
            bucket.fixable += 1;
        }
        if bucket.hits.len() < 200 {
            bucket.hits.push(obj(vec![
                ("uri", path_to_uri(&canon).into()),
                ("fileName", fname.into()),
                ("line", line.into()),
                ("column", col.into()),
                ("range", range_coords(l0, c0, l1, c1)),
                ("message", f.message.clone().into()),
                ("severity", sev_str.into()),
                ("fixable", is_fixable.into()),
            ]));
        }
    }

    let domain_order = ["CMP", "RTL", "UVM", "SVA", "SVL"];
    let mut domains_json = Vec::new();
    for &dom_key in &domain_order {
        let Some(rules_map) = domains.remove(dom_key) else { continue };
        let dom_total: usize = rules_map.values().map(|b| b.count).sum();
        let mut rules_vec: Vec<RuleBucket> = rules_map.into_values().collect();
        rules_vec.sort_by(|a, b| b.count.cmp(&a.count).then_with(|| a.id.cmp(b.id)));
        let rules_json: Vec<Json> = rules_vec
            .into_iter()
            .map(|b| {
                obj(vec![
                    ("rule", b.id.into()),
                    ("name", b.name.into()),
                    ("severity", b.severity.into()),
                    ("count", (b.count as u32).into()),
                    ("fixable", (b.fixable as u32).into()),
                    ("hits", Json::Arr(b.hits)),
                ])
            })
            .collect();
        domains_json.push(obj(vec![
            ("domain", dom_key.into()),
            ("count", (dom_total as u32).into()),
            ("rules", Json::Arr(rules_json)),
        ]));
    }

    Ok(obj(vec![
        ("errors", errors.into()),
        ("warnings", warnings.into()),
        ("infos", infos.into()),
        ("waived", (checked.waived as u32).into()),
        ("filesChecked", (checked.files.iter().filter(|f| !f.is_empty()).count() as u32).into()),
        ("domains", Json::Arr(domains_json)),
    ]))
}

// ---- Instant Zero-$UVM_HOME UVM Testbench Component Hierarchy (`svlang/uvmHierarchy`) ----

fn bare_cls(raw: &str) -> &str {
    let no_p = raw.split('#').next().unwrap_or(raw).trim();
    no_p.rsplit("::").next().unwrap_or(no_p).trim()
}

fn known_uvm_role(base: &str) -> Option<&'static str> {
    match base {
        "uvm_test" => Some("uvm_test"),
        "uvm_env" => Some("uvm_env"),
        "uvm_agent" => Some("uvm_agent"),
        "uvm_driver" | "uvm_push_driver" => Some("uvm_driver"),
        "uvm_monitor" => Some("uvm_monitor"),
        "uvm_sequencer" | "uvm_push_sequencer" => Some("uvm_sequencer"),
        "uvm_scoreboard" => Some("uvm_scoreboard"),
        "uvm_subscriber" => Some("uvm_subscriber"),
        "uvm_reg_block" => Some("uvm_reg_block"),
        "uvm_component" | "uvm_report_object" => Some("uvm_component"),
        _ => None,
    }
}

fn classify_uvm_class(
    ws: &Workspace,
    r: SymRef,
    memo: &mut HashMap<SymRef, Option<&'static str>>,
    depth: usize,
) -> Option<&'static str> {
    if depth > 16 {
        return None;
    }
    if let Some(&cached) = memo.get(&r) {
        return cached;
    }
    memo.insert(r, None);
    let sym = ws.sym(r);
    if let Some(direct) = known_uvm_role(&sym.name) {
        memo.insert(r, Some(direct));
        return Some(direct);
    }
    let base_raw = sym.type_name.as_deref()?;
    let base_name = bare_cls(base_raw);
    if let Some(role) = known_uvm_role(base_name) {
        memo.insert(r, Some(role));
        return Some(role);
    }
    let role = ws
        .resolve_scoped_type(r.0, sym.type_scope.as_deref(), base_name, &[SymKind::Class])
        .into_iter()
        .find_map(|b| classify_uvm_class(ws, b, memo, depth + 1));
    memo.insert(r, role);
    role
}

/// `svlang/uvmHierarchy`: builds the UVM testbench component tree (`uvm_test_top -> env -> agent -> driver/monitor/sequencer`)
/// directly from the indexed `Workspace` in <2 ms without requiring `$UVM_HOME` or clean full elaboration.
pub fn uvm_hierarchy(ws: &Workspace, libraries: &[PathBuf], p: &Json) -> Json {
    let active_path = p.get("activeUri").as_str().filter(|s| !s.is_empty()).map(uri_to_path);
    let active_proj = active_path.as_deref().and_then(|ap| ws.project_root_for_path(ap));
    let is_lib = |path: &Path| libraries.iter().any(|lib| path.starts_with(lib));

    let use_proj_scope = active_proj
        .as_ref()
        .is_some_and(|proj| ws.files.iter().flatten().any(|fx| !is_lib(&fx.path) && fx.path.starts_with(proj)));

    let mut memo: HashMap<SymRef, Option<&'static str>> = HashMap::new();
    let mut user_components: Vec<(SymRef, &'static str)> = Vec::new();

    for (fi, fx_opt) in ws.files.iter().enumerate() {
        let Some(fx) = fx_opt else { continue };
        if is_lib(&fx.path) || fx.path.file_name().is_some_and(|n| n == "uvm_mock.svh") {
            continue;
        }
        if use_proj_scope {
            if let Some(proj) = &active_proj {
                if !fx.path.starts_with(proj) {
                    continue;
                }
            }
        }
        for (si, sym) in fx.symbols.iter().enumerate() {
            if sym.kind == SymKind::Class && !sym.name.starts_with("uvm_") {
                let r = (fi, si as u32);
                if let Some(role) = classify_uvm_class(ws, r, &mut memo, 0) {
                    user_components.push((r, role));
                }
            }
        }
    }

    let comp_role_by_ref: HashMap<SymRef, &'static str> = user_components.iter().copied().collect();
    let mut instantiated_types: HashSet<SymRef> = HashSet::new();
    let mut children_map: HashMap<SymRef, Vec<(String, SymRef, SymRef)>> = HashMap::new();

    for &(cls_ref, _) in &user_components {
        let mut kids: Vec<(String, SymRef, SymRef)> = Vec::new();
        let mut seen_fields: HashSet<String> = HashSet::new();
        for m in ws.members(cls_ref) {
            let ms = ws.sym(m);
            if ms.kind != SymKind::Variable || ms.local {
                continue;
            }
            let Some(ty_raw) = ms.type_name.as_deref() else { continue };
            let ty_name = bare_cls(ty_raw);
            if let Some(target_cls) = ws
                .resolve_scoped_type(m.0, ms.type_scope.as_deref(), ty_name, &[SymKind::Class])
                .into_iter()
                .find(|r| comp_role_by_ref.contains_key(r))
            {
                if seen_fields.insert(ms.name.clone()) {
                    instantiated_types.insert(target_cls);
                    kids.push((ms.name.clone(), m, target_cls));
                }
            }
        }
        children_map.insert(cls_ref, kids);
    }

    // Roots: prefer `uvm_test` classes; if a VIP/block repo has only `uvm_env`/`uvm_agent`s,
    // surface uninstantiated top-level components (`uvm_env` -> `uvm_agent` -> ...).
    let mut roots: Vec<(SymRef, &'static str)> =
        user_components.iter().copied().filter(|&(_, role)| role == "uvm_test").collect();
    if roots.is_empty() {
        roots = user_components
            .iter()
            .copied()
            .filter(|&(r, role)| role != "uvm_reg_block" && !instantiated_types.contains(&r))
            .collect();
    }
    roots.sort_by(|&(a, _), &(b, _)| ws.sym(a).name.cmp(&ws.sym(b).name));

    fn build_node(
        ws: &Workspace,
        inst_name: &str,
        site_ref: SymRef,
        cls_ref: SymRef,
        role_map: &HashMap<SymRef, &'static str>,
        kids_map: &HashMap<SymRef, Vec<(String, SymRef, SymRef)>>,
        ancestors: &mut HashSet<SymRef>,
    ) -> Json {
        let cls_sym = ws.sym(cls_ref);
        let cls_file = ws.file(cls_ref.0);
        let (dl0, dc0) = cls_file.position(cls_sym.sel_start);
        let (dl1, dc1) = cls_file.position(cls_sym.sel_end);
        let def_uri = path_to_uri(&cls_file.path);
        let def_range = range_coords(dl0, dc0, dl1, dc1);

        let site_sym = ws.sym(site_ref);
        let site_file = ws.file(site_ref.0);
        let (sl0, sc0) = site_file.position(site_sym.sel_start);
        let (sl1, sc1) = site_file.position(site_sym.sel_end);
        let site_uri = path_to_uri(&site_file.path);
        let site_range = range_coords(sl0, sc0, sl1, sc1);

        let mut children_json = Vec::new();
        if ancestors.insert(cls_ref) {
            if let Some(kids) = kids_map.get(&cls_ref) {
                for (field_name, field_ref, child_cls) in kids {
                    children_json
                        .push(build_node(ws, field_name, *field_ref, *child_cls, role_map, kids_map, ancestors));
                }
            }
            ancestors.remove(&cls_ref);
        }

        let role = role_map.get(&cls_ref).copied().unwrap_or("uvm_component");
        obj(vec![
            ("instanceName", inst_name.into()),
            ("className", cls_sym.name.clone().into()),
            ("role", role.into()),
            ("uri", site_uri.into()),
            ("range", site_range),
            ("definitionUri", def_uri.into()),
            ("definitionRange", def_range),
            ("children", Json::Arr(children_json)),
        ])
    }

    let mut anc = HashSet::new();
    let root_nodes: Vec<Json> = roots
        .into_iter()
        .take(150)
        .map(|(r, role)| {
            let inst = if role == "uvm_test" { "uvm_test_top" } else { ws.sym(r).name.as_str() };
            build_node(ws, inst, r, r, &comp_role_by_ref, &children_map, &mut anc)
        })
        .collect();

    obj(vec![("roots", Json::Arr(root_nodes)), ("componentCount", (user_components.len() as u32).into())])
}
