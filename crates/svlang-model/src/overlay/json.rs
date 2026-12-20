//! Deterministic RFC 8259 JSON export for [`DesignGraph`].

use std::fmt::Write as _;

use crate::rdl::escape_json_str;

use super::graph::DesignGraph;

impl DesignGraph {
    /// Exports the complete multi-domain [`DesignGraph`] (layers, entities, edges,
    /// and resolved overlays with provenance) as deterministic RFC 8259 JSON.
    pub fn to_json(&self) -> String {
        let mut out = String::with_capacity(1024);
        out.push_str("{\"layers\":[");
        for (i, layer) in self.overlays.layers().iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"id\":{},\"name\":", layer.id.0);
            escape_json_str(&layer.name, &mut out);
            out.push_str(",\"domain\":");
            escape_json_str(&layer.domain, &mut out);
            out.push_str(",\"mode\":");
            escape_json_str(&layer.mode, &mut out);
            out.push_str(",\"precedence\":");
            escape_json_str(layer.precedence.as_str(), &mut out);
            out.push_str(",\"source_file\":");
            escape_json_str(&layer.source_file, &mut out);
            out.push('}');
        }

        out.push_str("],\"entities\":[");
        for (i, rec) in self.entities.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"id\":{},\"parent\":", rec.id.0);
            match rec.parent {
                Some(p) => {
                    let _ = write!(out, "{}", p.0);
                }
                None => out.push_str("null"),
            }
            out.push_str(",\"kind\":");
            escape_json_str(rec.kind.as_str(), &mut out);
            out.push_str(",\"name\":");
            escape_json_str(&rec.name, &mut out);
            out.push_str(",\"path\":");
            escape_json_str(rec.path.as_str(), &mut out);
            let _ = write!(out, ",\"width\":{},\"is_signed\":{},\"domain_tag\":", rec.width, rec.is_signed);
            escape_json_str(&rec.domain_tag, &mut out);
            out.push_str(",\"source_file\":");
            escape_json_str(&rec.source_file, &mut out);
            let _ = write!(out, ",\"line\":{},\"overlays\":{{", rec.line);
            if let Some(schemas) = self.overlays.opinions.get(&rec.id) {
                for (si, (schema, props)) in schemas.iter().enumerate() {
                    if si > 0 {
                        out.push(',');
                    }
                    escape_json_str(schema, &mut out);
                    out.push_str(":{");
                    let mut first_prop = true;
                    for (prop, ops) in props {
                        let Some(best) = ops.iter().max_by_key(|o| o.strength_key()) else {
                            continue;
                        };
                        if !first_prop {
                            out.push(',');
                        }
                        first_prop = false;
                        escape_json_str(prop, &mut out);
                        out.push(':');
                        best.write_json(&mut out);
                    }
                    out.push('}');
                }
            }
            out.push_str("}}");
        }

        out.push_str("],\"edges\":[");
        for (i, edge) in self.edges.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"src\":{},\"dst\":{},\"kind\":", edge.src.0, edge.dst.0);
            escape_json_str(&edge.kind, &mut out);
            out.push('}');
        }
        out.push_str("]}");
        out
    }
}
