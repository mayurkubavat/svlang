//! config_db calls and their field arguments, generate headers and literal
//! shapes, for the type rules.

use svlang::syntax::NodeId;

use svlang::syntax::SyntaxKind::*;

use crate::support::slang_ast::kids;

use crate::support::style_config::ast_visits;

use crate::syntax::Cst;

/// In a generate construct's header (a loop's bounds, an `if` or `case`
/// condition): elaboration evaluates it, the AST walk does not reach it.
pub(crate) fn in_generate_header(c: &Cst, e: NodeId) -> bool {
    for a in crate::support::slang_ast::ancestors(c, e) {
        match c.kind(a) {
            LoopGenerate | IfGenerate | CaseGenerate => return true,
            GenerateBlock | ElseClause | ModuleDecl | InterfaceDecl | ProgramDecl | ClassDecl | FunctionDecl
            | TaskDecl | ProceduralBlock | ContinuousAssign | DataDecl | Instantiation => return false,
            _ => {}
        }
    }
    false
}

/// The operand under explicit casts and parentheses, as a rule sees it
/// after stripping conversions.
pub(crate) fn strip(c: &Cst, mut e: NodeId) -> NodeId {
    loop {
        match c.kind(e) {
            ParenExpr => match kids(c, e).first() {
                Some(&i) => e = i,
                None => return e,
            },
            CastExpr => match kids(c, e).get(1) {
                Some(&i) => e = i,
                None => return e,
            },
            _ => return e,
        }
    }
}

pub(crate) fn strip_parens(c: &Cst, mut e: NodeId) -> NodeId {
    while c.kind(e) == ParenExpr {
        match kids(c, e).first() {
            Some(&i) => e = i,
            None => break,
        }
    }
    e
}

/// How often `swe::UserCodeVisitor` reaches `n`: never in library code,
/// each elaborated copy of module code, once in a class (its default
/// specialization).
pub(crate) fn user_visits(c: &Cst, n: NodeId) -> usize {
    if crate::support::slang_ast::is_library(c, n) {
        return 0;
    }
    if crate::support::slang_ast::ancestors(c, n)
        .any(|a| matches!(c.kind(a), ModuleDecl | InterfaceDecl | ProgramDecl | CheckerDecl))
    {
        if let Some(m) = crate::support::slang_ast::elab_copies(c, n) {
            return m;
        }
    }
    crate::support::sva_cov::user_code_times(c, n)
}

/// An expression with the parentheses around it: slang binds `(x)` to `x`
/// with the parenthesized syntax.
pub(crate) fn with_parens(c: &Cst, mut e: NodeId) -> NodeId {
    while let Some(p) = c.parent(e).filter(|&p| c.kind(p) == ParenExpr) {
        e = p;
    }
    e
}

/// 0 or 1 for a 0/1 integer literal (under casts), else None.
pub(crate) fn bool_literal(c: &Cst, e: NodeId) -> Option<i128> {
    let x = strip(c, e);
    if crate::expr_types::slang_kind(c, x) != Some("IntegerLiteral") {
        return None;
    }
    let text = c.tree.bare_text(x).replace('_', "");
    let digits = match text.find('\'') {
        Some(q) => {
            let rest = text[q + 1..].trim_start_matches(['s', 'S']);
            let radix = match rest.as_bytes().first().map(|b| b.to_ascii_lowercase()) {
                Some(b'b') => 2,
                Some(b'o') => 8,
                Some(b'd') => 10,
                Some(b'h') => 16,
                _ => return None,
            };
            i128::from_str_radix(&rest[1..], radix).ok()?
        }
        None => text.parse::<i128>().ok()?,
    };
    matches!(digits, 0 | 1).then_some(digits)
}

/// A `uvm_config_db#(T)::set` or `get` call, as the rules see it.
pub(crate) struct CfgCall {
    pub(crate) set: bool,
    /// The value argument's type as slang prints it: for `set`, the formal
    /// `T` when the value is converted to it.
    pub(crate) ty: String,
    pub(crate) class: String,
    pub(crate) field: String,
    /// The instance-name argument, as [`field_arg`] reads it.
    pub(crate) inst: String,
    pub(crate) loc: svlang_model::Loc,
    pub(crate) visits: usize,
    /// The field name is a string literal (not a variable a wrapper
    /// forwards).
    pub(crate) literal: bool,
}

/// The field-name argument: a string literal's value, else its text.
pub(crate) fn field_arg(c: &Cst, a: NodeId) -> String {
    let a = strip(c, a);
    let t = crate::support::type_text::expr_text(c, a);
    let t = t.trim_matches([' ', '\t']);
    if t.len() >= 2 && t.starts_with('"') && t.ends_with('"') {
        return t[1..t.len() - 1].to_string();
    }
    t.to_string()
}

/// Normalizes equivalent SystemVerilog type spellings for `uvm_config_db#(T)`
/// comparison (e.g., `bit[0:0]` <-> `bit`, `logic[0:0]` <-> `logic`,
/// `virtual interface X` <-> `virtual X`).
fn normalize_cfg_type(ty: &str) -> String {
    svlang::semantic::model::format_type(ty)
}

pub(crate) fn config_db_calls(csts: &[Cst]) -> Vec<CfgCall> {
    let mut out = Vec::new();
    for c in csts {
        let cfg = crate::expr_types::cfgdb_types(c);
        let ix = c.index();
        for e in c.nodes(CallExpr) {
            let Some((generic, entries)) = cfg.get(&(ix, e)) else { continue };
            let Some((_, name, _)) = crate::support::slang_ast::call_parts(c, e) else { continue };
            if name != "set" && name != "get" {
                continue;
            }
            if !crate::support::sema_facts::ast_ok(c, e) {
                continue;
            }
            let args = crate::expr_types::call_args(c, e);
            let Some(&f) = args.get(2) else { continue };
            let field = field_arg(c, f);
            if field.is_empty() {
                continue;
            }
            let literal = c.kind(strip(c, f)) == Literal && c.tree.bare_text(strip(c, f)).starts_with('"');
            let set = name == "set";
            let class = crate::support::slang_ast::enclosing_class(c, e)
                .map(|k| crate::support::slang_ast::decl_name(c, k))
                .unwrap_or_default();
            let Some(t) = c.first_tok(e) else { continue };
            // A generic class's body: once per specialization, typed there.
            let visits = if *generic { 1 } else { ast_visits(c, e) };
            for (ty, canon, _) in entries {
                // Preserve class-scoped type parameter names (e.g. `cls::CFG_T`)
                // so UVM-CFG-001/005 skip unspecialized generic wrappers, while
                // otherwise using the canonicalized specialization type T.
                let class_scoped = !class.is_empty()
                    && (ty.text.starts_with(&format!("{class}::")) || ty.text.contains(&format!("::{class}::")));
                let resolved = if class_scoped { ty.text.clone() } else { normalize_cfg_type(canon) };
                out.push(CfgCall {
                    set,
                    ty: resolved,
                    class: class.clone(),
                    field: field.clone(),
                    inst: args.get(1).map(|&a| field_arg(c, a)).unwrap_or_default(),
                    loc: c.loc(t),
                    visits,
                    literal,
                });
            }
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn canonical_builtin_and_config_db_type_formatting() {
        assert_eq!(normalize_cfg_type("int"), "int");
        assert_eq!(normalize_cfg_type("string"), "string");
        assert_eq!(normalize_cfg_type("real"), "real");
        assert_eq!(normalize_cfg_type("logic"), "logic");
        assert_eq!(normalize_cfg_type("bit"), "bit");
        assert_eq!(normalize_cfg_type("int signed"), "int");
        assert_eq!(normalize_cfg_type("bit [0:0]"), "bit");
        assert_eq!(normalize_cfg_type("logic [0:0]"), "logic");
        assert_eq!(normalize_cfg_type("reg"), "logic");
        assert_eq!(normalize_cfg_type("virtual interface vif_if"), "virtual vif_if");
        assert_eq!(normalize_cfg_type("uvm_config_db #( int )"), "uvm_config_db#(int)");
    }

    #[test]
    fn config_db_calls_bind_and_lint_canonical_builtin_types() {
        let src = "\
package uvm_pkg;
  class uvm_component; endclass
  class uvm_config_db #(type T = int);
    static function void set(uvm_component c, string i, string f, T v); endfunction
    static function bit get(uvm_component c, string i, string f, inout T v); return 1; endfunction
  endclass
endpackage
import uvm_pkg::*;
class producer;
  function void build();
    uvm_config_db#(int)::set(null, \"*\", \"k_int\", 42);
    uvm_config_db#(string)::set(null, \"*\", \"k_str\", \"ok\");
    uvm_config_db#(real)::set(null, \"*\", \"k_real\", 1.5);
    uvm_config_db#(logic)::set(null, \"*\", \"k_logic\", 1'b1);
    uvm_config_db#(bit)::set(null, \"*\", \"k_bit\", 1'b0);
  endfunction
endclass
class consumer;
  function void build();
    int vi;
    string vs;
    real vr;
    logic vl;
    bit vb;
    string bad_int;
    void'(uvm_config_db#(int)::get(null, \"*\", \"k_int\", vi));
    void'(uvm_config_db#(string)::get(null, \"*\", \"k_str\", vs));
    void'(uvm_config_db#(real)::get(null, \"*\", \"k_real\", vr));
    void'(uvm_config_db#(logic)::get(null, \"*\", \"k_logic\", vl));
    void'(uvm_config_db#(bit)::get(null, \"*\", \"k_bit\", vb));
    void'(uvm_config_db#(string)::get(null, \"*\", \"k_int\", bad_int));
  endfunction
endclass
";
        let d = std::env::temp_dir().join(format!("svlang-lint-cfgdb-canon-{}", std::process::id()));
        std::fs::create_dir_all(&d).unwrap();
        let p = d.join("cfg.sv");
        std::fs::write(&p, src).unwrap();
        let args = [p.display().to_string()];
        let (design, trees) = svlang_model::load_with_trees(&args).unwrap();
        let (_, found) = crate::lint_all(&design, &trees, |r| r == "UVM-CFG-001");
        std::fs::remove_dir_all(&d).ok();

        assert_eq!(found.len(), 1, "expected only k_int mismatch, got: {found:?}");
        assert!(
            found[0].message.contains("k_int")
                && found[0].message.contains("int")
                && found[0].message.contains("string"),
            "{}",
            found[0].message
        );
    }
}
