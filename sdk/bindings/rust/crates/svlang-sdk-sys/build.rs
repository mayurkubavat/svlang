use std::env;
use std::path::{Path, PathBuf};

fn dylib_filename(target_os: &str) -> &'static str {
    match target_os {
        "macos" => "libsvlang_sdk_c.dylib",
        "windows" => "svlang_sdk_c.dll",
        _ => "libsvlang_sdk_c.so",
    }
}

fn has_sdk_library(dir: &Path, target_os: &str) -> bool {
    if !dir.is_dir() {
        return false;
    }
    let primary = dir.join(dylib_filename(target_os));
    if primary.exists() {
        return true;
    }
    if target_os == "windows" && dir.join("svlang_sdk_c.lib").exists() {
        return true;
    }
    false
}

fn canonical_or_original(path: PathBuf) -> PathBuf {
    path.canonicalize().unwrap_or(path)
}

fn resolve_lib_dir(manifest_dir: &Path, target_os: &str) -> PathBuf {
    if let Ok(env_dir) = env::var("SVLANG_SDK_LIB_DIR") {
        let trimmed = env_dir.trim();
        if !trimmed.is_empty() {
            let candidate = canonical_or_original(PathBuf::from(trimmed));
            assert!(
                candidate.is_dir(),
                "SVLANG_SDK_LIB_DIR points to a non-existent directory: {}",
                candidate.display()
            );
            return candidate;
        }
    }

    let candidates =
        [manifest_dir.join("../../../../build/release/abi/c"), manifest_dir.join("../../../../build/dev/abi/c")];

    for rel in &candidates {
        if has_sdk_library(rel, target_os) {
            return canonical_or_original(rel.clone());
        }
    }

    let searched: Vec<String> = candidates.iter().map(|p| p.display().to_string()).collect();
    panic!(
        "Could not locate `{}` for svlang-sdk-sys.\n\
         Checked:\n  - SVLANG_SDK_LIB_DIR (unset or empty)\n  - {}\n\
         Build the C ABI library first (e.g. `cmake --preset release && cmake --build build/release --target svlang_sdk_c`) \
         or set SVLANG_SDK_LIB_DIR.",
        dylib_filename(target_os),
        searched.join("\n  - "),
    );
}

fn main() {
    println!("cargo:rerun-if-env-changed=SVLANG_SDK_LIB_DIR");
    if env::var_os("DOCS_RS").is_some() {
        return;
    }

    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be set by Cargo"));
    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();

    let lib_dir = resolve_lib_dir(&manifest_dir, &target_os);
    let lib_file = lib_dir.join(dylib_filename(&target_os));
    if lib_file.exists() {
        println!("cargo:rerun-if-changed={}", lib_file.display());
    }

    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=dylib=svlang_sdk_c");

    if target_os == "macos" || target_os == "linux" {
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
    }

    // Export resolved library directory for downstream build scripts via `DEP_SVLANG_SDK_C_LIB_DIR`.
    println!("cargo:lib_dir={}", lib_dir.display());
}
