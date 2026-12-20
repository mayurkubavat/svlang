//! Deterministic RFC 8259 JSON serialization for [`SdcConstraints`].

use std::fmt::Write as _;

use crate::rdl::escape_json_str;

use super::SdcConstraints;

/// Writes a finite `f64` as JSON (or `"null"` for `NaN` / infinity).
pub(crate) fn format_f64_json(v: f64, out: &mut String) {
    if !v.is_finite() {
        out.push_str("null");
    } else if v == 0.0 {
        out.push('0');
    } else {
        let _ = write!(out, "{v}");
    }
}

/// Writes a slice of strings as a JSON string array.
pub(crate) fn append_json_str_array(items: &[String], out: &mut String) {
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        escape_json_str(item, out);
    }
    out.push(']');
}

/// Serializes `sdc` to deterministic RFC 8259 JSON.
pub fn dump_sdc_json(sdc: &SdcConstraints) -> String {
    let mut out = String::with_capacity(512);
    out.push_str("{\"mode_name\":");
    escape_json_str(&sdc.mode_name, &mut out);

    out.push_str(",\"clocks\":[");
    for (i, clk) in sdc.clocks.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"name\":");
        escape_json_str(&clk.name, &mut out);
        out.push_str(",\"period_ns\":");
        format_f64_json(clk.period_ns, &mut out);
        out.push_str(",\"waveform\":[");
        for (w, &edge) in clk.waveform.iter().enumerate() {
            if w > 0 {
                out.push(',');
            }
            format_f64_json(edge, &mut out);
        }
        out.push_str("],\"targets\":");
        append_json_str_array(&clk.targets, &mut out);
        let _ = write!(out, ",\"is_generated\":{},\"source_target\":", clk.is_generated);
        escape_json_str(&clk.source_target, &mut out);
        let _ = write!(out, ",\"source_line\":{}}}", clk.source_line);
    }

    out.push_str("],\"io_delays\":[");
    for (i, io) in sdc.io_delays.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"direction\":");
        escape_json_str(if io.is_input { "input" } else { "output" }, &mut out);
        let _ = write!(out, ",\"is_input\":{},\"clock_name\":", io.is_input);
        escape_json_str(&io.clock_name, &mut out);
        out.push_str(",\"delay_ns\":");
        format_f64_json(io.delay_ns, &mut out);
        out.push_str(",\"targets\":");
        append_json_str_array(&io.targets, &mut out);
        let _ = write!(out, ",\"source_line\":{}}}", io.source_line);
    }

    out.push_str("],\"exceptions\":[");
    for (i, ex) in sdc.exceptions.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"kind\":");
        escape_json_str(&ex.kind, &mut out);
        out.push_str(",\"from\":");
        append_json_str_array(&ex.from, &mut out);
        out.push_str(",\"to\":");
        append_json_str_array(&ex.to, &mut out);
        out.push_str(",\"through\":");
        append_json_str_array(&ex.through, &mut out);
        let _ = write!(out, ",\"multiplier\":{},\"delay_ns\":", ex.multiplier);
        match ex.delay_ns {
            Some(d) => format_f64_json(d, &mut out),
            None => out.push_str("null"),
        }
        let _ = write!(out, ",\"async_groups\":{},\"source_line\":{}}}", ex.async_groups, ex.source_line);
    }

    out.push_str("]}");
    out
}
