/**
 * Interactive QuickPick menus launched from the dual svlang status bar pills.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import { clearBinaryWarnings } from '../binary';
import {
    getLatestProject,
    getLatestStatus,
    refreshProjectInfo,
    startServer,
    stopServer
} from '../client';
import { effectiveTrigger, findWorkspaceConfigFile, getSetting } from '../config';

interface ActionItem extends vscode.QuickPickItem {
    run?: () => Thenable<unknown> | void;
}

/**
 * Open the Project & Auto-Discovery QuickPick menu.
 *
 * @param _context - Extension activation context.
 */
export async function showProjectMenu(_context: vscode.ExtensionContext): Promise<void> {
    await refreshProjectInfo(false);
    const info = getLatestProject();
    const status = getLatestStatus();
    const hasCfg = Boolean(info?.configPath || status.hasConfig || findWorkspaceConfigFile());
    const flCount = info?.discoveredFilelists.length ?? 0;

    const items: ActionItem[] = [
        {
            label: '$(target) Switch Active Target (RTL / Testbench / FPV)...',
            description: info?.activeTarget
                ? `Active: ${info.activeTarget} (${info.targets?.length ?? 1} target(s))`
                : `${info?.targets?.length ?? 0} target(s) discovered`,
            run: () => vscode.commands.executeCommand('svlang.selectTarget')
        },
        {
            label: '$(save) Save Auto-Discovered Project (.svlang/project.json + generated/*.f)',
            description: 'Zero-Python multi-target manifest (auto_discover: false) + per-target .f filelists',
            run: () => vscode.commands.executeCommand('svlang.saveAutoProject')
        },
        {
            label: '$(file-code) Generate Simulator Filelists Only (.svlang/generated/*.f)',
            description: 'Auto-infer +incdir+, package compile order, and per-target RTL/DV/FPV filelists',
            run: () => vscode.commands.executeCommand('svlang.generateFilelist')
        },
        {
            label: '$(list-selection) Select Active .f Filelist...',
            description: flCount ? `${flCount} .f filelist(s) discovered in workspace` : 'Browse for a .f filelist',
            run: () => vscode.commands.executeCommand('svlang.selectFilelist')
        },
        {
            label: '$(terminal) Import Simulator Compile Command -> .svlang/generated/imported.f...',
            description: 'Paste a simulator compile command to generate a portable .f filelist',
            run: () => vscode.commands.executeCommand('svlang.importSimCommand')
        },
        {
            label: '$(symbol-constant) Set Preprocessor Defines...',
            description: info?.defines.length ? info.defines.join(', ') : 'None',
            run: () => vscode.commands.executeCommand('svlang.setDefines')
        }
    ];

    if (hasCfg) {
        items.push({
            label: '$(go-to-file) Open Active Project Config',
            description: path.basename(info?.configPath ?? status.configPath ?? findWorkspaceConfigFile() ?? ''),
            run: () => vscode.commands.executeCommand('svlang.openConfig')
        });
    }
    items.push({
        label: '$(list-tree) Focus Explorer -> Project & Compile Order',
        description: `${info?.compileOrder.length ?? 0} compile unit(s), ${info?.includeDirs.length ?? 0} +incdir+ root(s)`,
        run: () => vscode.commands.executeCommand('svlang.projectFiles.focus')
    });

    const modeLabel =
        info?.mode === 'config'
            ? 'Repo Config'
            : info?.mode === 'filelist'
                ? `Filelist (${info.activeFilelists.join(', ')})`
                : 'Auto-Inferred Project';

    const picked = await vscode.window.showQuickPick(items, {
        title: `svlang Project Setup — ${info?.projectName ?? 'Workspace'} (${modeLabel}, ${info?.svFiles ?? status.files ?? 0} SV files)`,
        placeHolder: 'Manage project auto-discovery, .f filelists, and compile settings'
    });
    if (picked?.run) {
        await picked.run();
    }
}

/**
 * Open the Linter Control Center QuickPick menu.
 *
 * @param context - Extension activation context.
 */
export async function showControlMenu(context: vscode.ExtensionContext): Promise<void> {
    const trig = effectiveTrigger();
    const status = getLatestStatus();
    const project = getLatestProject();
    const preset = status.preset || getSetting<string>('preset', 'preset', '') || 'default';
    const hasCfg = Boolean(project?.configPath || status.hasConfig || findWorkspaceConfigFile());

    const items: ActionItem[] = [
        {
            label: '$(play) Lint Current File / Open Files Now',
            description: 'Check open files and show results in Problems',
            run: () => vscode.commands.executeCommand('svlang.lintNow')
        },
        {
            label: '$(checklist) Lint Entire Project (Populate Lint Triage)',
            description: 'Refresh Lint Triage for the project or pinned target',
            run: () => vscode.commands.executeCommand('svlang.lintProject')
        },
        {
            label: '$(sparkle) Quick Linter Setup',
            description: 'Try a ruleset once or save project settings',
            run: () => vscode.commands.executeCommand('svlang.quickSetupLinter')
        },
        {
            label: '$(shield) Baseline Existing Project Findings (.svlang/baseline.json)',
            description: 'Silence current legacy debt across all targets so only new issues report',
            run: () => vscode.commands.executeCommand('svlang.updateBaseline')
        },
        {
            label: '$(target) Switch Active Target (RTL / Testbench / FPV)...',
            description: project?.activeTarget ? `Current: ${project.activeTarget}` : 'Auto / Default',
            run: () => vscode.commands.executeCommand('svlang.selectTarget')
        },
        {
            label: '$(zap) Set Lint Trigger...',
            description: `Current: ${trig}`,
            run: () => vscode.commands.executeCommand('svlang.switchTrigger')
        },
        {
            label: '$(sliders) Switch Lint Preset...',
            description: `Current: ${preset}`,
            run: () => vscode.commands.executeCommand('svlang.switchPreset')
        },
        {
            label: hasCfg
                ? '$(go-to-file) Open Active Project Config'
                : '$(save) Save Auto-Discovered Project (.svlang/project.json)',
            description: hasCfg
                ? path.basename(project?.configPath ?? status.configPath ?? findWorkspaceConfigFile() ?? '')
                : 'Materialize pure-Rust .svlang/project.json + generated/*.f',
            run: () => vscode.commands.executeCommand(hasCfg ? 'svlang.openConfig' : 'svlang.saveAutoProject')
        },
        {
            label: '$(exclude) Open Project Waiver File (.svlang/waivers.json)',
            description: project?.hasWaivers ? 'Active waivers.json' : 'Create or inspect external waivers',
            run: () => vscode.commands.executeCommand('svlang.openWaivers')
        },
        {
            label: '$(open-preview) Expand Preprocessor Macro at Cursor',
            description: 'Open full SystemVerilog macro expansion in a side editor',
            run: () => vscode.commands.executeCommand('svlang.expandMacro')
        },
        {
            label: '$(call-incoming) Trace Signal Drivers & Loads at Cursor',
            description: 'Classify writers vs readers in Explorer -> Signal Trace',
            run: () => vscode.commands.executeCommand('svlang.traceSignal')
        },
        {
            label: '$(plug) Copy MCP Server Config (svlang-cpp mcp)',
            description: 'Copy JSON config for VS Code / agent hosts',
            run: () => vscode.commands.executeCommand('svlang.copyMcpConfig')
        },
        {
            label: '$(gear) Open svlang Settings',
            description: 'Configure global or workspace options',
            run: () => vscode.commands.executeCommand('svlang.openSettings')
        },
        {
            label: '$(output) Show Language Server Output',
            run: () => vscode.commands.executeCommand('svlang.showOutput')
        },
        {
            label: '$(refresh) Restart Language Server',
            run: async () => {
                clearBinaryWarnings();
                await stopServer();
                await startServer(context);
            }
        }
    ];

    const picked = await vscode.window.showQuickPick(items, {
        title: `svlang Control Center (${status.files ?? 0} indexed files, ${status.symbols ?? 0} symbols)`,
        placeHolder: 'Choose an action'
    });
    if (picked?.run) {
        await picked.run();
    }
}
