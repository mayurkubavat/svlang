/**
 * Project setup, baseline, waiver, target/filelist switching, macro expansion,
 * rule explanation, and signal tracing command handlers.
 */

import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { LanguageClient } from 'vscode-languageclient/node';
import {
    activeSvUriString,
    getClient,
    getLatestProject,
    getLatestStatus,
    getUiRefs,
    refreshProjectInfo,
    registerMacroDoc,
    startServer
} from '../client';
import { configTarget, findWorkspaceConfigFile, getSetting, isPathWithinRoot } from '../config';
import {
    BaselineResult,
    ExpandMacroResult,
    InitProjectResult,
    LintProjectResult,
    TraceResult,
    WaiveResult
} from '../types';

/**
 * Check whether the connected `svlang lsp` server advertises a required experimental capability.
 *
 * @param server - Connected LSP client.
 * @param feature - Experimental capability key required by the action.
 * @returns `true` if supported; otherwise displays an upgrade warning and returns `false`.
 */
export function supportsProjectOption(
    server: LanguageClient,
    feature: 'svlangProjectPreflight' | 'svlangAuditPreset' | 'svlangAllTargetBaseline'
): boolean {
    const flags = server.initializeResult?.capabilities.experimental as Record<string, unknown> | undefined;
    if (flags?.[feature] === true) {
        return true;
    }
    void vscode.window.showWarningMessage(
        'This action needs a newer svlang server. Update svlang.serverPath or switch to the bundled server.'
    );
    return false;
}

/**
 * Guide the user through choosing a lint preset and deciding between an
 * in-memory audit, saving `.svlang/project.json`, or baselining legacy debt.
 *
 * @param context - Extension activation context.
 */
export async function runQuickLinterSetup(context: vscode.ExtensionContext): Promise<void> {
    const pickedPreset = await vscode.window.showQuickPick(
        [
            {
                label: '$(bug) Default — UVM & SV Bug-Finding',
                value: 'default',
                description: 'Soundness, UVM methodology, performance, and security (low noise)'
            },
            {
                label: '$(verified) Formal-Ready — RTL + SVA Pre-FPV Signoff',
                value: 'formal-ready',
                description: 'RTL synthesis/FSM/CDC + SVA-FPV-001..005 formal readiness'
            },
            {
                label: '$(flame) Soundness Only — High-Confidence Correctness & Races',
                value: 'soundness',
                description: 'Zero style/methodology noise; pure functional & concurrency bugs'
            },
            {
                label: '$(beaker) UVM Methodology — Factory, Phasing, config_db & TLM',
                value: 'methodology',
                description: 'IEEE 1800.2 testbench architecture and reuse checks'
            },
            {
                label: '$(checklist) All Non-Experimental Rules (478 Rules)',
                value: 'all',
                description: 'Full soundness, methodology, style, naming, and maintainability audit'
            }
        ],
        {
            title: 'svlang Quick Setup (Step 1 of 2): Choose Lint Ruleset',
            placeHolder: 'Select the rule profile for this project'
        }
    );
    if (!pickedPreset) {
        return;
    }

    const pickedMode = await vscode.window.showQuickPick(
        [
            {
                label: '$(play) Run In-Memory Audit Only',
                mode: 'inMemory',
                description: 'Check this project once. No files or settings will change.'
            },
            {
                label: '$(save) Save Project Config & Audit All Existing Findings',
                mode: 'saveAndAudit',
                description: 'Save project.json, reuse or generate filelists and enable lint on save'
            },
            {
                label: '$(shield) Save Project Config + Baseline Existing Warnings',
                mode: 'saveAndBaseline',
                description: 'Also write baseline.json to suppress existing warnings on future runs'
            }
        ],
        {
            title: 'svlang Quick Setup (Step 2 of 2): Handle Existing Findings & Config',
            placeHolder: 'Choose whether to baseline existing warnings or inspect all findings now'
        }
    );
    if (!pickedMode) {
        return;
    }

    if (pickedMode.mode === 'inMemory') {
        await runProjectLint(context, pickedPreset.value);
        return;
    }
    const baseline = pickedMode.mode === 'saveAndBaseline';
    if (!(await runMaterializeProject(context, 'json', baseline, pickedPreset.value))) {
        return;
    }
    const cfg = vscode.workspace.getConfiguration('svlang');
    await cfg.update('preset', pickedPreset.value, vscode.ConfigurationTarget.Workspace);
    await cfg.update('lint.trigger', 'onSave', vscode.ConfigurationTarget.Workspace);
    if (!baseline) {
        await runProjectLint(context);
    }
}

/**
 * Request project file creation from `svlang lsp` with overwrite preflight confirmation.
 *
 * @param params - Project initialization options forwarded to `svlang/initProject`.
 * @returns Server result, or `undefined` if unsupported or cancelled by the user.
 */
export async function createProjectFiles(params: {
    format: 'json' | 'filelist' | 'py';
    activeUri: string;
    rawArgs?: string;
    writeBaseline?: boolean;
    preset?: string;
}): Promise<InitProjectResult | undefined> {
    const server = getClient();
    if (!server || !supportsProjectOption(server, 'svlangProjectPreflight')) {
        return;
    }
    const request = (overwrite: boolean) =>
        server.sendRequest<InitProjectResult>('svlang/initProject', { ...params, overwrite });
    const result = await request(false);
    if (!result.conflicts?.length) {
        return result;
    }
    const confirm = await vscode.window.showWarningMessage(
        'Replace existing svlang project files?',
        { modal: true, detail: result.conflicts.join('\n') },
        'Replace Files'
    );
    return confirm === 'Replace Files' ? request(true) : undefined;
}

/**
 * Materialize `.svlang/project.json` and/or `.svlang/generated/*.f` filelists.
 *
 * @param context - Extension activation context.
 * @param format - Target output format (`"json"`, `"filelist"`, or `"py"`).
 * @param writeBaseline - Whether to simultaneously write `.svlang/baseline.json`.
 * @param presetOverride - Optional preset to persist in the manifest.
 * @returns `true` if project files were written, else `undefined`.
 */
export async function runMaterializeProject(
    context: vscode.ExtensionContext,
    format: 'json' | 'filelist' | 'py',
    writeBaseline: boolean,
    presetOverride?: string
): Promise<boolean | undefined> {
    if (!vscode.workspace.workspaceFolders?.length) {
        vscode.window.showWarningMessage('Open a workspace folder before saving project files.');
        return;
    }
    if (!getClient()) {
        await startServer(context);
    }
    if (!getClient()) {
        return;
    }
    const activeUri = activeSvUriString();
    const res = await vscode.window.withProgress(
        {
            location: vscode.ProgressLocation.Notification,
            title:
                format === 'filelist'
                    ? 'svlang: Auto-discovering include dirs & compile order into .svlang/generated/*.f...'
                    : 'svlang: Materializing .svlang/project.json & per-target filelists...'
        },
        () =>
            createProjectFiles({
                format,
                writeBaseline,
                preset: presetOverride ?? getSetting<string>('preset', 'preset', ''),
                activeUri
            })
    );
    if (!res) {
        return;
    }
    if (!res.ok) {
        vscode.window.showWarningMessage(`svlang project setup: ${res?.error ?? 'unknown error'}`);
        return;
    }
    await refreshProjectInfo(true);
    const ui = getUiRefs();
    ui?.rtlProvider.refresh();
    ui?.uvmProvider.refresh();
    const firstFile = res.created?.[0];
    if (firstFile && fs.existsSync(firstFile)) {
        const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(firstFile));
        await vscode.window.showTextDocument(doc);
    }
    const baseMsg = writeBaseline ? ` (${res.baselined ?? 0} existing finding(s) baselined)` : '';
    vscode.window.showInformationMessage(
        `svlang: Created ${(res.created ?? []).map(p => path.basename(p)).join(', ')}${baseMsg}.`
    );
    return true;
}

/**
 * Switch the active build/verification target via direct name or QuickPick.
 *
 * @param directTarget - Optional target name to activate without prompting.
 */
export async function selectActiveTarget(directTarget?: string): Promise<void> {
    if (typeof directTarget === 'string') {
        await vscode.workspace.getConfiguration('svlang').update('target', directTarget, configTarget());
        return;
    }
    await refreshProjectInfo(false);
    const project = getLatestProject();
    const targets = project?.targets ?? [];
    interface TargetPick extends vscode.QuickPickItem {
        targetValue: string;
    }
    const curSetting = vscode.workspace.getConfiguration('svlang').get<string>('target', '').trim();
    const items: TargetPick[] = targets.map(t => {
        const icon = t.kind === 'rtl' ? '$(circuit-board)' : t.kind === 'fpv' ? '$(verified)' : '$(beaker)';
        const check = t.active ? '$(check) ' : '';
        const meta = [t.kind.toUpperCase(), t.top ? `top: ${t.top}` : '', t.preset ? `preset: ${t.preset}` : '']
            .filter(Boolean)
            .join(' · ');
        return {
            label: `${check}${icon} ${t.name}`,
            description: meta,
            targetValue: t.name
        };
    });
    items.push({
        label: `${!curSetting ? '$(check) ' : ''}$(sparkle) Auto (Project Default / Per-File Multi-TB Routing)`,
        description: project?.defaultTarget ? `Default: ${project.defaultTarget}` : 'Route automatically by opened file',
        targetValue: ''
    });
    const picked = await vscode.window.showQuickPick(items, {
        title: 'svlang: Switch Active Target (RTL / Multiple Testbenches / FPV)',
        placeHolder: 'Select an RTL, DV testbench, or FPV target'
    });
    if (picked) {
        await vscode.workspace.getConfiguration('svlang').update('target', picked.targetValue, configTarget());
    }
}

/**
 * Let the user choose a discovered `.f`/`.vc` filelist, browse for one, or reset to auto-discovery.
 */
export async function selectActiveFilelist(): Promise<void> {
    await refreshProjectInfo(false);
    const discovered = getLatestProject()?.discoveredFilelists ?? [];
    interface FlItem extends vscode.QuickPickItem {
        relPath?: string;
        browse?: boolean;
        clear?: boolean;
    }
    const items: FlItem[] = discovered.map(f => ({
        label: `${f.active ? '$(check) ' : '$(file-code) '}${f.relPath}`,
        description: f.active ? 'Active' : f.path,
        relPath: f.relPath
    }));
    items.push(
        {
            label: '$(folder-opened) Browse for .f / .vc Filelist...',
            browse: true
        },
        {
            label: '$(clear-all) Use Automatic Workspace Discovery (Clear Manual Filelists)',
            clear: true
        }
    );
    const picked = await vscode.window.showQuickPick(items, {
        title: 'svlang: Select Active Simulator Filelist (.f / .vc)',
        placeHolder: 'Choose a discovered .f filelist or switch back to Auto-Discovery'
    });
    if (!picked) {
        return;
    }
    const cfg = vscode.workspace.getConfiguration('svlang');
    if (picked.clear) {
        await cfg.update('compile.filelists', [], configTarget());
        return;
    }
    if (picked.browse) {
        const uris = await vscode.window.showOpenDialog({
            canSelectFiles: true,
            canSelectMany: true,
            filters: { 'Simulator Filelist': ['f', 'F', 'vc'] }
        });
        if (uris?.length) {
            const root = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? '';
            const rels = uris.map(u =>
                isPathWithinRoot(root, u.fsPath) ? path.relative(root, u.fsPath) : u.fsPath
            );
            await cfg.update('compile.filelists', rels, configTarget());
        }
        return;
    }
    if (picked.relPath) {
        await cfg.update('compile.filelists', [picked.relPath], configTarget());
    }
}

/**
 * Prompt for a simulator compile command and materialize `.svlang/generated/imported.f`.
 *
 * @param context - Extension activation context.
 */
export async function importSimulatorCommand(context: vscode.ExtensionContext): Promise<void> {
    const rawArgs = await vscode.window.showInputBox({
        title: 'svlang: Import Simulator Compile Command',
        placeHolder: 'e.g. -sverilog +incdir+rtl/inc -f sim/rtl.f tb/top_tb.sv',
        prompt: 'Paste a simulator command to import its paths into .svlang/generated/imported.f'
    });
    if (!rawArgs?.trim()) {
        return;
    }
    if (!getClient()) {
        await startServer(context);
    }
    if (!getClient()) {
        return;
    }
    const res = await createProjectFiles({
        format: 'filelist',
        rawArgs: rawArgs.trim(),
        activeUri: activeSvUriString()
    });
    if (!res) {
        return;
    }
    if (!res.ok) {
        vscode.window.showWarningMessage(`svlang import failed: ${res?.error ?? 'unknown error'}`);
        return;
    }
    await vscode.workspace
        .getConfiguration('svlang')
        .update('compile.filelists', ['.svlang/generated/imported.f'], configTarget());
    await refreshProjectInfo(true);
    if (res.created?.[0] && fs.existsSync(res.created[0])) {
        const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(res.created[0]));
        await vscode.window.showTextDocument(doc);
    }
}

/**
 * Record a line- or file-scoped waiver in `.svlang/waivers.json` via `svlang/waiveFinding`.
 *
 * @param ruleId - Rule identifier to waive.
 * @param uriStr - Stringified document URI.
 * @param line1Based - 1-based line number, or `0` for a file-wide waiver.
 */
export async function waiveFindingInProject(
    ruleId: string,
    uriStr: string,
    line1Based: number
): Promise<void> {
    const server = getClient();
    if (!server || !ruleId || !uriStr) {
        return;
    }
    const res = await server.sendRequest<WaiveResult>('svlang/waiveFinding', {
        rule: ruleId,
        uri: uriStr,
        line: line1Based,
        reason: 'Waived in VS Code'
    });
    if (!res?.ok) {
        vscode.window.showWarningMessage(`svlang waiver failed: ${res?.error ?? 'unknown error'}`);
        return;
    }
    await refreshProjectInfo(false);
    const scopeText = line1Based > 0 ? `line ${line1Based}` : path.basename(vscode.Uri.parse(uriStr).fsPath);
    const waiverLabel = res.waiverFile
        ? path.relative(getLatestProject()?.root ?? '', res.waiverFile) || 'waivers.json'
        : '.svlang/waivers.json';
    const action = await vscode.window.showInformationMessage(
        `Waived ${ruleId} (${scopeText}) in ${waiverLabel}.`,
        'Open waivers.json'
    );
    if (action === 'Open waivers.json' && res.waiverFile && fs.existsSync(res.waiverFile)) {
        const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(res.waiverFile));
        await vscode.window.showTextDocument(doc);
    }
}

/**
 * Confirm and write a fresh project-wide `.svlang/baseline.json` across all targets.
 *
 * @param context - Extension activation context.
 */
export async function runUpdateBaseline(context: vscode.ExtensionContext): Promise<void> {
    if (!getClient()) {
        await startServer(context);
    }
    const server = getClient();
    if (!server) {
        return;
    }
    if (!supportsProjectOption(server, 'svlangAllTargetBaseline')) {
        return;
    }
    const activeUri = activeSvUriString();
    const confirm = await vscode.window.showWarningMessage(
        'Write a new baseline across all targets?',
        {
            modal: true,
            detail: 'This replaces any existing project baseline and suppresses current findings on future runs.'
        },
        'Write Baseline'
    );
    if (confirm !== 'Write Baseline') {
        return;
    }
    const res = await vscode.window.withProgress(
        {
            location: vscode.ProgressLocation.Notification,
            title: 'svlang: Baselining existing project findings into .svlang/baseline.json...'
        },
        () => server.sendRequest<BaselineResult>('svlang/updateBaseline', { activeUri })
    );
    if (!res?.ok) {
        vscode.window.showWarningMessage(`svlang baseline failed: ${res?.error ?? 'unknown error'}`);
        return;
    }
    await refreshProjectInfo(false);
    if (getUiRefs()?.triageTreeView.visible) {
        await runProjectLint(context);
    }
    const choice = await vscode.window.showInformationMessage(
        `svlang: Baselined ${res.baselined ?? 0} existing finding(s) in .svlang/baseline.json.`,
        'Open baseline.json'
    );
    if (choice === 'Open baseline.json' && res.baselineFile && fs.existsSync(res.baselineFile)) {
        const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(res.baselineFile));
        await vscode.window.showTextDocument(doc);
    }
}

/**
 * Run a full project lint scan and populate the Lint Triage Explorer view.
 *
 * Guards against null clients and catches transport/server errors cleanly.
 *
 * @param context - Extension activation context.
 * @param auditPreset - Optional one-off preset used without mutating project config.
 */
export async function runProjectLint(
    context: vscode.ExtensionContext,
    auditPreset?: string
): Promise<void> {
    if (!getClient()) {
        await startServer(context);
    }
    const server = getClient();
    if (!server) {
        return;
    }
    if (auditPreset && !supportsProjectOption(server, 'svlangAuditPreset')) {
        return;
    }
    const triage = getUiRefs()?.triageProvider;
    const revision = triage?.revision;
    let res: LintProjectResult | undefined;
    try {
        res = await vscode.window.withProgress(
            {
                location: vscode.ProgressLocation.Notification,
                title: 'svlang: Linting project...'
            },
            () =>
                server.sendRequest<LintProjectResult>('svlang/lintProject', {
                    activeUri: activeSvUriString(),
                    auditPreset
                })
        );
    } catch (err) {
        triage?.markStale();
        vscode.window.showWarningMessage(`svlang project lint failed: ${err}`);
        return;
    }
    if (!res || res.ok === false) {
        triage?.markStale();
        vscode.window.showWarningMessage(`svlang project lint: ${res?.error ?? 'failed'}`);
        return;
    }
    triage?.setResult(res, auditPreset, revision);
    await vscode.commands.executeCommand('svlang.lintTriage.focus');
}

/** Open the active project configuration file, or offer to materialize one. */
export async function openActiveConfig(): Promise<void> {
    const cfgPath =
        getLatestProject()?.configPath || getLatestStatus().configPath || findWorkspaceConfigFile();
    if (!cfgPath || !fs.existsSync(cfgPath)) {
        const choice = await vscode.window.showInformationMessage(
            'No .svlang/project.json config file found in this workspace yet.',
            'Save Auto-Discovered Project (.svlang/project.json)'
        );
        if (choice) {
            await vscode.commands.executeCommand('svlang.saveAutoProject');
        }
        return;
    }
    const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(cfgPath));
    await vscode.window.showTextDocument(doc);
}

/** Open `.svlang/waivers.json` (or legacy `.svlang-lint/waivers.json`), creating it if missing. */
export async function openWaiversFile(): Promise<void> {
    const project = getLatestProject();
    const root = project?.root ?? vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
    if (!root) {
        return;
    }
    const legacyPath = path.join(root, '.svlang-lint', 'waivers.json');
    const primaryPath = path.join(root, '.svlang', 'waivers.json');
    const waiverPath =
        project?.waiverPath ||
        (fs.existsSync(primaryPath)
            ? primaryPath
            : fs.existsSync(legacyPath)
                ? legacyPath
                : fs.existsSync(path.join(root, '.svlang-lint')) && !fs.existsSync(path.join(root, '.svlang'))
                    ? legacyPath
                    : primaryPath);
    if (!fs.existsSync(waiverPath)) {
        fs.mkdirSync(path.dirname(waiverPath), { recursive: true });
        fs.writeFileSync(waiverPath, '{\n  "waivers": []\n}\n', 'utf8');
    }
    const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(waiverPath));
    await vscode.window.showTextDocument(doc);
}

/**
 * Expand a SystemVerilog preprocessor macro at the cursor and open the result beside the editor.
 *
 * @param context - Extension activation context.
 * @param arg - Optional explicit URI and 0-based position from hover links.
 */
export async function expandMacroAtCursor(
    context: vscode.ExtensionContext,
    arg?: { uri?: string; line?: number; character?: number }
): Promise<void> {
    if (!getClient()) {
        await startServer(context);
    }
    const server = getClient();
    if (!server) {
        return;
    }
    const ed = vscode.window.activeTextEditor;
    const uri = arg?.uri ?? ed?.document.uri.toString();
    const line = arg?.line ?? ed?.selection.active.line ?? 0;
    const character = arg?.character ?? ed?.selection.active.character ?? 0;
    if (!uri) {
        return;
    }
    const res = await server.sendRequest<ExpandMacroResult>('svlang/expandMacro', {
        textDocument: { uri },
        position: { line, character }
    });
    if (!res?.ok || !res.name) {
        vscode.window.showInformationMessage(
            res?.error ?? 'Place the cursor on a SystemVerilog preprocessor macro invocation (e.g. `MY_MACRO) to expand.'
        );
        return;
    }
    const srcFile = path.basename(vscode.Uri.parse(uri).fsPath);
    const headerLines = [
        `// ============================================================================`,
        `// svlang Preprocessor Expansion: ${res.callText || `\`${res.name}`}`,
        `// Invocation Site : ${srcFile}:${line + 1}:${character + 1}`
    ];
    if (res.definition?.path) {
        headerLines.push(`// Macro Definition: ${path.basename(res.definition.path)}:${res.definition.line}`);
        if (res.definition.detail) {
            headerLines.push(`// Signature       : ${res.definition.detail}`);
        }
    }
    headerLines.push(`// ============================================================================`, '');
    const body = `${headerLines.join('\n')}${res.expanded || '// (expands to empty token stream)'}\n`;

    const virtualUri = registerMacroDoc(res.name, body);
    const doc = await vscode.workspace.openTextDocument(virtualUri);
    await vscode.languages.setTextDocumentLanguage(doc, 'systemverilog');
    await vscode.window.showTextDocument(doc, {
        viewColumn: vscode.ViewColumn.Beside,
        preview: true,
        preserveFocus: false
    });
}

/**
 * Open a read-only Markdown preview explaining a lint rule via `svlang/explainRule`.
 *
 * @param ruleId - Rule ID or name (prompts the user if omitted).
 */
export async function showRuleExplanation(ruleId?: string): Promise<void> {
    const server = getClient();
    if (!server) {
        return;
    }
    const id =
        ruleId ??
        (
            await vscode.window.showInputBox({
                title: 'svlang: Explain Lint Rule',
                prompt: 'Enter a rule ID or name (e.g. UVM-OBJ-002, RTL-SYN-001, SVL-CON-024)'
            })
        )?.trim();
    if (!id) {
        return;
    }
    const res = await server.sendRequest<{ ok?: boolean; error?: string; rule?: string; explanation?: string }>(
        'svlang/explainRule',
        { rule: id }
    );
    if (res?.ok === false || !res?.explanation) {
        vscode.window.showWarningMessage(`svlang explain: ${res?.error ?? `unknown rule ${id}`}`);
        return;
    }
    const doc = await vscode.workspace.openTextDocument({
        language: 'markdown',
        content: res.explanation
    });
    await vscode.window.showTextDocument(doc, { preview: true, viewColumn: vscode.ViewColumn.Beside });
}

/**
 * Trace drivers, loads, and declarations for the symbol at the cursor and focus Signal Trace.
 *
 * @param arg - Optional explicit URI and 0-based position from hover links.
 */
export async function traceSignalAtCursor(arg?: {
    uri?: string;
    line?: number;
    character?: number;
}): Promise<void> {
    const server = getClient();
    if (!server) {
        return;
    }
    const ed = vscode.window.activeTextEditor;
    const uri = arg?.uri ?? ed?.document.uri.toString();
    const line = arg?.line ?? ed?.selection.active.line;
    const character = arg?.character ?? ed?.selection.active.character;
    if (!uri || line === undefined || character === undefined) {
        return;
    }
    try {
        const res = await server.sendRequest<TraceResult | null>('svlang/traceSignal', {
            textDocument: { uri },
            position: { line, character }
        });
        if (!res) {
            vscode.window.showInformationMessage(
                'Place the cursor on a signal, port, variable, or class property to trace.'
            );
            return;
        }
        getUiRefs()?.traceProvider.setTrace(res);
        await vscode.commands.executeCommand('svlang.signalTrace.focus');
    } catch (err) {
        vscode.window.showWarningMessage(`svlang signal trace failed: ${err}`);
    }
}
