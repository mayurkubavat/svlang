//! Deterministic RFC 8259 JSON serialization for [`RdlAddrMap`].

use std::fmt::Write as _;

use super::ir::RdlAddrMap;

/// Escapes `s` as a quoted RFC 8259 JSON string and appends it to `out`.
pub(crate) fn escape_json_str(s: &str, out: &mut String) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

/// Serializes `map` to deterministic RFC 8259 JSON.
pub fn dump_rdl_json(map: &RdlAddrMap) -> String {
    let mut out = String::with_capacity(512);
    out.push_str("{\"name\":");
    escape_json_str(&map.name, &mut out);
    let _ = write!(out, ",\"base_addr\":{},\"registers\":[", map.base_addr);
    for (i, reg) in map.registers.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"name\":");
        escape_json_str(&reg.name, &mut out);
        let _ = write!(out, ",\"offset\":{},\"width_bits\":{},\"desc\":", reg.offset, reg.width_bits);
        escape_json_str(&reg.desc, &mut out);
        out.push_str(",\"fields\":[");
        for (j, fld) in reg.fields.iter().enumerate() {
            if j > 0 {
                out.push(',');
            }
            out.push_str("{\"name\":");
            escape_json_str(&fld.name, &mut out);
            let _ = write!(out, ",\"msb\":{},\"lsb\":{},\"sw_access\":", fld.msb, fld.lsb);
            escape_json_str(&fld.sw_access, &mut out);
            out.push_str(",\"hw_access\":");
            escape_json_str(&fld.hw_access, &mut out);
            out.push_str(",\"reset_value\":");
            match fld.reset_value {
                Some(v) => {
                    let _ = write!(out, "{v}");
                }
                None => out.push_str("null"),
            }
            out.push_str(",\"desc\":");
            escape_json_str(&fld.desc, &mut out);
            out.push('}');
        }
        out.push_str("]}");
    }
    out.push_str("]}");
    out
}
