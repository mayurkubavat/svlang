fn main() {
    println!("cargo:rerun-if-env-changed=SVLANG_SDK_LIB_DIR");
    if let Ok(dir) = std::env::var("SVLANG_SDK_LIB_DIR") {
        if !dir.is_empty() && !cfg!(target_os = "windows") {
            println!("cargo:rustc-link-arg=-Wl,-rpath,{dir}");
        }
    }
}
