# svlang — SystemVerilog & UVM

Trace a signal to its driver, jump into a child module and catch an unintended latch before simulation. Svlang bundles a language server and linter for VS Code, Cursor and other compatible editors.

**Compiler checks start automatically. Static lint runs on request by default.** You can try both without a simulator, project configuration or baseline.

Install `svlang.svlang` from [Visual Studio Marketplace](https://marketplace.visualstudio.com/items?itemName=svlang.svlang) or [Open VSX](https://open-vsx.org/extension/svlang/svlang). For a [downloaded package](https://github.com/mayurkubavat/svlang/releases/tag/v0.10.2), choose **Extensions: Install from VSIX...** and select the file for your platform.

## Find and fix a latch

Open an empty folder and save this as `select_byte.sv`. The output should be zero when `sel` is low.

```systemverilog
module select_byte (
  input  logic       sel,
  input  logic [7:0] data_i,
  output logic [7:0] data_o
);
  always_comb begin
    if (sel) begin
      data_o = data_i;
    end
  end
endmodule
```

1. Open the Command Palette with **Cmd+Shift+P** on macOS or **Ctrl+Shift+P** on Windows or Linux. Run **svlang: Lint Current File / Open Files Now**.
2. In **View → Problems**, select **RTL-SYN-005**. Line 8 assigns `data_o` only when `sel` is high, so it can retain its previous value. To read the rule explanation, run **svlang: Explain Lint Rule** and enter `RTL-SYN-005`.
3. Insert `data_o = '0;` immediately after `always_comb begin`, before the `if`. Save and rerun **svlang: Lint Current File / Open Files Now**. The warning should disappear.

![The editor highlights the incomplete assignment to data_o on line 8 and explains the inferred latch.](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/editors/vscode/images/latch-diagnostic.jpg)

## Follow a signal across two files

Copy [examples/try-svlang](https://github.com/mayurkubavat/svlang/tree/v0.10.2/examples/try-svlang) outside any existing project and open the copy as a folder. This keeps parent lint settings out of the example. Its `files.f` lists both RTL files. The child module still has the bug.

1. In `files.f`, put the cursor on `rtl/top.sv` and press **F12** or choose **Go to Definition**.
2. In `top.sv`, right-click `selected` on line 14 and choose **svlang: Trace Signal Drivers & Loads**. In **Explorer → Signal Trace**, the output connection on line 11 drives `selected`. The assignment to `result` on line 14 reads it. Select either entry to jump there.
3. Press **F12** on `select_byte` at line 8 to open the child module. Run **svlang: Lint Entire Project (Populate Lint Triage)**. Expand **Explorer → Lint Triage → RTL → RTL-SYN-005** and select the finding.
4. Apply the same fix, save and select **Rerun** in Lint Triage. Expect two files checked and no warnings.

![Signal Trace shows one driver, one load and one declaration of selected alongside top.sv.](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/editors/vscode/images/signal-trace.jpg)

## Choose what to check

| Goal | Command or action | Results |
| --- | --- | --- |
| Catch compiler errors | Open a source file | Problems |
| Lint open files once | **svlang: Lint Current File / Open Files Now** | Problems |
| Check the project or active target | **svlang: Lint Entire Project (Populate Lint Triage)** | Explorer → Lint Triage |
| Lint on save | **svlang: Set Lint Trigger (On Type / On Save / Off)** → **On Save** | Problems |

**Lint Triage shows the last project run.** Save your edits and select **Rerun** to refresh it. An empty Problems panel alone doesn't tell you whether the project has been checked.

## Try a UVM or formal check

For each example, open a separate empty folder. Save the linked files there, then run **svlang: Quick Linter Setup (Choose Ruleset & Baseline Legacy Warnings)**. Choose the preset below and **Run In-Memory Audit Only**. Look in **Explorer → Lint Triage**. This one-time check leaves project files and settings unchanged.

### UVM · Find a configuration type mismatch

Save [the example](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/testdata/rules/uvm/UVM-CFG-001/bad.sv) as `retry.sv` alongside [uvm_mock.svh](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/testdata/common/uvm_mock.svh). The mock supplies the declarations for this exercise.

1. Choose **UVM Methodology**. Open `UVM-CFG-001` on line 19. The testbench writes `retry_limit` as an `int` and reads it as a `string`.
2. Press **F12** on `"retry_limit"` in the `get` call. Follow the match to the `set` on line 17.
3. Change `string mode_str;` to `int mode_str;` and use `uvm_config_db#(int)::get`. Save and select **Rerun**. The mismatch should disappear.

### Formal · Check what the assumptions exclude

Save [the counter](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/testdata/rules/sva/SVA-FPV-001/bad.sv) as `counter.sv`. Choose **Formal-Ready**. Expect two `SVA-FPV-001` warnings on lines 14 and 15. The assumptions rule out an output value and part of the counter’s state space. Replace the file contents with [the input-constrained example](https://raw.githubusercontent.com/mayurkubavat/svlang/v0.10.2/testdata/rules/sva/SVA-FPV-001/good.sv), save and rerun. Both warnings should clear. This lint check does not prove the assertions.

## Open an existing design

| Starting point | First step |
| --- | --- |
| Simulator filelist | Run **svlang: Select Active .f Filelist**. Check **Explorer → Project & Compile Order** for missing files and include paths. |
| Separate RTL and testbenches | Run **svlang: Switch Active Target (RTL / Testbench / FPV)**. Pick the testbench for UVM checks. RTL-only targets skip UVM rules. |
| UVM package and headers | Include the library sources and include directories in your build inputs. Check `UVM_HOME` for library navigation. Run **svlang: Expand Preprocessor Macro** on an invocation. |
| Team project | Share targets in `.svlang/project.json`. Try a preset once before saving settings or recording a baseline. |

The [editor guide](https://github.com/mayurkubavat/svlang/blob/main/docs/guide/vscode.md) covers simulator command import, target configuration, waivers and navigation between RTL, SystemRDL, IP-XACT, SDC and UPF/CPF.

## Platforms and support

VS Code 1.82 or newer. Native packages are available for macOS (Apple Silicon and Intel), Linux (x64 and ARM64) and Windows (x64).

[Report an issue](https://github.com/mayurkubavat/svlang/issues) with your editor and extension versions, operating system, active target and a minimal example. Remove proprietary source and paths before sharing.

[Rule catalog](https://github.com/mayurkubavat/svlang/blob/main/docs/rules/README.md) · [Lint guide](https://github.com/mayurkubavat/svlang/blob/main/docs/guide/svlang-lint.md) · [Source](https://github.com/mayurkubavat/svlang) · Apache-2.0
