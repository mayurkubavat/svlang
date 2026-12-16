# Why does `result` keep its previous value?

When `enable` is high, `result` should follow `payload`. When `enable` is low, `result` should be zero. The design contains one deliberate bug. Find it with [svlang](../../editors/vscode/README.md) and check the repair without a simulator.

Copy **this folder** outside any existing project and open the copy as your workspace with `svlang.svlang` installed. This prevents a parent configuration from changing the rules or source list. Keep [files.f](files.f) beside `rtl/`. Skip Quick Linter Setup. Open the Command Palette with **Cmd+Shift+P** on macOS or **Ctrl+Shift+P** on Windows or Linux.

## 1. Find the driver

Open `files.f`. Put the cursor on `rtl/top.sv` and press **F12** or choose **Go to Definition**. In [top.sv](rtl/top.sv), right-click `selected` on line 14 and choose **svlang: Trace Signal Drivers & Loads**. You can also run the command from the Command Palette.

| Explorer → Signal Trace | Location | What it tells you |
| --- | --- | --- |
| Drivers / Writes (1) | `top.sv:11` | The output of `u_select` drives the signal. |
| Loads / Reads (1) | `top.sv:14` | The assignment to `result` reads it. |
| Declarations (1) | `top.sv:6` | The signal is eight bits wide. |

Select the driver. Press **F12** on the module type `select_byte` on line 8. You should land on line 1 of [select_byte.sv](rtl/select_byte.sv).

## 2. Find the missing path

Opening the file runs compiler checks. This code compiles, so Problems can be empty until you request static lint.

1. Run **svlang: Lint Current File / Open Files Now**. Open **View → Problems**. With default settings, expect **RTL-SYN-005** on the assignment at line 8, column 7.
2. Run **svlang: Explain Lint Rule** and enter `RTL-SYN-005`. Which path through the block leaves the output unassigned?
3. Run **svlang: Lint Entire Project (Populate Lint Triage)**. Expand **Explorer → Lint Triage → RTL → RTL-SYN-005**. Select the finding to jump to the same assignment.

## 3. Repair and confirm

When `sel` is low, the block skips the only assignment to `data_o`. Give it the required default value before testing `sel`. The assignment inside the `if` overrides the default when the gate is enabled.

```systemverilog
  always_comb begin
    data_o = '0;
    if (sel) begin
      data_o = data_i;
    end
  end
```

Save and rerun **both** lint commands. Open-file lint should clear the warning in Problems. In Lint Triage, select **Changed since scan · Rerun** to rerun project lint. Both project runs should check two files. After the fix, expect zero files with findings and no errors or warnings. Saving alone leaves the previous project results in place.

If you have the standalone CLI, run `svlang lint --no-config --no-cache -f files.f` from this folder before and after the edit. Look for the warning in the output. A warning can still return exit code zero.

See the [editor guide](../../docs/guide/vscode.md) to use your own filelists, targets and lint settings.
