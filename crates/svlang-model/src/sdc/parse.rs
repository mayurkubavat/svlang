//! SDC 2.1 command parsers producing [`SdcConstraints`].

use super::tcl_lex::{
    append_unique, extract_targets, parse_f64_exact, parse_u32_exact, split_commands, tokenize_command,
};
use super::{infer_sdc_mode_from_path, tcl_glob_match, SdcClock, SdcConstraints, SdcDiag, SdcException, SdcIoDelay};

fn target_pattern_matches_name(pattern: &str, name: &str) -> bool {
    if pattern.is_empty() || name.is_empty() {
        return false;
    }
    if pattern == name || tcl_glob_match(pattern, name) {
        return true;
    }
    let norm_pat = pattern.trim_start_matches('/');
    let norm_name = name.trim_start_matches('/');
    if tcl_glob_match(norm_pat, norm_name) {
        return true;
    }
    if let Some((_, leaf)) = norm_pat.rsplit_once('/') {
        if !norm_name.contains('/') && tcl_glob_match(leaf, norm_name) {
            return true;
        }
    } else if let Some((_, leaf)) = norm_name.rsplit_once('/') {
        if tcl_glob_match(norm_pat, leaf) {
            return true;
        }
    }
    false
}

fn parse_create_clock(toks: &[String], line: u32, is_generated: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut clk = SdcClock {
        name: String::new(),
        period_ns: 0.0,
        waveform: Vec::new(),
        targets: Vec::new(),
        is_generated,
        source_target: String::new(),
        source_line: line,
    };
    let mut has_period = false;
    let mut divide_by: Option<f64> = None;
    let mut multiply_by: Option<f64> = None;
    let mut master_clock = String::new();

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-name" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-name requires an argument"));
                }
                clk.name = toks[i].clone();
            }
            "-period" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-period requires a value"));
                }
                let Some(p) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid clock period '{}'", toks[i])));
                };
                clk.period_ns = p;
                has_period = true;
            }
            "-waveform" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-waveform requires a list"));
                }
                let edges = tokenize_command(&toks[i], line)?;
                for edge_str in edges {
                    let Some(val) = parse_f64_exact(&edge_str) else {
                        return Err(SdcDiag::new(line, format!("invalid waveform edge '{edge_str}'")));
                    };
                    clk.waveform.push(val);
                }
            }
            "-source" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-source requires a target"));
                }
                let mut src_targets = Vec::new();
                extract_targets(&toks[i], line, &mut src_targets);
                if let Some(first) = src_targets.into_iter().next() {
                    clk.source_target = first;
                }
            }
            "-master_clock" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-master_clock requires a name"));
                }
                master_clock = toks[i].clone();
            }
            "-divide_by" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-divide_by requires a number"));
                }
                let Some(d) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid -divide_by value '{}'", toks[i])));
                };
                divide_by = Some(d);
            }
            "-multiply_by" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-multiply_by requires a number"));
                }
                let Some(m) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid -multiply_by value '{}'", toks[i])));
                };
                multiply_by = Some(m);
            }
            "-edges" | "-edge_shift" | "-duty_cycle" | "-phase" | "-comment" => {
                if i + 1 < toks.len() {
                    i += 1;
                }
            }
            "-add" | "-invert" | "-combinational" => {}
            other if other.starts_with('-') => {}
            other => {
                extract_targets(other, line, &mut clk.targets);
            }
        }
        i += 1;
    }

    if !is_generated && !has_period {
        return Err(SdcDiag::new(line, "create_clock missing -period"));
    }

    if is_generated && !has_period && (divide_by.is_some() || multiply_by.is_some()) {
        let master = out.clocks.iter().find(|existing| {
            (!master_clock.is_empty() && existing.name == master_clock)
                || (!clk.source_target.is_empty()
                    && existing.targets.iter().any(|t| target_pattern_matches_name(t, &clk.source_target)))
        });
        if let Some(m) = master.filter(|m| m.period_ns > 0.0) {
            let mut derived = m.period_ns;
            if let Some(d) = divide_by {
                derived *= d;
            }
            if let Some(mult) = multiply_by {
                derived /= mult;
            }
            clk.period_ns = derived;
        }
    }

    if clk.name.is_empty() {
        if let Some(first) = clk.targets.first() {
            clk.name = first.clone();
        }
    }
    if clk.name.is_empty() {
        return Err(SdcDiag::new(line, "clock definition missing both -name and targets"));
    }

    out.clocks.push(clk);
    Ok(())
}

fn parse_io_delay(toks: &[String], line: u32, is_input: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut io =
        SdcIoDelay { is_input, clock_name: String::new(), delay_ns: 0.0, targets: Vec::new(), source_line: line };
    let mut has_delay = false;

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-clock" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-clock requires a name"));
                }
                let mut names = Vec::new();
                extract_targets(&toks[i], line, &mut names);
                if let Some(first) = names.into_iter().next() {
                    io.clock_name = first;
                }
            }
            "-reference_pin" | "-comment" => {
                if i + 1 < toks.len() {
                    i += 1;
                }
            }
            "-max"
            | "-min"
            | "-rise"
            | "-fall"
            | "-clock_fall"
            | "-add_delay"
            | "-network_latency_included"
            | "-source_latency_included" => {}
            other if other.starts_with('-') && parse_f64_exact(other).is_none() => {}
            other => {
                if !has_delay {
                    if let Some(v) = parse_f64_exact(other) {
                        io.delay_ns = v;
                        has_delay = true;
                        i += 1;
                        continue;
                    }
                }
                extract_targets(other, line, &mut io.targets);
            }
        }
        i += 1;
    }

    if !has_delay {
        return Err(SdcDiag::new(line, format!("{} missing numeric delay value", toks[0])));
    }
    out.io_delays.push(io);
    Ok(())
}

fn parse_false_path(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "false_path".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            _ => {}
        }
        i += 1;
    }

    out.exceptions.push(ex);
    Ok(())
}

fn parse_multicycle_path(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "multicycle_path".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };
    let mut has_mult = false;

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            "-setup" | "-hold" | "-start" | "-end" | "-rise" | "-fall" => {}
            other if other.starts_with('-') => {}
            other if !has_mult => {
                let Some(m) = parse_u32_exact(other) else {
                    return Err(SdcDiag::new(line, format!("invalid set_multicycle_path multiplier '{other}'")));
                };
                ex.multiplier = m;
                has_mult = true;
            }
            _ => {}
        }
        i += 1;
    }

    if !has_mult {
        return Err(SdcDiag::new(line, "set_multicycle_path missing cycle multiplier"));
    }
    out.exceptions.push(ex);
    Ok(())
}

fn parse_max_min_delay(toks: &[String], line: u32, is_max: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let kind = if is_max { "max_delay" } else { "min_delay" };
    let mut ex = SdcException {
        kind: kind.to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            "-rise" | "-fall" | "-ignore_clock_latency" | "-datapath_only" => {}
            other if other.starts_with('-') && parse_f64_exact(other).is_none() => {}
            other if ex.delay_ns.is_none() => {
                let Some(d) = parse_f64_exact(other) else {
                    return Err(SdcDiag::new(line, format!("invalid {} delay value '{other}'", toks[0])));
                };
                ex.delay_ns = Some(d);
            }
            _ => {}
        }
        i += 1;
    }

    if ex.delay_ns.is_none() {
        return Err(SdcDiag::new(line, format!("{} missing numeric delay value", toks[0])));
    }
    out.exceptions.push(ex);
    Ok(())
}

fn parse_clock_groups(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "clock_groups".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };
    let mut groups: Vec<Vec<String>> = Vec::new();

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-asynchronous" => ex.async_groups = true,
            "-group" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-group requires a clock list"));
                }
                let mut grp = Vec::new();
                extract_targets(&toks[i], line, &mut grp);
                groups.push(grp);
            }
            "-name" | "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            _ => {}
        }
        i += 1;
    }

    if let Some((first, rest)) = groups.split_first() {
        for item in first {
            append_unique(&mut ex.from, item);
        }
        for grp in rest {
            for item in grp {
                append_unique(&mut ex.to, item);
            }
        }
    }

    out.exceptions.push(ex);
    Ok(())
}

/// Parses an SDC 2.1 text buffer into structured timing constraints tagged with `mode_name`.
pub fn parse_sdc(source: &str, mode_name: &str) -> Result<SdcConstraints, SdcDiag> {
    let mut result = SdcConstraints {
        mode_name: if mode_name.is_empty() { "default".to_string() } else { mode_name.to_string() },
        ..SdcConstraints::default()
    };

    let cmds = split_commands(source)?;
    for cmd in cmds {
        let toks = tokenize_command(&cmd.text, cmd.line)?;
        if toks.is_empty() {
            continue;
        }
        match toks[0].as_str() {
            "create_clock" => parse_create_clock(&toks, cmd.line, false, &mut result)?,
            "create_generated_clock" => parse_create_clock(&toks, cmd.line, true, &mut result)?,
            "set_input_delay" => parse_io_delay(&toks, cmd.line, true, &mut result)?,
            "set_output_delay" => parse_io_delay(&toks, cmd.line, false, &mut result)?,
            "set_false_path" => parse_false_path(&toks, cmd.line, &mut result)?,
            "set_multicycle_path" => parse_multicycle_path(&toks, cmd.line, &mut result)?,
            "set_max_delay" => parse_max_min_delay(&toks, cmd.line, true, &mut result)?,
            "set_min_delay" => parse_max_min_delay(&toks, cmd.line, false, &mut result)?,
            "set_clock_groups" => parse_clock_groups(&toks, cmd.line, &mut result)?,
            _ => {}
        }
    }
    Ok(result)
}

/// Parses an SDC 2.1 text buffer, automatically inferring the mode (`func`,
/// `scan`, `mbist`, or `default`) from `source_path`.
pub fn parse_sdc_for_path(source: &str, source_path: &str) -> Result<SdcConstraints, SdcDiag> {
    let mode = infer_sdc_mode_from_path(source_path);
    parse_sdc(source, &mode)
}
