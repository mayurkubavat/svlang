//! Structural legality validation and source-line attribution for [`RdlAddrMap`].

use super::ir::{RdlAddrMap, RdlDiag, RdlDiagKind, RdlLineMap};

/// Validates `map` for SystemRDL 2.0 / IEEE 1685 IP-XACT structural legality.
///
/// Rejects:
/// - zero-width registers ([`RdlDiagKind::RegisterZeroWidth`])
/// - inverted field bit slices `lsb > msb` ([`RdlDiagKind::FieldInvertedSlice`])
/// - fields exceeding register bit width `msb >= width_bits` ([`RdlDiagKind::FieldWidthOverflow`])
/// - overlapping field bit-slices within any register ([`RdlDiagKind::FieldOverlap`])
/// - exact or partial register/regfile byte-range address collisions ([`RdlDiagKind::RegisterOffsetCollision`])
pub fn validate_rdl_addrmap(map: &RdlAddrMap) -> Result<(), Vec<RdlDiag>> {
    let mut diags = Vec::new();

    for reg in &map.registers {
        if reg.width_bits == 0 {
            diags.push(RdlDiag::new(
                RdlDiagKind::RegisterZeroWidth,
                0,
                0,
                format!("register '{}' in '{}' has zero bit width", reg.name, map.name),
            ));
            continue;
        }
        for (i, fi) in reg.fields.iter().enumerate() {
            if fi.lsb > fi.msb {
                diags.push(RdlDiag::new(
                    RdlDiagKind::FieldInvertedSlice,
                    0,
                    0,
                    format!(
                        "field '{}' in register '{}' has inverted bit slice [{}:{}]",
                        fi.name, reg.name, fi.msb, fi.lsb
                    ),
                ));
            }
            if fi.msb >= reg.width_bits {
                diags.push(RdlDiag::new(
                    RdlDiagKind::FieldWidthOverflow,
                    0,
                    0,
                    format!(
                        "field '{}' [{}:{}] exceeds register '{}' width ({} bits)",
                        fi.name, fi.msb, fi.lsb, reg.name, reg.width_bits
                    ),
                ));
            }
            for fj in reg.fields.iter().skip(i + 1) {
                if fi.lsb <= fj.msb && fj.lsb <= fi.msb {
                    diags.push(RdlDiag::new(
                        RdlDiagKind::FieldOverlap,
                        0,
                        0,
                        format!(
                            "register '{}' has overlapping fields '{}' [{}:{}] and '{}' [{}:{}]",
                            reg.name, fi.name, fi.msb, fi.lsb, fj.name, fj.msb, fj.lsb
                        ),
                    ));
                }
            }
        }
    }

    for (i, ri) in map.registers.iter().enumerate() {
        let bytes_i = u64::from(ri.width_bits).div_ceil(8).max(1);
        let end_i = ri.offset.saturating_add(bytes_i - 1);
        for rj in map.registers.iter().skip(i + 1) {
            let bytes_j = u64::from(rj.width_bits).div_ceil(8).max(1);
            let end_j = rj.offset.saturating_add(bytes_j - 1);
            if ri.offset <= end_j && rj.offset <= end_i {
                diags.push(RdlDiag::new(
                    RdlDiagKind::RegisterOffsetCollision,
                    0,
                    0,
                    format!(
                        "address map '{}' has overlapping register offsets: '{}' @ 0x{:x} ({}B) collides with '{}' @ 0x{:x} ({}B)",
                        map.name, ri.name, ri.offset, bytes_i, rj.name, rj.offset, bytes_j
                    ),
                ));
            }
        }
    }

    if diags.is_empty() {
        Ok(())
    } else {
        Err(diags)
    }
}

/// Populates 1-based line numbers on structural validation diagnostics using `lines`.
pub(super) fn attach_rdl_diag_lines(diags: &mut [RdlDiag], map: &RdlAddrMap, lines: &RdlLineMap) {
    for d in diags {
        if d.line > 0 {
            continue;
        }
        for reg in &map.registers {
            let rtag = format!("'{}'", reg.name);
            if d.message.contains(&rtag) {
                for f in &reg.fields {
                    let ftag = format!("'{}'", f.name);
                    if d.message.contains(&ftag) {
                        let fl = lines.field_line(&reg.name, &f.name);
                        if fl > 0 {
                            d.line = fl;
                        }
                    }
                }
                if d.line == 0 {
                    let rl = lines.reg_line(&reg.name);
                    if rl > 0 {
                        d.line = rl;
                    }
                }
            }
        }
        if d.line == 0 && lines.map_line > 0 {
            d.line = lines.map_line;
        }
    }
}
