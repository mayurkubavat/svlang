import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import * as vscode from 'vscode';
import {
    Executable,
    LanguageClient,
    LanguageClientOptions,
    ServerOptions
} from 'vscode-languageclient/node';

// ---- Server & RPC Types ----

interface ServerStatus {
    state: 'indexing' | 'linting' | 'ready' | 'syntax' | 'standalone' | 'off' | 'error';
    hasConfig?: boolean;
    configPath?: string;
    preset?: string;
    trigger?: string;
    errors?: number;
    warnings?: number;
    files?: number;
    symbols?: number;
}

interface LspPos {
    line: number;
    character: number;
}

interface LspRange {
    start: LspPos;
    end: LspPos;
}

interface LspLoc {
    uri: string;
    range: LspRange;
}

interface ProjectSymbolRef {
    name: string;
    uri?: string;
    range?: LspRange;
}

interface ProjectCompileUnit {
    path: string;
    relPath: string;
    uri: string;
    kind: 'package' | 'interface' | 'module' | 'library' | 'source';
}

interface ProjectFilelistEntry {
    relPath: string;
    path: string;
    uri: string;
    active: boolean;
}

interface ProjectDirEntry {
    relPath: string;
    path: string;
    uri: string;
}

interface AutoLinkedLibrary {
    label: string;
    path: string;
    uri: string;
    fileCount: number;
}

interface ProjectTargetEntry {
    name: string;
    kind: 'rtl' | 'dv' | 'fpv' | string;
    top?: string | null;
    preset?: string | null;
    active: boolean;
    filelists: string[];
    sourceCount: number;
}

interface ProjectCollaterals {
    rdl: ProjectDirEntry[];
    ipxact: ProjectDirEntry[];
    sdc: ProjectDirEntry[];
    upf: ProjectDirEntry[];
}

interface ProjectInfo {
    mode: 'config' | 'filelist' | 'inferred';
    autoDiscover?: boolean;
    projectName: string;
    root: string;
    configPath?: string | null;
    hasWaivers?: boolean;
    waiverPath?: string;
    hasBaseline?: boolean;
    baselinePath?: string;
    svFiles: number;
    activeTarget?: string | null;
    defaultTarget?: string | null;
    targets?: ProjectTargetEntry[];
    collaterals?: ProjectCollaterals;
    activeFilelists: string[];
    discoveredFilelists: ProjectFilelistEntry[];
    includeDirs: ProjectDirEntry[];
    defines: string[];
    topModules: ProjectSymbolRef[];
    uvmTests: ProjectSymbolRef[];
    compileOrder: ProjectCompileUnit[];
    autoLinkedLibraries: AutoLinkedLibrary[];
    uvmNote?: string;
}

interface ExpandMacroResult {
    ok: boolean;
    error?: string;
    name?: string;
    callText?: string;
    expanded?: string;
    definition?: {
        uri: string;
        path: string;
        line: number;
        detail: string;
    } | null;
}

interface InitProjectResult {
    ok: boolean;
    error?: string;
    created?: string[];
    conflicts?: string[];
    uris?: string[];
    baselined?: number;
    svFiles?: number;
}

interface WaiveResult {
    ok: boolean;
    error?: string;
    waiverFile?: string;
    uri?: string;
    count?: number;
}

interface BaselineResult {
    ok: boolean;
    error?: string;
    baselineFile?: string;
    uri?: string;
    baselined?: number;
}

interface RtlNode {
    instanceName: string;
    moduleName: string;
    kind: string;
    uri: string;
    range: LspRange;
    definitionUri: string;
    definitionRange: LspRange;
    hasChildren?: boolean;
    children?: RtlNode[];
}

interface UvmNode {
    instanceName: string;
    className: string;
    role: string;
    uri: string;
    range: LspRange;
    definitionUri: string;
    definitionRange: LspRange;
    children: UvmNode[];
}

interface TraceHit {
    uri: string;
    fileName: string;
    line: number;
    range: LspRange;
    lineText: string;
    container: string;
    kind: string;
}

interface TraceResult {
    symbol: {
        name: string;
        kind: string;
        detail: string;
        uri: string;
        range: LspRange;
    };
    declarations: TraceHit[];
    drivers: TraceHit[];
    loads: TraceHit[];
}

interface TriageHit {
    uri: string;
    fileName: string;
    line: number;
    column: number;
    range: LspRange;
    message: string;
    severity: string;
    fixable: boolean;
}

interface TriageRule {
    rule: string;
    name: string;
    severity: string;
    count: number;
    fixable: number;
    hits: TriageHit[];
}

interface TriageDomain {
    domain: string;
    count: number;
    rules: TriageRule[];
}

interface LintProjectResult {
    ok?: boolean;
    error?: string;
    errors: number;
    warnings: number;
    infos: number;
    waived: number;
    filesChecked: number;
    filesWithFindings?: number;
    root?: string;
    target?: string;
    domains: TriageDomain[];
}

// ---- Module State ----

let client: LanguageClient | undefined;
let statusBar: vscode.StatusBarItem | undefined;
let projectStatusBar: vscode.StatusBarItem | undefined;
let inactiveDecoration: vscode.TextEditorDecorationType | undefined;
let currentOpacity = -1;
let latestStatus: ServerStatus = { state: 'syntax', trigger: 'off', preset: 'default' };
let latestProject: ProjectInfo | undefined;
let projectInfoRequest = 0;
const watchers: vscode.Disposable[] = [];
const warned = new Set<string>();

let projectProvider: ProjectFilesProvider | undefined;
let projectTreeView: vscode.TreeView<vscode.TreeItem> | undefined;
let rtlProvider: RtlHierarchyProvider | undefined;
let rtlTreeView: vscode.TreeView<vscode.TreeItem> | undefined;
let uvmProvider: UvmHierarchyProvider | undefined;
let uvmTreeView: vscode.TreeView<vscode.TreeItem> | undefined;
let traceProvider: SignalTraceProvider | undefined;
let triageProvider: LintTriageProvider | undefined;
let triageTreeView: vscode.TreeView<vscode.TreeItem> | undefined;
let lastActiveSvUri: string | undefined;

const SV_LANGUAGES = new Set([
    'systemverilog',
    'verilog',
    'sv-filelist',
    'systemrdl',
    'ipxact',
    'sdc',
    'upf'
]);

const MACRO_SCHEME = 'svlang-macro';
const macroVirtualDocs = new Map<string, string>();
const macroDocEmitter = new vscode.EventEmitter<vscode.Uri>();
let macroDocSeq = 0;

const documentSelector = [
    { scheme: 'file', language: 'systemverilog' },
    { scheme: 'file', language: 'verilog' },
    { scheme: 'file', language: 'sv-filelist' },
    { scheme: 'file', language: 'systemrdl' },
    { scheme: 'file', language: 'ipxact' },
    { scheme: 'file', language: 'sdc' },
    { scheme: 'file', language: 'upf' }
];

const PRESETS: Array<{ label: string; value: string; description: string }> = [
    { label: 'Default (Config / Bug-Finding)', value: '', description: 'Soundness + UVM methodology + performance + security' },
    { label: 'formal-ready', value: 'formal-ready', description: 'Pre-FPV formal-readiness pack (SVA-FPV-001..005) and SVA checks' },
    { label: 'soundness', value: 'soundness', description: 'Correctness, concurrency, SVA, and type-safety bugs' },
    { label: 'methodology', value: 'methodology', description: 'UVM factory, phasing, objections, config_db, and TLM checks' },
    { label: 'performance', value: 'performance', description: 'Simulation and elaboration performance checks' },
    { label: 'style', value: 'style', description: 'Formatting, naming conventions, and end labels' },
    { label: 'maintainability', value: 'maintainability', description: 'Complexity, cohesion/coupling, and design smells' },
    { label: 'uvm-1800.2', value: 'uvm-1800.2', description: 'IEEE 1800.2 / UVM migration deprecation checks' },
    { label: 'reuse', value: 'reuse', description: 'UVM reuse guidelines (MG-1 through MG-5)' },
    { label: 'all', value: 'all', description: 'All non-experimental rules (including style, smells, and advisory)' }
];

// ---- Activation ----

export async function activate(context: vscode.ExtensionContext) {
    await vscode.commands.executeCommand('setContext', 'svlang.active', true);

    projectStatusBar = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 101);
    projectStatusBar.command = 'svlang.projectMenu';
    statusBar = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 100);
    statusBar.command = 'svlang.openMenu';
    context.subscriptions.push(projectStatusBar, statusBar);

    projectProvider = new ProjectFilesProvider();
    projectTreeView = vscode.window.createTreeView('svlang.projectFiles', {
        treeDataProvider: projectProvider,
        showCollapseAll: true
    });
    rtlProvider = new RtlHierarchyProvider();
    rtlTreeView = vscode.window.createTreeView('svlang.rtlHierarchy', {
        treeDataProvider: rtlProvider,
        showCollapseAll: true
    });
    uvmProvider = new UvmHierarchyProvider();
    uvmTreeView = vscode.window.createTreeView('svlang.uvmHierarchy', {
        treeDataProvider: uvmProvider,
        showCollapseAll: true
    });
    traceProvider = new SignalTraceProvider();
    triageProvider = new LintTriageProvider();
    triageTreeView = vscode.window.createTreeView('svlang.lintTriage', {
        treeDataProvider: triageProvider,
        showCollapseAll: true
    });

    if (vscode.window.activeTextEditor && isSvDocument(vscode.window.activeTextEditor.document)) {
        lastActiveSvUri = vscode.window.activeTextEditor.document.uri.toString();
    }

    context.subscriptions.push(
        projectTreeView,
        projectTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                void refreshProjectInfo(true);
            }
        }),
        rtlTreeView,
        rtlTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                rtlProvider?.refresh();
            }
        }),
        uvmTreeView,
        uvmTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                uvmProvider?.refresh();
            }
        }),
        triageTreeView,
        vscode.window.registerTreeDataProvider('svlang.signalTrace', traceProvider),
        vscode.workspace.registerTextDocumentContentProvider(MACRO_SCHEME, {
            onDidChange: macroDocEmitter.event,
            provideTextDocumentContent: (uri: vscode.Uri) => macroVirtualDocs.get(uri.toString()) ?? ''
        })
    );

    registerCommands(context);

    for (const doc of vscode.workspace.textDocuments) {
        maybePromoteIpxactDocument(doc);
    }

    context.subscriptions.push(
        vscode.workspace.onDidOpenTextDocument(doc => {
            maybePromoteIpxactDocument(doc);
        }),
        vscode.window.onDidChangeActiveTextEditor(ed => {
            updateStatusBarVisibility();
            if (ed) {
                if (isSvDocument(ed.document)) {
                    const nextUri = ed.document.uri.toString();
                    const prevDir = lastActiveSvUri ? path.dirname(vscode.Uri.parse(lastActiveSvUri).fsPath) : '';
                    const nextDir = path.dirname(ed.document.uri.fsPath);
                    lastActiveSvUri = nextUri;
                    if (prevDir !== nextDir) {
                        void refreshProjectInfo(Boolean(projectTreeView?.visible));
                        if (rtlTreeView?.visible) {
                            rtlProvider?.refresh();
                        }
                        if (uvmTreeView?.visible) {
                            uvmProvider?.refresh();
                        }
                    }
                }
                void refreshInactiveRegions(ed);
            }
        }),
        vscode.workspace.onDidChangeTextDocument(ev => {
            if (ev.contentChanges.length && isSvDocument(ev.document)) {
                triageProvider?.markStale();
            }
            const ed = vscode.window.activeTextEditor;
            if (ed && ed.document === ev.document && isSvSourceDocument(ed.document)) {
                void refreshInactiveRegions(ed);
            }
        }),
        vscode.workspace.onDidSaveTextDocument(doc => {
            if (isSvDocument(doc)) {
                triageProvider?.markStale();
                if (projectTreeView?.visible) {
                    void refreshProjectInfo(true);
                }
                if (rtlTreeView?.visible) {
                    rtlProvider?.refresh();
                }
                if (uvmTreeView?.visible) {
                    uvmProvider?.refresh();
                }
            }
        }),
        vscode.workspace.onDidChangeConfiguration(async e => {
            if (!e.affectsConfiguration('svlang') && !e.affectsConfiguration('svlang-lint')) {
                return;
            }
            triageProvider?.markStale();
            if (e.affectsConfiguration('svlang.files.extraExtensions')) {
                await syncExtraExtensions();
            }
            if (e.affectsConfiguration('svlang.statusBar.show')) {
                updateStatusBarVisibility();
            }
            if (
                e.affectsConfiguration('svlang.inactiveRegions.enable') ||
                e.affectsConfiguration('svlang.inactiveRegions.opacity')
            ) {
                resetInactiveDecoration();
                await refreshAllVisibleInactiveRegions();
            }
            const needsServerRestart =
                e.affectsConfiguration('svlang.serverPath') ||
                e.affectsConfiguration('svlang.navigation') ||
                e.affectsConfiguration('svlang.codeLens') ||
                e.affectsConfiguration('svlang.semanticHighlighting') ||
                e.affectsConfiguration('svlang.trace.server');
            if (needsServerRestart) {
                await stopServer();
                await startServer(context);
            } else {
                await pushLiveLintOptions();
                await refreshProjectInfo(Boolean(projectTreeView?.visible));
                await refreshAllVisibleInactiveRegions();
            }
        })
    );

    await syncExtraExtensions();
    await startServer(context);
    updateStatusBar();
    updateStatusBarVisibility();
}

// ---- Commands & Menus ----

function registerCommands(context: vscode.ExtensionContext) {
    context.subscriptions.push(
        vscode.commands.registerCommand('svlang.openMenu', () => showControlMenu(context)),
        vscode.commands.registerCommand('svlang.projectMenu', () => showProjectMenu(context)),
        vscode.commands.registerCommand('svlang.quickSetupLinter', () => runQuickLinterSetup(context)),
        vscode.commands.registerCommand('svlang.lintNow', async () => {
            if (!client) {
                await startServer(context);
            }
            if (client) {
                latestStatus = { ...latestStatus, state: 'linting' };
                updateStatusBar();
                await client.sendRequest('svlang/lintNow', {});
            }
        }),
        vscode.commands.registerCommand('svlang.lintProject', () => runProjectLint(context)),
        vscode.commands.registerCommand('svlang.rerunProjectLint', () =>
            runProjectLint(context, triageProvider?.auditPreset)
        ),
        vscode.commands.registerCommand('svlang.updateBaseline', () => runUpdateBaseline(context)),
        vscode.commands.registerCommand('svlang.selectTarget', async (targetName?: string) => {
            await selectActiveTarget(targetName);
        }),
        vscode.commands.registerCommand(
            'svlang.expandMacro',
            async (arg?: { uri?: string; line?: number; character?: number }) => {
                await expandMacroAtCursor(context, arg);
            }
        ),
        vscode.commands.registerCommand('svlang.switchTrigger', async () => {
            const cur = effectiveTrigger();
            const picked = await vscode.window.showQuickPick(
                [
                    { label: '$(zap) On Type', value: 'onType', description: cur === 'onType' ? 'Current — lint after typing pauses (250 ms)' : 'Lint after typing pauses (250 ms)' },
                    { label: '$(save) On Save', value: 'onSave', description: cur === 'onSave' ? 'Current — lint on file open and save' : 'Lint only when files are opened or saved' },
                    { label: '$(svlang-logo) Off (Browsing + Syntax/Semantics)', value: 'off', description: cur === 'off' ? 'Current — code browsing + IEEE 1800 syntax/semantics; Lint Now anytime' : 'Code browsing + IEEE 1800 syntax/semantics; run Lint Now anytime' }
                ],
                { placeHolder: 'Select when svlang runs automatic lint checks' }
            );
            if (!picked) {
                return;
            }
            const cfg = vscode.workspace.getConfiguration('svlang');
            if (picked.value !== 'off' && !cfg.get<boolean>('enable', true)) {
                await cfg.update('enable', true, configTarget());
            }
            await cfg.update('lint.trigger', picked.value, configTarget());
        }),
        vscode.commands.registerCommand('svlang.switchPreset', async () => {
            const cur = getSetting<string>('preset', 'preset', '');
            const picked = await vscode.window.showQuickPick(
                PRESETS.map(p => ({
                    label: p.value === cur ? `$(check) ${p.label}` : p.label,
                    description: p.description,
                    value: p.value
                })),
                { placeHolder: 'Select svlang lint preset' }
            );
            if (picked) {
                await vscode.workspace.getConfiguration('svlang').update('preset', picked.value, configTarget());
            }
        }),
        vscode.commands.registerCommand('svlang.setDefines', async () => {
            const cfg = vscode.workspace.getConfiguration('svlang');
            const current = cfg.get<string[]>('compile.defines', []);
            const raw = await vscode.window.showInputBox({
                title: 'svlang: Active Preprocessor Defines',
                prompt: 'Comma- or space-separated defines (e.g. SYNTHESIS, FORMAL, WIDTH=64). Leave empty to clear.',
                value: current.join(', ')
            });
            if (raw === undefined) {
                return;
            }
            const list = raw
                .split(/[,\s]+/)
                .map(s => s.trim())
                .filter(Boolean);
            await cfg.update('compile.defines', list, configTarget());
        }),
        vscode.commands.registerCommand('svlang.saveAutoProject', () =>
            runMaterializeProject(context, 'json', false)
        ),
        vscode.commands.registerCommand('svlang.generateFilelist', () =>
            runMaterializeProject(context, 'filelist', false)
        ),
        vscode.commands.registerCommand('svlang.selectFilelist', () => selectActiveFilelist()),
        vscode.commands.registerCommand('svlang.importSimCommand', () => importSimulatorCommand(context)),
        vscode.commands.registerCommand('svlang.initConfig', () =>
            runMaterializeProject(context, 'json', false)
        ),
        vscode.commands.registerCommand('svlang.openConfig', () => openActiveConfig()),
        vscode.commands.registerCommand('svlang.openWaivers', () => openWaiversFile()),
        vscode.commands.registerCommand(
            'svlang.waiveFindingLine',
            async (ruleId: string, uriStr: string, line1Based: number) => {
                await waiveFindingInProject(ruleId, uriStr, line1Based);
            }
        ),
        vscode.commands.registerCommand('svlang.waiveRuleFile', async (ruleId: string, uriStr: string) => {
            await waiveFindingInProject(ruleId, uriStr, 0);
        }),
        vscode.commands.registerCommand('svlang.explainRule', async (ruleId?: string) => {
            await showRuleExplanation(ruleId);
        }),
        vscode.commands.registerCommand('svlang.openSettings', () => {
            void vscode.commands.executeCommand('workbench.action.openSettings', '@ext:svlang.svlang');
        }),
        vscode.commands.registerCommand(
            'svlang.traceSignal',
            async (arg?: { uri?: string; line?: number; character?: number }) => {
                await traceSignalAtCursor(arg);
            }
        ),
        vscode.commands.registerCommand('svlang.refreshProjectView', () => {
            void refreshProjectInfo(true);
        }),
        vscode.commands.registerCommand('svlang.refreshRtlHierarchy', () => {
            rtlProvider?.refresh();
        }),
        vscode.commands.registerCommand('svlang.refreshUvmHierarchy', () => {
            uvmProvider?.refresh();
        }),
        vscode.commands.registerCommand('svlang.openLocation', async (uriStr: string, pos: LspPos) => {
            const targetUri = vscode.Uri.parse(uriStr);
            const p = new vscode.Position(pos?.line ?? 0, pos?.character ?? 0);
            await vscode.window.showTextDocument(targetUri, { selection: new vscode.Range(p, p) });
        }),
        vscode.commands.registerCommand(
            'svlang.peekLocations',
            async (uriStr: string, pos: LspPos, locs: LspLoc[]) => {
                if (!locs?.length) {
                    return;
                }
                if (locs.length === 1) {
                    const only = locs[0];
                    const r = only.range;
                    await vscode.window.showTextDocument(vscode.Uri.parse(only.uri), {
                        selection: new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character)
                    });
                    return;
                }
                const vscodeLocs = locs.map(
                    l =>
                        new vscode.Location(
                            vscode.Uri.parse(l.uri),
                            new vscode.Range(
                                l.range.start.line,
                                l.range.start.character,
                                l.range.end.line,
                                l.range.end.character
                            )
                        )
                );
                await vscode.commands.executeCommand(
                    'editor.action.peekLocations',
                    vscode.Uri.parse(uriStr),
                    new vscode.Position(pos.line, pos.character),
                    vscodeLocs,
                    'peek'
                );
            }
        ),
        vscode.commands.registerCommand('svlang.ignoreRuleWorkspace', async (ruleId?: string) => {
            await addIgnoredRule(ruleId, vscode.ConfigurationTarget.Workspace);
        }),
        vscode.commands.registerCommand('svlang.ignoreRuleUser', async (ruleId?: string) => {
            await addIgnoredRule(ruleId, vscode.ConfigurationTarget.Global);
        }),
        vscode.commands.registerCommand('svlang.showOutput', () => {
            client?.outputChannel.show(true);
        }),
        vscode.commands.registerCommand('svlang.restartServer', async () => {
            warned.clear();
            await stopServer();
            await startServer(context);
            vscode.window.showInformationMessage('svlang language server restarted.');
        }),
        vscode.commands.registerCommand('svlang.copyMcpConfig', async () => {
            const bin =
                vscode.workspace
                    .getConfiguration('svlang')
                    .get<string>('mcp.sdkBinaryPath', 'svlang-cpp')
                    .trim() || 'svlang-cpp';
            const snippet = JSON.stringify(
                {
                    mcpServers: {
                        'svlang-sdk': {
                            command: bin,
                            args: ['mcp']
                        }
                    }
                },
                null,
                2
            );
            await vscode.env.clipboard.writeText(snippet);
            vscode.window.showInformationMessage(
                `Copied svlang-sdk MCP server config (${bin} mcp) to clipboard.`
            );
        })
    );
}

async function showProjectMenu(_context: vscode.ExtensionContext) {
    await refreshProjectInfo(false);
    const info = latestProject;
    const hasCfg = Boolean(info?.configPath || latestStatus.hasConfig || findWorkspaceConfigFile());
    const flCount = info?.discoveredFilelists.length ?? 0;

    interface ActionItem extends vscode.QuickPickItem {
        run?: () => Thenable<unknown> | void;
    }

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
            label: '$(terminal) Import VCS / Xcelium Compile Command -> .svlang/generated/imported.f...',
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
            description: path.basename(info?.configPath ?? latestStatus.configPath ?? findWorkspaceConfigFile() ?? ''),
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
        title: `svlang Project Setup — ${info?.projectName ?? 'Workspace'} (${modeLabel}, ${info?.svFiles ?? latestStatus.files ?? 0} SV files)`,
        placeHolder: 'Manage project auto-discovery, .f filelists, and compile settings'
    });
    if (picked?.run) {
        await picked.run();
    }
}

async function showControlMenu(context: vscode.ExtensionContext) {
    const trig = effectiveTrigger();
    const preset = latestStatus.preset || getSetting<string>('preset', 'preset', '') || 'default';
    const hasCfg = Boolean(latestProject?.configPath || latestStatus.hasConfig || findWorkspaceConfigFile());

    interface ActionItem extends vscode.QuickPickItem {
        run?: () => Thenable<unknown> | void;
    }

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
            description: latestProject?.activeTarget ? `Current: ${latestProject.activeTarget}` : 'Auto / Default',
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
                ? path.basename(latestProject?.configPath ?? latestStatus.configPath ?? findWorkspaceConfigFile() ?? '')
                : 'Materialize pure-Rust .svlang/project.json + generated/*.f',
            run: () => vscode.commands.executeCommand(hasCfg ? 'svlang.openConfig' : 'svlang.saveAutoProject')
        },
        {
            label: '$(exclude) Open Project Waiver File (.svlang/waivers.json)',
            description: latestProject?.hasWaivers ? 'Active waivers.json' : 'Create or inspect external waivers',
            run: () => vscode.commands.executeCommand('svlang.openWaivers')
        },
        {
            label: '$(open-preview) Expand Preprocessor Macro at Cursor',
            description: 'Open full SystemVerilog macro expansion in a side editor',
            run: () => vscode.commands.executeCommand('svlang.expandMacro')
        },
        {
            label: '$(CallIncoming) Trace Signal Drivers & Loads at Cursor',
            description: 'Classify writers vs readers in Explorer -> Signal Trace',
            run: () => vscode.commands.executeCommand('svlang.traceSignal')
        },
        {
            label: '$(plug) Copy MCP Server Config (svlang-cpp mcp)',
            description: 'Copy JSON config for VS Code / Antigravity / agent hosts',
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
                warned.clear();
                await stopServer();
                await startServer(context);
            }
        }
    ];

    const picked = await vscode.window.showQuickPick(items, {
        title: `svlang Control Center (${latestStatus.files ?? 0} indexed files, ${latestStatus.symbols ?? 0} symbols)`,
        placeHolder: 'Choose an action'
    });
    if (picked?.run) {
        await picked.run();
    }
}

// ---- Guided Linter Onboarding, Materialization, Waivers & Baseline ----

async function runQuickLinterSetup(context: vscode.ExtensionContext) {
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
                label: '$(checklist) All Non-Experimental Rules (475 Rules)',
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

// Older external servers silently ignore unknown request fields.
function supportsProjectOption(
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

// The server knows all generated destinations, including per-target filelists.
// A declined replacement must leave both project files and editor settings alone.
async function createProjectFiles(params: {
    format: 'json' | 'filelist' | 'py';
    activeUri: string;
    rawArgs?: string;
    writeBaseline?: boolean;
    preset?: string;
}): Promise<InitProjectResult | undefined> {
    const server = client!;
    if (!supportsProjectOption(server, 'svlangProjectPreflight')) {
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

async function runMaterializeProject(
    context: vscode.ExtensionContext,
    format: 'json' | 'filelist' | 'py',
    writeBaseline: boolean,
    presetOverride?: string
) {
    if (!vscode.workspace.workspaceFolders?.length) {
        vscode.window.showWarningMessage('Open a workspace folder before saving project files.');
        return;
    }
    if (!client) {
        await startServer(context);
    }
    if (!client) {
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
    rtlProvider?.refresh();
    uvmProvider?.refresh();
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

async function selectActiveTarget(directTarget?: string) {
    if (typeof directTarget === 'string') {
        await vscode.workspace.getConfiguration('svlang').update('target', directTarget, configTarget());
        return;
    }
    await refreshProjectInfo(false);
    const targets = latestProject?.targets ?? [];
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
        description: latestProject?.defaultTarget ? `Default: ${latestProject.defaultTarget}` : 'Route automatically by opened file',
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

async function selectActiveFilelist() {
    await refreshProjectInfo(false);
    const discovered = latestProject?.discoveredFilelists ?? [];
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
            const rels = uris.map(u => (root && u.fsPath.startsWith(root) ? path.relative(root, u.fsPath) : u.fsPath));
            await cfg.update('compile.filelists', rels, configTarget());
        }
        return;
    }
    if (picked.relPath) {
        await cfg.update('compile.filelists', [picked.relPath], configTarget());
    }
}

async function importSimulatorCommand(context: vscode.ExtensionContext) {
    const rawArgs = await vscode.window.showInputBox({
        title: 'svlang: Import VCS / Xcelium / Verilator Compile Command',
        placeHolder: 'e.g. vcs -sverilog -ntb_opts uvm +incdir+rtl/inc -f sim/rtl.f tb/top_tb.sv',
        prompt: 'Paste a simulator command to import its paths into .svlang/generated/imported.f'
    });
    if (!rawArgs?.trim()) {
        return;
    }
    if (!client) {
        await startServer(context);
    }
    if (!client) {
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

async function waiveFindingInProject(ruleId: string, uriStr: string, line1Based: number) {
    if (!client || !ruleId || !uriStr) {
        return;
    }
    const res = await client.sendRequest<WaiveResult>('svlang/waiveFinding', {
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
    const waiverLabel = res.waiverFile ? path.relative(latestProject?.root ?? '', res.waiverFile) || 'waivers.json' : '.svlang/waivers.json';
    const action = await vscode.window.showInformationMessage(
        `Waived ${ruleId} (${scopeText}) in ${waiverLabel}.`,
        'Open waivers.json'
    );
    if (action === 'Open waivers.json' && res.waiverFile && fs.existsSync(res.waiverFile)) {
        const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(res.waiverFile));
        await vscode.window.showTextDocument(doc);
    }
}

async function runUpdateBaseline(context: vscode.ExtensionContext) {
    if (!client) {
        await startServer(context);
    }
    if (!client) {
        return;
    }
    const server = client;
    if (!supportsProjectOption(server, 'svlangAllTargetBaseline')) {
        return;
    }
    const activeUri = activeSvUriString();
    const confirm = await vscode.window.showWarningMessage(
        'Write a new baseline across all targets?',
        { modal: true, detail: 'This replaces any existing project baseline and suppresses current findings on future runs.' },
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
        () =>
            server.sendRequest<BaselineResult>('svlang/updateBaseline', { activeUri })
    );
    if (!res?.ok) {
        vscode.window.showWarningMessage(`svlang baseline failed: ${res?.error ?? 'unknown error'}`);
        return;
    }
    await refreshProjectInfo(false);
    if (triageTreeView?.visible) {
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

async function runProjectLint(context: vscode.ExtensionContext, auditPreset?: string) {
    if (!client) {
        await startServer(context);
    }
    if (!client) {
        return;
    }
    if (auditPreset && !supportsProjectOption(client, 'svlangAuditPreset')) {
        return;
    }
    const revision = triageProvider?.revision;
    const res = await vscode.window.withProgress(
        {
            location: vscode.ProgressLocation.Notification,
            title: 'svlang: Linting project...'
        },
        () =>
            client!.sendRequest<LintProjectResult>('svlang/lintProject', {
                activeUri: activeSvUriString(),
                auditPreset
            })
    );
    if (res?.ok === false) {
        triageProvider?.markStale();
        vscode.window.showWarningMessage(`svlang project lint: ${res.error ?? 'failed'}`);
        return;
    }
    triageProvider?.setResult(res, auditPreset, revision);
    await vscode.commands.executeCommand('svlang.lintTriage.focus');
}

async function openWaiversFile() {
    const root = latestProject?.root ?? vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
    if (!root) {
        return;
    }
    const legacyPath = path.join(root, '.svlang-lint', 'waivers.json');
    const primaryPath = path.join(root, '.svlang', 'waivers.json');
    const waiverPath =
        latestProject?.waiverPath ||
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

function maybePromoteIpxactDocument(doc: vscode.TextDocument) {
    if (doc.languageId !== 'xml' && !doc.fileName.toLowerCase().endsWith('.xml')) {
        return;
    }
    if (doc.languageId === 'ipxact') {
        return;
    }
    const head = doc.getText(new vscode.Range(0, 0, Math.min(doc.lineCount, 80), 0));
    if (
        head.includes('<ipxact:') ||
        head.includes('<spirit:') ||
        head.includes('xmlns:ipxact') ||
        head.includes('xmlns:spirit') ||
        (head.includes('<component') && head.includes('<memoryMaps'))
    ) {
        void vscode.languages.setTextDocumentLanguage(doc, 'ipxact');
    }
}

async function expandMacroAtCursor(
    context: vscode.ExtensionContext,
    arg?: { uri?: string; line?: number; character?: number }
) {
    if (!client) {
        await startServer(context);
    }
    if (!client) {
        return;
    }
    const ed = vscode.window.activeTextEditor;
    const uri = arg?.uri ?? ed?.document.uri.toString();
    const line = arg?.line ?? ed?.selection.active.line ?? 0;
    const character = arg?.character ?? ed?.selection.active.character ?? 0;
    if (!uri) {
        return;
    }
    const res = await client.sendRequest<ExpandMacroResult>('svlang/expandMacro', {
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

    macroDocSeq += 1;
    const virtualUri = vscode.Uri.parse(`${MACRO_SCHEME}:/${res.name}.sv?seq=${macroDocSeq}`);
    macroVirtualDocs.set(virtualUri.toString(), body);
    macroDocEmitter.fire(virtualUri);

    const doc = await vscode.workspace.openTextDocument(virtualUri);
    await vscode.languages.setTextDocumentLanguage(doc, 'systemverilog');
    await vscode.window.showTextDocument(doc, {
        viewColumn: vscode.ViewColumn.Beside,
        preview: true,
        preserveFocus: false
    });
}

async function showRuleExplanation(ruleId?: string) {
    if (!client) {
        return;
    }
    const id =
        ruleId ??
        (await vscode.window.showInputBox({
            title: 'svlang: Explain Lint Rule',
            prompt: 'Enter a rule ID or name (e.g. UVM-OBJ-002, RTL-SYN-001, SVL-CON-024)'
        }))?.trim();
    if (!id) {
        return;
    }
    const res = await client.sendRequest<{ ok?: boolean; error?: string; rule?: string; explanation?: string }>(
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

// ---- Language Server Lifecycle ----

async function startServer(context: vscode.ExtensionContext) {
    const config = vscode.workspace.getConfiguration('svlang');
    const workspaceRoot = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
    const watcher = vscode.workspace.createFileSystemWatcher(
        '**/*.{sv,svh,v,vh,svi,svp,f,F,vc,rdl,ipxact,sdc,upf,cpf}'
    );
    const configWatcher = vscode.workspace.createFileSystemWatcher(
        '**/{.svlang/*,.svlang/generated/*,svlang.json,.svlang-lint/*,svlang_lint_config.py,.svlang-lint.py,.svlang-lint.json,svlang-lint.json}'
    );
    watchers.push(watcher, configWatcher);
    for (const source of [watcher, configWatcher]) {
        const invalidate = () => triageProvider?.markStale();
        watchers.push(source.onDidCreate(invalidate), source.onDidDelete(invalidate), source.onDidChange(invalidate));
    }

    const rawServerPath = getSetting<string>('serverPath', 'navigation.serverPath', 'svlang').trim();
    const serverPath = rawServerPath === 'dv-lsp' || rawServerPath === 'dv-lsp.exe' ? 'svlang' : rawServerPath;
    const exe = resolveExecutable(context, serverPath, 'svlang');
    if (!exe) {
        missing('svlang', 'svlang.serverPath', 'linting and code browsing');
        latestStatus = { state: 'error' };
        updateStatusBar();
        return;
    }

    const lintOpts = collectLintOptions();
    const initializationOptions: Record<string, unknown> = {
        ...lintOpts,
        lint: lintOpts.trigger !== 'off',
        lintTrigger: lintOpts.trigger,
        navigation: getSetting<boolean>('navigation.enable', 'navigation.enable', true),
        codeLens: config.get<boolean>('codeLens.enable', true),
        semanticHighlighting: config.get<boolean>('semanticHighlighting.enable', true),
        libraryPaths: getSetting<string[]>('navigation.libraryPaths', 'navigation.libraryPaths', []),
        exclude: getSetting<string[]>('navigation.exclude', 'navigation.exclude', []),
        useUvmHome: getSetting<boolean>('navigation.useUvmHome', 'navigation.useUvmHome', true)
    };

    const base = path.basename(exe).toLowerCase();
    const args = base === 'dv-lsp' || base === 'dv-lsp.exe' ? [] : ['lsp'];
    const runExe: Executable = { command: exe, args, options: { env: process.env, cwd: workspaceRoot } };
    const serverOptions: ServerOptions = { run: runExe, debug: runExe };
    const clientOptions: LanguageClientOptions = {
        documentSelector,
        synchronize: { fileEvents: [watcher, configWatcher] },
        initializationOptions,
        middleware: {
            provideCodeActions: async (document, range, context, token, next) => {
                const actions = await next(document, range, context, token);
                if (token.isCancellationRequested || !isSvSourceDocument(document)) {
                    return actions;
                }
                return mergeQuickFixes(actions ?? [], document, context);
            },
            provideHover: async (document, position, token, next) => {
                const hover = await next(document, position, token);
                if (!hover) {
                    return hover;
                }
                hover.contents = hover.contents.map(item => {
                    if (item instanceof vscode.MarkdownString) {
                        const ms = new vscode.MarkdownString(item.value, true);
                        ms.isTrusted = true;
                        ms.supportThemeIcons = true;
                        ms.supportHtml = true;
                        return ms;
                    }
                    const val =
                        typeof item === 'string' ? item : `\`\`\`${item.language}\n${item.value}\n\`\`\``;
                    const ms = new vscode.MarkdownString(val, true);
                    ms.isTrusted = true;
                    ms.supportThemeIcons = true;
                    ms.supportHtml = true;
                    return ms;
                });
                return hover;
            }
        }
    };

    client = new LanguageClient('svlang', 'svlang', serverOptions, clientOptions);
    client.onNotification('svlang/status', (st: ServerStatus) => {
        const wasIndexing = latestStatus.state === 'indexing';
        latestStatus = { ...latestStatus, ...st };
        updateStatusBar();
        if (wasIndexing && st.state !== 'indexing') {
            void refreshProjectInfo(Boolean(projectTreeView?.visible));
            if (rtlTreeView?.visible) {
                rtlProvider?.refresh();
            }
            if (uvmTreeView?.visible) {
                uvmProvider?.refresh();
            }
        }
    });

    try {
        await client.start();
        const snap = await client.sendRequest<ServerStatus>('svlang/status', {});
        if (snap) {
            latestStatus = { ...latestStatus, ...snap };
        }
        await refreshProjectInfo(Boolean(projectTreeView?.visible));
        updateStatusBar();
        if (rtlTreeView?.visible) {
            rtlProvider?.refresh();
        }
        if (uvmTreeView?.visible) {
            uvmProvider?.refresh();
        }
        await refreshAllVisibleInactiveRegions();
    } catch (err) {
        vscode.window.showErrorMessage(`svlang: could not start ${exe}: ${err}`);
        latestStatus = { state: 'error' };
        updateStatusBar();
    }
}

async function stopServer() {
    for (const w of watchers.splice(0)) {
        w.dispose();
    }
    if (client) {
        const c = client;
        client = undefined;
        await c.stop().catch(() => undefined);
    }
}

export function deactivate(): Thenable<void> | undefined {
    return stopServer();
}

function activeSvUriString(): string {
    const activeEd = vscode.window.activeTextEditor;
    if (activeEd && isSvDocument(activeEd.document)) {
        return activeEd.document.uri.toString();
    }
    return lastActiveSvUri ?? '';
}

async function refreshProjectInfo(refreshTree: boolean) {
    if (!client) {
        return;
    }
    try {
        const request = ++projectInfoRequest;
        const info = await client.sendRequest<ProjectInfo>('svlang/projectInfo', {
            activeUri: activeSvUriString()
        });
        if (info && request === projectInfoRequest) {
            triageProvider?.selectProject(info.root);
            latestProject = info;
            updateProjectStatusBar();
            if (refreshTree) {
                projectProvider?.refresh();
            }
        }
    } catch {
        // Ignore transient requests during restart.
    }
}

// ---- Settings & Live Reconfiguration ----

function getSetting<T>(key: string, legacyKey: string, fallback: T): T {
    const primary = vscode.workspace.getConfiguration('svlang');
    const legacy = vscode.workspace.getConfiguration('svlang-lint');
    const inspected = primary.inspect<T>(key);
    if (
        inspected?.workspaceFolderValue !== undefined ||
        inspected?.workspaceValue !== undefined ||
        inspected?.globalValue !== undefined
    ) {
        return primary.get<T>(key, fallback);
    }
    const leg = legacy.inspect<T>(legacyKey);
    if (
        leg?.workspaceFolderValue !== undefined ||
        leg?.workspaceValue !== undefined ||
        leg?.globalValue !== undefined
    ) {
        return legacy.get<T>(legacyKey, fallback);
    }
    return primary.get<T>(key, fallback);
}

function effectiveTrigger(): 'onType' | 'onSave' | 'off' {
    const enabled = getSetting<boolean>('enable', 'enable', true);
    if (!enabled) {
        return 'off';
    }
    const raw = vscode.workspace.getConfiguration('svlang').get<string>('lint.trigger', 'off');
    if (raw === 'onType' || raw === 'onSave') {
        return raw;
    }
    return 'off';
}

function collectLintOptions() {
    const cfg = vscode.workspace.getConfiguration('svlang');
    const enabled = getSetting<boolean>('enable', 'enable', true);
    return {
        trigger: effectiveTrigger(),
        syntaxDiagnostics: enabled && cfg.get<boolean>('diagnostics.syntaxAndSemantics', true),
        codeLens: cfg.get<boolean>('codeLens.enable', true),
        preset: getSetting<string>('preset', 'preset', '').trim(),
        configPath: cfg.get<string>('lint.configPath', '').trim(),
        configPreference: cfg.get<string>('lint.configPreference', 'filesystemFirst'),
        requireConfig: cfg.get<boolean>('lint.requireConfig', false),
        select: cfg.get<string[]>('lint.select', []),
        ignore: cfg.get<string[]>('lint.ignore', []),
        filelists: cfg.get<string[]>('compile.filelists', []),
        defines: cfg.get<string[]>('compile.defines', []),
        includeDirs: cfg.get<string[]>('compile.includeDirs', []),
        target: cfg.get<string>('target', '').trim()
    };
}

async function pushLiveLintOptions() {
    if (!client) {
        return;
    }
    const opts = collectLintOptions();
    await client.sendRequest('svlang/setLintOptions', opts).catch(() => undefined);
    const snap = await client.sendRequest<ServerStatus>('svlang/status', {}).catch(() => undefined);
    if (snap) {
        latestStatus = { ...latestStatus, ...snap };
    }
    updateStatusBar();
}

function configTarget(): vscode.ConfigurationTarget {
    return vscode.workspace.workspaceFolders?.length
        ? vscode.ConfigurationTarget.Workspace
        : vscode.ConfigurationTarget.Global;
}

async function syncExtraExtensions() {
    const cfg = vscode.workspace.getConfiguration('svlang');
    const extras = cfg.get<string[]>('files.extraExtensions', []);
    if (!extras.length) {
        return;
    }
    const filesCfg = vscode.workspace.getConfiguration('files');
    const assoc = { ...(filesCfg.get<Record<string, string>>('associations') ?? {}) };
    let changed = false;
    for (const raw of extras) {
        const ext = raw.trim();
        if (!ext) {
            continue;
        }
        const pat = ext.startsWith('*.') ? ext : ext.startsWith('.') ? `*${ext}` : `*.${ext}`;
        if (assoc[pat] !== 'systemverilog') {
            assoc[pat] = 'systemverilog';
            changed = true;
        }
    }
    if (changed) {
        await filesCfg.update('associations', assoc, configTarget());
    }
}

// ---- Dual Status Bar (Project Pill + Linter Pill) ----

function isSvSourceDocument(doc: vscode.TextDocument | undefined): boolean {
    return Boolean(doc && (doc.languageId === 'systemverilog' || doc.languageId === 'verilog'));
}

function isSvDocument(doc: vscode.TextDocument | undefined): boolean {
    if (!doc) {
        return false;
    }
    if (SV_LANGUAGES.has(doc.languageId)) {
        return true;
    }
    const base = path.basename(doc.fileName);
    return (
        base === 'svlang.json' ||
        base === 'svlang_lint_config.py' ||
        base === 'svlang-lint.json' ||
        base === '.svlang-lint.json' ||
        doc.fileName.includes(`${path.sep}.svlang${path.sep}`) ||
        doc.fileName.includes(`${path.sep}.svlang-lint${path.sep}`)
    );
}

function updateStatusBarVisibility() {
    if (!statusBar || !projectStatusBar) {
        return;
    }
    const mode = vscode.workspace.getConfiguration('svlang').get<string>('statusBar.show', 'whenSvOpen');
    if (mode === 'never') {
        statusBar.hide();
        projectStatusBar.hide();
        return;
    }
    if (mode === 'always' || isSvDocument(vscode.window.activeTextEditor?.document)) {
        projectStatusBar.show();
        statusBar.show();
    } else {
        projectStatusBar.hide();
        statusBar.hide();
    }
}

function updateProjectStatusBar() {
    if (!projectStatusBar) {
        return;
    }
    const p = latestProject;
    if (!p) {
        projectStatusBar.text = '$(chip) Auto Project';
        projectStatusBar.tooltip = 'Click to configure or materialize svlang project files';
        return;
    }
    const topHint = p.topModules[0]?.name ?? p.uvmTests[0]?.name ?? p.projectName;
    const targetBadge = p.activeTarget ? ` [${p.activeTarget}]` : '';
    if (p.mode === 'config') {
        const icon = p.autoDiscover === false ? '$(lock)' : '$(chip)';
        const cfgBase = p.configPath ? path.basename(p.configPath) : 'project.json';
        projectStatusBar.text = `${icon} ${topHint}${targetBadge} · ${cfgBase}`;
    } else if (p.mode === 'filelist' && p.activeFilelists.length) {
        projectStatusBar.text = `$(chip) ${path.basename(p.activeFilelists[0])}${targetBadge}`;
    } else {
        projectStatusBar.text = `$(chip) ${topHint}${targetBadge} (Auto · ${p.svFiles})`;
    }

    const tip = new vscode.MarkdownString(undefined, true);
    tip.isTrusted = true;
    tip.supportThemeIcons = true;
    tip.appendMarkdown(`**svlang Project** — \`${p.projectName}\`\n\n`);
    tip.appendMarkdown(
        `- **Mode**: \`${p.mode}\`${p.autoDiscover === false ? ' (`auto_discover: false` — locked pre-configured `.svlang`)' : ''} (${p.svFiles} SV files, ${p.includeDirs.length} \`+incdir+\` dirs)\n`
    );
    if (p.activeTarget || p.targets?.length) {
        tip.appendMarkdown(
            `- **Active Target**: \`${p.activeTarget ?? 'auto'}\` (${p.targets?.map(t => t.name).join(', ') || 'default'})\n`
        );
    }
    if (p.activeFilelists.length) {
        tip.appendMarkdown(`- **Active Filelist(s)**: \`${p.activeFilelists.join(', ')}\`\n`);
    }
    if (p.topModules.length) {
        tip.appendMarkdown(`- **Top Modules**: \`${p.topModules.slice(0, 4).map(t => t.name).join(', ')}\`\n`);
    }
    if (p.uvmTests.length) {
        tip.appendMarkdown(`- **UVM Tests**: \`${p.uvmTests.slice(0, 4).map(t => t.name).join(', ')}\`\n`);
    }
    if (p.defines.length) {
        tip.appendMarkdown(`- **Defines**: \`${p.defines.join(', ')}\`\n`);
    }
    tip.appendMarkdown(
        `\n[$(target) Switch Target](command:svlang.selectTarget) · [$(save) Save .svlang/project.json](command:svlang.saveAutoProject) · [$(gear) Project Menu](command:svlang.projectMenu)`
    );
    projectStatusBar.tooltip = tip;
}

function updateStatusBar() {
    updateProjectStatusBar();
    if (!statusBar) {
        return;
    }
    const st = latestStatus.state;
    const errs = latestStatus.errors ?? 0;
    const warns = latestStatus.warnings ?? 0;
    const preset =
        st !== 'syntax' && latestStatus.preset && latestStatus.preset !== 'default'
            ? ` · ${latestStatus.preset}`
            : '';

    const trigger = effectiveTrigger();
    const mode = trigger === 'off' ? 'Lint on demand' : trigger === 'onSave' ? 'Lint on save' : 'Lint on type';
    if (st === 'indexing' || st === 'linting') {
        statusBar.text = `$(sync~spin) svlang`;
        statusBar.backgroundColor = undefined;
    } else if (st === 'error') {
        statusBar.text = `$(error) svlang`;
        statusBar.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
    } else if (st === 'off') {
        statusBar.text = `$(circle-slash) svlang · off`;
        statusBar.backgroundColor = undefined;
    } else if (st === 'standalone') {
        statusBar.text = errs > 0 ? `$(error) svlang · ${errs}` : `$(svlang-logo) svlang · standalone`;
        statusBar.backgroundColor = undefined;
    } else if (errs > 0) {
        statusBar.text = `$(error) svlang · ${errs}${preset}`;
        statusBar.backgroundColor = undefined;
    } else if (warns > 0) {
        statusBar.text = `$(warning) svlang · ${warns}${preset}`;
        statusBar.backgroundColor = undefined;
    } else {
        statusBar.text = `$(svlang-logo) svlang${preset}`;
        statusBar.backgroundColor = undefined;
    }
    if (st === 'syntax' || st === 'ready') {
        statusBar.text += ` · ${mode}`;
    }

    const tip = new vscode.MarkdownString(undefined, true);
    tip.isTrusted = true;
    tip.appendMarkdown(`**svlang** — IEEE 1800-2023 Language Server & 475-Rule Linter\n\n`);
    if (st === 'syntax') {
        tip.appendMarkdown(`- **Mode**: Auto-Browsing + IEEE 1800 Syntax/Semantics (\`auto-lint: off\`)\n`);
    } else {
        tip.appendMarkdown(
            `- **State**: \`${st}\` (trigger: \`${effectiveTrigger()}\`, preset: \`${latestStatus.preset || 'default'}\`)\n`
        );
    }
    tip.appendMarkdown(
        `- **Config**: ${
            latestStatus.hasConfig
                ? `\`${latestStatus.configPath ?? '.svlang-lint/config.json'}\``
                : '_Zero-Config AutoProject_'
        }\n`
    );
    tip.appendMarkdown(
        `\n[Lint Open Files → Problems](command:svlang.lintNow) · [Lint Project → Triage](command:svlang.lintProject) · [Menu](command:svlang.openMenu)`
    );
    statusBar.tooltip = tip;
}

// ---- Inactive Preprocessor (`ifdef) Dimming ----

function ensureInactiveDecoration(): vscode.TextEditorDecorationType {
    const opacity = vscode.workspace.getConfiguration('svlang').get<number>('inactiveRegions.opacity', 0.5);
    if (!inactiveDecoration || currentOpacity !== opacity) {
        inactiveDecoration?.dispose();
        currentOpacity = opacity;
        inactiveDecoration = vscode.window.createTextEditorDecorationType({
            opacity: String(Math.max(0.15, Math.min(1.0, opacity)))
        });
    }
    return inactiveDecoration;
}

function resetInactiveDecoration() {
    inactiveDecoration?.dispose();
    inactiveDecoration = undefined;
    currentOpacity = -1;
}

async function refreshInactiveRegions(editor: vscode.TextEditor) {
    if (!isSvSourceDocument(editor.document)) {
        return;
    }
    const enabled = vscode.workspace.getConfiguration('svlang').get<boolean>('inactiveRegions.enable', true);
    if (!enabled) {
        if (inactiveDecoration) {
            editor.setDecorations(inactiveDecoration, []);
        }
        return;
    }
    if (!client) {
        return;
    }
    const deco = ensureInactiveDecoration();
    try {
        const raw = await client.sendRequest<LspRange[]>('svlang/inactiveRanges', {
            textDocument: { uri: editor.document.uri.toString() }
        });
        const ranges = (raw ?? []).map(
            r => new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character)
        );
        editor.setDecorations(deco, ranges);
    } catch {
        // Ignore transient requests during shutdown/restart.
    }
}

async function refreshAllVisibleInactiveRegions() {
    await Promise.all(vscode.window.visibleTextEditors.map(ed => refreshInactiveRegions(ed)));
}

// ---- Verissimo-Style External Waivers, Rule Docs & Settings Quick-Fixes ----

// A single provider keeps the server's inline waiver behind Explain. Never add
// UI commands to automatic source.fixAll requests.
function mergeQuickFixes(
    serverActions: (vscode.CodeAction | vscode.Command)[],
    document: vscode.TextDocument,
    context: vscode.CodeActionContext
) {
    if (context.only && !context.only.contains(vscode.CodeActionKind.QuickFix)) {
        return serverActions;
    }
    const explanations: vscode.CodeAction[] = [];
    const suppressions: vscode.CodeAction[] = [];
    const seenLineKey = new Set<string>();
    const seenRule = new Set<string>();
    const fileName = path.basename(document.uri.fsPath);

    for (const diag of context.diagnostics) {
        if (diag.source !== 'svlang-lint') {
            continue;
        }
        const code = typeof diag.code === 'object' ? String(diag.code.value) : String(diag.code ?? '');
        if (!code || code === 'CMP-ERR-001' || code === 'CMP-ERR-002' || code === 'SVL-WVR-002') {
            continue;
        }
        const line1 = diag.range.start.line + 1;
        const lineKey = `${code}:${line1}`;

        if (vscode.workspace.workspaceFolders?.length && !seenLineKey.has(lineKey)) {
            seenLineKey.add(lineKey);
            const waiveLine = new vscode.CodeAction(
                `Waive ${code} on line ${line1} in .svlang/waivers.json`,
                vscode.CodeActionKind.QuickFix
            );
            waiveLine.command = {
                command: 'svlang.waiveFindingLine',
                title: waiveLine.title,
                arguments: [code, document.uri.toString(), line1]
            };
            waiveLine.diagnostics = [diag];
            suppressions.push(waiveLine);
        }

        if (seenRule.has(code)) {
            continue;
        }
        seenRule.add(code);

        if (vscode.workspace.workspaceFolders?.length) {
            const waiveFile = new vscode.CodeAction(
                `Waive ${code} for ${fileName} in .svlang/waivers.json`,
                vscode.CodeActionKind.QuickFix
            );
            waiveFile.command = {
                command: 'svlang.waiveRuleFile',
                title: waiveFile.title,
                arguments: [code, document.uri.toString()]
            };
            waiveFile.diagnostics = [diag];
            suppressions.push(waiveFile);

            const wsAction = new vscode.CodeAction(
                `Ignore ${code} in Workspace Settings`,
                vscode.CodeActionKind.QuickFix
            );
            wsAction.command = {
                command: 'svlang.ignoreRuleWorkspace',
                title: wsAction.title,
                arguments: [code]
            };
            wsAction.diagnostics = [diag];
            suppressions.push(wsAction);
        }

        const explainAction = new vscode.CodeAction(
            `Explain ${code} (Open Rule Documentation)`,
            vscode.CodeActionKind.QuickFix
        );
        explainAction.command = {
            command: 'svlang.explainRule',
            title: explainAction.title,
            arguments: [code]
        };
        explainAction.diagnostics = [diag];
        explanations.push(explainAction);

        const userAction = new vscode.CodeAction(
            `Ignore ${code} in User Settings`,
            vscode.CodeActionKind.QuickFix
        );
        userAction.command = {
            command: 'svlang.ignoreRuleUser',
            title: userAction.title,
            arguments: [code]
        };
        userAction.diagnostics = [diag];
        suppressions.push(userAction);
    }
    const repairs = serverActions.filter(action => !action.title.startsWith('Waive '));
    const inlineWaivers = serverActions.filter(action => action.title.startsWith('Waive '));
    return [...repairs, ...explanations, ...inlineWaivers, ...suppressions];
}

async function addIgnoredRule(ruleId: string | undefined, target: vscode.ConfigurationTarget) {
    const id = ruleId ?? (await vscode.window.showInputBox({ prompt: 'Rule ID to ignore (e.g. SVL-STY-104)' }))?.trim();
    if (!id) {
        return;
    }
    const cfg = vscode.workspace.getConfiguration('svlang');
    const existing = cfg.get<string[]>('lint.ignore', []);
    if (!existing.includes(id)) {
        await cfg.update('lint.ignore', [...existing, id], target);
    }
    if (latestStatus.hasConfig && cfg.get<string>('lint.configPreference', 'filesystemFirst') === 'filesystemFirst') {
        const choice = await vscode.window.showInformationMessage(
            `Added ${id} to svlang.lint.ignore. Because a repository config exists, switch configPreference to "editorFirst" if you want VS Code settings to override it.`,
            'Use editorFirst'
        );
        if (choice === 'Use editorFirst') {
            await cfg.update('lint.configPreference', 'editorFirst', target);
        }
    }
}

// ---- Project Config Lookup & Open ----

function findWorkspaceConfigFile(): string | undefined {
    const root = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
    if (!root) {
        return undefined;
    }
    for (const rel of [
        '.svlang/project.json',
        '.svlang/config.py',
        '.svlang/config.json',
        'svlang.json',
        '.svlang-lint/config.py',
        '.svlang-lint/config.json',
        'svlang_lint_config.py',
        '.svlang-lint.py',
        '.svlang-lint.json',
        'svlang-lint.json'
    ]) {
        const full = path.join(root, rel);
        if (fs.existsSync(full)) {
            return full;
        }
    }
    return undefined;
}

async function openActiveConfig() {
    const cfgPath = latestProject?.configPath || latestStatus.configPath || findWorkspaceConfigFile();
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

// ---- Explorer View 1: Project & Compile Order (DVT-Style Compiled Files & Auto-Linked) ----

class ProjectGroupItem extends vscode.TreeItem {
    constructor(
        label: string,
        icon: string,
        public readonly children: vscode.TreeItem[],
        expanded = false
    ) {
        super(
            label,
            children.length
                ? expanded
                    ? vscode.TreeItemCollapsibleState.Expanded
                    : vscode.TreeItemCollapsibleState.Collapsed
                : vscode.TreeItemCollapsibleState.None
        );
        this.iconPath = new vscode.ThemeIcon(icon);
    }
}

class ProjectFilesProvider implements vscode.TreeDataProvider<vscode.TreeItem> {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    refresh() {
        this.emitter.fire();
    }

    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        if (element instanceof ProjectGroupItem) {
            return element.children;
        }
        if (!latestProject && client) {
            await refreshProjectInfo(false);
        }
        const p = latestProject;
        if (!p) {
            const loading = new vscode.TreeItem('Discovering SystemVerilog project...');
            loading.iconPath = new vscode.ThemeIcon('sync~spin');
            return [loading];
        }

        const out: vscode.TreeItem[] = [];
        const modeBanner = new vscode.TreeItem(
            p.mode === 'config'
                ? `${p.autoDiscover === false ? 'Locked ' : ''}Config: ${path.basename(p.configPath ?? 'project.json')}`
                : p.mode === 'filelist'
                    ? `Filelist: ${p.activeFilelists.join(', ')}`
                    : `Auto-Inferred (${p.svFiles} SV files — click Save to export .svlang/)`
        );
        modeBanner.iconPath = new vscode.ThemeIcon(
            p.mode === 'inferred' ? 'sparkle' : p.autoDiscover === false ? 'lock' : 'check'
        );
        modeBanner.command = {
            command: p.mode === 'config' ? 'svlang.openConfig' : 'svlang.projectMenu',
            title: 'Configure Project'
        };
        out.push(modeBanner);

        // 0. Multi-Target RTL / DV Testbenches / FPV Switcher
        if (p.targets?.length) {
            const targetItems = p.targets.map(t => {
                const it = new vscode.TreeItem(t.name, vscode.TreeItemCollapsibleState.None);
                const meta = [t.kind.toUpperCase(), t.top ? `top: ${t.top}` : '', t.active ? 'active' : '']
                    .filter(Boolean)
                    .join(' · ');
                it.description = meta;
                it.iconPath = new vscode.ThemeIcon(
                    t.active ? 'pass' : t.kind === 'rtl' ? 'circuit-board' : t.kind === 'fpv' ? 'verified' : 'beaker'
                );
                it.command = {
                    command: 'svlang.selectTarget',
                    title: 'Activate Target',
                    arguments: [t.name]
                };
                return it;
            });
            out.push(new ProjectGroupItem(`Targets (${targetItems.length})`, 'target', targetItems, true));
        }

        // 1. Tops & UVM Tests
        if (p.topModules.length || p.uvmTests.length) {
            const topItems: vscode.TreeItem[] = [];
            for (const m of p.topModules) {
                const it = new vscode.TreeItem(m.name, vscode.TreeItemCollapsibleState.None);
                it.description = 'top module';
                it.iconPath = new vscode.ThemeIcon('chip');
                if (m.uri && m.range) {
                    it.command = openRangeCmd(m.uri, m.range, 'Go to Top Module');
                }
                topItems.push(it);
            }
            for (const t of p.uvmTests) {
                const it = new vscode.TreeItem(t.name, vscode.TreeItemCollapsibleState.None);
                it.description = 'uvm_test';
                it.iconPath = new vscode.ThemeIcon('beaker');
                if (t.uri && t.range) {
                    it.command = openRangeCmd(t.uri, t.range, 'Go to UVM Test');
                }
                topItems.push(it);
            }
            out.push(
                new ProjectGroupItem(
                    `Tops & UVM Tests (${topItems.length})`,
                    'symbol-event',
                    topItems,
                    true
                )
            );
        }

        // 2. Compile Order
        const compileItems = p.compileOrder.map((cu, idx) => {
            const it = new vscode.TreeItem(`${idx + 1}. ${cu.relPath}`, vscode.TreeItemCollapsibleState.None);
            it.description = cu.kind;
            it.iconPath = new vscode.ThemeIcon(
                cu.kind === 'package'
                    ? 'package'
                    : cu.kind === 'interface'
                        ? 'plug'
                        : cu.kind === 'library'
                            ? 'library'
                            : 'file-code'
            );
            it.command = {
                command: 'vscode.open',
                title: 'Open Source File',
                arguments: [vscode.Uri.parse(cu.uri)]
            };
            return it;
        });
        out.push(new ProjectGroupItem(`Compile Order (${compileItems.length})`, 'list-ordered', compileItems, false));

        // 3. Include Directories (+incdir+)
        if (p.includeDirs.length) {
            const incItems = p.includeDirs.map(inc => {
                const it = new vscode.TreeItem(inc.relPath, vscode.TreeItemCollapsibleState.None);
                it.description = '+incdir+';
                it.iconPath = new vscode.ThemeIcon('folder');
                it.tooltip = inc.path;
                return it;
            });
            out.push(new ProjectGroupItem(`Include Dirs (${incItems.length})`, 'folder-library', incItems, false));
        }

        // 4. Discovered .f Filelists
        if (p.discoveredFilelists.length) {
            const flItems = p.discoveredFilelists.map(fl => {
                const it = new vscode.TreeItem(fl.relPath, vscode.TreeItemCollapsibleState.None);
                it.description = fl.active ? 'active' : undefined;
                it.iconPath = new vscode.ThemeIcon(fl.active ? 'pass' : 'file-text');
                it.command = {
                    command: 'vscode.open',
                    title: 'Open Filelist',
                    arguments: [vscode.Uri.parse(fl.uri)]
                };
                return it;
            });
            out.push(new ProjectGroupItem(`Filelists (${flItems.length})`, 'files', flItems, false));
        }

        // 5. Hardware Collaterals (SystemRDL, IP-XACT, SDC, UPF/CPF)
        if (p.collaterals) {
            const colItems: vscode.TreeItem[] = [];
            const pushCols = (entries: ProjectDirEntry[] | undefined, badge: string, icon: string) => {
                for (const c of entries ?? []) {
                    const it = new vscode.TreeItem(c.relPath, vscode.TreeItemCollapsibleState.None);
                    it.description = badge;
                    it.iconPath = new vscode.ThemeIcon(icon);
                    it.command = {
                        command: 'vscode.open',
                        title: `Open ${badge} File`,
                        arguments: [vscode.Uri.parse(c.uri)]
                    };
                    colItems.push(it);
                }
            };
            pushCols(p.collaterals.rdl, 'SystemRDL', 'table');
            pushCols(p.collaterals.ipxact, 'IP-XACT', 'file-code');
            pushCols(p.collaterals.sdc, 'SDC', 'watch');
            pushCols(p.collaterals.upf, 'UPF/CPF', 'zap');
            if (colItems.length) {
                out.push(
                    new ProjectGroupItem(`Hardware Collaterals (${colItems.length})`, 'circuit-board', colItems, true)
                );
            }
        }

        // 6. Auto-Linked External Libraries ($UVM_HOME)
        if (p.autoLinkedLibraries.length) {
            const libItems = p.autoLinkedLibraries.map(lib => {
                const it = new vscode.TreeItem(lib.label, vscode.TreeItemCollapsibleState.None);
                it.description = `${lib.fileCount} files · ${lib.path}`;
                it.iconPath = new vscode.ThemeIcon('library');
                it.tooltip = lib.path;
                return it;
            });
            out.push(new ProjectGroupItem(`Auto-Linked Libraries (${libItems.length})`, 'library', libItems, false));
        }

        return out;
    }
}

function openRangeCmd(uriStr: string, r: LspRange, title: string): vscode.Command {
    return {
        command: 'vscode.open',
        title,
        arguments: [
            vscode.Uri.parse(uriStr),
            { selection: new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character) }
        ]
    };
}

// ---- Explorer View 2: RTL Hierarchy ----

class RtlTreeItem extends vscode.TreeItem {
    constructor(
        public readonly node: RtlNode,
        public readonly ancestors: string[]
    ) {
        const isRoot = ancestors.length <= 1 && node.instanceName === node.moduleName;
        const label = isRoot ? node.moduleName : `${node.instanceName} : ${node.moduleName}`;
        const expandable = Boolean(node.hasChildren ?? node.children?.length);
        super(
            label,
            expandable
                ? vscode.TreeItemCollapsibleState.Collapsed
                : vscode.TreeItemCollapsibleState.None
        );
        this.description = isRoot ? node.kind : undefined;
        this.iconPath = new vscode.ThemeIcon(node.kind === 'interface' ? 'plug' : isRoot ? 'chip' : 'symbol-module');
        const targetUri = isRoot ? node.definitionUri : node.uri;
        const r = isRoot ? node.definitionRange : node.range;
        this.command = openRangeCmd(targetUri, r, 'Go to Module / Instance');
        this.tooltip = `${node.kind} ${node.moduleName}`;
    }
}

class RtlHierarchyProvider implements vscode.TreeDataProvider<vscode.TreeItem> {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    refresh() {
        this.emitter.fire();
    }

    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        if (!client) {
            return [];
        }
        if (element instanceof RtlTreeItem) {
            if (element.node.children?.length) {
                return element.node.children.map(c => new RtlTreeItem(c, [...element.ancestors, c.moduleName]));
            }
            if (!element.node.hasChildren) {
                return [];
            }
            try {
                const res = await client.sendRequest<{ children: RtlNode[] }>('svlang/rtlHierarchy', {
                    moduleName: element.node.moduleName,
                    activeUri: element.node.definitionUri,
                    ancestors: element.ancestors
                });
                return (res?.children ?? []).map(c => new RtlTreeItem(c, [...element.ancestors, c.moduleName]));
            } catch {
                return [];
            }
        }
        try {
            const res = await client.sendRequest<{ roots: RtlNode[] }>('svlang/rtlHierarchy', {
                activeUri: activeSvUriString()
            });
            const roots = res?.roots ?? [];
            if (!roots.length) {
                const empty = new vscode.TreeItem(
                    latestStatus.state === 'indexing'
                        ? 'Indexing workspace RTL modules...'
                        : 'No RTL modules indexed in workspace'
                );
                empty.iconPath = new vscode.ThemeIcon(latestStatus.state === 'indexing' ? 'sync~spin' : 'info');
                return [empty];
            }
            return roots.map(r => new RtlTreeItem(r, [r.moduleName]));
        } catch {
            return [];
        }
    }
}

// ---- Explorer View 3: UVM Testbench Hierarchy ----

function uvmRoleIcon(role: string): string {
    switch (role) {
        case 'uvm_test':
            return 'beaker';
        case 'uvm_env':
            return 'layers';
        case 'uvm_agent':
            return 'organization';
        case 'uvm_driver':
            return 'play-circle';
        case 'uvm_monitor':
            return 'eye';
        case 'uvm_sequencer':
            return 'list-ordered';
        case 'uvm_scoreboard':
            return 'checklist';
        case 'uvm_reg_block':
            return 'table';
        default:
            return 'symbol-class';
    }
}

class UvmTreeItem extends vscode.TreeItem {
    constructor(
        public readonly node: UvmNode,
        isRoot: boolean
    ) {
        const label =
            isRoot && node.instanceName === node.className
                ? node.className
                : `${node.instanceName} : ${node.className}`;
        super(
            label,
            node.children?.length
                ? vscode.TreeItemCollapsibleState.Expanded
                : vscode.TreeItemCollapsibleState.None
        );
        this.description = node.role;
        this.iconPath = new vscode.ThemeIcon(uvmRoleIcon(node.role));
        this.command = openRangeCmd(
            isRoot ? node.definitionUri : node.uri,
            isRoot ? node.definitionRange : node.range,
            'Go to UVM Component'
        );
        this.tooltip = `${node.role} ${node.className}`;
    }
}

class UvmHierarchyProvider implements vscode.TreeDataProvider<vscode.TreeItem> {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    refresh() {
        this.emitter.fire();
    }

    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        if (element instanceof UvmTreeItem) {
            return (element.node.children ?? []).map(c => new UvmTreeItem(c, false));
        }
        if (!client) {
            return [];
        }
        try {
            const res = await client.sendRequest<{ roots: UvmNode[] }>('svlang/uvmHierarchy', {
                activeUri: activeSvUriString()
            });
            const roots = res?.roots ?? [];
            if (!roots.length) {
                const empty = new vscode.TreeItem(
                    latestStatus.state === 'indexing'
                        ? 'Indexing UVM testbench classes...'
                        : 'No UVM components indexed in workspace'
                );
                empty.iconPath = new vscode.ThemeIcon(latestStatus.state === 'indexing' ? 'sync~spin' : 'info');
                return [empty];
            }
            return roots.map(r => new UvmTreeItem(r, true));
        } catch {
            return [];
        }
    }
}

// ---- Explorer View 4: Signal Trace ----

class TraceGroupItem extends vscode.TreeItem {
    constructor(
        label: string,
        icon: string,
        public readonly hits: TraceHit[]
    ) {
        super(
            `${label} (${hits.length})`,
            hits.length ? vscode.TreeItemCollapsibleState.Expanded : vscode.TreeItemCollapsibleState.Collapsed
        );
        this.iconPath = new vscode.ThemeIcon(icon);
    }
}

class TraceHitItem extends vscode.TreeItem {
    constructor(hit: TraceHit) {
        super(`${hit.fileName}:${hit.line}`, vscode.TreeItemCollapsibleState.None);
        this.description = hit.lineText;
        this.tooltip = `${hit.container ? `${hit.container} — ` : ''}${hit.lineText}`;
        this.iconPath = new vscode.ThemeIcon(
            hit.kind === 'driver' || hit.kind === 'initializer'
                ? 'arrow-right'
                : hit.kind === 'declaration'
                    ? 'symbol-variable'
                    : 'arrow-left'
        );
        this.command = openRangeCmd(hit.uri, hit.range, 'Jump to Reference');
    }
}

class SignalTraceProvider implements vscode.TreeDataProvider<vscode.TreeItem> {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;
    private current?: TraceResult;

    setTrace(trace: TraceResult | undefined) {
        this.current = trace;
        this.emitter.fire();
    }

    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    getChildren(element?: vscode.TreeItem): vscode.TreeItem[] {
        if (element instanceof TraceGroupItem) {
            return element.hits.map(h => new TraceHitItem(h));
        }
        if (!this.current) {
            const hint = new vscode.TreeItem('Right-click a signal -> Trace Signal Drivers & Loads');
            hint.iconPath = new vscode.ThemeIcon('search');
            return [hint];
        }
        const header = new vscode.TreeItem(
            `${this.current.symbol.name} (${this.current.symbol.kind})`,
            vscode.TreeItemCollapsibleState.None
        );
        header.description = this.current.symbol.detail;
        header.iconPath = new vscode.ThemeIcon('symbol-field');
        header.command = openRangeCmd(this.current.symbol.uri, this.current.symbol.range, 'Go to Declaration');
        return [
            header,
            new TraceGroupItem('Drivers / Writes', 'arrow-right', this.current.drivers),
            new TraceGroupItem('Loads / Reads', 'arrow-left', this.current.loads),
            new TraceGroupItem('Declarations', 'symbol-variable', this.current.declarations)
        ];
    }
}

async function traceSignalAtCursor(arg?: { uri?: string; line?: number; character?: number }) {
    if (!client) {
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
        const res = await client.sendRequest<TraceResult | null>('svlang/traceSignal', {
            textDocument: { uri },
            position: { line, character }
        });
        if (!res) {
            vscode.window.showInformationMessage(
                'Place the cursor on a signal, port, variable, or class property to trace.'
            );
            return;
        }
        traceProvider?.setTrace(res);
        await vscode.commands.executeCommand('svlang.signalTrace.focus');
    } catch (err) {
        vscode.window.showWarningMessage(`svlang signal trace failed: ${err}`);
    }
}

// ---- Explorer View 5: Verissimo-Style Lint Triage (Domain -> Rule -> Findings) ----

class TriageDomainItem extends vscode.TreeItem {
    constructor(public readonly dom: TriageDomain) {
        super(`${dom.domain} (${dom.count})`, vscode.TreeItemCollapsibleState.Expanded);
        this.iconPath = new vscode.ThemeIcon(dom.domain === 'CMP' ? 'error' : 'folder-active');
    }
}

class TriageRuleItem extends vscode.TreeItem {
    constructor(public readonly rule: TriageRule) {
        super(`${rule.rule} · ${rule.name}`, vscode.TreeItemCollapsibleState.Collapsed);
        this.description = `${rule.count}${rule.fixable ? ` (${rule.fixable} auto-fixable)` : ''}`;
        const severity = rule.severity.toLowerCase();
        this.iconPath = new vscode.ThemeIcon(severity === 'error' ? 'error' : severity === 'info' ? 'info' : 'warning');
        this.tooltip = `${rule.rule} (${rule.name}) — ${rule.count} finding(s)`;
    }
}

class TriageHitItem extends vscode.TreeItem {
    constructor(
        ruleId: string,
        hit: TriageHit
    ) {
        super(`${hit.fileName}:${hit.line}`, vscode.TreeItemCollapsibleState.None);
        this.description = hit.message;
        this.tooltip = `[${ruleId}] ${hit.fileName}:${hit.line}:${hit.column} — ${hit.message}`;
        this.iconPath = new vscode.ThemeIcon(hit.fixable ? 'lightbulb-autofix' : 'go-to-file');
        this.command = openRangeCmd(hit.uri, hit.range, 'Jump to Finding');
    }
}

class LintTriageProvider implements vscode.TreeDataProvider<vscode.TreeItem> {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;
    private current?: LintProjectResult;
    private completedAt = '';
    private stale = false;
    private unsaved = false;
    revision = 0;
    auditPreset?: string;
    private activeRoot?: string;

    selectProject(root?: string) {
        if (this.current && (this.current.root ?? this.activeRoot) !== root) {
            this.current = undefined;
            this.auditPreset = undefined;
            this.emitter.fire();
        }
        this.activeRoot = root;
    }

    markStale() {
        this.revision++;
        if (this.current && (!this.stale || this.unsaved)) {
            this.stale = true;
            this.unsaved = false;
            this.emitter.fire();
        }
    }

    setResult(res: LintProjectResult, auditPreset?: string, revision = this.revision) {
        // Discard late replies after switching projects in an umbrella workspace.
        if (res.root && this.activeRoot && res.root !== this.activeRoot) {
            return;
        }
        this.current = res;
        this.auditPreset = auditPreset;
        this.completedAt = new Date().toLocaleTimeString();
        // An editor overlay may differ from what teammates and CI read on disk.
        this.unsaved = vscode.workspace.textDocuments.some(doc => {
            if (!doc.isDirty || doc.uri.scheme !== 'file' || !isSvDocument(doc)) {
                return false;
            }
            const rel = path.relative(res.root ?? this.activeRoot ?? '', doc.uri.fsPath);
            return !res.root && !this.activeRoot || (!path.isAbsolute(rel) && rel !== '..' && !rel.startsWith('..' + path.sep));
        });
        this.stale = this.unsaved || revision !== this.revision;
        this.emitter.fire();
    }

    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    getChildren(element?: vscode.TreeItem): vscode.TreeItem[] {
        if (element instanceof TriageDomainItem) {
            return element.dom.rules.map(r => new TriageRuleItem(r));
        }
        if (element instanceof TriageRuleItem) {
            const { rule, hits, count } = element.rule;
            const rows: vscode.TreeItem[] = hits.map(h => new TriageHitItem(rule, h));
            if (hits.length < count) {
                rows.push(new vscode.TreeItem(`Showing ${hits.length} of ${count} findings`));
            }
            return rows;
        }
        if (!this.current) {
            const runItem = new vscode.TreeItem('Click ▶ to audit entire project by Domain & Rule');
            runItem.iconPath = new vscode.ThemeIcon('play');
            runItem.command = { command: 'svlang.lintProject', title: 'Lint Entire Project' };
            return [runItem];
        }
        const { errors, warnings, infos, filesChecked, filesWithFindings, waived, target, domains } = this.current;
        const scope = target || (this.current.root && path.basename(this.current.root)) || 'Project';
        const staleLabel = this.unsaved ? 'Unsaved edits · Save and rerun' : 'Changed since scan · Rerun';
        const run = new vscode.TreeItem(this.stale ? staleLabel : `${scope} · Rerun`);
        run.iconPath = new vscode.ThemeIcon(this.stale ? 'history' : 'refresh');
        run.description = [this.stale ? scope : '', this.auditPreset, this.completedAt].filter(Boolean).join(' · ');
        run.command = { command: 'svlang.rerunProjectLint', title: 'Rerun project lint' };
        run.tooltip = this.current.root;
        const count = (n: number, noun: string) => `${n} ${noun}${n === 1 ? '' : 's'}`;
        const summary = new vscode.TreeItem(
            `${count(errors, 'error')} · ${count(warnings, 'warning')}${infos ? ` · ${infos} info` : ''}`
        );
        summary.description = waived ? `${waived} waived/baselined` : undefined;
        summary.iconPath = new vscode.ThemeIcon(
            errors ? 'error' : warnings ? 'warning' : infos || this.stale || !filesChecked ? 'info' : 'pass'
        );
        // Older external servers only count files that have findings.
        const coverage = new vscode.TreeItem(
            filesWithFindings === undefined
                ? `${count(filesChecked, 'file')} with findings`
                : !filesChecked ? 'No files checked' : `${count(filesChecked, 'file')} checked · ${filesWithFindings} with findings`
        );
        return [run, coverage, summary, ...domains.map(d => new TriageDomainItem(d))];
    }
}

// ---- Binary Discovery ----

function missing(binary: string, setting: string, what: string) {
    if (warned.has(binary)) {
        return;
    }
    warned.add(binary);
    vscode.window
        .showWarningMessage(
            `svlang: \`${binary}\` was not found, so ${what} is off. Install \`svlang\` or set ${setting}.`,
            'Open Settings'
        )
        .then(choice => {
            if (choice) {
                void vscode.commands.executeCommand('workbench.action.openSettings', setting);
            }
        });
}

function resolveExecutable(context: vscode.ExtensionContext, configured: string, name: string): string | undefined {
    const isWin = process.platform === 'win32';
    const exe = isWin ? `${name}.exe` : name;
    if (configured && configured !== name && configured !== exe) {
        const expanded = configured.replace(/^~(?=[/\\]|$)/, os.homedir());
        const abs = path.isAbsolute(expanded)
            ? expanded
            : path.join(vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? '', expanded);
        if (isExecutable(abs)) {
            return abs;
        }
        if (isWin && !abs.toLowerCase().endsWith('.exe') && isExecutable(`${abs}.exe`)) {
            return `${abs}.exe`;
        }
        return onPath(expanded);
    }
    const bundled = context.asAbsolutePath(path.join('bin', `${process.platform}-${process.arch}`, exe));
    if (isExecutable(bundled)) {
        return bundled;
    }
    return onPath(exe);
}

function isExecutable(p: string): boolean {
    try {
        fs.accessSync(p, fs.constants.X_OK);
        return fs.statSync(p).isFile();
    } catch {
        return false;
    }
}

function onPath(exe: string): string | undefined {
    const isWin = process.platform === 'win32';
    const candidates = isWin && !exe.toLowerCase().endsWith('.exe') ? [exe, `${exe}.exe`] : [exe];
    for (const dir of (process.env.PATH ?? '').split(path.delimiter)) {
        if (!dir) {
            continue;
        }
        for (const cand of candidates) {
            const full = path.join(dir, cand);
            if (isExecutable(full)) {
                return full;
            }
        }
    }
    return undefined;
}
