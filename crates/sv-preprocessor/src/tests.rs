use super::*;
use crate::include::DirEntries;

fn pp(src: &str) -> Vec<String> {
    let mut p = Preprocessor::new(Options::default());
    let out = p.run_source(src, "t.sv");
    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    out.tokens.iter().map(|t| t.text.to_string()).collect()
}

#[test]
fn include_named_by_a_macro_keeps_what_follows() {
    // The file name comes from a macro, with and without arguments, and the include is
    // found beside the including file; the token after the directive is not lost, and
    // neither is an include on the last line.
    let dir = std::env::temp_dir().join(format!("sv-pp-include-macro-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("inc.svh"), "x").unwrap();
    let run = |name: &str, src: &str| {
        let top = dir.join(name);
        std::fs::write(&top, src).unwrap();
        let out = Preprocessor::new(Options::default()).run_file(&top);
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        out.tokens.iter().map(|t| t.text.to_string()).collect::<Vec<_>>()
    };
    assert_eq!(run("a.sv", "`define F \"inc.svh\"\n`include `F\ny z"), ["x", "y", "z"]);
    assert_eq!(run("b.sv", "`define F(f) `\"f`\"\n`include `F(inc.svh)\ny"), ["x", "y"]);
    assert_eq!(run("c.sv", "`define F(f) `\"f`\"\ny\n`include `F(inc.svh)\n"), ["y", "x"]);
}

#[test]
fn macro_text_cannot_split_a_string() {
    let mut p = Preprocessor::new(Options::default());
    let out = p.run_source("`define HALF \"start of\nmodule m; initial $display(`HALF string\"); endmodule", "t.sv");
    assert!(
        out.diagnostics.iter().any(|d| d.message.contains("unterminated string literal in the text of macro `HALF")),
        "{:?}",
        out.diagnostics
    );
    // A whole string, and the macro quotes that build one, are fine.
    pp("`define WHOLE \"a string\"\n`define Q(x) `\"x`\"\n`WHOLE `Q(y)");
}

#[test]
fn object_and_function_macros() {
    assert_eq!(
        pp("`define A 1\n`define F(x, y=2) (x+y)\na=`A; b=`F(3); c=`F(4,5);"),
        ["a", "=", "1", ";", "b", "=", "(", "3", "+", "2", ")", ";", "c", "=", "(", "4", "+", "5", ")", ";"]
    );
}

#[test]
fn stringify_paste_and_nesting() {
    let src = "`define S(x) `\"x is `\\`\"q`\\`\"`\"\n`define CAT(a,b) a``_``b\n`define N `CAT(m, n)\n`S(foo) `N";
    assert_eq!(pp(src), ["\"foo is \\\"q\\\"\"", "m_n"]);
}

#[test]
fn stringify_spacing_matches_slang() {
    // Whitespace before a line continuation lands inside the string;
    // a nested string literal is escaped; an argument takes the
    // formal parameter's spacing.
    let src = "`define N(T) h(a, \\\n     `\"T``(s)`\");\n`N(q)\n`define S(x) `\"x  \"y\"`\"\n`S( z)";
    assert_eq!(pp(src), ["h", "(", "a", ",", "\" q(s)\"", ")", ";", "\"z  \\\"y\\\"\""]);
}

#[test]
fn pasted_comment_is_dropped() {
    // `/``* ... *``/` makes a comment, as in PULP's registers.svh.
    let src = "`define F(q) /``* keep `\"q`\" *``/ q <= 1;\n`F(x)";
    assert_eq!(pp(src), ["x", "<=", "1", ";"]);
}

#[test]
fn conditionals() {
    let src = "`define A\n`ifdef A a `elsif B b `else c `endif\n`ifndef A d `elsif A e `endif\n`ifdef (A && !B) f `endif\n`ifdef B `ifdef A g `endif `else h `endif";
    assert_eq!(pp(src), ["a", "e", "f", "h"]);
}

#[test]
fn multi_line_define_and_undef() {
    assert_eq!(
        pp("`define M(a) \\\n  begin \\\n    a; \\\n  end\n`M(x)\n`undef M\n`ifdef M y `endif"),
        ["begin", "x", ";", "end"]
    );
}

#[test]
fn utf8_bom_at_start_of_source_is_clean() {
    let src = "\u{FEFF}`define W 8\nlogic [`W-1:0] x;\n";
    let mut p = Preprocessor::new(Options::default());
    let out = p.run_source(src, "bom.sv");
    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    let texts: Vec<_> = out.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts, ["logic", "[", "8", "-", "1", ":", "0", "]", "x", ";"]);
    // Byte offset of `logic` accounts for the 3-byte BOM.
    assert_eq!(out.tokens[0].origin.offset as usize, src.find("logic").unwrap());

    // Token immediately after BOM keeps exact offset 3 and no synthetic space_before.
    let direct = Preprocessor::new(Options::default()).run_source("\u{FEFF}logic x;\n", "bom2.sv");
    assert!(direct.diagnostics.is_empty(), "{:?}", direct.diagnostics);
    assert_eq!(direct.tokens[0].origin.offset, 3);
    assert!(!direct.tokens[0].space_before);
}

#[test]
fn include_dir_cache_handles_subdirs_missing_dirs_and_overlays() {
    let root = std::env::temp_dir().join(format!("sv-pp-dircache-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    let inc1 = root.join("inc1");
    let inc2 = root.join("inc2");
    let sub = inc2.join("sub");
    let missing = root.join("does_not_exist");
    std::fs::create_dir_all(&inc1).unwrap();
    std::fs::create_dir_all(&sub).unwrap();
    std::fs::write(inc1.join("a.svh"), "int a;\n").unwrap();
    std::fs::write(sub.join("b.svh"), "int b;\n").unwrap();
    let top = root.join("top.sv");
    let overlay_path = inc1.join("virtual_only.svh");

    let src = "`include \"a.svh\"\n`include \"sub/b.svh\"\n`include \"./sub/b.svh\"\n`include \"virtual_only.svh\"\n";
    std::fs::write(&top, src).unwrap();

    let opts = Options { include_dirs: vec![missing.clone(), inc1.clone(), inc2.clone()], ..Default::default() };
    let mut p = Preprocessor::new(opts);
    // Prime dir_cache with an initial lookup before adding the overlay.
    let pre = p.run_source("`include \"a.svh\"\n", "prime.sv");
    assert!(pre.diagnostics.is_empty(), "{:?}", pre.diagnostics);
    assert!(p.dir_cache.contains_key(&inc1));
    assert!(matches!(p.dir_cache.get(&missing), Some(DirEntries::Missing)));

    // Overlay must win even when `inc1` is already cached without `virtual_only.svh`.
    overlay::set(&overlay_path, "int v;\n");
    let out = p.run_file(&top);
    overlay::clear(&overlay_path);

    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    let texts: Vec<_> = out.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts, ["int", "a", ";", "int", "b", ";", "int", "b", ";", "int", "v", ";"]);
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn vcs_compat_option_controls_wildcard_ops() {
    let src = "a =?= b && c !?= d";
    let strict = Preprocessor::new(Options::default()).run_source(src, "s.sv");
    let strict_t: Vec<_> = strict.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(strict_t, ["a", "=", "?", "=", "b", "&&", "c", "!", "?", "=", "d"]);

    let vcs = Preprocessor::new(Options { vcs_compat: true, ..Default::default() }).run_source(src, "v.sv");
    let vcs_t: Vec<_> = vcs.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(vcs_t, ["a", "=?=", "b", "&&", "c", "!?=", "d"]);
}

#[test]
fn macro_use_captures_call_end_and_structured_args() {
    let src = concat!(
        "`define OBJ 42\n",
        "`define ZERO() 0\n",
        "`define uvm_field_int(ARG, FLAG) /* stub */\n",
        "`define NEST(a, b, c) a + b + c\n",
        "int x = `OBJ + `ZERO();\n",
        "`uvm_field_int(my_addr, UVM_ALL_ON | UVM_HEX)\n",
        "`NEST(foo(1, 2), , {a, b})\n",
    );
    let out = Preprocessor::new(Options::default()).run_source(src, "m.sv");
    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    assert_eq!(out.macro_uses.len(), 4);

    let obj = &out.macro_uses[0];
    assert_eq!(&*obj.name, "OBJ");
    assert!(!obj.function_like);
    assert!(obj.defined);
    assert!(obj.args.is_empty());
    assert_eq!(&src[obj.origin.offset as usize..obj.call_end_origin.unwrap().offset as usize], "`OBJ");

    let zero = &out.macro_uses[1];
    assert_eq!(&*zero.name, "ZERO");
    assert!(zero.function_like);
    assert!(zero.args.is_empty());
    assert_eq!(&src[zero.origin.offset as usize..zero.call_end_origin.unwrap().offset as usize], "`ZERO()");

    let field = &out.macro_uses[2];
    assert_eq!(&*field.name, "uvm_field_int");
    assert!(field.function_like);
    assert!(field.defined);
    assert_eq!(
        &src[field.origin.offset as usize..field.call_end_origin.unwrap().offset as usize],
        "`uvm_field_int(my_addr, UVM_ALL_ON | UVM_HEX)"
    );
    assert_eq!(field.args.len(), 2);
    assert_eq!(&*field.args[0].text, "my_addr");
    assert_eq!(&src[field.args[0].origin.offset as usize..field.args[0].end as usize], "my_addr");
    assert_eq!(&*field.args[1].text, "UVM_ALL_ON | UVM_HEX");
    assert_eq!(&src[field.args[1].origin.offset as usize..field.args[1].end as usize], "UVM_ALL_ON | UVM_HEX");

    let nest = &out.macro_uses[3];
    assert_eq!(nest.args.len(), 3);
    assert_eq!(&*nest.args[0].text, "foo(1, 2)");
    assert_eq!(&*nest.args[1].text, "");
    assert_eq!(&*nest.args[2].text, "{a, b}");
}

#[test]
fn unknown_macro_uses_opt_in_records_uvm_fields() {
    let src = "class c;\n  `uvm_field_int(addr, UVM_ALL_ON)\n  `UNDEF_OBJ\nendclass\n";

    // Default: unknown macros are not added to macro_uses.
    let default_out = Preprocessor::new(Options::default()).run_source(src, "u.sv");
    assert!(default_out.macro_uses.is_empty());
    assert_eq!(default_out.diagnostics.len(), 2);

    // Opt-in: unknown macros are recorded with args and defined = false.
    let opts = Options { record_unknown_macro_uses: true, ..Default::default() };
    let out = Preprocessor::new(opts).run_source(src, "u.sv");
    assert_eq!(out.macro_uses.len(), 2);
    let u0 = &out.macro_uses[0];
    assert_eq!(&*u0.name, "uvm_field_int");
    assert!(u0.function_like);
    assert!(!u0.defined);
    assert_eq!(
        &src[u0.origin.offset as usize..u0.call_end_origin.unwrap().offset as usize],
        "`uvm_field_int(addr, UVM_ALL_ON)"
    );
    assert_eq!(u0.args.len(), 2);
    assert_eq!(&*u0.args[0].text, "addr");
    assert_eq!(&*u0.args[1].text, "UVM_ALL_ON");

    let u1 = &out.macro_uses[1];
    assert_eq!(&*u1.name, "UNDEF_OBJ");
    assert!(!u1.function_like);
    assert!(!u1.defined);
    assert!(u1.args.is_empty());
    assert_eq!(&src[u1.origin.offset as usize..u1.call_end_origin.unwrap().offset as usize], "`UNDEF_OBJ");
}

#[test]
fn skipped_ranges_handle_elsif_chains_nested_ifdef_and_eof() {
    let src = "`ifdef A\n  dead1;\n`elsif B\n  dead2;\n`else\n  live;\n`endif\n";
    let out = Preprocessor::new(Options::default()).run_source(src, "s.sv");
    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    let slices: Vec<&str> = out
        .skipped
        .iter()
        .map(|&(f, a, b)| {
            assert_eq!(f, 0);
            &src[a as usize..b as usize]
        })
        .collect();
    assert_eq!(slices, ["`ifdef A\n  dead1;\n", "`elsif B\n  dead2;\n"]);

    // Trailing EOF without `endif still records the skipped branch up to EOF.
    let eof_src = "`ifdef MISSING\n  int dead;\n`elsif ALSO_MISSING\n  int dead2;\n";
    let eof_out = Preprocessor::new(Options::default()).run_source(eof_src, "eof.sv");
    assert!(eof_out.diagnostics.iter().any(|d| d.message.contains("missing `endif")));
    let eof_slices: Vec<&str> = eof_out.skipped.iter().map(|&(_, a, b)| &eof_src[a as usize..b as usize]).collect();
    assert_eq!(eof_slices, ["`ifdef MISSING\n  int dead;\n", "`elsif ALSO_MISSING\n  int dead2;\n"]);
}

#[test]
fn edition_policy_controls_begin_keywords_and_default_edition() {
    let src_2005 = "`begin_keywords \"1800-2005\"\nmodule m; logic checker; endmodule\n`end_keywords\n";
    let out_disabled = Preprocessor::new(Options {
        edition_policy: EditionPolicy::min_edition(KeywordVersion::V1800_2012),
        ..Default::default()
    })
    .run_source(src_2005, "d.sv");
    assert!(
        out_disabled
            .diagnostics
            .iter()
            .any(|d| d.message.contains("1800-2005 is disabled by the active EditionPolicy")),
        "expected disabled edition diagnostic, got {:?}",
        out_disabled.diagnostics
    );

    let src_2023 = "`begin_keywords \"1800-2023\"\nmodule m; logic x; endmodule\n`end_keywords\n";
    let out_2023 = Preprocessor::new(Options { edition_policy: EditionPolicy::sv2023_only(), ..Default::default() })
        .run_source(src_2023, "k.sv");
    assert!(out_2023.diagnostics.is_empty(), "{:?}", out_2023.diagnostics);

    if cfg!(feature = "edition-2005") {
        let out_default_2005 = Preprocessor::new(Options {
            edition_policy: EditionPolicy::only(KeywordVersion::V1800_2005),
            ..Default::default()
        })
        .run_source("module m; logic checker, nettype; endmodule\n", "def2005.sv");
        assert!(out_default_2005.diagnostics.is_empty(), "{:?}", out_default_2005.diagnostics);
        let checker_tok = out_default_2005.tokens.iter().find(|t| &*t.text == "checker").unwrap();
        let nettype_tok = out_default_2005.tokens.iter().find(|t| &*t.text == "nettype").unwrap();
        assert_eq!(checker_tok.kind, Kind::Identifier);
        assert_eq!(nettype_tok.kind, Kind::Identifier);
    }
}

#[test]
fn ifdef_2023_precedence_and_right_associative_implication() {
    // IEEE 1800-2023 §22.6: `||` binds tighter than `->`/`<->`, and `->` is right-associative.
    let src = "\
`define T 1
`ifdef (F -> F -> F)
  r_assoc_ok
`endif
`ifdef (F <-> F || T)
  bad_or_equiv
`else
  or_tighter_than_equiv
`endif
`ifdef (T || F -> F)
  bad_or_impl
`else
  or_tighter_than_impl
`endif
";
    assert_eq!(pp(src), ["r_assoc_ok", "or_tighter_than_equiv", "or_tighter_than_impl"]);
}

#[test]
fn macro_stringification_escapes_triple_quoted_strings() {
    let src = "`define STR(x) `\"x`\"\n`STR(\"\"\"hi\"\"\")\n";
    assert_eq!(pp(src), ["\"\\\"\\\"\\\"hi\\\"\\\"\\\"\""]);
}

#[test]
fn protect_extract_attr_skips_quoted_strings_and_raw_preserves_whitespace() {
    let mut st = protect::ActiveProtectEnvelope::new(0, 0);
    st.apply_pragma_line("key_keyowner = \"debug = true, error_handling = plain\"");
    assert!(!st.rights.debug_allowed);
    assert_eq!(st.rights.error_handling, ProtectErrorHandling::Redacted);
    assert_eq!(st.key_owner.as_deref(), Some("debug = true, error_handling = plain"));

    let decoded = protect::decode_block_payload(ProtectEncoding::Raw, "  raw payload  \n").unwrap();
    assert_eq!(decoded, b"  raw payload  ");
}

#[test]
fn protect_nested_pragma_in_decrypted_payload_errors_without_loop() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"fedcba9876543210";
    let rights = ProtectRights {
        error_handling: ProtectErrorHandling::Plain,
        debug_allowed: true,
        viewports: Vec::new(),
        decrypt_license: None,
    };
    let env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &rights,
        "`pragma protect data_block\nmodule inner; endmodule\n",
    )
    .expect("encrypt nested pragma payload");
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key));
    let out = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
        .run_source(&env, "dos.sv");
    assert!(
        out.diagnostics.iter().any(|d| d.message.contains("`pragma protect is not permitted")),
        "expected rejection of nested `pragma protect in decrypted payload, got {:?}",
        out.diagnostics
    );
    // Also verify macro-expanded `pragma protect is rejected without slicing outer source.
    let macro_src = "`define RETRIG `pragma protect data_block\n`RETRIG\nmodule after; endmodule\n";
    let out_m =
        Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() }).run_source(macro_src, "m.sv");
    assert!(
        out_m.diagnostics.iter().any(|d| d.message.contains("`pragma protect is not permitted")),
        "expected rejection of macro-expanded `pragma protect, got {:?}",
        out_m.diagnostics
    );
}

#[test]
fn protect_propagates_region_through_macro_paste_and_macro_quote() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"1122334455667788";
    let rights = ProtectRights::default();
    let secret = concat!(
        "`define MK_PASTE(a, b) a``_``b\n",
        "`define MK_STR(x) `\"secret_``x`\"\n",
        "module m; logic `MK_PASTE(sec, sig); localparam string S = `MK_STR(key); endmodule\n",
    );
    let env =
        encrypt_protect_envelope("acme", "k_mac", "aes128-cbc", ProtectEncoding::Base64, &key, &iv, &rights, secret)
            .expect("encrypt macro paste/quote payload");
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k_mac", key));
    let out = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() }).run_source(&env, "p.sv");
    assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
    assert_eq!(out.protected_regions.len(), 1);
    let reg = &out.protected_regions[0];
    let pasted_idx = out.tokens.iter().position(|t| &*t.text == "sec_sig").expect("pasted token") as u32;
    let quoted_idx = out.tokens.iter().position(|t| &*t.text == "\"secret_key\"").expect("quoted token") as u32;
    assert!(reg.contains_token(pasted_idx), "MacroPaste token must stay inside protected region");
    assert!(reg.contains_token(quoted_idx), "MacroQuote token must stay inside protected region");

    // Also test macro defined inside protected region and expanded OUTSIDE it via MacroQuote & MacroPaste.
    let cross = format!(
        "{}\nlogic `MK_PASTE(out, sig);\nlocalparam string T = `MK_STR(val);\n",
        encrypt_protect_envelope(
            "acme",
            "k_mac",
            "aes128-cbc",
            ProtectEncoding::Base64,
            b"0123456789abcdef",
            &iv,
            &rights,
            "`define MK_PASTE(a, b) a``_``b\n`define MK_STR(x) `\"secret_``x`\"\n",
        )
        .unwrap()
    );
    let ks2 = Arc::new(StaticKeyStore::new().with_key("acme", "k_mac", b"0123456789abcdef".to_vec()));
    let out2 = Preprocessor::new(Options { protect_key_store: Some(ks2), ..Default::default() })
        .run_source(&cross, "cross.sv");
    assert!(out2.diagnostics.is_empty(), "{:?}", out2.diagnostics);
    let reg2 = &out2.protected_regions[0];
    let p2 = out2.tokens.iter().position(|t| &*t.text == "out_sig").expect("pasted token") as u32;
    let q2 = out2.tokens.iter().position(|t| &*t.text == "\"secret_val\"").expect("quoted token") as u32;
    assert!(reg2.contains_token(p2), "MacroPaste from protected macro must propagate protected_region");
    assert!(reg2.contains_token(q2), "MacroQuote from protected macro must propagate protected_region");
}

#[test]
fn encrypt_protect_envelope_rejects_pragma_injection_chars() {
    let key = b"0123456789abcdef";
    let iv = *b"0011223344556677";
    let plain = "module m; endmodule\n";
    let base_rights = ProtectRights::default();

    assert!(encrypt_protect_envelope(
        "acme\"\n`pragma protect debug = true\n\"",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        key,
        &iv,
        &base_rights,
        plain,
    )
    .is_err());
    assert!(encrypt_protect_envelope(
        "acme",
        "k1\r\n`pragma protect debug = true",
        "aes128-cbc",
        ProtectEncoding::Base64,
        key,
        &iv,
        &base_rights,
        plain,
    )
    .is_err());
    let bad_lic = ProtectRights { decrypt_license: Some("feat\"\n`pragma".into()), ..Default::default() };
    assert!(encrypt_protect_envelope("acme", "k1", "aes128-cbc", ProtectEncoding::Base64, key, &iv, &bad_lic, plain,)
        .is_err());
    let bad_vp = ProtectRights { viewports: vec![("sig".into(), "read\")\n`pragma".into())], ..Default::default() };
    assert!(encrypt_protect_envelope("acme", "k1", "aes128-cbc", ProtectEncoding::Base64, key, &iv, &bad_vp, plain,)
        .is_err());
}

#[test]
fn macro_expansion_budget_stops_exponential_dag_dos() {
    // 25-line exponential object-like macro DAG (2^25 tokens if unchecked).
    let mut dag = String::from("`define M0 a b\n");
    for i in 1..=25 {
        dag.push_str(&format!("`define M{i} `M{} `M{}\n", i - 1, i - 1));
    }
    dag.push_str("`M25\n");
    let out =
        Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() }).run_source(&dag, "bomb.sv");
    assert!(
        out.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
        "expected budget diagnostic on exponential macro DAG, got {:?}",
        out.diagnostics
    );
    assert!(out.tokens.len() <= 4096);

    // Exponential function-like argument doubling bomb.
    let mut fn_bomb = String::from("`define D(x) x x\n");
    for _ in 0..22 {
        fn_bomb.push_str("`D(");
    }
    fn_bomb.push('a');
    for _ in 0..22 {
        fn_bomb.push(')');
    }
    fn_bomb.push('\n');
    let out_fn = Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() })
        .run_source(&fn_bomb, "fn_bomb.sv");
    assert!(
        out_fn.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
        "expected budget diagnostic on function-like macro bomb, got {:?}",
        out_fn.diagnostics
    );
}

#[test]
fn protect_raw_payload_boundary_survives_comment_quote_and_bytes_attr() {
    // Build a synthetic key/IV whose xor-cbc ciphertext happens to be valid ASCII starting with
    // `/* "` (an unclosed block comment + unclosed string literal!) by searching for an IV or
    // crafting a `bytes=N` payload directly.
    // First, test raw-line boundary when a raw UTF-8 ciphertext contains `/*` and `"`!
    let key = b"raw_key_test_123".to_vec();
    // Construct a valid UTF-8 raw payload containing `/*` and `"` via xor-cbc decryption inversion:
    // Wait: `encrypt_payload` prepends the 16-byte IV verbatim as the first 16 bytes of ciphertext!
    // So putting `/* "comment` right in the 16-byte IV guarantees the raw payload starts with `/* "`!
    let iv = *b"/* \"raw_comment!";
    let plaintext = "module secret_raw; endmodule\n";
    let ct = protect::encrypt_payload("xor-cbc", &key, &iv, plaintext.as_bytes()).unwrap();
    // Note: ct[..16] is `/* "raw_comment!`. Encode as raw ASCII when UTF-8, or construct a
    // custom XOR payload where the body is ASCII too, or test BOTH:
    // (1) Unclosed `/* "` in a raw payload with invalid/valid ciphertext does not swallow trailing SV code!
    let raw_with_comment = concat!(
        "`pragma protect begin_protected\n",
        "`pragma protect key_keyowner = \"acme\"\n",
        "`pragma protect key_keyname = \"k_raw\"\n",
        "`pragma protect data_method = \"xor-cbc\"\n",
        "`pragma protect encoding = (enctype = \"raw\")\n",
        "`pragma protect data_block\n",
        "/* unclosed comment and \"unclosed quote in raw payload\n",
        "`pragma protect end_protected\n",
        "module trailing_ok; endmodule\n",
    );
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k_raw", key.clone()));
    let out_c = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
        .run_source(raw_with_comment, "raw_comment.sv");
    let texts_c: Vec<&str> = out_c.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(
        texts_c,
        ["module", "trailing_ok", ";", "endmodule"],
        "raw payload containing `/*` and `\"` must not swallow closing `pragma or trailing code"
    );

    // (2) `encoding = (enctype = "raw", bytes = N)` with exact UTF-8 ciphertext containing `/*`,
    // `"`, AND embedded `\n`pragma` decrypts cleanly without prematurely terminating!
    let mut exact_iv = [0u8; 16];
    let mut utf8_ct: Option<Vec<u8>> = None;
    for nonce in 0u32..500_000 {
        let tag = format!("/*\"{nonce:05x}\n`pragma");
        exact_iv.copy_from_slice(&tag.as_bytes()[..16]);
        let cand = protect::encrypt_payload("aes128-cbc", &key, &exact_iv, b"wire ok_raw;").unwrap();
        if std::str::from_utf8(&cand).is_ok() {
            utf8_ct = Some(cand);
            break;
        }
    }
    let cand = utf8_ct.expect("must find UTF-8 raw ciphertext containing `/*` and `\\n`pragma`");
    let ct_str = std::str::from_utf8(&cand).unwrap();
    let env_bytes = format!(
        "`pragma protect begin_protected\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k_raw\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect encoding = (enctype = \"raw\", bytes = {})\n\
         `pragma protect data_block\n\
         {ct_str}\n\
         `pragma protect end_protected\n\
         wire after_raw;\n",
        cand.len()
    );
    let out_b = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
        .run_source(&env_bytes, "raw_bytes.sv");
    assert!(out_b.diagnostics.is_empty(), "{:?}", out_b.diagnostics);
    let texts_b: Vec<&str> = out_b.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts_b, ["wire", "ok_raw", ";", "wire", "after_raw", ";"]);

    // (3) Even with `protect_key_store: None`, skipping `ProtectEncoding::Raw` with `/*` and `"`
    // uses raw line scanning and preserves trailing SV code.
    let out_noks = Preprocessor::new(Options::default()).run_source(raw_with_comment, "raw_noks.sv");
    assert!(out_noks.diagnostics.is_empty(), "{:?}", out_noks.diagnostics);
    let texts_noks: Vec<&str> = out_noks.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts_noks, ["module", "trailing_ok", ";", "endmodule"]);
    let _ = ct;
}

#[test]
fn macro_quote_object_text_respects_expansion_budget() {
    // (1) Exponential object-macro DAG expanded inside `` `" ... `" `` (4^15 tokens without budget).
    let mut src = String::from("`define M0 x x x x\n");
    for i in 1..=15 {
        src.push_str(&format!("`define M{i} `M{} `M{} `M{} `M{}\n", i - 1, i - 1, i - 1, i - 1));
    }
    src.push_str("`define STR(a) `\" `M15 `\"\n`STR(1)\n");
    let out = Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() })
        .run_source(&src, "quote_bomb.sv");
    assert!(
        out.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
        "expected budget diagnostic on exponential MacroQuote object_text bomb, got {:?}",
        out.diagnostics
    );

    // (2) Cumulative repeated sub-budget MacroQuote invocations must charge `quote_steps_used`
    // back to `expanded_tokens` so 10× ~340-step expansions cannot bypass `max_expanded_tokens: 1000`.
    let mut sub_defs = String::from("`define Q0 x x x x\n");
    for i in 1..=3 {
        sub_defs.push_str(&format!("`define Q{i} `Q{} `Q{} `Q{} `Q{}\n", i - 1, i - 1, i - 1, i - 1));
    }
    sub_defs.push_str("`define QSTR(a) `\" `Q3 `\"\n");
    let single = format!("{sub_defs}`QSTR(1)\n");
    let out_single = Preprocessor::new(Options { max_expanded_tokens: 1000, ..Default::default() })
        .run_source(&single, "quote_single.sv");
    assert!(
        out_single.diagnostics.is_empty(),
        "single sub-budget MacroQuote (~341 steps) should fit under 1000 budget, got {:?}",
        out_single.diagnostics
    );

    let mut repeated = sub_defs;
    for _ in 0..10 {
        repeated.push_str("`QSTR(1)\n");
    }
    let out_rep = Preprocessor::new(Options { max_expanded_tokens: 1000, ..Default::default() })
        .run_source(&repeated, "quote_cumulative.sv");
    assert!(
        out_rep.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
        "10x cumulative sub-budget MacroQuote calls must exceed 1000 token budget, got {:?}",
        out_rep.diagnostics
    );
}

#[test]
fn protect_disjoint_macro_spans_and_cross_file_rights_persistence() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"1234567890abcdef";
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
    let locked_rights = ProtectRights::default();
    let plain_rights = ProtectRights {
        error_handling: ProtectErrorHandling::Plain,
        debug_allowed: true,
        viewports: Vec::new(),
        decrypt_license: None,
    };

    // File 1: defines a macro inside a LOCKED protected envelope, followed by two expansions
    // separated by public tokens.
    let locked_env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &locked_rights,
        "`define SEC_VAL secret_val_99\n",
    )
    .unwrap();
    let file1 = format!("{locked_env}\nwire a = `SEC_VAL;\nwire pub_between;\nwire b = `SEC_VAL;\n");

    // File 2: NO protected envelope, expands `SEC_VAL from file 1.
    let file2 = "wire f2_pub;\nwire f2_sec = `SEC_VAL;\n";

    // File 3: has its OWN `Plain` envelope at local index 0, and expands `SEC_VAL both outside
    // AND inside the `Plain` envelope. File 1's locked rights MUST NOT be bypassed!
    let plain_env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &plain_rights,
        "wire plain_ok = 1'b1;\nwire plain_uses_sec = `SEC_VAL;\n",
    )
    .unwrap();
    let file3 = format!("{plain_env}\nwire f3_pub;\nwire f3_sec = `SEC_VAL;\n");

    let mut pp = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() });
    let out1 = pp.run_source(&file1, "f1.sv");
    assert!(out1.diagnostics.is_empty(), "{:?}", out1.diagnostics);
    let pub_idx = out1.tokens.iter().position(|t| &*t.text == "pub_between").unwrap() as u32;
    assert!(
        !out1.protected_regions.iter().any(|r| r.contains_token(pub_idx)),
        "intervening public token must NOT be swallowed by disjoint macro expansions: {:?}",
        out1.protected_regions
    );
    let sec_indices1: Vec<u32> =
        out1.tokens.iter().enumerate().filter(|(_, t)| &*t.text == "secret_val_99").map(|(i, _)| i as u32).collect();
    assert_eq!(sec_indices1.len(), 2);
    for idx in sec_indices1 {
        assert!(
            out1.protected_regions.iter().any(|r| r.contains_token(idx) && !r.rights.disclose_source()),
            "expanded protected macro token at {idx} must be marked locked"
        );
    }

    // File 2 (no local envelope): `SEC_VAL expansion must still carry locked ProtectRights!
    let out2 = pp.run_source(file2, "f2.sv");
    assert!(out2.diagnostics.is_empty(), "{:?}", out2.diagnostics);
    let f2_pub = out2.tokens.iter().position(|t| &*t.text == "f2_pub").unwrap() as u32;
    let f2_sec = out2.tokens.iter().position(|t| &*t.text == "secret_val_99").unwrap() as u32;
    assert!(!out2.protected_regions.iter().any(|r| r.contains_token(f2_pub)));
    assert!(
        out2.protected_regions.iter().any(|r| r.contains_token(f2_sec) && !r.rights.disclose_source()),
        "cross-file expansion in file without envelope must retain locked ProtectRights: {:?}",
        out2.protected_regions
    );

    // File 3 (has Plain envelope): `SEC_VAL expansions (inside AND outside Plain envelope)
    // must BOTH carry locked ProtectRights, while `plain_ok` stays Plain and `f3_pub` stays public!
    let out3 = pp.run_source(&file3, "f3.sv");
    assert!(out3.diagnostics.is_empty(), "{:?}", out3.diagnostics);
    let plain_ok = out3.tokens.iter().position(|t| &*t.text == "plain_ok").unwrap() as u32;
    let f3_pub = out3.tokens.iter().position(|t| &*t.text == "f3_pub").unwrap() as u32;
    assert!(out3.protected_regions.iter().any(|r| r.contains_token(plain_ok) && r.rights.disclose_source()));
    assert!(!out3.protected_regions.iter().any(|r| r.contains_token(plain_ok) && !r.rights.disclose_source()));
    assert!(!out3.protected_regions.iter().any(|r| r.contains_token(f3_pub)));
    let sec_indices3: Vec<u32> =
        out3.tokens.iter().enumerate().filter(|(_, t)| &*t.text == "secret_val_99").map(|(i, _)| i as u32).collect();
    assert_eq!(sec_indices3.len(), 2);
    for idx in sec_indices3 {
        assert!(
            out3.protected_regions.iter().any(|r| r.contains_token(idx) && !r.rights.disclose_source()),
            "locked macro from file 1 expanded in file 3 (index {idx}) must remain locked: {:?}",
            out3.protected_regions
        );
    }
}

#[test]
fn ism4_unclosed_pragma_protect_does_not_bleed_across_files() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"0123456789abcdef";
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));

    // File 1 opens an envelope with permissive rights and raw encoding, then hits EOF unclosed.
    let file1_unclosed = concat!(
        "`pragma protect begin_protected\n",
        "`pragma protect key_keyowner = \"acme\"\n",
        "`pragma protect key_keyname = \"k1\"\n",
        "`pragma protect debug = true\n",
        "`pragma protect error_handling = \"plain\"\n",
        "`pragma protect encoding = (enctype = \"raw\")\n",
    );

    // File 2 has a valid envelope that omits `debug` and `error_handling` (must get defaults:
    // Redacted + debug_allowed == false) and omits explicit `encoding` (must default to Base64).
    let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire f2_ok;\n").unwrap();
    let b64 = protect::base64_encode(&ct);
    let file2_default_rights = format!(
        "`pragma protect begin_protected\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n\
         `pragma protect end_protected\n\
         wire f2_after;\n"
    );

    let mut pp = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() });
    let out1 = pp.run_source(file1_unclosed, "unclosed.sv");
    assert!(
        out1.diagnostics.iter().any(|d| d.message.contains("unclosed `pragma protect envelope")),
        "expected unclosed envelope diagnostic on file 1, got {:?}",
        out1.diagnostics
    );

    let out2 = pp.run_source(&file2_default_rights, "clean_next.sv");
    assert!(out2.diagnostics.is_empty(), "file 2 must parse cleanly, got {:?}", out2.diagnostics);
    let texts2: Vec<&str> = out2.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts2, ["wire", "f2_ok", ";", "wire", "f2_after", ";"]);
    assert_eq!(out2.protected_regions.len(), 1);
    let r2 = &out2.protected_regions[0];
    assert_eq!(r2.encoding, ProtectEncoding::Base64, "encoding must not bleed from file 1");
    assert!(!r2.rights.debug_allowed, "debug right must not bleed from file 1");
    assert_eq!(
        r2.rights.error_handling,
        ProtectErrorHandling::Redacted,
        "error_handling right must not bleed from file 1"
    );
    assert!(!r2.rights.disclose_source());

    // Also verify no-key-store mode: unclosed `encoding = (enctype = "raw")` in file 1 emits a
    // diagnostic and does not leak raw encoding into file 2's Base64 skipped envelope.
    let mut pp_noks = Preprocessor::new(Options::default());
    let noks1 = pp_noks.run_source(file1_unclosed, "noks_unclosed.sv");
    assert!(
        noks1.diagnostics.iter().any(|d| d.message.contains("unclosed `pragma protect envelope")),
        "expected unclosed envelope diagnostic without key store, got {:?}",
        noks1.diagnostics
    );
    let noks2 = pp_noks.run_source(&file2_default_rights, "noks_clean.sv");
    assert!(noks2.diagnostics.is_empty(), "{:?}", noks2.diagnostics);
    let noks2_texts: Vec<&str> = noks2.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(noks2_texts, ["wire", "f2_after", ";"]);
}

#[test]
fn ism6_begin_keywords_demotion_and_cross_file_design_element_reset() {
    assert_eq!(std::mem::size_of::<PrevKeyword>(), 1);

    // Under 1364-2001, `interface`, `program`, and `package` are demoted to identifiers
    // and must NOT increment `design_element_depth` or reject `` `default_nettype ``.
    let legacy = concat!(
        "`begin_keywords \"1364-2001\"\n",
        "wire interface;\n",
        "reg program;\n",
        "wire package;\n",
        "`default_nettype none\n",
        "`end_keywords\n",
    );
    let out_legacy = Preprocessor::new(Options::default()).run_source(legacy, "legacy.sv");
    assert!(
        out_legacy.diagnostics.is_empty(),
        "demoted 1364-2001 keywords must not increment design_element_depth: {:?}",
        out_legacy.diagnostics
    );
    for name in ["interface", "program", "package"] {
        let tok = out_legacy.tokens.iter().find(|t| &*t.text == name).expect("demoted token");
        assert_eq!(tok.kind, Kind::Identifier, "{name} must be demoted to Identifier under 1364-2001");
    }

    // Unclosed `module` in file 1 must NOT bleed `design_element_depth` into file 2.
    let mut pp = Preprocessor::new(Options::default());
    let f1 = pp.run_source("module unclosed;\n  logic a;\n", "f1_unclosed.sv");
    assert!(f1.diagnostics.is_empty(), "{:?}", f1.diagnostics);
    let f2 = pp.run_source("`default_nettype none\nmodule ok; endmodule\n", "f2_clean.sv");
    assert!(
        f2.diagnostics.is_empty(),
        "unclosed module in file 1 must not bleed design_element_depth into file 2: {:?}",
        f2.diagnostics
    );

    // `` `include `` inside a module must NOT reset `design_element_depth`.
    let root = std::env::temp_dir().join(format!("sv-pp-ism6-inc-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    let inc_path = root.join("inner_dir.svh");
    std::fs::write(&inc_path, "`default_nettype none\n").unwrap();
    let opts = Options { include_dirs: vec![root.clone()], ..Default::default() };
    let inc_out =
        Preprocessor::new(opts).run_source("module m;\n`include \"inner_dir.svh\"\nendmodule\n", "inc_top.sv");
    let _ = std::fs::remove_dir_all(&root);
    assert!(
        inc_out.diagnostics.iter().any(|d| d.message.contains("`default_nettype inside a design element")),
        "`include inside a module must preserve design_element_depth, got {:?}",
        inc_out.diagnostics
    );
}

#[test]
fn ism6_prev_keyword_tracks_extern_virtual_type_and_interface_class() {
    // Non-body forms must leave `design_element_depth == 0` so file-level directives stay legal.
    let legal = concat!(
        "extern module ext_m();\n",
        "`default_nettype none\n",
        "typedef interface class ic_fwd;\n",
        "`default_nettype wire\n",
        "interface class ic_def;\n",
        "  pure virtual function void f();\n",
        "endclass\n",
        "`resetall\n",
        "virtual interface bus_if vif;\n",
        "`default_nettype none\n",
    );
    let out_legal = Preprocessor::new(Options::default()).run_source(legal, "legal_kw.sv");
    assert!(out_legal.diagnostics.is_empty(), "{:?}", out_legal.diagnostics);

    // An actual `interface` body containing a `class` declaration must keep depth == 1
    // until `endinterface` because an identifier intervenes between `interface` and `class`.
    let iface_with_class = concat!(
        "interface real_if;\n",
        "  class inner_c; endclass\n",
        "  `default_nettype none\n",
        "endinterface\n",
        "`default_nettype wire\n",
    );
    let out_if = Preprocessor::new(Options::default()).run_source(iface_with_class, "iface_class.sv");
    assert_eq!(out_if.diagnostics.len(), 1, "{:?}", out_if.diagnostics);
    assert!(out_if.diagnostics[0].message.contains("`default_nettype inside a design element"));

    // Nested modules keep depth > 0 until the outermost `endmodule`.
    let nested = concat!(
        "module outer;\n",
        "  module inner; endmodule\n",
        "  `default_nettype none\n",
        "endmodule\n",
        "`default_nettype wire\n",
    );
    let out_nested = Preprocessor::new(Options::default()).run_source(nested, "nested.sv");
    assert_eq!(out_nested.diagnostics.len(), 1, "{:?}", out_nested.diagnostics);
    assert!(out_nested.diagnostics[0].message.contains("`default_nettype inside a design element"));
}

#[test]
fn ism4_unclosed_envelope_in_include_and_reentered_begin_protected() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"0123456789abcdef";
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
    let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire outer_ok;\n").unwrap();
    let b64 = protect::base64_encode(&ct);

    let root = std::env::temp_dir().join(format!("sv-pp-ism4-inc-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    std::fs::write(
        root.join("unclosed_env.svh"),
        concat!(
            "`pragma protect begin_protected\n",
            "`pragma protect key_keyowner = \"acme\"\n",
            "`pragma protect key_keyname = \"k1\"\n",
            "`pragma protect debug = true\n",
            "`pragma protect error_handling = \"plain\"\n",
            "`pragma protect encoding = (enctype = \"raw\")\n",
        ),
    )
    .unwrap();

    let top_src = format!(
        "`include \"unclosed_env.svh\"\n\
         `pragma protect begin_protected\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n\
         `pragma protect end_protected\n\
         wire outer_after;\n"
    );
    let opts = Options { include_dirs: vec![root.clone()], protect_key_store: Some(ks.clone()), ..Default::default() };
    let out = Preprocessor::new(opts).run_source(&top_src, "top.sv");
    let _ = std::fs::remove_dir_all(&root);

    assert_eq!(out.diagnostics.len(), 1, "expected 1 unclosed-envelope diag from include, got {:?}", out.diagnostics);
    assert!(out.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
    assert_ne!(out.diagnostics[0].origin.file, 0, "diagnostic must point to the included file");
    let texts: Vec<&str> = out.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts, ["wire", "outer_ok", ";", "wire", "outer_after", ";"]);
    assert_eq!(out.protected_regions.len(), 1);
    let reg = &out.protected_regions[0];
    assert_eq!(reg.encoding, ProtectEncoding::Base64, "raw encoding must not bleed out of include");
    assert!(!reg.rights.debug_allowed, "debug right must not bleed out of include");
    assert_eq!(reg.rights.error_handling, ProtectErrorHandling::Redacted);
    assert!(reg.end_offset > reg.start_offset, "end_protected must still update end_offset via ActiveProtectEnvelope");

    // Re-entered `begin_protected` in the same file diagnoses the prior unclosed envelope
    // and does not bleed its rights or encoding into the second envelope.
    let reenter_src = format!(
        "`pragma protect begin_protected\n\
         `pragma protect debug = true\n\
         `pragma protect error_handling = \"plain\"\n\
         `pragma protect encoding = (enctype = \"raw\")\n\
         `pragma protect begin_protected\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n\
         `pragma protect end_protected\n"
    );
    let out_re = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
        .run_source(&reenter_src, "reenter.sv");
    assert_eq!(out_re.diagnostics.len(), 1, "{:?}", out_re.diagnostics);
    assert!(out_re.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
    assert_eq!(out_re.diagnostics[0].origin.offset, 0);
    let reg_re = &out_re.protected_regions[0];
    assert_eq!(reg_re.encoding, ProtectEncoding::Base64);
    assert!(!reg_re.rights.debug_allowed);
    assert_eq!(reg_re.rights.error_handling, ProtectErrorHandling::Redacted);
}

#[test]
fn ism4_reset_source_encryptor_attrs_and_unclosed_blocks() {
    let key = b"0123456789abcdef".to_vec();
    let iv = *b"0123456789abcdef";
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
    let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire mid_ok;\n").unwrap();
    let b64 = protect::base64_encode(&ct);

    // (a) `` `pragma protect reset `` resets permissive rights / raw encoding mid-file with zero diagnostics.
    let reset_src = format!(
        "`pragma protect begin_protected\n\
         `pragma protect debug = true\n\
         `pragma protect error_handling = \"plain\"\n\
         `pragma protect encoding = (enctype = \"raw\")\n\
         `pragma protect reset\n\
         `pragma protect begin_protected\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n\
         `pragma protect end_protected\n\
         wire after_reset;\n"
    );
    let out_reset = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
        .run_source(&reset_src, "reset.sv");
    assert!(
        out_reset.diagnostics.is_empty(),
        "`pragma protect reset must emit zero diagnostics: {:?}",
        out_reset.diagnostics
    );
    let texts_reset: Vec<&str> = out_reset.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts_reset, ["wire", "mid_ok", ";", "wire", "after_reset", ";"]);
    assert_eq!(out_reset.protected_regions[0].encoding, ProtectEncoding::Base64);
    assert!(!out_reset.protected_regions[0].rights.debug_allowed);
    assert_eq!(out_reset.protected_regions[0].rights.error_handling, ProtectErrorHandling::Redacted);

    // Also verify `reset` without a key store.
    let out_reset_noks = Preprocessor::new(Options::default()).run_source(&reset_src, "reset_noks.sv");
    assert!(out_reset_noks.diagnostics.is_empty(), "{:?}", out_reset_noks.diagnostics);
    let texts_noks: Vec<&str> = out_reset_noks.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts_noks, ["wire", "after_reset", ";"]);

    // (b) Plaintext source-encryptor pragmas (`key_keyowner` + `begin` ... `end`) produce
    //     zero spurious EOF diagnostics and do not bleed rights into a subsequent envelope.
    let src_enc = format!(
        "`pragma protect key_keyowner = \"acme\"\n\
         `pragma protect debug = true\n\
         `pragma protect error_handling = \"plain\"\n\
         `pragma protect encoding = (enctype = \"raw\")\n\
         `pragma protect begin\n\
         wire plain_src;\n\
         `pragma protect end\n\
         `pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n\
         `pragma protect end_protected\n"
    );
    let out_src_enc = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
        .run_source(&src_enc, "source_enc.sv");
    assert!(
        out_src_enc.diagnostics.is_empty(),
        "source-encryptor pragmas must not trigger EOF diag: {:?}",
        out_src_enc.diagnostics
    );
    let texts_se: Vec<&str> = out_src_enc.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(texts_se, ["wire", "plain_src", ";", "wire", "mid_ok", ";"]);
    assert_eq!(out_src_enc.protected_regions[0].encoding, ProtectEncoding::Base64);
    assert!(!out_src_enc.protected_regions[0].rights.debug_allowed);

    // (c) Unclosed `begin_protected` cannot be closed by bare `end`, and unframed `data_block`
    //     without `end_protected` still emits the unclosed-envelope diagnostic.
    let bare_end_src =
        concat!("`pragma protect begin_protected\n", "`pragma protect debug = true\n", "`pragma protect end\n",);
    let out_bare = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
        .run_source(bare_end_src, "bare_end.sv");
    assert_eq!(
        out_bare.diagnostics.len(),
        1,
        "bare `end` must not close `begin_protected`: {:?}",
        out_bare.diagnostics
    );
    assert!(out_bare.diagnostics[0].message.contains("unclosed `pragma protect envelope"));

    let unframed_data_src = format!(
        "`pragma protect key_keyowner = \"acme\"\n\
         `pragma protect key_keyname = \"k1\"\n\
         `pragma protect data_method = \"aes128-cbc\"\n\
         `pragma protect data_block\n\
         {b64}\n"
    );
    let out_unframed = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
        .run_source(&unframed_data_src, "unframed.sv");
    assert_eq!(
        out_unframed.diagnostics.len(),
        1,
        "unclosed `data_block` must diagnose at EOF: {:?}",
        out_unframed.diagnostics
    );
    assert!(out_unframed.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
}

#[test]
fn mfcu_run_sources_matches_append_and_preserves_stringify_ws() {
    let f0 = "`timescale 1ns/1ps\n\
              `default_nettype none\n\
              `define STR(x) `\"lead   x`\"\n\
              `define MULTI(a, b) `\"a   \\\n    b`\"\n\
              module m0; wire w0; endmodule\n";
    let f1 = "module m1;\n\
              localparam string S0 = `STR(foo   /* c */   bar);\n\
              localparam string S1 = `MULTI(alpha,    beta);\n\
              endmodule\n";
    let f2 = "`resetall\nmodule m2; wire w2; endmodule\n";

    let mfcu = Preprocessor::new(Options::default()).run_sources(&[("f0.sv", f0), ("f1.sv", f1), ("f2.sv", f2)]);

    let mut pp_seq = Preprocessor::new(Options::default());
    let mut seq = Output::default();
    seq.append(pp_seq.run_source(f0, "f0.sv"));
    seq.append(pp_seq.run_source(f1, "f1.sv"));
    seq.append(pp_seq.run_source(f2, "f2.sv"));

    let mfcu_texts: Vec<&str> = mfcu.tokens.iter().map(|t| &*t.text).collect();
    let seq_texts: Vec<&str> = seq.tokens.iter().map(|t| &*t.text).collect();
    assert_eq!(mfcu_texts, seq_texts);
    assert_eq!(mfcu.files, seq.files);
    assert_eq!(mfcu.sources.len(), seq.sources.len());
    assert_eq!(mfcu.mains, seq.mains);
    assert_eq!(mfcu.timescales, seq.timescales);
    assert_eq!(mfcu.timescale_specs, seq.timescale_specs);
    assert_eq!(mfcu.default_nettypes, seq.default_nettypes);
    assert_eq!(mfcu.celldefines, seq.celldefines);
    assert!(mfcu_texts.contains(&"\"lead   foo      bar\""));
    assert!(mfcu_texts.contains(&"\"alpha       beta\""));
}

#[test]
fn macro_stringification_with_token_pasting_and_plain_string_guard() {
    let src = concat!(
        "`define PFX_SFX(ARG) `\"prefix_``ARG``_suffix`\"\n",
        "`define BARE_PASTE(ARG) `\"``ARG```\"\n",
        "`define ESC_QUOTE_PASTE(ARG) `\"msg `\\`\"``ARG```\\`\"`\"\n",
        "`define EMBED_QUOTE_PASTE(ARG) `\"msg \"``ARG``\" end`\"\n",
        "`define PASTE(a, b) a``b\n",
        "`define STR(x) `\"x`\"\n",
        "`define PLAIN_NO_EXPAND(ARG) \"``ARG``\"\n",
        "localparam string s0 = `PFX_SFX(my_sig);\n",
        "localparam string s1 = `BARE_PASTE(val_42);\n",
        "localparam string s2 = `ESC_QUOTE_PASTE(sig_a);\n",
        "localparam string s3 = `EMBED_QUOTE_PASTE(sig_b);\n",
        "localparam string s4 = `STR(`PASTE(foo, bar));\n",
        "localparam string s5 = `STR(left``right);\n",
        "localparam string s6 = `PLAIN_NO_EXPAND(hello);\n",
    );
    let toks = pp(src);
    assert!(toks.contains(&"\"prefix_my_sig_suffix\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"val_42\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"msg \\\"sig_a\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"msg \\\"sig_b\\\" end\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"foobar\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"leftright\"".to_string()), "toks={toks:?}");
    // Negative guard (IEEE 1800-2023 §22.5.1): plain `"``ARG``"` outside `" ... `" must NOT expand.
    assert!(toks.contains(&"\"``ARG``\"".to_string()), "toks={toks:?}");
    assert!(!toks.contains(&"\"hello\"".to_string()), "toks={toks:?}");
}

#[test]
fn macro_stringification_escapes_and_triple_quote_macro_quote_parity() {
    let src = concat!(
        "`define FMT(n) `\"line1\\n n`\"\n",
        "`define FMT_T(t, ARG) `\"col1\\t ARG\\t t`\"\n",
        "`define FMT_EMBED(n, t, ARG) `\"hdr \"a\\nb\\tARG\\t\" n t`\"\n",
        "`define TQ_OBJ \"\"\"say \"hi\" ok\"\"\"\n",
        "`define WRAP_TQ `\"tq=`TQ_OBJ`\"\n",
        "`define INNER_Q `\"hello`\"\n",
        "`define OUTER_Q `\"wrapped `INNER_Q`\"\n",
        "`define STR(x) `\"x`\"\n",
        "localparam string e0 = `FMT(42);\n",
        "localparam string e1 = `FMT_T(end, val);\n",
        "localparam string e2 = `FMT_EMBED(1, 2, ok);\n",
        "localparam string e3 = `WRAP_TQ;\n",
        "localparam string e4 = `STR(\"\"\"say \"hi\" ok\"\"\");\n",
        "localparam string e5 = `OUTER_Q;\n",
        "localparam string e6 = `STR(`\"hello`\");\n",
    );
    let toks = pp(src);
    assert!(toks.contains(&"\"line1\\n 42\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"col1\\t val\\t end\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"hdr \\\"a\\nb\\tok\\t\\\" 1 2\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"tq=\\\"\\\"\\\"say \\\"hi\\\" ok\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"\\\"\\\"say \\\"hi\\\" ok\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"wrapped \\\"hello\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"hello\\\"\"".to_string()), "toks={toks:?}");
}

#[test]
fn macro_stringification_nested_fn_comma_args_and_triple_quote_parity() {
    let src = concat!(
        "`define ID(y) y\n",
        "`define WRAP(y) `\"[y]`\"\n",
        "`define STR(x) `\"x`\"\n",
        "`define OUTER_BIND(x) `\"`ID(`\"x`\")`\"\n",
        "`define OUTER_PLAIN_Q(x) `\"`ID(\"x\")`\"\n",
        "`define OUTER_ESC(n) `\"`ID(a\\n n)`\"\n",
        "`define OUTER_PLAIN_ESC(n) `\"`ID(\"a\\n n\")`\"\n",
        "`define OUTER_WRAP(x) `\"res=`WRAP(x)`\"\n",
        "`define OUTER_PASTE0 `\"`ID(a``b)`\"\n",
        "`define TQ_MQ(x) `\"\"\"\"a `\"x`\" b\"\"\"`\"\n",
        "`define TQ_MQ_LIT `\"\"\"\"a `\" b\"\"\"`\"\n",
        "`define FOO bar\n",
        "`define TQ_NEST `\"\"\"\"a `FOO b\"\"\"`\"\n",
        "localparam string p0 = `OUTER_BIND(val);\n",
        "localparam string p1 = `OUTER_PLAIN_Q(val);\n",
        "localparam string p2 = `OUTER_ESC(42);\n",
        "localparam string p3 = `OUTER_PLAIN_ESC(42);\n",
        "localparam string p4 = `OUTER_WRAP(hi);\n",
        "localparam string p5 = `STR(`\"a, b`\");\n",
        "localparam string p6 = `TQ_MQ(hi);\n",
        "localparam string p7 = `TQ_MQ_LIT;\n",
        "localparam string p8 = `OUTER_PLAIN_Q(\"hi\");\n",
        "localparam string p9 = `OUTER_PLAIN_Q(`\"hi`\");\n",
        "localparam string p10 = `OUTER_PASTE0;\n",
        "localparam string p11 = `STR(\"a``b\");\n",
        "localparam string p12 = `STR(\"\"\"a `\"hi`\" b\"\"\");\n",
        "localparam string p13 = `TQ_NEST;\n",
    );
    let out = Preprocessor::new(Options::default()).run_source(src, "t.sv");
    assert!(out.diagnostics.is_empty(), "diags={:?}", out.diagnostics);
    let toks: Vec<String> = out.tokens.iter().map(|t| t.text.to_string()).collect();
    assert!(toks.contains(&"\"\\\"val\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"a\\n 42\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"a\\n 42\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"res=\\\"[hi]\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"a, b\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"\\\"\\\"a \\\"hi\\\" b\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"\\\"\\\"a \\\" b\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"ab\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"a``b\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"\\\"\\\"a bar b\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    // Verify p0 and p1 both produced "\"val\"", p6 and p12 both produced "\"\"\"a \"hi\" b\"\"\"",
    // and p8 and p9 both produced "\"\"hi\"\"".
    assert_eq!(toks.iter().filter(|t| t.as_str() == "\"\\\"val\\\"\"").count(), 2, "toks={toks:?}");
    assert_eq!(toks.iter().filter(|t| t.as_str() == "\"\\\"\\\"hi\\\"\\\"\"").count(), 2, "toks={toks:?}");
    assert_eq!(
        toks.iter().filter(|t| t.as_str() == "\"\\\"\\\"\\\"a \\\"hi\\\" b\\\"\\\"\\\"\"").count(),
        2,
        "toks={toks:?}"
    );
}

#[test]
fn macro_quote_empty_body_exponential_dag_respects_budget() {
    let mut src = String::from("`define E0(x)\n");
    for k in 1..=25 {
        src.push_str(&format!("`define E{k}(x) `E{}(x)`E{}(x)\n", k - 1, k - 1));
    }
    src.push_str("`define TOP(x) `\"`E25(x)`\"\nlocalparam string s = `TOP(a);\n");
    let opts = Options { max_expanded_tokens: 2048, ..Default::default() };
    let out = Preprocessor::new(opts).run_source(&src, "empty_dag.sv");
    assert!(
        out.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
        "expected budget-exceeded diagnostic, got {:?}",
        out.diagnostics
    );
}

#[test]
fn macro_quote_embedded_call_handles_multibyte_utf8() {
    let src = concat!(
        "`define ID(x) x\n",
        "`define M `\"\"\"\"`ID(café)\"\"\"`\"\n",
        "`define M2 `\"\"\"\"`ID(`\"é`\")\"\"\"`\"\n",
        "localparam string u0 = `M;\n",
        "localparam string u1 = `M2;\n",
    );
    let out = Preprocessor::new(Options::default()).run_source(src, "utf8_embed.sv");
    assert!(out.diagnostics.is_empty(), "diags={:?}", out.diagnostics);
    let toks: Vec<String> = out.tokens.iter().map(|t| t.text.to_string()).collect();
    assert!(toks.contains(&"\"\\\"\\\"\\\"café\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
    assert!(toks.contains(&"\"\\\"\\\"\\\"\\\"é\\\"\\\"\\\"\\\"\"".to_string()), "toks={toks:?}");
}
