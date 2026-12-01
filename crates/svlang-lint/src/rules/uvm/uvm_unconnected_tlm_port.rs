//! UVM-TLM-001 (UvmUnconnectedTlmPort): Mandatory TLM ports and exports
//! declared in uvm_component must be connected in connect_phase to prevent
//! runtime fatal errors or null-pointer dereferences.

use std::collections::HashMap;

use crate::rules::uvm::tlm_topology_checker::{connections, Connection};
use crate::syntax::Cst;
use crate::{Severity, Sink};
use svlang_model::{ClassId, Design};

/// Strips array/queue subscripts and outer whitespace from a dotted path
/// segment (`mon[i]` -> `mon`, `ap[0]` -> `ap`).
fn strip_index(seg: &str) -> &str {
    let s = seg.trim();
    s.split('[').next().unwrap_or(s).trim()
}

/// Extracts the bare class name from a property type (`pkg::mon_c#(int)[2]` -> `mon_c`).
fn base_type_name(ty: &str) -> &str {
    let s = ty.trim();
    let s = s.split('#').next().unwrap_or(s);
    let s = s.split('[').next().unwrap_or(s);
    let s = s.trim();
    s.rsplit("::").next().unwrap_or(s).trim()
}

/// Walks a dotted prefix (`mon` or `agt.mon`) starting from `caller_id` via
/// declared class properties. Returns `Some(owner_id)` when every segment
/// resolves to a known class in `d`, or `None` if any segment cannot be typed.
fn resolve_owner(d: &Design, by_name: &HashMap<&str, ClassId>, caller_id: ClassId, prefix: &[&str]) -> Option<ClassId> {
    let mut cur = caller_id;
    for &raw in prefix {
        let seg = strip_index(raw);
        if seg.is_empty() || seg == "this" || seg == "super" {
            continue;
        }
        let prop = d
            .class(cur)
            .properties
            .iter()
            .find(|p| p.name == seg)
            .or_else(|| d.ancestors(cur).find_map(|a| a.properties.iter().find(|p| p.name == seg)))?;
        cur = *by_name.get(base_type_name(&prop.ty))?;
    }
    Some(cur)
}

/// True when `a` and `b` are the same class or related by inheritance.
fn related(d: &Design, a: ClassId, b: ClassId) -> bool {
    a == b || d.ancestors(a).any(|x| x.id == b) || d.ancestors(b).any(|x| x.id == a)
}

/// True when one endpoint (`source` or `target`) of a `.connect(...)` call
/// binds port `port_name` belonging to component class `cls_id`.
fn endpoint_connects_port(
    d: &Design,
    by_name: &HashMap<&str, ClassId>,
    conn: &Connection,
    endpoint: &str,
    cls_id: ClassId,
    cls_name: &str,
    port_name: &str,
) -> bool {
    let segs: Vec<&str> = endpoint.split('.').map(strip_index).filter(|s| !s.is_empty()).collect();
    let Some(&last) = segs.last() else { return false };
    if last != port_name {
        return false;
    }
    let prefix = &segs[..segs.len() - 1];
    let caller_id = by_name.get(conn.class.as_str()).copied();
    let in_self = caller_id.is_some_and(|cid| related(d, cid, cls_id)) || conn.class == cls_name;

    if prefix.is_empty() || prefix.iter().all(|&s| s == "this" || s == "super") {
        // Bare `ap.connect(...)` or `this.ap.connect(...)`: binds `cls`'s port only inside `cls` / subclasses.
        return in_self;
    }

    // Dotted access `mon.ap` / `agt.mon.ap` (typically in parent `uvm_env`/`uvm_agent::connect_phase`).
    // Verify the parent chain's class type whenever known so unrelated classes
    // sharing a port name (e.g. `mon_a.ap` vs `mon_b.ap`) do not mask each other.
    if let Some(cid) = caller_id {
        if let Some(owner_id) = resolve_owner(d, by_name, cid, prefix) {
            return related(d, owner_id, cls_id);
        }
    }
    // Unresolved prefix (local variable, external base, or module-level call):
    // match cross-component calls, never mistaking `child.ap` inside `cls` for `cls.ap`.
    !in_self
}

pub(crate) fn uvm_unconnected_tlm_port(d: &Design, csts: &[Cst], out: &mut Sink) {
    let conns = connections(csts);
    let by_name: HashMap<&str, ClassId> = d.classes().iter().map(|c| (c.name.as_str(), c.id)).collect();

    for cls in d.classes() {
        if cls.is_parameterized || !cls.uvm.is_component() {
            continue;
        }
        let ports: Vec<_> =
            cls.properties.iter().filter(|p| p.ty.contains("_port") || p.ty.contains("_export")).collect();
        if ports.is_empty() {
            continue;
        }
        for p in ports {
            let is_connected = conns.iter().any(|conn| {
                endpoint_connects_port(d, &by_name, conn, &conn.source, cls.id, &cls.name, &p.name)
                    || endpoint_connects_port(d, &by_name, conn, &conn.target, cls.id, &cls.name, &p.name)
            });
            if is_connected {
                continue;
            }
            out.add(
                "UVM-TLM-001",
                "UvmUnconnectedTlmPort",
                Severity::Warning,
                format!(
                    "TLM port/export '{}' in component '{}' is declared but never connected via .connect(...). \
Unconnected TLM ports can cause simulation fatal errors upon transaction transfer.",
                    p.name, cls.name
                ),
                p.loc,
            );
        }
    }
}
