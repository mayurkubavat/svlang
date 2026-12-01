use std::env;

fn main() {
    println!("cargo:rerun-if-env-changed=SVLANG_SDK_LIB_DIR");

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if target_os == "macos" || target_os == "linux" {
        if let Ok(lib_dir) = env::var("DEP_SVLANG_SDK_C_LIB_DIR") {
            let trimmed = lib_dir.trim();
            if !trimmed.is_empty() {
                println!("cargo:rustc-link-arg=-Wl,-rpath,{trimmed}");
            }
        }
    }
}
