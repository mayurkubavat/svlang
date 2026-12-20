/**
 * VS Code extension entry point wiring the svlang language server, dual status
 * bar, five Explorer views, virtual macro expansion provider, and commands.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import {
    activeSvUriString,
    bindUiRefs,
    disposeResources,
    evictMacroDoc,
    getClient,
    getLastActiveSvUri,
    getLatestProject,
    getLatestStatus,
    getMacroDocEmitter,
    pushLiveLintOptions,
    readMacroDoc,
    refreshAllVisibleInactiveRegions,
    refreshInactiveRegions,
    refreshProjectInfo,
    resetInactiveDecoration,
    setLastActiveSvUri,
    startServer,
    stopServer
} from './client';
import {
    isSvDocument,
    isSvSourceDocument,
    maybePromoteIpxactDocument,
    syncExtraExtensions
} from './config';
import { registerCommands } from './commands';
import { StatusBarController } from './statusBar';
import { MACRO_SCHEME } from './types';
import {
    LintTriageProvider,
    ProjectFilesProvider,
    RtlHierarchyProvider,
    SignalTraceProvider,
    UvmHierarchyProvider
} from './views';

/**
 * Activate the svlang VS Code extension, register views and commands, and start `svlang lsp`.
 *
 * @param context - VS Code extension activation context.
 */
export async function activate(context: vscode.ExtensionContext): Promise<void> {
    await vscode.commands.executeCommand('setContext', 'svlang.active', true);

    const statusBar = new StatusBarController();
    const projectProvider = new ProjectFilesProvider(
        () => getLatestProject(),
        () => refreshProjectInfo(false)
    );
    const projectTreeView = vscode.window.createTreeView('svlang.projectFiles', {
        treeDataProvider: projectProvider,
        showCollapseAll: true
    });
    const rtlProvider = new RtlHierarchyProvider(
        () => getClient(),
        () => getLatestStatus(),
        () => activeSvUriString()
    );
    const rtlTreeView = vscode.window.createTreeView('svlang.rtlHierarchy', {
        treeDataProvider: rtlProvider,
        showCollapseAll: true
    });
    const uvmProvider = new UvmHierarchyProvider(
        () => getClient(),
        () => getLatestStatus(),
        () => activeSvUriString()
    );
    const uvmTreeView = vscode.window.createTreeView('svlang.uvmHierarchy', {
        treeDataProvider: uvmProvider,
        showCollapseAll: true
    });
    const traceProvider = new SignalTraceProvider();
    const triageProvider = new LintTriageProvider();
    const triageTreeView = vscode.window.createTreeView('svlang.lintTriage', {
        treeDataProvider: triageProvider,
        showCollapseAll: true
    });

    bindUiRefs({
        statusBar,
        projectProvider,
        projectTreeView,
        rtlProvider,
        rtlTreeView,
        uvmProvider,
        uvmTreeView,
        traceProvider,
        triageProvider,
        triageTreeView
    });

    if (vscode.window.activeTextEditor && isSvDocument(vscode.window.activeTextEditor.document)) {
        setLastActiveSvUri(vscode.window.activeTextEditor.document.uri.toString());
    }

    const macroEmitter = getMacroDocEmitter();

    context.subscriptions.push(
        statusBar,
        projectProvider,
        rtlProvider,
        uvmProvider,
        traceProvider,
        triageProvider,
        projectTreeView,
        projectTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                void refreshProjectInfo(true);
            }
        }),
        rtlTreeView,
        rtlTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                rtlProvider.refresh();
            }
        }),
        uvmTreeView,
        uvmTreeView.onDidChangeVisibility(e => {
            if (e.visible) {
                uvmProvider.refresh();
            }
        }),
        triageTreeView,
        vscode.window.registerTreeDataProvider('svlang.signalTrace', traceProvider),
        vscode.workspace.registerTextDocumentContentProvider(MACRO_SCHEME, {
            onDidChange: macroEmitter.event,
            provideTextDocumentContent: (uri: vscode.Uri) => readMacroDoc(uri)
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
        vscode.workspace.onDidCloseTextDocument(doc => {
            if (doc.uri.scheme === MACRO_SCHEME) {
                evictMacroDoc(doc.uri.toString());
            }
        }),
        vscode.window.onDidChangeActiveTextEditor(ed => {
            statusBar.updateVisibility();
            if (ed) {
                if (isSvDocument(ed.document)) {
                    const nextUri = ed.document.uri.toString();
                    const prev = getLastActiveSvUri();
                    const prevDir = prev ? path.dirname(vscode.Uri.parse(prev).fsPath) : '';
                    const nextDir = path.dirname(ed.document.uri.fsPath);
                    setLastActiveSvUri(nextUri);
                    if (prevDir !== nextDir) {
                        void refreshProjectInfo(Boolean(projectTreeView.visible));
                        if (rtlTreeView.visible) {
                            rtlProvider.refresh();
                        }
                        if (uvmTreeView.visible) {
                            uvmProvider.refresh();
                        }
                    }
                }
                void refreshInactiveRegions(ed);
            }
        }),
        vscode.workspace.onDidChangeTextDocument(ev => {
            if (ev.contentChanges.length && isSvDocument(ev.document)) {
                triageProvider.markStale();
            }
            const ed = vscode.window.activeTextEditor;
            if (ed && ed.document === ev.document && isSvSourceDocument(ed.document)) {
                void refreshInactiveRegions(ed);
            }
        }),
        vscode.workspace.onDidSaveTextDocument(doc => {
            if (isSvDocument(doc)) {
                triageProvider.markStale();
                if (projectTreeView.visible) {
                    void refreshProjectInfo(true);
                }
                if (rtlTreeView.visible) {
                    rtlProvider.refresh();
                }
                if (uvmTreeView.visible) {
                    uvmProvider.refresh();
                }
            }
        }),
        vscode.workspace.onDidChangeConfiguration(async e => {
            if (!e.affectsConfiguration('svlang') && !e.affectsConfiguration('svlang-lint')) {
                return;
            }
            triageProvider.markStale();
            if (e.affectsConfiguration('svlang.files.extraExtensions')) {
                await syncExtraExtensions();
            }
            if (e.affectsConfiguration('svlang.statusBar.show')) {
                statusBar.updateVisibility();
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
                await refreshProjectInfo(Boolean(projectTreeView.visible));
                await refreshAllVisibleInactiveRegions();
            }
        })
    );

    await syncExtraExtensions();
    await startServer(context);
    statusBar.updateStatus(getLatestStatus(), getLatestProject());
    statusBar.updateVisibility();
}

/**
 * Stop the language server and dispose all emitters, providers, and decorations.
 *
 * @returns Promise resolving when the language server has stopped cleanly.
 */
export async function deactivate(): Promise<void> {
    try {
        await stopServer();
    } finally {
        disposeResources();
    }
}
