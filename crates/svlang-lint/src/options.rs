//! Rule options from the project configuration (`rules.<RULE>.options`),
//! keyed by rule ID and option name, falling back to each rule's default when
//! unset.
//!
//! The values live in the run's [`Session`](crate::Session); the setters
//! here change the process's own session.

use crate::session;
use std::collections::HashMap;

/// Resolves `(rule ID or name, key, value)` entries to canonical rule IDs.
pub(crate) fn resolved_map<V: Clone>(options: &[(String, String, V)]) -> HashMap<(String, String), V> {
    let rules = crate::rules();
    let id_of =
        |k: &str| -> String { rules.iter().find(|r| r.name == k).map_or_else(|| k.to_string(), |r| r.id.to_string()) };
    options.iter().map(|(r, k, v)| ((id_of(r), k.clone()), v.clone())).collect()
}

/// Options by (rule ID, key), with rule names resolved to IDs.
pub(crate) fn resolved(options: &[(String, String, i64)]) -> HashMap<(String, String), i64> {
    resolved_map(options)
}

/// Sets the options: (rule ID or name, key, value). Names are resolved to
/// IDs here.
pub fn set(options: &[(String, String, i64)]) {
    let m = resolved(options);
    session::change_process(|s| s.options = m);
}

/// Sets string per-rule options: (rule ID or name, key, value).
pub fn set_str(options: &[(String, String, String)]) {
    let m = resolved_map(options);
    session::change_process(|s| s.str_options = m);
}

/// Sets string-list per-rule options: (rule ID or name, key, values).
pub fn set_list(options: &[(String, String, Vec<String>)]) {
    let m = resolved_map(options);
    session::change_process(|s| s.list_options = m);
}

/// The value of option `key` of rule `id`, else `default`.
pub(crate) fn get(id: &str, key: &str, default: i64) -> i64 {
    session::with(|s| s.options.get(&(id.to_string(), key.to_string())).copied()).unwrap_or(default)
}

/// String option `key` of rule `id`, else `default`.
pub fn get_str(id: &str, key: &str, default: &str) -> String {
    session::with(|s| s.str_options.get(&(id.to_string(), key.to_string())).cloned())
        .unwrap_or_else(|| default.to_string())
}

/// String-list option `key` of rule `id`, else empty.
pub fn get_list(id: &str, key: &str) -> Vec<String> {
    session::with(|s| s.list_options.get(&(id.to_string(), key.to_string())).cloned()).unwrap_or_default()
}

/// A `style` setting from the project configuration.
#[derive(Clone, Debug)]
pub enum StyleValue {
    /// Boolean style flag.
    Bool(bool),
    /// Integer style parameter (e.g. `max_line_length`).
    Int(i64),
    /// String style parameter (e.g. `file_header_pattern`).
    Str(String),
}

/// Sets the `style` block (key, value), as svlang-lint's StyleConfiguration.
pub fn set_style(style: &[(String, StyleValue)]) {
    session::change_process(|s| s.style = style.iter().cloned().collect());
}

fn style(key: &str) -> Option<StyleValue> {
    session::with(|s| s.style.get(key).cloned())
}

pub(crate) fn style_bool(key: &str, default: bool) -> bool {
    match style(key) {
        Some(StyleValue::Bool(b)) => b,
        _ => default,
    }
}

pub(crate) fn style_int(key: &str, default: i64) -> i64 {
    match style(key) {
        Some(StyleValue::Int(n)) => n,
        _ => default,
    }
}

pub(crate) fn style_str(key: &str, default: &str) -> String {
    match style(key) {
        Some(StyleValue::Str(s)) => s,
        _ => default.to_string(),
    }
}

/// One `naming.<Target>` block: the keys it sets.
#[derive(Clone, Debug, Default)]
pub struct NamingOverride {
    /// Required name prefix, if configured.
    pub prefix: Option<String>,
    /// Required name suffix, if configured.
    pub suffix: Option<String>,
    /// Regular expression pattern override, if configured.
    pub pattern: Option<String>,
    /// Naming case convention (`snake_case`, `camelCase`, ...), if configured.
    pub casing: Option<String>,
    /// Diagnostic severity override, if configured.
    pub severity: Option<String>,
    /// Explicit enable/disable toggle for this naming target.
    pub enabled: Option<bool>,
}

/// Sets the `naming` block (target, settings).
pub fn set_naming(naming: &[(String, NamingOverride)]) {
    session::change_process(|s| s.naming = naming.iter().cloned().collect());
}

pub(crate) fn naming(target: &str) -> Option<NamingOverride> {
    session::with(|s| s.naming.get(target).cloned())
}
