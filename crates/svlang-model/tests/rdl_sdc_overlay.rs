use svlang::Compilation;
use svlang_model::overlay::{CanonicalPath, DesignGraph, EntityKind, LayerPrecedence, OverlayRegistry, OverlayValue};
use svlang_model::rdl::{
    dump_rdl_json, parse_ipxact_xml, parse_system_rdl, validate_rdl_addrmap, RdlAddrMap, RdlDiagKind, RdlField, RdlReg,
};
use svlang_model::sdc::{dump_sdc_json, infer_sdc_mode_from_path, parse_sdc, parse_sdc_for_path, tcl_glob_match};

fn approx_eq(a: f64, b: f64) -> bool {
    (a - b).abs() <= 1e-9
}

#[test]
fn rdl01_systemrdl_parse_addrmap_regfile_types_and_offsets() {
    let rdl_src = r#"
// Top-level reusable register & field types
field ro_flag_t {
  sw = r;
  hw = w;
  reset = 1'b0;
};

reg irq_reg_t {
  desc = "Interrupt status/enable register";
  field {
    sw = rw;
    hw = w;
    reset = 1'b0;
    desc = "TX FIFO empty interrupt";
  } tx_empty[0];
  field {
    sw = r;
    hw = rw;
    reset = 8'hA5;
    desc = "Error code";
  } err_code[15:8];
};

/* Primary peripheral CSR map */
addrmap uart_csr {
  default regwidth = 32;

  reg {
    desc = "Control register";
    field {
      sw = rw;
      hw = r;
      reset = 0x1;
      desc = "UART enable";
    } enable[0:0];
    field {
      sw = rw;
      hw = r;
      reset = 0x3;
      desc = "Baud divider";
    } baud_div[11:4];
  } CTRL @ 0x00;

  // Auto-incremented offset (0x04)
  reg {
    ro_flag_t busy[0];
    field {
      sw = r;
      hw = w;
      reset = 0x0;
    } rx_count[7:1];
  } STATUS;

  // Named 64-bit register type inside addrmap
  reg data_reg_t {
    regwidth = 64;
    desc = "64-bit DMA data window";
    field {
      sw = rw;
      hw = rw;
      reset = 0x0;
    } payload[63:0];
  };

  data_reg_t DATA_LO @ 0x10;
  data_reg_t DATA_HI;

  // Top-level named type at decimal offset
  irq_reg_t IRQ @ 32;

  // Regfile with explicit base and internal auto-offset
  regfile {
    reg {
      field { sw = rw; hw = r; reset = 4'b0101; } level[3:0];
    } THRESH @ 0x00;
    reg {
      field { sw = r; hw = w; } count[7:0] = 0;
    } DEPTH;
  } FIFO @ 0x40;
};
"#;

    let map = parse_system_rdl(rdl_src).expect("valid SystemRDL");
    assert_eq!(map.name, "uart_csr");
    assert_eq!(map.base_addr, 0);
    assert_eq!(map.registers.len(), 7);

    // CTRL @ 0x00
    assert_eq!(map.registers[0].name, "CTRL");
    assert_eq!(map.registers[0].offset, 0x00);
    assert_eq!(map.registers[0].width_bits, 32);
    assert_eq!(map.registers[0].desc, "Control register");
    assert_eq!(map.registers[0].fields.len(), 2);
    assert_eq!(map.registers[0].fields[0].name, "enable");
    assert_eq!((map.registers[0].fields[0].msb, map.registers[0].fields[0].lsb), (0, 0));
    assert_eq!(map.registers[0].fields[0].sw_access, "rw");
    assert_eq!(map.registers[0].fields[0].hw_access, "r");
    assert_eq!(map.registers[0].fields[0].reset_value, Some(1));
    assert_eq!(map.registers[0].fields[1].name, "baud_div");
    assert_eq!((map.registers[0].fields[1].msb, map.registers[0].fields[1].lsb), (11, 4));
    assert_eq!(map.registers[0].fields[1].reset_value, Some(3));

    // STATUS auto-offset @ 0x04
    assert_eq!(map.registers[1].name, "STATUS");
    assert_eq!(map.registers[1].offset, 0x04);
    assert_eq!(map.registers[1].fields[0].name, "busy");
    assert_eq!(map.registers[1].fields[0].sw_access, "r");
    assert_eq!(map.registers[1].fields[0].hw_access, "w");
    assert_eq!(map.registers[1].fields[0].reset_value, Some(0));

    // DATA_LO @ 0x10 (64-bit), DATA_HI auto-offset @ 0x18
    assert_eq!(map.registers[2].name, "DATA_LO");
    assert_eq!(map.registers[2].offset, 0x10);
    assert_eq!(map.registers[2].width_bits, 64);
    assert_eq!(map.registers[3].name, "DATA_HI");
    assert_eq!(map.registers[3].offset, 0x18);
    assert_eq!(map.registers[3].width_bits, 64);

    // IRQ @ 32 (0x20)
    assert_eq!(map.registers[4].name, "IRQ");
    assert_eq!(map.registers[4].offset, 32);
    assert_eq!(map.registers[4].fields[1].name, "err_code");
    assert_eq!((map.registers[4].fields[1].msb, map.registers[4].fields[1].lsb), (15, 8));
    assert_eq!(map.registers[4].fields[1].reset_value, Some(0xA5));

    // Regfile flattened registers @ 0x40 and 0x44
    assert_eq!(map.registers[5].name, "FIFO_THRESH");
    assert_eq!(map.registers[5].offset, 0x40);
    assert_eq!(map.registers[5].fields[0].reset_value, Some(5));
    assert_eq!(map.registers[6].name, "FIFO_DEPTH");
    assert_eq!(map.registers[6].offset, 0x44);
    assert_eq!(map.registers[6].fields[0].reset_value, Some(0));

    // Deterministic JSON export
    let j1 = dump_rdl_json(&map);
    let j2 = dump_rdl_json(&map);
    assert_eq!(j1, j2);
    assert!(j1.contains("\"name\":\"uart_csr\""));
    assert!(j1.contains("\"name\":\"DATA_HI\",\"offset\":24,\"width_bits\":64"));

    // Syntax error cases
    assert_eq!(parse_system_rdl("reg orphan { field {} a[0]; };").unwrap_err().kind, RdlDiagKind::Syntax);
    assert_eq!(parse_system_rdl("addrmap m { unknown_t r0 @ 0x0; };").unwrap_err().kind, RdlDiagKind::Syntax);
    assert_eq!(parse_system_rdl("/* unterminated").unwrap_err().kind, RdlDiagKind::Syntax);
}

#[test]
fn rdl02_validate_rdl_addrmap_overlaps_width_and_collisions() {
    // 1. Overlapping field bit-slices inside a register (SystemRDL)
    let rdl_field_overlap = r#"
addrmap bad_fields {
  reg {
    field { sw = rw; } lo[7:0];
    field { sw = rw; } hi[11:4];
  } CTRL @ 0x0;
};
"#;
    let err = parse_system_rdl(rdl_field_overlap).unwrap_err();
    assert_eq!(err.kind, RdlDiagKind::FieldOverlap);
    assert!(err.message.contains("overlapping fields"), "{err}");

    // 2. Field exceeding register width (SystemRDL)
    let rdl_field_oob = r#"
addrmap bad_width {
  reg {
    regwidth = 32;
    field { sw = rw; } wide[35:28];
  } CTRL @ 0x0;
};
"#;
    let err = parse_system_rdl(rdl_field_oob).unwrap_err();
    assert_eq!(err.kind, RdlDiagKind::FieldWidthOverflow);
    assert!(err.message.contains("exceeds register"), "{err}");

    // 3. Exact register offset collision (SystemRDL)
    let rdl_exact_collision = r#"
addrmap bad_offsets {
  reg { field {} a[0]; } R0 @ 0x04;
  reg { field {} b[0]; } R1 @ 0x04;
};
"#;
    let err = parse_system_rdl(rdl_exact_collision).unwrap_err();
    assert_eq!(err.kind, RdlDiagKind::RegisterOffsetCollision);
    assert!(err.message.contains("overlapping register offsets"), "{err}");

    // 4. Partial byte-range collision: 64-bit @ 0x00 (0x00..=0x07) vs 32-bit @ 0x04 (0x04..=0x07)
    let rdl_partial_collision = r#"
addrmap bad_partial {
  reg { regwidth = 64; field {} w[63:0]; } R64 @ 0x00;
  reg { regwidth = 32; field {} v[31:0]; } R32 @ 0x04;
};
"#;
    let err = parse_system_rdl(rdl_partial_collision).unwrap_err();
    assert_eq!(err.kind, RdlDiagKind::RegisterOffsetCollision);

    // 5. Regfile offset collision
    let rdl_regfile_collision = r#"
addrmap bad_rf {
  reg { field {} a[0]; } BASE_REG @ 0x10;
  regfile {
    reg { field {} b[0]; } INNER @ 0x00;
  } RF @ 0x10;
};
"#;
    let err = parse_system_rdl(rdl_regfile_collision).unwrap_err();
    assert_eq!(err.kind, RdlDiagKind::RegisterOffsetCollision);

    // 6. Direct `validate_rdl_addrmap` collects multiple structured diagnostics at once
    let malformed = RdlAddrMap {
        name: "multi_err".into(),
        base_addr: 0,
        registers: vec![
            RdlReg { name: "ZERO_W".into(), offset: 0x00, width_bits: 0, desc: String::new(), fields: vec![] },
            RdlReg {
                name: "BAD_REG".into(),
                offset: 0x08,
                width_bits: 16,
                desc: String::new(),
                fields: vec![
                    RdlField { name: "inv".into(), msb: 2, lsb: 5, ..RdlField::default() },
                    RdlField { name: "f0".into(), msb: 7, lsb: 0, ..RdlField::default() },
                    RdlField { name: "f1".into(), msb: 19, lsb: 6, ..RdlField::default() },
                ],
            },
            RdlReg { name: "COLLIDE".into(), offset: 0x09, width_bits: 16, desc: String::new(), fields: vec![] },
        ],
    };
    let diags = validate_rdl_addrmap(&malformed).unwrap_err();
    assert!(diags.iter().any(|d| d.kind == RdlDiagKind::RegisterZeroWidth));
    assert!(diags.iter().any(|d| d.kind == RdlDiagKind::FieldInvertedSlice));
    assert!(diags.iter().any(|d| d.kind == RdlDiagKind::FieldWidthOverflow));
    assert!(diags.iter().any(|d| d.kind == RdlDiagKind::FieldOverlap));
    assert!(diags.iter().any(|d| d.kind == RdlDiagKind::RegisterOffsetCollision));
}

#[test]
fn rdl03_ipxact_xml_parse_and_canonical_rdl_parity() {
    // 1. Canonical parity: identical CSR map authored in SystemRDL 2.0 and IEEE 1685 IP-XACT XML
    let rdl_src = r#"
addrmap spi_csr {
  base_addr = 0x4000_0000;
  default regwidth = 32;

  reg {
    desc = "SPI Control & Mode <v1>";
    field {
      sw = rw;
      hw = r;
      reset = 0x1;
      desc = "Enable SPI engine";
    } enable[0:0];
    field {
      sw = rw;
      hw = r;
      reset = 0x5;
    } clk_div[7:4];
  } SPI_CTRL @ 0x00;

  reg {
    field {
      sw = r;
      hw = r;
      reset = 0x0;
    } busy[0];
  } SPI_STAT @ 0x04;

  regfile {
    reg {
      field {
        sw = w;
        hw = r;
      } byte[7:0];
    } TX_DATA @ 0x04;
  } fifo_rf @ 0x20;
};
"#;

    let ipxact_xml = r#"<?xml version="1.0" encoding="UTF-8"?>
<!-- SPI Master Controller IP-XACT Register Map -->
<ipxact:component xmlns:ipxact="http://www.accellera.org/XMLSchema/IPXACT/1685-2014">
  <ipxact:vendor>svlang</ipxact:vendor>
  <ipxact:library>periph</ipxact:library>
  <ipxact:name>spi_ctrl</ipxact:name>
  <ipxact:version>1.0</ipxact:version>
  <ipxact:memoryMaps>
    <ipxact:memoryMap>
      <ipxact:name>spi_csr</ipxact:name>
      <ipxact:addressBlock>
        <ipxact:name>regs</ipxact:name>
        <ipxact:baseAddress>0x4000_0000</ipxact:baseAddress>
        <ipxact:range>0x100</ipxact:range>
        <ipxact:width>32</ipxact:width>
        <ipxact:register>
          <ipxact:name>SPI_CTRL</ipxact:name>
          <ipxact:description>SPI Control &amp; Mode &lt;v1&gt;</ipxact:description>
          <ipxact:addressOffset>0x00</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:reset>
            <ipxact:value>0x00000011</ipxact:value>
          </ipxact:reset>
          <ipxact:field>
            <ipxact:name>enable</ipxact:name>
            <ipxact:description><![CDATA[Enable SPI engine]]></ipxact:description>
            <ipxact:bitOffset>0</ipxact:bitOffset>
            <ipxact:bitWidth>1</ipxact:bitWidth>
            <ipxact:access>read-write</ipxact:access>
          </ipxact:field>
          <ipxact:field>
            <ipxact:name>clk_div</ipxact:name>
            <ipxact:bitOffset>4</ipxact:bitOffset>
            <ipxact:bitWidth>4</ipxact:bitWidth>
            <ipxact:access>read-write</ipxact:access>
            <ipxact:resets>
              <ipxact:reset>
                <ipxact:value>0x5</ipxact:value>
              </ipxact:reset>
            </ipxact:resets>
          </ipxact:field>
        </ipxact:register>
        <ipxact:register>
          <ipxact:name>SPI_STAT</ipxact:name>
          <ipxact:addressOffset>'h04</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field>
            <ipxact:name>busy</ipxact:name>
            <ipxact:bitOffset>0</ipxact:bitOffset>
            <ipxact:bitWidth>1</ipxact:bitWidth>
            <ipxact:access>read-only</ipxact:access>
            <ipxact:resets>
              <ipxact:reset>
                <ipxact:value>0</ipxact:value>
              </ipxact:reset>
            </ipxact:resets>
          </ipxact:field>
        </ipxact:register>
        <ipxact:registerFile>
          <ipxact:name>fifo_rf</ipxact:name>
          <ipxact:addressOffset>0x20</ipxact:addressOffset>
          <ipxact:register>
            <ipxact:name>TX_DATA</ipxact:name>
            <ipxact:addressOffset>0x04</ipxact:addressOffset>
            <ipxact:size>32</ipxact:size>
            <ipxact:field>
              <ipxact:name>byte</ipxact:name>
              <ipxact:bitOffset>0</ipxact:bitOffset>
              <ipxact:bitWidth>8</ipxact:bitWidth>
              <ipxact:access>write-only</ipxact:access>
            </ipxact:field>
          </ipxact:register>
        </ipxact:registerFile>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
  </ipxact:memoryMaps>
</ipxact:component>
"#;

    let rdl_map = parse_system_rdl(rdl_src).expect("valid RDL");
    let xml_map = parse_ipxact_xml(ipxact_xml).expect("valid IP-XACT XML");

    // Exact canonical IR & JSON parity between SystemRDL 2.0 and IEEE 1685 IP-XACT XML!
    assert_eq!(rdl_map, xml_map);
    assert_eq!(dump_rdl_json(&rdl_map), dump_rdl_json(&xml_map));

    // 2. IEEE 1685-2009 `spirit:` namespace with `#hex` literals
    let spirit_xml = r#"
<spirit:memoryMap>
  <spirit:name>gpio_map</spirit:name>
  <spirit:addressBlock>
    <spirit:name>blk</spirit:name>
    <spirit:baseAddress>#1000</spirit:baseAddress>
    <spirit:width>32</spirit:width>
    <spirit:register>
      <spirit:name>OUT_VAL</spirit:name>
      <spirit:addressOffset>#08</spirit:addressOffset>
      <spirit:field>
        <spirit:name>pins</spirit:name>
        <spirit:bitOffset>0</spirit:bitOffset>
        <spirit:bitWidth>16</spirit:bitWidth>
        <spirit:access>read-write</spirit:access>
      </spirit:field>
    </spirit:register>
  </spirit:addressBlock>
</spirit:memoryMap>
"#;
    let spirit = parse_ipxact_xml(spirit_xml).expect("valid spirit XML");
    assert_eq!(spirit.name, "gpio_map");
    assert_eq!(spirit.base_addr, 0x1000);
    assert_eq!(spirit.registers[0].offset, 0x08);
    assert_eq!((spirit.registers[0].fields[0].msb, spirit.registers[0].fields[0].lsb), (15, 0));

    // 3. IP-XACT overlap & collision rejection via `validate_rdl_addrmap`
    let xml_field_overlap = r#"<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>bad_xml_fields</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>CTRL</ipxact:name>
      <ipxact:addressOffset>0x0</ipxact:addressOffset>
      <ipxact:field><ipxact:name>f0</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>8</ipxact:bitWidth></ipxact:field>
      <ipxact:field><ipxact:name>f1</ipxact:name><ipxact:bitOffset>6</ipxact:bitOffset><ipxact:bitWidth>4</ipxact:bitWidth></ipxact:field>
    </ipxact:register>
  </ipxact:addressBlock>
</ipxact:memoryMap>
"#;
    assert_eq!(parse_ipxact_xml(xml_field_overlap).unwrap_err().kind, RdlDiagKind::FieldOverlap);

    let xml_reg_overlap = r#"<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>bad_xml_offsets</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>R0</ipxact:name>
      <ipxact:addressOffset>0x10</ipxact:addressOffset>
      <ipxact:size>32</ipxact:size>
      <ipxact:field><ipxact:name>a</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
    </ipxact:register>
    <ipxact:registerFile>
      <ipxact:name>rf</ipxact:name>
      <ipxact:addressOffset>0x10</ipxact:addressOffset>
      <ipxact:register>
        <ipxact:name>R1</ipxact:name>
        <ipxact:addressOffset>0x00</ipxact:addressOffset>
        <ipxact:size>32</ipxact:size>
        <ipxact:field><ipxact:name>b</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
      </ipxact:register>
    </ipxact:registerFile>
  </ipxact:addressBlock>
</ipxact:memoryMap>
"#;
    assert_eq!(parse_ipxact_xml(xml_reg_overlap).unwrap_err().kind, RdlDiagKind::RegisterOffsetCollision);

    // 4. Malformed XML errors
    assert_eq!(parse_ipxact_xml("").unwrap_err().kind, RdlDiagKind::XmlSyntax);
    assert_eq!(parse_ipxact_xml("<memoryMap><name>x</other></memoryMap>").unwrap_err().kind, RdlDiagKind::XmlSyntax);
    assert_eq!(
        parse_ipxact_xml("<component><name>no_maps</name></component>").unwrap_err().kind,
        RdlDiagKind::XmlSemantic
    );
}

#[test]
fn sdc01_parse_sdc_commands_tcl_tokens_and_wildcards() {
    let sdc_src = r#"
# Complete SDC 2.1 constraint set with continuations, braces, quotes, and brackets
create_clock -name "clk_core" \
  -period 5.0 \
  -waveform {0.0 2.5} \
  [get_ports clk]

create_clock -name clk_aux -period 12.5 [get_ports aux_clk]

create_generated_clock -name clk_div \
  -source [get_ports clk] \
  -divide_by 2 \
  [get_pins u_div/clk_div]

set_input_delay -clock clk_core -max 1.25 [get_ports {din_a din_b}]; set_output_delay -clock clk_core -max 0.75 [get_ports dout]

set_false_path -from [get_ports async_rst_n] -to [get_ports dout]
set_multicycle_path 2 -setup -from [get_ports din_a] -to [get_ports dout]
set_max_delay 3.5 -from [get_ports din_b] -through [get_pins u_div/clk_div] -to [get_ports dout]
set_min_delay -0.25 -from [get_ports din_a] -to [get_ports dout]
set_clock_groups -asynchronous -group {clk_core} -group {clk_aux}
"#;

    let sdc = parse_sdc(sdc_src, "func").expect("valid SDC 2.1");
    assert_eq!(sdc.mode_name, "func");
    assert_eq!(sdc.clocks.len(), 3);
    assert_eq!(sdc.clocks[0].name, "clk_core");
    assert!(approx_eq(sdc.clocks[0].period_ns, 5.0));
    assert_eq!(sdc.clocks[0].waveform, vec![0.0, 2.5]);
    assert!(!sdc.clocks[0].is_generated);
    assert_eq!(sdc.clocks[0].targets, vec!["clk"]);

    assert_eq!(sdc.clocks[2].name, "clk_div");
    assert!(sdc.clocks[2].is_generated);
    assert_eq!(sdc.clocks[2].source_target, "clk");
    assert!(approx_eq(sdc.clocks[2].period_ns, 10.0));
    assert_eq!(sdc.clocks[2].targets, vec!["u_div/clk_div"]);

    assert_eq!(sdc.io_delays.len(), 2);
    assert!(sdc.io_delays[0].is_input);
    assert_eq!(sdc.io_delays[0].clock_name, "clk_core");
    assert!(approx_eq(sdc.io_delays[0].delay_ns, 1.25));
    assert_eq!(sdc.io_delays[0].targets, vec!["din_a", "din_b"]);
    assert!(!sdc.io_delays[1].is_input);
    assert!(approx_eq(sdc.io_delays[1].delay_ns, 0.75));

    assert_eq!(sdc.exceptions.len(), 5);
    assert_eq!(sdc.exceptions[0].kind, "false_path");
    assert_eq!(sdc.exceptions[0].from, vec!["async_rst_n"]);
    assert_eq!(sdc.exceptions[0].to, vec!["dout"]);

    assert_eq!(sdc.exceptions[1].kind, "multicycle_path");
    assert_eq!(sdc.exceptions[1].multiplier, 2);

    assert_eq!(sdc.exceptions[2].kind, "max_delay");
    assert!(approx_eq(sdc.exceptions[2].delay_ns.unwrap(), 3.5));
    assert_eq!(sdc.exceptions[2].through, vec!["u_div/clk_div"]);

    assert_eq!(sdc.exceptions[3].kind, "min_delay");
    assert!(approx_eq(sdc.exceptions[3].delay_ns.unwrap(), -0.25));

    assert_eq!(sdc.exceptions[4].kind, "clock_groups");
    assert!(sdc.exceptions[4].async_groups);
    assert_eq!(sdc.exceptions[4].from, vec!["clk_core"]);
    assert_eq!(sdc.exceptions[4].to, vec!["clk_aux"]);

    // Tcl wildcard matching (`*`, `?`, escapes)
    assert!(tcl_glob_match("din_*", "din_a"));
    assert!(tcl_glob_match("dout_?", "dout_0"));
    assert!(!tcl_glob_match("dout_?", "dout_10"));
    assert!(tcl_glob_match("clk\\*", "clk*"));
    assert!(!tcl_glob_match("clk\\*", "clk_a"));

    // Deterministic JSON export
    let j1 = dump_sdc_json(&sdc);
    let j2 = dump_sdc_json(&sdc);
    assert_eq!(j1, j2);
    assert!(j1.contains("\"kind\":\"max_delay\""));
    assert!(j1.contains("\"kind\":\"min_delay\""));

    // Error diagnostics
    assert!(parse_sdc("create_clock -name bad_clk [get_ports clk]\n", "func").is_err());
    assert!(parse_sdc("create_clock -name x -period 5.0 {unclosed\n", "func").is_err());
    assert!(parse_sdc("set_multicycle_path -from a -to b\n", "func").is_err());
    assert!(parse_sdc("set_max_delay -from a -to b\n", "func").is_err());
    assert!(parse_sdc("set_min_delay -from a -to b\n", "func").is_err());
}

#[test]
fn sdc02_multimode_func_scan_mbist_and_path_inference() {
    assert_eq!(infer_sdc_mode_from_path("constraints/func.sdc"), "func");
    assert_eq!(infer_sdc_mode_from_path("timing/top_scan.sdc"), "scan");
    assert_eq!(infer_sdc_mode_from_path("sdc/chip.mbist.sdc"), "mbist");
    assert_eq!(infer_sdc_mode_from_path("sdc/chip-MBIST.sdc"), "mbist");
    assert_eq!(infer_sdc_mode_from_path("constraints/common.sdc"), "default");

    let sv_src = r#"
module top(
  input  logic       clk,
  input  logic       async_rst_n,
  input  logic [7:0] din_a,
  output logic [7:0] dout
);
  always_ff @(posedge clk or negedge async_rst_n) begin
    if (!async_rst_n) dout <= 8'd0;
    else dout <= din_a;
  end
endmodule
"#;
    let comp = Compilation::from_source("top.sv", sv_src);
    assert!(comp.diagnostics().is_empty(), "{:?}", comp.diagnostics());
    let elab = comp.elaborate();
    let mut graph = DesignGraph::from_elaborated(&elab.design);

    let func_sdc = parse_sdc_for_path(
        "create_clock -name clk_func -period 5.0 [get_ports clk]\n\
         set_input_delay -clock clk_func -max 1.25 [get_ports din_a]\n\
         set_max_delay 4.0 -from [get_ports din_a] -to [get_ports dout]\n",
        "constraints/func.sdc",
    )
    .unwrap();
    let scan_sdc = parse_sdc_for_path(
        "create_clock -name clk_scan -period 25.0 [get_ports clk]\n\
         set_input_delay -clock clk_scan 4.0 [get_ports din_a]\n\
         set_multicycle_path 2 -setup -from [get_ports din_a] -to [get_ports dout]\n",
        "constraints/top_scan.sdc",
    )
    .unwrap();
    let mbist_sdc = parse_sdc_for_path(
        "create_clock -name clk_mbist -period 10.0 [get_ports clk]\n\
         set_input_delay -clock clk_mbist 2.0 [get_ports din_a]\n\
         set_false_path -from [get_ports async_rst_n] -to [get_ports dout]\n",
        "constraints/mbist.sdc",
    )
    .unwrap();

    assert_eq!(func_sdc.mode_name, "func");
    assert_eq!(scan_sdc.mode_name, "scan");
    assert_eq!(mbist_sdc.mode_name, "mbist");

    graph.apply_sdc(&func_sdc, "constraints/func.sdc");
    graph.apply_sdc(&scan_sdc, "constraints/top_scan.sdc");
    graph.apply_sdc(&mbist_sdc, "constraints/mbist.sdc");

    assert!(approx_eq(
        graph.get_overlay_value("/top/clk", "sdc.clock:func", "period_ns").unwrap().as_f64().unwrap(),
        5.0
    ));
    assert!(approx_eq(
        graph.get_overlay_value("/top/clk", "sdc.clock:scan", "period_ns").unwrap().as_f64().unwrap(),
        25.0
    ));
    assert!(approx_eq(
        graph.get_overlay_value("/top/clk", "sdc.clock:mbist", "period_ns").unwrap().as_f64().unwrap(),
        10.0
    ));

    assert!(approx_eq(
        graph.get_overlay_value("/top/din_a", "sdc.io_delay:func", "delay_ns").unwrap().as_f64().unwrap(),
        1.25
    ));
    assert!(approx_eq(
        graph.get_overlay_value("/top/din_a", "sdc.io_delay:scan", "delay_ns").unwrap().as_f64().unwrap(),
        4.0
    ));
    assert!(approx_eq(
        graph.get_overlay_value("/top/din_a", "sdc.io_delay:mbist", "delay_ns").unwrap().as_f64().unwrap(),
        2.0
    ));

    assert_eq!(graph.get_overlay_value("/top/dout", "sdc.exception:func", "kind").unwrap().as_str(), Some("max_delay"));
    assert_eq!(
        graph.get_overlay_value("/top/dout", "sdc.exception:scan", "kind").unwrap().as_str(),
        Some("multicycle_path")
    );
    assert_eq!(
        graph.get_overlay_value("/top/dout", "sdc.exception:mbist", "kind").unwrap().as_str(),
        Some("false_path")
    );
}

#[test]
fn ovl01_multidomain_design_graph_provenance_explain_and_json_determinism() {
    // 1. Elaborate multi-instance SystemVerilog design
    let sv_src = r#"
module clk_div2(
  input  logic clk_in,
  output logic clk_div
);
  assign clk_div = clk_in;
endmodule

module soc_top(
  input  logic       clk_main,
  input  logic       clk_aux,
  input  logic       async_rst_n,
  input  logic [7:0] din_0,
  input  logic [7:0] din_1,
  output logic [7:0] dout_0
);
  wire div_wire;
  clk_div2 u_div(.clk_in(clk_main), .clk_div(div_wire));
  assign dout_0 = din_0 ^ din_1;
endmodule
"#;
    let comp = Compilation::from_source("rtl/soc_top.sv", sv_src);
    assert!(comp.diagnostics().is_empty(), "{:?}", comp.diagnostics());
    let elab = comp.elaborate();
    let mut graph = DesignGraph::from_elaborated(&elab.design);

    // Verify SV hierarchy + entity kinds (port vs net vs instance)
    assert_eq!(graph.get_entity(graph.find_by_path("/soc_top").unwrap()).unwrap().kind, EntityKind::Module);
    assert_eq!(graph.get_entity(graph.find_by_path("soc_top.u_div").unwrap()).unwrap().kind, EntityKind::Instance);
    assert_eq!(graph.get_entity(graph.find_by_path("/soc_top/clk_main").unwrap()).unwrap().kind, EntityKind::Port);
    assert_eq!(graph.get_entity(graph.find_by_path("/soc_top/div_wire").unwrap()).unwrap().kind, EntityKind::Net);

    // 2. Attach SystemRDL 2.0 register map with exact line provenance
    let rdl_src = r#"addrmap uart_csr {
  base_addr = 0x1000;
  reg {
    field { sw = rw; hw = r; reset = 0x1; } enable[0];
    field { sw = rw; hw = r; reset = 0xA; } divider[7:4];
  } CTRL @ 0x00;
};
"#;
    graph.ingest_rdl_source(rdl_src, "regs/uart_csr.rdl").expect("valid RDL ingestion");

    // 3. Attach IEEE 1685 IP-XACT XML register map with exact line provenance
    let xml_src = r#"<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>dma_csr</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:baseAddress>0x2000</ipxact:baseAddress>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>DMA_GO</ipxact:name>
      <ipxact:addressOffset>0x04</ipxact:addressOffset>
      <ipxact:field>
        <ipxact:name>start</ipxact:name>
        <ipxact:bitOffset>0</ipxact:bitOffset>
        <ipxact:bitWidth>1</ipxact:bitWidth>
        <ipxact:access>write-only</ipxact:access>
      </ipxact:field>
    </ipxact:register>
  </ipxact:addressBlock>
</ipxact:memoryMap>
"#;
    graph.ingest_ipxact_source(xml_src, "ipxact/dma_csr.xml").expect("valid IP-XACT ingestion");

    // 4. Attach multi-mode SDC overlays (`func`, `scan`, `mbist`) using wildcards & dotted hierarchy
    graph
        .apply_sdc_source_for_path(
            "create_clock -name all_clks -period 4.0 [get_ports /soc_top/clk_*]\n\
             create_generated_clock -name div_clk -source [get_ports clk_main] -divide_by 2 [get_pins u_div.clk_div]\n\
             set_input_delay -clock all_clks 1.0 [get_ports din_*]\n\
             set_clock_groups -asynchronous -group {all_clks} -group {div_clk}\n",
            "sdc/soc_func.sdc",
        )
        .expect("valid func SDC");
    graph
        .apply_sdc_source_for_path(
            "create_clock -name scan_clk -period 20.0 [get_ports clk_main]\n",
            "sdc/soc_scan.sdc",
        )
        .expect("valid scan SDC");
    graph
        .apply_sdc_source_for_path(
            "create_clock -name mbist_clk -period 8.0 [get_ports clk_main]\n\
             set_false_path -from [get_ports async_rst_n] -to [get_ports dout_?]\n",
            "sdc/soc_mbist.sdc",
        )
        .expect("valid mbist SDC");

    // 5. Verify provenance across all 4 domains (SV, RDL, IP-XACT, SDC)
    let div_exp = graph.explain("/uart_csr/CTRL/divider", "rdl.field", "reset").unwrap();
    let div_win = div_exp.winner.as_ref().unwrap();
    assert_eq!(div_win.value, OverlayValue::Uint(0xA));
    assert_eq!(div_win.provenance.domain, "rdl");
    assert_eq!(div_win.provenance.mode, "default");
    assert_eq!(div_win.provenance.source_file, "regs/uart_csr.rdl");
    assert!(div_win.provenance.line > 0);
    assert_eq!(div_win.provenance.target_path, "/uart_csr/CTRL/divider");

    let dma_exp = graph.explain("/dma_csr/DMA_GO", "rdl.reg", "abs_addr").unwrap();
    let dma_win = dma_exp.winner.as_ref().unwrap();
    assert_eq!(dma_win.value, OverlayValue::Uint(0x2004));
    assert_eq!(dma_win.provenance.domain, "ipxact");
    assert_eq!(dma_win.provenance.source_file, "ipxact/dma_csr.xml");
    assert!(dma_win.provenance.line > 0);
    assert_eq!(dma_win.provenance.target_path, "/dma_csr/DMA_GO");

    let func_clk_exp = graph.explain("/soc_top/clk_main", "sdc.clock:func", "period_ns").unwrap();
    let func_win = func_clk_exp.winner.as_ref().unwrap();
    assert!(approx_eq(func_win.value.as_f64().unwrap(), 4.0));
    assert_eq!(func_win.provenance.domain, "sdc");
    assert_eq!(func_win.provenance.mode, "func");
    assert_eq!(func_win.provenance.source_file, "sdc/soc_func.sdc");
    assert_eq!(func_win.provenance.line, 1);
    assert_eq!(func_win.provenance.target_path, "/soc_top/clk_main");

    // Generated clock resolved via dotted hierarchy target `u_div.clk_div`
    assert!(approx_eq(
        graph.get_overlay_value("/soc_top/u_div/clk_div", "sdc.clock:func", "period_ns").unwrap().as_f64().unwrap(),
        8.0
    ));
    // Wildcard `din_*` matched both `din_0` and `din_1`
    assert!(approx_eq(
        graph.get_overlay_value("/soc_top/din_0", "sdc.io_delay:func", "delay_ns").unwrap().as_f64().unwrap(),
        1.0
    ));
    assert!(approx_eq(
        graph.get_overlay_value("/soc_top/din_1", "sdc.io_delay:func", "delay_ns").unwrap().as_f64().unwrap(),
        1.0
    ));
    // `mbist` false_path wildcard `dout_?` matched `/soc_top/dout_0`
    assert_eq!(
        graph.get_overlay_value("/soc_top/dout_0", "sdc.exception:mbist", "kind").unwrap().as_str(),
        Some("false_path")
    );

    // 6. Layer precedence override + shadowed opinion explanation
    let clk_ent = graph.find_by_path("/soc_top/clk_main").unwrap();
    let whatif_layer = graph.overlays_mut().add_layer(
        "user.whatif",
        "sdc",
        "func",
        LayerPrecedence::WhatIfOverride,
        "overrides/turbo.sdc",
    );
    graph.overlays_mut().apply_opinion(
        whatif_layer,
        clk_ent,
        "/soc_top/clk_main",
        "sdc.clock:func",
        "period_ns",
        OverlayValue::Float(2.5),
        7,
        "turbo target",
    );
    let override_exp = graph.explain("/soc_top/clk_main", "sdc.clock:func", "period_ns").unwrap();
    assert!(approx_eq(override_exp.winner.as_ref().unwrap().value.as_f64().unwrap(), 2.5));
    assert_eq!(override_exp.winner.as_ref().unwrap().precedence, LayerPrecedence::WhatIfOverride);
    assert_eq!(override_exp.shadowed.len(), 1);
    assert!(approx_eq(override_exp.shadowed[0].value.as_f64().unwrap(), 4.0));
    assert_eq!(override_exp.shadowed[0].provenance.source_file, "sdc/soc_func.sdc");

    // 7. Fail-closed overlap rejection leaves graph untouched
    let count_before = graph.entity_count();
    let bad_rdl = "addrmap bad { reg { field {} a[3:0]; field {} b[5:2]; } R0 @ 0x0; };";
    assert_eq!(graph.ingest_rdl_source(bad_rdl, "bad.rdl").unwrap_err().kind, RdlDiagKind::FieldOverlap);
    assert_eq!(graph.entity_count(), count_before);

    // 8. Domain/mode queries & CanonicalPath globs
    assert!(!graph.overlays().opinions_for_domain("rdl").is_empty());
    assert!(!graph.overlays().opinions_for_domain("ipxact").is_empty());
    assert!(!graph.overlays().opinions_for_mode("mbist").is_empty());
    assert_eq!(graph.find_matching("/soc_top/din_*").len(), 2);
    assert!(CanonicalPath::parse("soc_top.u_div.clk_div").matches_glob("/soc_top/**/clk_*"));

    // 9. Byte-for-byte JSON determinism
    let json1 = graph.to_json();
    let json2 = graph.to_json();
    assert_eq!(json1, json2);
    assert!(json1.contains("\"domain\":\"rdl\""));
    assert!(json1.contains("\"domain\":\"ipxact\""));
    assert!(json1.contains("\"mode\":\"mbist\""));
    assert!(json1.contains("\"rdl.reg\""));
    assert!(json1.contains("\"rdl.field\""));
    assert!(json1.contains("\"sdc.clock:func\""));
    assert!(json1.contains("\"sdc.clock:scan\""));
    assert!(json1.contains("\"sdc.clock:mbist\""));

    let exp_json1 = OverlayRegistry::dump_explanation_json(&override_exp);
    let exp_json2 = OverlayRegistry::dump_explanation_json(&override_exp);
    assert_eq!(exp_json1, exp_json2);
    assert!(exp_json1.contains("\"overrides/turbo.sdc\""));
    assert!(exp_json1.contains("\"sdc/soc_func.sdc\""));
}

#[test]
fn ipxact_xml_utf8_comments_pi_cdata_no_panic() {
    let xml = r#"<?xml version="1.0" encoding="UTF-8"?>
<!-- Copyright © 2026 — Timing budget 5µs (日本語コメント) -->
<?vendor-tool note="© 10µs — metadata" ?>
<!DOCTYPE component [ <!-- © doctype µs --> ]>
<ipxact:component xmlns:ipxact="http://www.accellera.org/XMLSchema/IPXACT/1685-2014" note="© 2026 µs">
  <ipxact:memoryMaps>
    <ipxact:memoryMap>
      <ipxact:name>utf8_csr</ipxact:name>
      <ipxact:addressBlock>
        <ipxact:name>regs</ipxact:name>
        <ipxact:baseAddress>0x0</ipxact:baseAddress>
        <ipxact:width>32</ipxact:width>
        <!-- Inner register comment © µs -->
        <?inner-pi © µs ?>
        <ipxact:register>
          <ipxact:name>CTRL</ipxact:name>
          <ipxact:description><![CDATA[Copyright © 2026 — 5µs timeout & <raw>]]></ipxact:description>
          <ipxact:addressOffset>0x0</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field>
            <ipxact:name>EN</ipxact:name>
            <ipxact:description>Enable © 1µs</ipxact:description>
            <ipxact:bitOffset>0</ipxact:bitOffset>
            <ipxact:bitWidth>1</ipxact:bitWidth>
            <ipxact:access>read-write</ipxact:access>
          </ipxact:field>
        </ipxact:register>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
  </ipxact:memoryMaps>
</ipxact:component>
<!-- Trailing © µs comment -->
<?trailing-pi © µs ?>
"#;

    let map = parse_ipxact_xml(xml).expect("IP-XACT XML with multi-byte UTF-8 must parse without panicking");
    assert_eq!(map.name, "utf8_csr");
    assert_eq!(map.registers.len(), 1);
    assert_eq!(map.registers[0].name, "CTRL");
    assert_eq!(map.registers[0].desc, "Copyright © 2026 — 5µs timeout & <raw>");
    assert_eq!(map.registers[0].fields.len(), 1);
    assert_eq!(map.registers[0].fields[0].name, "EN");
    assert_eq!(map.registers[0].fields[0].desc, "Enable © 1µs");
}

#[test]
fn sdc_multi_command_braced_list_and_tcl_escapes() {
    let sdc_src = r#"
create_clock -name clk_a -period 5.0 [get_ports clk_a]
create_clock -name clk_b -period 8.0 [get_ports clk_b]
set_clock_groups -asynchronous -group {[get_clocks clk_a] [get_clocks clk_b]} -group [get_clocks clk_c]
set_false_path -from [get_pins u/reg\[0\]/Q] -to [get_pins u/dst\[3\]/D]
set_false_path -comment {escaped \{brace\} text} -from [get_ports p_a] -to [get_ports p_b]
set_input_delay -clock clk_a 1.5 [get_ports din\[0\]]
"#;
    let sdc = parse_sdc(sdc_src, "func").expect("valid SDC with multi-command braced list and escapes");
    assert_eq!(sdc.exceptions.len(), 3);
    assert_eq!(sdc.exceptions[0].kind, "clock_groups");
    assert_eq!(sdc.exceptions[0].from, vec!["clk_a", "clk_b"]);
    assert_eq!(sdc.exceptions[0].to, vec!["clk_c"]);

    assert_eq!(sdc.exceptions[1].from, vec!["u/reg[0]/Q"]);
    assert_eq!(sdc.exceptions[1].to, vec!["u/dst[3]/D"]);

    assert_eq!(sdc.exceptions[2].from, vec!["p_a"]);
    assert_eq!(sdc.exceptions[2].to, vec!["p_b"]);

    assert_eq!(sdc.io_delays.len(), 1);
    assert_eq!(sdc.io_delays[0].targets, vec!["din[0]"]);
}

#[test]
fn rdl_array_dimensions_strides_and_explicit_offset_max() {
    let rdl_src = r#"
addrmap arr_map {
  default regwidth = 32;
  reg elem_t {
    field { sw = rw; } data[31:0];
  };
  elem_t arr[4] += 0x8;
  elem_t after_arr;
  elem_t high_reg @ 0x80;
  elem_t low_reg @ 0x40;
  elem_t after_explicit;
};
"#;
    let map = parse_system_rdl(rdl_src).expect("valid RDL with arrays, strides, and out-of-order explicit offsets");
    assert_eq!(map.registers.len(), 5);
    assert_eq!(map.registers[0].name, "arr");
    assert_eq!(map.registers[0].offset, 0x00);
    // 4 elements * stride 0x8 = 0x20
    assert_eq!(map.registers[1].name, "after_arr");
    assert_eq!(map.registers[1].offset, 0x20);
    // high_reg @ 0x80 advances next_offset to 0x84; low_reg @ 0x40 must NOT rewind next_offset below 0x84
    assert_eq!(map.registers[2].offset, 0x80);
    assert_eq!(map.registers[3].offset, 0x40);
    assert_eq!(map.registers[4].name, "after_explicit");
    assert_eq!(map.registers[4].offset, 0x84);
}

#[test]
fn ipxact_multiple_memory_maps_regfile_prefix_dim_and_address_unit_bits() {
    let xml = r#"<?xml version="1.0"?>
<ipxact:component xmlns:ipxact="http://www.accellera.org/XMLSchema/IPXACT/1685-2014">
  <ipxact:name>multi_mm</ipxact:name>
  <ipxact:memoryMaps>
    <ipxact:memoryMap>
      <ipxact:name>mm_main</ipxact:name>
      <ipxact:addressUnitBits>32</ipxact:addressUnitBits>
      <ipxact:addressBlock>
        <ipxact:name>blk0</ipxact:name>
        <ipxact:baseAddress>0x0</ipxact:baseAddress>
        <ipxact:width>32</ipxact:width>
        <ipxact:register>
          <ipxact:name>ARR</ipxact:name>
          <ipxact:dim>4</ipxact:dim>
          <ipxact:addressOffset>0</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field><ipxact:name>v</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>32</ipxact:bitWidth></ipxact:field>
        </ipxact:register>
        <ipxact:register>
          <ipxact:name>AFTER_ARR</ipxact:name>
          <ipxact:size>32</ipxact:size>
          <ipxact:field><ipxact:name>v</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>32</ipxact:bitWidth></ipxact:field>
        </ipxact:register>
        <ipxact:registerFile>
          <ipxact:name>rf_a</ipxact:name>
          <ipxact:addressOffset>0x10</ipxact:addressOffset>
          <ipxact:register>
            <ipxact:name>STAT</ipxact:name>
            <ipxact:addressOffset>0x0</ipxact:addressOffset>
            <ipxact:size>32</ipxact:size>
            <ipxact:field><ipxact:name>ok</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
          </ipxact:register>
        </ipxact:registerFile>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
    <ipxact:memoryMap>
      <ipxact:name>mm_aux</ipxact:name>
      <ipxact:addressBlock>
        <ipxact:name>blk1</ipxact:name>
        <ipxact:baseAddress>0x200</ipxact:baseAddress>
        <ipxact:width>32</ipxact:width>
        <ipxact:register>
          <ipxact:name>AUX_CTRL</ipxact:name>
          <ipxact:addressOffset>0x0</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field><ipxact:name>en</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
        </ipxact:register>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
  </ipxact:memoryMaps>
</ipxact:component>
"#;
    let map = parse_ipxact_xml(xml).expect("valid multi-memoryMap IP-XACT XML");
    assert_eq!(map.registers.len(), 4);
    assert_eq!(map.registers[0].name, "ARR");
    assert_eq!(map.registers[0].offset, 0x00);
    // dim=4 * 4B = 0x10
    assert_eq!(map.registers[1].name, "AFTER_ARR");
    assert_eq!(map.registers[1].offset, 0x10);
    // addressUnitBits=32 -> 4 bytes per address unit -> rf_a @ 0x10 * 4 = 0x40
    assert_eq!(map.registers[2].name, "rf_a_STAT");
    assert_eq!(map.registers[2].offset, 0x40);
    // Second memoryMap is preserved!
    assert_eq!(map.registers[3].name, "AUX_CTRL");
    assert_eq!(map.registers[3].offset, 0x200);
}
