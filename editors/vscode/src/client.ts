/**
 * LSP client lifecycle, shared extension runtime state, virtual macro document
 * store, and inactive preprocessor region (`ifdef) decoration management.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import {
    Executable,
    LanguageClient,
    LanguageClientOptions,
    ServerOptions
} from 'vscode-languageclient/node';
import { resolveExecutable, warnMissingBinary } from './binary';
import { collectLintOptions, getSetting, isSvDocument, isSvSourceDocument } from './config';
import { mergeQuickFixes } from './quickFixes';
import { StatusBarController } from './statusBar';
import {
    DOCUMENT_SELECTOR,
    HOVER_TRUSTED_COMMANDS,
    LspRange,
    MACRO_SCHEME,
    ProjectInfo,
    ServerStatus
} from './types';
import {
    LintTriageProvider,
    ProjectFilesProvider,
    RtlHierarchyProvider,
    SignalTraceProvider,
    UvmHierarchyProvider
} from './views';

/** Bundle of initialized UI controllers owned by the active extension session. */
export interface ExtensionUiRefs {
    statusBar: StatusBarController;
    projectProvider: ProjectFilesProvider;
    projectTreeView: vscode.TreeView<vscode.TreeItem>;
    rtlProvider: RtlHierarchyProvider;
    rtlTreeView: vscode.TreeView<vscode.TreeItem>;
    uvmProvider: UvmHierarchyProvider;
    uvmTreeView: vscode.TreeView<vscode.TreeItem>;
    traceProvider: SignalTraceProvider;
    triageProvider: LintTriageProvider;
    triageTreeView: vscode.TreeView<vscode.TreeItem>;
}

let client: LanguageClient | undefined;
let ui: ExtensionUiRefs | undefined;
let inactiveDecoration: vscode.TextEditorDecorationType | undefined;
let currentOpacity = -1;
let latestStatus: ServerStatus = { state: 'syntax', trigger: 'off', preset: 'default' };
let latestProject: ProjectInfo | undefined;
let projectInfoRequest = 0;
let lastActiveSvUri: string | undefined;

const watchers: vscode.Disposable[] = [];
const macroVirtualDocs = new Map<string, string>();
let macroDocEmitter: vscode.EventEmitter<vscode.Uri> | undefined;
let macroDocSeq = 0;

/**
 * Bind initialized tree providers and status bar controllers to the client module.
 *
 * @param refs - Active UI controllers created during `activate()`.
 */
export function bindUiRefs(refs: ExtensionUiRefs): void {
    ui = refs;
}

/** Return the active UI controller bundle, if initialized. */
export function getUiRefs(): ExtensionUiRefs | undefined {
    return ui;
}

/** Return the active LSP client instance, if started. */
export function getClient(): LanguageClient | undefined {
    return client;
}

/**
 * Override the active LSP client reference (used by unit tests).
 *
 * @param next - Mock or real {@link LanguageClient} instance.
 */
export function setClient(next: LanguageClient | undefined): void {
    client = next;
}

/** Return the latest server status snapshot. */
export function getLatestStatus(): ServerStatus {
    return latestStatus;
}

/**
 * Merge partial status updates and refresh the status bar immediately.
 *
 * @param patch - Partial status fields to apply.
 */
export function patchLatestStatus(patch: Partial<ServerStatus>): void {
    latestStatus = { ...latestStatus, ...patch };
    ui?.statusBar.updateStatus(latestStatus, latestProject);
}

/** Return the latest `svlang/projectInfo` payload, if fetched. */
export function getLatestProject(): ProjectInfo | undefined {
    return latestProject;
}

/**
 * Record the URI of the most recently focused SystemVerilog document.
 *
 * @param uri - Stringified document URI.
 */
export function setLastActiveSvUri(uri: string | undefined): void {
    lastActiveSvUri = uri;
}

/** Return the last recorded active SystemVerilog document URI. */
export function getLastActiveSvUri(): string | undefined {
    return lastActiveSvUri;
}

/**
 * Return the URI string of the currently active SystemVerilog editor, or the
 * last focused SystemVerilog document if another pane currently has focus.
 *
 * @returns Stringified document URI, or `""` if none has been seen.
 */
export function activeSvUriString(): string {
    const activeEd = vscode.window.activeTextEditor;
    if (activeEd && isSvDocument(activeEd.document)) {
        return activeEd.document.uri.toString();
    }
    return lastActiveSvUri ?? '';
}

/**
 * Create (or return) the shared virtual macro document change emitter.
 *
 * @returns Active `vscode.EventEmitter<vscode.Uri>`.
 */
export function getMacroDocEmitter(): vscode.EventEmitter<vscode.Uri> {
    if (!macroDocEmitter) {
        macroDocEmitter = new vscode.EventEmitter<vscode.Uri>();
    }
    return macroDocEmitter;
}

/**
 * Store an expanded macro body under a unique `svlang-macro:` virtual URI.
 *
 * @param name - Macro identifier used in the virtual document filename.
 * @param body - Rendered SystemVerilog expansion content.
 * @returns Virtual `vscode.Uri` backed by the in-memory store.
 */
export function registerMacroDoc(name: string, body: string): vscode.Uri {
    macroDocSeq += 1;
    const virtualUri = vscode.Uri.parse(`${MACRO_SCHEME}:/${name}.sv?seq=${macroDocSeq}`);
    macroVirtualDocs.set(virtualUri.toString(), body);
    getMacroDocEmitter().fire(virtualUri);
    return virtualUri;
}

/**
 * Read a stored virtual macro expansion document body.
 *
 * @param uri - Virtual document URI.
 * @returns Stored document content, or `""` if evicted/unknown.
 */
export function readMacroDoc(uri: vscode.Uri): string {
    return macroVirtualDocs.get(uri.toString()) ?? '';
}

/**
 * Evict a closed `svlang-macro:` virtual document from memory.
 *
 * @param uriStr - Stringified URI of the closed virtual document.
 * @returns `true` if an entry was removed.
 */
export function evictMacroDoc(uriStr: string): boolean {
    return macroVirtualDocs.delete(uriStr);
}

/** Return the current count of cached virtual macro documents (useful for tests). */
export function macroDocCount(): number {
    return macroVirtualDocs.size;
}

/**
 * Transform an LSP hover response so markdown command links are trusted only
 * for the explicit {@link HOVER_TRUSTED_COMMANDS} allowlist.
 *
 * @param hover - Hover object returned by the language server.
 * @returns Hover with scoped `isTrusted` on all markdown contents.
 */
export function scopeHoverTrust(hover: vscode.Hover): vscode.Hover {
    const trustedCommands = { enabledCommands: [...HOVER_TRUSTED_COMMANDS] };
    hover.contents = hover.contents.map(item => {
        if (item instanceof vscode.MarkdownString) {
            const ms = new vscode.MarkdownString(item.value, true);
            ms.isTrusted = trustedCommands;
            ms.supportThemeIcons = true;
            ms.supportHtml = true;
            return ms;
        }
        const val =
            typeof item === 'string' ? item : `\`\`\`${item.language}\n${item.value}\n\`\`\``;
        const ms = new vscode.MarkdownString(val, true);
        ms.isTrusted = trustedCommands;
        ms.supportThemeIcons = true;
        ms.supportHtml = true;
        return ms;
    });
    return hover;
}

/**
 * Start the `svlang lsp` language server, register file watchers, and refresh UI views.
 *
 * @param context - Extension activation context.
 */
export async function startServer(context: vscode.ExtensionContext): Promise<void> {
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
        const invalidate = () => ui?.triageProvider.markStale();
        watchers.push(source.onDidCreate(invalidate), source.onDidDelete(invalidate), source.onDidChange(invalidate));
    }

    const rawServerPath = getSetting<string>('serverPath', 'navigation.serverPath', 'svlang').trim();
    const serverPath = rawServerPath === 'dv-lsp' || rawServerPath === 'dv-lsp.exe' ? 'svlang' : rawServerPath;
    const exe = resolveExecutable(context, serverPath, 'svlang');
    if (!exe) {
        warnMissingBinary('svlang', 'svlang.serverPath', 'linting and code browsing');
        patchLatestStatus({ state: 'error' });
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
        documentSelector: DOCUMENT_SELECTOR,
        synchronize: { fileEvents: [watcher, configWatcher] },
        initializationOptions,
        middleware: {
            provideCodeActions: async (document, range, actionContext, token, next) => {
                const actions = await next(document, range, actionContext, token);
                if (token.isCancellationRequested || !isSvSourceDocument(document)) {
                    return actions;
                }
                return mergeQuickFixes(actions ?? [], document, actionContext);
            },
            provideHover: async (document, position, token, next) => {
                const hover = await next(document, position, token);
                if (!hover) {
                    return hover;
                }
                return scopeHoverTrust(hover);
            }
        }
    };

    client = new LanguageClient('svlang', 'svlang', serverOptions, clientOptions);
    client.onNotification('svlang/status', (st: ServerStatus) => {
        const wasIndexing = latestStatus.state === 'indexing';
        patchLatestStatus(st);
        if (wasIndexing && st.state !== 'indexing') {
            void refreshProjectInfo(Boolean(ui?.projectTreeView.visible));
            if (ui?.rtlTreeView.visible) {
                ui.rtlProvider.refresh();
            }
            if (ui?.uvmTreeView.visible) {
                ui.uvmProvider.refresh();
            }
        }
    });

    try {
        await client.start();
        const snap = await client.sendRequest<ServerStatus>('svlang/status', {});
        if (snap) {
            latestStatus = { ...latestStatus, ...snap };
        }
        await refreshProjectInfo(Boolean(ui?.projectTreeView.visible));
        ui?.statusBar.updateStatus(latestStatus, latestProject);
        if (ui?.rtlTreeView.visible) {
            ui.rtlProvider.refresh();
        }
        if (ui?.uvmTreeView.visible) {
            ui.uvmProvider.refresh();
        }
        await refreshAllVisibleInactiveRegions();
    } catch (err) {
        vscode.window.showErrorMessage(`svlang: could not start ${exe}: ${err}`);
        patchLatestStatus({ state: 'error' });
    }
}

/**
 * Dispose active file watchers and stop the running `svlang lsp` client.
 */
export async function stopServer(): Promise<void> {
    for (const w of watchers.splice(0)) {
        w.dispose();
    }
    if (client) {
        const c = client;
        client = undefined;
        await c.stop().catch(() => undefined);
    }
}

/**
 * Dispose all module-level UI resources (macro emitter, inactive decoration,
 * tree providers, status bar) on extension deactivation.
 */
export function disposeResources(): void {
    resetInactiveDecoration();
    macroVirtualDocs.clear();
    if (macroDocEmitter) {
        macroDocEmitter.dispose();
        macroDocEmitter = undefined;
    }
    if (ui) {
        ui.projectProvider.dispose();
        ui.rtlProvider.dispose();
        ui.uvmProvider.dispose();
        ui.traceProvider.dispose();
        ui.triageProvider.dispose();
        ui.statusBar.dispose();
        ui = undefined;
    }
}

/**
 * Fetch the latest project compile order and target metadata from `svlang lsp`.
 *
 * @param refreshTree - When `true`, also fire a refresh on the Project tree view.
 */
export async function refreshProjectInfo(refreshTree: boolean): Promise<void> {
    if (!client) {
        return;
    }
    try {
        const request = ++projectInfoRequest;
        const info = await client.sendRequest<ProjectInfo>('svlang/projectInfo', {
            activeUri: activeSvUriString()
        });
        if (info && request === projectInfoRequest) {
            ui?.triageProvider.selectProject(info.root);
            latestProject = info;
            ui?.statusBar.updateProject(latestProject);
            if (refreshTree) {
                ui?.projectProvider.refresh();
            }
        }
    } catch {
        // Ignore transient requests during restart.
    }
}

/**
 * Push live lint configuration updates to `svlang lsp` without restarting.
 */
export async function pushLiveLintOptions(): Promise<void> {
    if (!client) {
        return;
    }
    const opts = collectLintOptions();
    await client.sendRequest('svlang/setLintOptions', opts).catch(() => undefined);
    const snap = await client.sendRequest<ServerStatus>('svlang/status', {}).catch(() => undefined);
    if (snap) {
        patchLatestStatus(snap);
    } else {
        ui?.statusBar.updateStatus(latestStatus, latestProject);
    }
}

/**
 * Ensure an editor decoration type exists with the configured inactive-region opacity.
 *
 * @returns Active `vscode.TextEditorDecorationType`.
 */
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

/** Dispose the current inactive-region decoration type so it is recreated on next use. */
export function resetInactiveDecoration(): void {
    inactiveDecoration?.dispose();
    inactiveDecoration = undefined;
    currentOpacity = -1;
}

/**
 * Query `svlang/inactiveRanges` and apply dimming decorations for one editor.
 *
 * @param editor - Visible text editor to decorate.
 */
export async function refreshInactiveRegions(editor: vscode.TextEditor): Promise<void> {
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

/** Refresh inactive preprocessor decorations across all visible SystemVerilog editors. */
export async function refreshAllVisibleInactiveRegions(): Promise<void> {
    await Promise.all(vscode.window.visibleTextEditors.map(ed => refreshInactiveRegions(ed)));
}
